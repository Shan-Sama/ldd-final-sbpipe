#!/usr/bin/env bash
set -u

MODULE="${1:-$HOME/sbpipe.ko}"
VARIANT="${VARIANT:-correct}"
STRESS_SEC="${STRESS_SEC:-60}"
OUT_DIR="$HOME/logs/$VARIANT"
RUN_ID="$(date +%s)"
FAIL=0

mkdir -p "$OUT_DIR"

# Xac thuc sudo truoc khi chay de khong bi hoi mat khau giua chung
sudo -v || { echo "FAIL: sudo authentication failed"; exit 1; }

DMESG_BEFORE=$(sudo dmesg | wc -l)
exec > >(tee "$OUT_DIR/test_run.log") 2>&1

klog() {
    echo "sbpipe-test[$RUN_ID]: $*" | sudo tee /dev/kmsg >/dev/null
}

reload_mod() {
    local cap="$1"
    sudo rmmod sbpipe 2>/dev/null || true
    sudo insmod "$MODULE" capacity="$cap" || return 1
    sudo chown "$(id -u):$(id -g)" /dev/sbpipe0 /dev/sbpipe1
    sudo chmod 660 /dev/sbpipe0 /dev/sbpipe1
}

run_tc() {
    local tc="$1"
    local desc="$2"
    shift 2
    echo ""
    echo "[$tc] $desc"
    klog "[$tc] begin"
    "$@"
    local rc=$?
    klog "[$tc] end (rc=$rc)"
    if [ "$rc" -eq 0 ]; then
        echo "  [OK] $tc passed"
    else
        echo "  [FAIL] $tc failed (rc=$rc)"
        FAIL=1
    fi
}

echo "------------------------------------------------------------"
echo "sbpipe test suite - variant: $VARIANT - $(date -u '+%Y-%m-%d %H:%M:%S UTC')"
echo "------------------------------------------------------------"
echo "kernel   : $(uname -r) ($(uname -m))"
echo "host     : $(hostname)"
echo "cpus     : $(nproc)"
echo "module   : $MODULE"
echo "stress   : ${STRESS_SEC}s"
echo "run id   : $RUN_ID"

# TC01 + TC02 + TC04 + TC07 + TC10 + TC11 + TC12 + TC13
tc_basic_suite() {
    reload_mod 64 || return 1
    ls -l /dev/sbpipe0 /dev/sbpipe1
    cat /sys/class/sbpipe/sbpipe0/dev /sys/class/sbpipe/sbpipe1/dev
    ~/test_basic
}
run_tc "TC01-TC02-TC04-TC07-TC10-TC13" "Co ban: doc lap, FIFO, EOF, nonblock read, EFAULT, poll, lseek" tc_basic_suite

# TC03: reader ngu cho du lieu
tc_blocking_read() {
    reload_mod 64 || return 1
    local t0 t1 out
    t0=$(date +%s)
    { sleep 2; printf "WAKEUP\n"; } > /dev/sbpipe0 &
    local wpid=$!
    out=$(cat /dev/sbpipe0)
    t1=$(date +%s)
    wait "$wpid" 2>/dev/null || true
    local dt=$((t1 - t0))
    echo "  data='$out' elapsed=${dt}s"
    [ "$out" = "WAKEUP" ] && [ "$dt" -ge 1 ]
}
run_tc "TC03" "read() khi rong va con writer phai ngu cho du lieu" tc_blocking_read

# TC05: writer ngu cho khi buffer day
tc_blocking_write() {
    reload_mod 64 || return 1
    python3 -c '
import os, time, subprocess, sys
t0 = time.monotonic()
p = subprocess.Popen(["bash", "-c", "sleep 2; dd if=/dev/sbpipe0 bs=64 count=1 status=none >/dev/null; cat /dev/sbpipe0"], stdout=subprocess.PIPE)
fd = os.open("/dev/sbpipe0", os.O_WRONLY)
n1 = os.write(fd, b"A"*64)
t_mid = time.monotonic()
n2 = os.write(fd, b"B"*10)
dt = time.monotonic() - t_mid
os.close(fd)
out, _ = p.communicate(timeout=5)
print(f"  write1={n1} write2={n2} blocked={dt:.2f}s tail={out!r}")
assert n1 == 64 and n2 == 10 and dt >= 1.5 and out == b"B"*10
'
}
run_tc "TC05" "write() khi buffer day phai ngu cho reader giai phong cho" tc_blocking_write

# TC08: O_NONBLOCK write khi day
tc_nonblock_write() {
    reload_mod 64 || return 1
    python3 -c '
import os, errno
fd = os.open("/dev/sbpipe0", os.O_RDWR | os.O_NONBLOCK)
n = os.write(fd, b"X"*64)
try:
    os.write(fd, b"Y")
    raise AssertionError("expected EAGAIN")
except OSError as e:
    print(f"  fill={n}, write_full errno={e.errno} ({errno.errorcode[e.errno]})")
    assert e.errno == errno.EAGAIN
os.close(fd)
'
}
run_tc "TC08" "write() voi O_NONBLOCK khi day tra EAGAIN" tc_nonblock_write

# TC09: signal ngat khi dang ngu
tc_signal_interrupt() {
    reload_mod 64 || return 1
    python3 -c '
import os, signal, errno, time
class GotSignal(Exception):
    pass
def handler(signum, frame):
    raise GotSignal(signum)
signal.signal(signal.SIGALRM, handler)
signal.siginterrupt(signal.SIGALRM, True)
wfd = os.open("/dev/sbpipe0", os.O_WRONLY)
rfd = os.open("/dev/sbpipe0", os.O_RDONLY)
t0 = time.monotonic()
signal.alarm(1)
try:
    os.read(rfd, 16)
    raise AssertionError("read was not interrupted")
except GotSignal:
    dt = time.monotonic() - t0
    print(f"  read interrupted by SIGALRM after {dt:.2f}s (EINTR/-ERESTARTSYS)")
finally:
    signal.alarm(0)
    os.close(rfd)
    os.close(wfd)
'
}
run_tc "TC09" "read() dang ngu nhan SIGINT phai bi ngat" tc_signal_interrupt

# TC14: rmmod khi con file mo bi tu choi
tc_rmmod_busy() {
    reload_mod 64 || return 1
    exec 3<>/dev/sbpipe0
    if sudo rmmod sbpipe 2>&1; then
        exec 3>&-
        return 1
    fi
    exec 3>&-
    return 0
}
run_tc "TC14" "rmmod bi tu choi khi con file descriptor mo" tc_rmmod_busy

# TC06 + TC16 + TC17: Stress test 4W+4R
tc_stress() {
    reload_mod 4096 || return 1
    ~/test_concurrent "$STRESS_SEC"
}
run_tc "TC06-TC16-TC17" "Stress test 4W+4R (${STRESS_SEC}s), atomic 64B, checksum & bitmap" tc_stress

# TC15: Go module sach se
tc_rmmod_clean() {
    sudo rmmod sbpipe && ! lsmod | grep -q '^sbpipe'
}
run_tc "TC15" "rmmod sach se sau khi dong het file" tc_rmmod_clean

# Kiem tra dmesg trong phien chay
echo ""
echo "[DMESG] Kiem tra oops/BUG/WARNING/Call Trace"
sudo dmesg | tail -n +"$((DMESG_BEFORE + 1))" > "$OUT_DIR/dmesg_suite.log"
sudo dmesg > "$OUT_DIR/dmesg.log"

if grep -Eqi 'oops|BUG:|WARNING:|Call Trace:' "$OUT_DIR/dmesg_suite.log"; then
    echo "  [FAIL] Phat hien canh bao kernel trong dmesg!"
    grep -Ei 'oops|BUG:|WARNING:|Call Trace:' "$OUT_DIR/dmesg_suite.log"
    FAIL=1
else
    echo "  [OK] dmesg sach (0 oops/BUG/WARNING)"
fi

echo ""
echo "------------------------------------------------------------"
echo "SUMMARY: $([ "$FAIL" -eq 0 ] && echo "ALL PASS" || echo "FAILED")"
echo "Logs saved to: $OUT_DIR/{test_run.log,dmesg_suite.log,dmesg.log}"
echo "------------------------------------------------------------"
exit "$FAIL"
