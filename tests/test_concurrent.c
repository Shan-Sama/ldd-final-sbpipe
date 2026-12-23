#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define DEV       "/dev/sbpipe0"
#define N_WRITERS 4
#define N_READERS 4

struct __attribute__((packed)) msg {
    uint32_t magic;
    uint32_t writer_id;
    uint32_t seq;
    uint32_t checksum;
    uint8_t  payload[48];
};

/* Moi writer ghi toi da vai trieu ban tin; dung bang dong theo block */
#define BITMAP_BITS (1U << 20) /* ho tro toi ~1M ban tin/writer */
static uint8_t seen[N_WRITERS][BITMAP_BITS / 8];
static pthread_mutex_t seen_lock = PTHREAD_MUTEX_INITIALIZER;

static _Atomic int stop_flag = 0;
static _Atomic uint64_t total_sent = 0;
static _Atomic uint64_t total_recv = 0;
static _Atomic uint64_t err_torn = 0;
static _Atomic uint64_t err_corrupt = 0;
static _Atomic uint64_t err_dup = 0;
static _Atomic uint64_t err_sys = 0;
static uint32_t writer_count[N_WRITERS];

static uint32_t calc_checksum(const struct msg *m) {
    uint32_t c = m->magic ^ m->writer_id ^ m->seq;
    for (int i = 0; i < 48; i++)
        c = c * 31 + m->payload[i];
    return c;
}

static void *writer_fn(void *arg) {
    uint32_t id = (uint32_t)(uintptr_t)arg;
    int fd = open(DEV, O_WRONLY);
    if (fd < 0) { perror("open writer"); err_sys++; return NULL; }

    uint32_t seq = 0;
    while (!stop_flag && seq < BITMAP_BITS) {
        struct msg m;
        m.magic = 0x53425050U;
        m.writer_id = id;
        m.seq = seq;
        memset(m.payload, (int)('A' + id), sizeof(m.payload));
        m.checksum = calc_checksum(&m);

        ssize_t n = write(fd, &m, sizeof(m));
        if (n != (ssize_t)sizeof(m)) {
            if (n < 0 && errno == EINTR) continue;
            fprintf(stderr, "writer %u write=%zd errno=%d\n", id, n, errno);
            err_sys++;
            break;
        }
        seq++;
        total_sent++;
    }
    writer_count[id] = seq;
    close(fd);
    return NULL;
}

static void *reader_fn(void *arg) {
    (void)arg;
    int fd = open(DEV, O_RDONLY);
    if (fd < 0) { perror("open reader"); err_sys++; return NULL; }

    struct msg m;
    while (1) {
        ssize_t n = read(fd, &m, sizeof(m));
        if (n == 0) break; /* EOF khi tat ca writer dong */
        if (n < 0) {
            if (errno == EINTR) continue;
            perror("read");
            err_sys++;
            break;
        }
        if (n != (ssize_t)sizeof(m)) {
            fprintf(stderr, "short/torn read: %zd bytes\n", n);
            err_torn++;
            continue;
        }
        if (m.magic != 0x53425050U || m.writer_id >= N_WRITERS ||
            m.seq >= BITMAP_BITS || m.checksum != calc_checksum(&m)) {
            fprintf(stderr, "corrupted msg! magic=0x%x wid=%u seq=%u\n",
                    m.magic, m.writer_id, m.seq);
            err_corrupt++;
            continue;
        }
        for (int i = 0; i < 48; i++) {
            if (m.payload[i] != (uint8_t)('A' + m.writer_id)) {
                err_corrupt++;
                break;
            }
        }

        pthread_mutex_lock(&seen_lock);
        uint8_t mask = (uint8_t)(1U << (m.seq & 7));
        if (seen[m.writer_id][m.seq >> 3] & mask) {
            err_dup++;
        } else {
            seen[m.writer_id][m.seq >> 3] |= mask;
        }
        pthread_mutex_unlock(&seen_lock);
        total_recv++;
    }
    close(fd);
    return NULL;
}

int main(int argc, char **argv) {
    int duration = (argc > 1) ? atoi(argv[1]) : 60;
    pthread_t wt[N_WRITERS], rt[N_READERS];
    struct timespec t0, t1;

    printf("=== SBPIPE CONCURRENT STRESS TEST ===\n");
    printf("config: writers=%d readers=%d msg_size=%zu duration=%ds\n",
           N_WRITERS, N_READERS, sizeof(struct msg), duration);

    clock_gettime(CLOCK_MONOTONIC, &t0);
    for (int i = 0; i < N_READERS; i++)
        pthread_create(&rt[i], NULL, reader_fn, (void *)(uintptr_t)i);
    for (int i = 0; i < N_WRITERS; i++)
        pthread_create(&wt[i], NULL, writer_fn, (void *)(uintptr_t)i);

    sleep((unsigned int)duration);
    stop_flag = 1;

    for (int i = 0; i < N_WRITERS; i++)
        pthread_join(wt[i], NULL);
    for (int i = 0; i < N_READERS; i++)
        pthread_join(rt[i], NULL);
    clock_gettime(CLOCK_MONOTONIC, &t1);

    uint64_t missing = 0;
    for (int w = 0; w < N_WRITERS; w++) {
        for (uint32_t s = 0; s < writer_count[w]; s++) {
            if (!(seen[w][s >> 3] & (uint8_t)(1U << (s & 7))))
                missing++;
        }
    }

    double elapsed = (t1.tv_sec - t0.tv_sec) + (t1.tv_nsec - t0.tv_nsec) / 1e9;
    double rate = (double)total_recv / (elapsed > 0 ? elapsed : 1.0);

    printf("elapsed=%.2fs throughput=%.0f msg/s (%.2f MB/s)\n",
           elapsed, rate, (rate * sizeof(struct msg)) / (1024.0 * 1024.0));
    printf("sent=%lu recv=%lu (w0=%u w1=%u w2=%u w3=%u)\n",
           (unsigned long)total_sent, (unsigned long)total_recv,
           writer_count[0], writer_count[1], writer_count[2], writer_count[3]);
    printf("errors: torn=%lu corrupt=%lu dup=%lu missing=%lu sys=%lu\n",
           (unsigned long)err_torn, (unsigned long)err_corrupt,
           (unsigned long)err_dup, (unsigned long)missing,
           (unsigned long)err_sys);

    if (err_torn || err_corrupt || err_dup || missing || err_sys ||
        total_sent != total_recv) {
        puts("RESULT: FAIL");
        return 1;
    }
    puts("RESULT: PASS");
    return 0;
}
