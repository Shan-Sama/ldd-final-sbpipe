// SPDX-License-Identifier: GPL-2.0
#include <linux/module.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/fs.h>
#include <linux/cdev.h>
#include <linux/device.h>
#include <linux/err.h>
#include <linux/uaccess.h>
#include <linux/errno.h>
#include <linux/slab.h>
#include <linux/mm.h>
#include <linux/spinlock.h>
#include <linux/mutex.h>
#include <linux/wait.h>
#include <linux/poll.h>
#include <linux/sched.h>
#include <linux/string.h>

#define PIPE_DEV_NAME    "sbpipe"
#define PIPE_DEV_COUNT   2
#define PIPE_ATOMIC_MAX  64
#define PIPE_CAP_MAX     (1024 * 1024)

static unsigned int capacity = 4096;
module_param(capacity, uint, 0444);
MODULE_PARM_DESC(capacity, "Ring buffer capacity in bytes (64..1048576)");

struct pipe_ctx {
    struct cdev cdev;
    dev_t devt;
    char *buf;
    size_t cap;
    size_t head;
    size_t tail;
    size_t used;
    spinlock_t lock;
    struct mutex rd_lock;
    wait_queue_head_t rd_wq;
    wait_queue_head_t wr_wq;
    unsigned int writers;
};

static struct pipe_ctx pipes[PIPE_DEV_COUNT];
static dev_t base_dev;
static struct class *pipe_cls;

static bool can_read(struct pipe_ctx *p)
{
    return READ_ONCE(p->used) > 0 || READ_ONCE(p->writers) == 0;
}

static bool can_write(struct pipe_ctx *p, size_t need)
{
    return READ_ONCE(p->used) <= p->cap - need;
}

static void ring_push(struct pipe_ctx *p, const char *src, size_t len)
{
    size_t chunk = min(len, p->cap - p->tail);
    memcpy(p->buf + p->tail, src, chunk);
    if (len > chunk)
        memcpy(p->buf, src + chunk, len - chunk);
    p->tail = (p->tail + len) % p->cap;
    p->used += len;
}

static void ring_peek(struct pipe_ctx *p, char *dst, size_t len)
{
    size_t chunk = min(len, p->cap - p->head);
    memcpy(dst, p->buf + p->head, chunk);
    if (len > chunk)
        memcpy(dst + chunk, p->buf, len - chunk);
}

static void ring_drop(struct pipe_ctx *p, size_t len)
{
    p->head = (p->head + len) % p->cap;
    p->used -= len;
}

static int pipe_open(struct inode *inode, struct file *filp)
{
    struct pipe_ctx *p;
    unsigned long flags;

    p = container_of(inode->i_cdev, struct pipe_ctx, cdev);
    filp->private_data = p;
    stream_open(inode, filp);

    if (filp->f_mode & FMODE_WRITE) {
        spin_lock_irqsave(&p->lock, flags);
        p->writers++;
        spin_unlock_irqrestore(&p->lock, flags);
        wake_up_interruptible(&p->rd_wq);
    }

    pr_info("sbpipe: opened minor=%u\n", iminor(inode));
    return 0;
}

static int pipe_release(struct inode *inode, struct file *filp)
{
    struct pipe_ctx *p = filp->private_data;
    unsigned long flags;

    if (filp->f_mode & FMODE_WRITE) {
        spin_lock_irqsave(&p->lock, flags);
        if (p->writers > 0)
            p->writers--;
        spin_unlock_irqrestore(&p->lock, flags);
        wake_up_interruptible(&p->rd_wq);
    }

    pr_info("sbpipe: released minor=%u\n", iminor(inode));
    return 0;
}

static ssize_t pipe_read(struct file *filp, char __user *ubuf,
                         size_t len, loff_t *ppos)
{
    struct pipe_ctx *p = filp->private_data;
    char *tmp;
    size_t n;
    unsigned long flags;
    int rc;

    (void)ppos;
    if (len == 0)
        return 0;

    rc = mutex_lock_interruptible(&p->rd_lock);
    if (rc)
        return -ERESTARTSYS;

    tmp = kmalloc(min(len, p->cap), GFP_KERNEL);
    if (!tmp) {
        mutex_unlock(&p->rd_lock);
        return -ENOMEM;
    }

    for (;;) {
        spin_lock_irqsave(&p->lock, flags);

        if (p->used > 0) {
            n = min(len, p->used);
            ring_peek(p, tmp, n);
            spin_unlock_irqrestore(&p->lock, flags);

            if (copy_to_user(ubuf, tmp, n)) {
                kfree(tmp);
                mutex_unlock(&p->rd_lock);
                return -EFAULT;
            }

            spin_lock_irqsave(&p->lock, flags);
            ring_drop(p, n);
            spin_unlock_irqrestore(&p->lock, flags);

            wake_up_interruptible(&p->wr_wq);
            kfree(tmp);
            mutex_unlock(&p->rd_lock);
            return n;
        }

        if (p->writers == 0) {
            spin_unlock_irqrestore(&p->lock, flags);
            kfree(tmp);
            mutex_unlock(&p->rd_lock);
            return 0;
        }

        spin_unlock_irqrestore(&p->lock, flags);

        if (filp->f_flags & O_NONBLOCK) {
            kfree(tmp);
            mutex_unlock(&p->rd_lock);
            return -EAGAIN;
        }

        rc = wait_event_interruptible(p->rd_wq, can_read(p));
        if (rc) {
            kfree(tmp);
            mutex_unlock(&p->rd_lock);
            return -ERESTARTSYS;
        }
    }
}

static ssize_t pipe_write(struct file *filp, const char __user *ubuf,
                          size_t len, loff_t *ppos)
{
    struct pipe_ctx *p = filp->private_data;
    char tmp[PIPE_ATOMIC_MAX];
    size_t n;
    unsigned long flags;
    int rc;

    (void)ppos;
    if (len == 0)
        return 0;

    n = min(len, (size_t)PIPE_ATOMIC_MAX);
    if (copy_from_user(tmp, ubuf, n))
        return -EFAULT;

    for (;;) {
        /* BUG: spin_lock_irqsave removed */ (void)flags;

        if (p->cap - p->used >= n) {
            ring_push(p, tmp, n);
            /* BUG: spin_unlock_irqrestore removed */
            wake_up_interruptible(&p->rd_wq);
            return n;
        }

        /* BUG: spin_unlock_irqrestore removed */

        if (filp->f_flags & O_NONBLOCK)
            return -EAGAIN;

        rc = wait_event_interruptible(p->wr_wq, can_write(p, n));
        if (rc)
            return -ERESTARTSYS;
    }
}

static __poll_t pipe_poll(struct file *filp, poll_table *wait)
{
    struct pipe_ctx *p = filp->private_data;
    __poll_t mask = 0;
    unsigned long flags;

    poll_wait(filp, &p->rd_wq, wait);
    poll_wait(filp, &p->wr_wq, wait);

    spin_lock_irqsave(&p->lock, flags);
    if (p->used > 0)
        mask |= EPOLLIN | EPOLLRDNORM;
    if (p->used < p->cap)
        mask |= EPOLLOUT | EPOLLWRNORM;
    spin_unlock_irqrestore(&p->lock, flags);

    return mask;
}

static const struct file_operations pipe_fops = {
    .owner   = THIS_MODULE,
    .open    = pipe_open,
    .release = pipe_release,
    .read    = pipe_read,
    .write   = pipe_write,
    .poll    = pipe_poll,
    .llseek  = no_llseek,
};

static int __init pipe_init(void)
{
    int rc, i;
    int bufs_ok = 0;
    int devs_ok = 0;
    struct device *devnode;

    if (capacity < PIPE_ATOMIC_MAX || capacity > PIPE_CAP_MAX) {
        pr_err("sbpipe: invalid capacity=%u\n", capacity);
        return -EINVAL;
    }

    for (i = 0; i < PIPE_DEV_COUNT; i++) {
        pipes[i].cap = capacity;
        pipes[i].head = 0;
        pipes[i].tail = 0;
        pipes[i].used = 0;
        pipes[i].writers = 0;
        spin_lock_init(&pipes[i].lock);
        mutex_init(&pipes[i].rd_lock);
        init_waitqueue_head(&pipes[i].rd_wq);
        init_waitqueue_head(&pipes[i].wr_wq);

        pipes[i].buf = kvzalloc(capacity, GFP_KERNEL);
        if (!pipes[i].buf) {
            rc = -ENOMEM;
            goto fail_bufs;
        }
        bufs_ok++;
    }

    rc = alloc_chrdev_region(&base_dev, 0, PIPE_DEV_COUNT, PIPE_DEV_NAME);
    if (rc < 0)
        goto fail_bufs;

    pipe_cls = class_create(THIS_MODULE, PIPE_DEV_NAME);
    if (IS_ERR(pipe_cls)) {
        rc = PTR_ERR(pipe_cls);
        goto fail_region;
    }

    for (i = 0; i < PIPE_DEV_COUNT; i++) {
        pipes[i].devt = MKDEV(MAJOR(base_dev), MINOR(base_dev) + i);
        cdev_init(&pipes[i].cdev, &pipe_fops);
        pipes[i].cdev.owner = THIS_MODULE;

        rc = cdev_add(&pipes[i].cdev, pipes[i].devt, 1);
        if (rc < 0)
            goto fail_devs;

        devnode = device_create(pipe_cls, NULL, pipes[i].devt,
                                NULL, "sbpipe%d", i);
        if (IS_ERR(devnode)) {
            rc = PTR_ERR(devnode);
            cdev_del(&pipes[i].cdev);
            goto fail_devs;
        }

        pr_info("sbpipe: registered sbpipe%d (major=%u, minor=%u, capacity=%u)\n",
                i, MAJOR(pipes[i].devt), MINOR(pipes[i].devt), capacity);
        devs_ok++;
    }

    return 0;

fail_devs:
    while (--devs_ok >= 0) {
        device_destroy(pipe_cls, pipes[devs_ok].devt);
        cdev_del(&pipes[devs_ok].cdev);
    }
    class_destroy(pipe_cls);
fail_region:
    unregister_chrdev_region(base_dev, PIPE_DEV_COUNT);
fail_bufs:
    while (--bufs_ok >= 0) {
        kvfree(pipes[bufs_ok].buf);
        pipes[bufs_ok].buf = NULL;
    }
    return rc;
}

static void __exit pipe_exit(void)
{
    int i;

    for (i = PIPE_DEV_COUNT - 1; i >= 0; i--) {
        device_destroy(pipe_cls, pipes[i].devt);
        cdev_del(&pipes[i].cdev);
        kvfree(pipes[i].buf);
        pipes[i].buf = NULL;
    }
    class_destroy(pipe_cls);
    unregister_chrdev_region(base_dev, PIPE_DEV_COUNT);
    pr_info("sbpipe: unregistered %d device(s)\n", PIPE_DEV_COUNT);
}

module_init(pipe_init);
module_exit(pipe_exit);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("Phung Khac Tam");
MODULE_DESCRIPTION("Concurrent stream character pipe driver");
