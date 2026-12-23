#!/usr/bin/env bash
set -e

STRESS_SEC="${1:-60}"
ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
TEST_LOG="$ROOT_DIR/test_log.txt"

# Lưu toàn bộ đầu ra kiểm thử vào test_log.txt đồng thời in ra màn hình
exec > >(tee "$TEST_LOG") 2>&1

echo "=== [0] Test session started at $(date) ==="
echo "Kernel: $(uname -r) | CPUs: $(nproc)"
echo "Saving test log to: $TEST_LOG"

echo "=== [1] Compiling C test suite ==="
gcc -O2 -Wall -pthread "$ROOT_DIR/tests/test_sbpipe.c" -o "$ROOT_DIR/tests/test_sbpipe"

echo "=== [2] Loading sbpipe kernel module ==="
sudo rmmod sbpipe 2>/dev/null || true
sudo insmod "$ROOT_DIR/sbpipe.ko"
ls -l /dev/sbpipe0 /dev/sbpipe1
lsmod | grep sbpipe

echo "=== [3] Running TC01 -> TC20 (stress ${STRESS_SEC}s) ==="
sudo "$ROOT_DIR/tests/test_sbpipe" "$STRESS_SEC"

echo "=== [4] Running TC11: Checking rmmod while device is open ==="
sudo sh -c 'sleep 2 < /dev/sbpipe0' &
HOLDER_PID=$!
sleep 0.3

if sudo rmmod sbpipe 2>&1; then
    echo "[FAIL] TC11: rmmod succeeded while /dev/sbpipe0 was still open"
    wait "$HOLDER_PID" 2>/dev/null || true
    exit 1
else
    echo "[PASS] TC11: rmmod refused while /dev/sbpipe0 is open"
fi

wait "$HOLDER_PID" 2>/dev/null || true
sleep 0.2

if sudo rmmod sbpipe; then
    echo "[PASS] TC11: rmmod succeeded after close and removed /dev/sbpipe*"
else
    echo "[FAIL] TC11: Failed to unload module after closing all files"
    exit 1
fi

echo "=== [5] Quick check dmesg (manual export: sudo dmesg | grep sbpipe > dmesg_log.txt) ==="
if sudo dmesg | tail -n 100 | grep -qiE "oops|BUG:|WARNING:|Call Trace"; then
    echo "[FAIL] Kernel warning/error detected in dmesg"
    exit 1
else
    echo "[PASS] dmesg is clean (no oops/BUG/WARNING)"
fi

echo "=== FINAL RESULT: ALL TESTS PASSED (exit 0) ==="
