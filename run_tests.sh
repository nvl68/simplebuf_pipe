#!/bin/sh
# run_tests.sh - Single test runner for sbpipe.ko (exit 0 iff all pass).
# Usage:
#   sudo ./run_tests.sh          Run full test suite on sbpipe.ko
#   sudo ./run_tests.sh --buggy  Run stress test on sbpipe_buggy.ko (expect fail)

set -u
cd "$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)" || exit 1

[ "$(id -u)" -eq 0 ] || { echo "Run as root"; exit 1; }

PASS=0
FAIL=0
HOLDER_PID=""

pass() { PASS=$((PASS + 1)); echo "[PASS] $1"; }
fail() { FAIL=$((FAIL + 1)); echo "[FAIL] $1"; }
mod_loaded() { grep -q "^$1 " /proc/modules 2>/dev/null; }
unload() { mod_loaded "$1" && rmmod "$1" 2>/dev/null || true; }

cleanup() {
    [ -n "$HOLDER_PID" ] && kill "$HOLDER_PID" 2>/dev/null && wait "$HOLDER_PID" 2>/dev/null
    unload sbpipe
    unload sbpipe_buggy
}
trap cleanup EXIT

if [ "${1:-}" = "--buggy" ]; then
    unload sbpipe
    unload sbpipe_buggy
    insmod ./sbpipe_buggy.ko || { fail "TC18: insmod sbpipe_buggy.ko"; exit 1; }
    if command -v timeout >/dev/null 2>&1; then
        timeout 25 ./test_sbpipe --stress-only
        RC=$?
    else
        ./test_sbpipe --stress-only
        RC=$?
    fi
    unload sbpipe_buggy
    if [ "$RC" -ne 0 ]; then
        pass "TC18: buggy driver failed as expected"
        exit 0
    else
        fail "TC18: buggy driver unexpectedly passed"
        exit 1
    fi
fi

unload sbpipe
unload sbpipe_buggy
dmesg -C 2>/dev/null || dmesg -c >/dev/null 2>&1 || true

# TC01: load module & auto-create /dev/sbpipe0, /dev/sbpipe1
if insmod ./sbpipe.ko && [ -c /dev/sbpipe0 ] && [ -c /dev/sbpipe1 ] && [ -d /sys/class/sbpipe ]; then
    pass "TC01: module loaded and devices created"
else
    fail "TC01: insmod or device creation failed"
    exit 1
fi

# TC03: capacity parameter
rmmod sbpipe || true
if ! insmod ./sbpipe.ko capacity=16 2>/dev/null &&
   insmod ./sbpipe.ko capacity=128 && ./test_sbpipe --check-cap 128 &&
   rmmod sbpipe && insmod ./sbpipe.ko && ./test_sbpipe --check-cap 4096; then
    pass "TC03: capacity parameter"
else
    unload sbpipe
    fail "TC03: capacity parameter"
    exit 1
fi

# TC02, TC04..TC14, TC16
if ./test_sbpipe; then
    pass "C test suite"
else
    fail "C test suite"
fi

# TC15: rmmod refused while open, clean after close
(exec 3</dev/sbpipe0; exec sleep 60) &
HOLDER_PID=$!
sleep 1
if rmmod sbpipe 2>/dev/null; then
    fail "TC15: rmmod succeeded while open"
else
    kill "$HOLDER_PID" 2>/dev/null || true
    wait "$HOLDER_PID" 2>/dev/null || true
    HOLDER_PID=""
    sleep 1
    if rmmod sbpipe && [ ! -e /dev/sbpipe0 ] && [ ! -e /dev/sbpipe1 ] &&
       [ ! -d /sys/class/sbpipe ] && ! mod_loaded sbpipe; then
        pass "TC15: rmmod while open and cleanup"
    else
        fail "TC15: rmmod cleanup failed"
    fi
fi

# TC17: dmesg check
DMESG_OUT="$(dmesg)"
if printf '%s\n' "$DMESG_OUT" | grep -Eiq '(oops|BUG:|WARNING:|Call Trace:|KASAN|UBSAN|lockdep|general protection fault|sleeping function called from invalid context)'; then
    fail "TC17: dmesg contains error/warning"
else
    pass "TC17: dmesg clean"
fi

echo "--- dmesg ---"
printf '%s\n' "$DMESG_OUT"
echo "RESULT: $PASS passed, $FAIL failed"
[ "$FAIL" -eq 0 ]
