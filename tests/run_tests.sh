#!/bin/bash
set -u

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
PROJECT_DIR="$(cd "$SCRIPT_DIR/.." && pwd)"
MODULE_PATH="$PROJECT_DIR/sbpipe.ko"
TEST_BIN="$SCRIPT_DIR/test_sbpipe"
STRESS_SEC="${1:-60}"

TEST_LOG="$PROJECT_DIR/test_log.txt"
DMESG_LOG="$PROJECT_DIR/dmesg_log.txt"

# Chuyen toan bo stdout/stderr ra ca man hinh va file test_log.txt
exec > >(tee "$TEST_LOG") 2>&1

echo "=== [0] Test session started at $(date) ==="
echo "    Kernel: $(uname -r) | CPUs: $(nproc)"
echo "    Saving test log to : $TEST_LOG"
echo "    Saving dmesg log to: $DMESG_LOG"

echo "=== [1] Compiling C test suite ==="
gcc -O2 -Wall -Wextra -pthread "$SCRIPT_DIR/test_sbpipe.c" -o "$TEST_BIN" || exit 1

echo "=== [2] Starting dmesg capture (no dmesg -C) and loading module ==="
sudo dmesg -w --since "now" > "$DMESG_LOG" &
DMESG_PID=$!
sleep 0.2

sudo rmmod sbpipe 2>/dev/null || true
sudo insmod "$MODULE_PATH" || {
    echo "[FAIL] Failed to load $MODULE_PATH"
    sudo kill "$DMESG_PID" 2>/dev/null || true
    exit 1
}
sleep 0.5

if [ ! -e /dev/sbpipe0 ] || [ ! -e /dev/sbpipe1 ]; then
    echo "[FAIL] /dev/sbpipe0 or /dev/sbpipe1 not found"
    sudo kill "$DMESG_PID" 2>/dev/null || true
    exit 1
fi
ls -l /dev/sbpipe0 /dev/sbpipe1
lsmod | grep sbpipe

echo "=== [3] Running TC01 -> TC20 (stress ${STRESS_SEC}s) ==="
sudo "$TEST_BIN" "$STRESS_SEC"
TEST_RC=$?

echo "=== [4] Running TC11: Checking rmmod while device is open ==="
sudo sh -c 'sleep 2 < /dev/sbpipe0' &
HOLDER_PID=$!
sleep 0.3
if sudo rmmod sbpipe 2>&1; then
    echo "[FAIL] TC11: rmmod succeeded while /dev/sbpipe0 was still open"
    TC11_RC=1
else
    echo "[PASS] TC11: rmmod refused while /dev/sbpipe0 is open"
    TC11_RC=0
fi
wait "$HOLDER_PID"

if sudo rmmod sbpipe 2>&1; then
    if [ ! -e /dev/sbpipe0 ] && [ ! -e /dev/sbpipe1 ]; then
        echo "[PASS] TC11: rmmod succeeded after close and removed /dev/sbpipe*"
    else
        echo "[FAIL] TC11: /dev/sbpipe* still exists after rmmod"
        TC11_RC=1
    fi
else
    echo "[FAIL] TC11: Failed to unload module after closing all files"
    TC11_RC=1
fi

sleep 0.3
sudo kill "$DMESG_PID" 2>/dev/null || true
wait "$DMESG_PID" 2>/dev/null || true

echo "=== [5] Checking dmesg captured during test ==="
DMESG_ERR=$(grep -iE "oops|BUG:|WARNING:|Call Trace|general protection" "$DMESG_LOG" || true)
if [ -n "$DMESG_ERR" ]; then
    echo "[FAIL] Errors or warnings detected in dmesg:"
    echo "$DMESG_ERR"
    DMESG_RC=1
else
    echo "[PASS] dmesg is clean (no oops/BUG/WARNING)"
    DMESG_RC=0
fi

echo "--- Captured dmesg lines ($DMESG_LOG) ---"
cat "$DMESG_LOG"
echo "-----------------------------------------"

if [ "$TEST_RC" -eq 0 ] && [ "$TC11_RC" -eq 0 ] && [ "$DMESG_RC" -eq 0 ]; then
    echo "=== FINAL RESULT: ALL TESTS PASSED (exit 0) ==="
    exit 0
else
    echo "=== FINAL RESULT: ONE OR MORE TESTS FAILED (exit 1) ==="
    exit 1
fi
