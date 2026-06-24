#!/bin/sh
set -eu

if [ "$#" -lt 3 ] || [ "$#" -gt 5 ]; then
    echo "usage: $0 <case-path> <guest-image> <out-dir> [max-exits] [timeout-seconds]" >&2
    exit 2
fi

CASE_PATH="$1"
GUEST_IMAGE="$2"
OUT_DIR="$3"
MAX_EXITS="${4:-256}"
TIMEOUT_SECS="${5:-20}"

mkdir -p "$OUT_DIR"

CASE_NAME="$(basename "$CASE_PATH")"
CASE_BASE="${CASE_NAME%.*}"
STDOUT_LOG="$OUT_DIR/${CASE_BASE}.stdout.log"
DMESG_LOG="$OUT_DIR/${CASE_BASE}.dmesg.log"
STATUS_LOG="$OUT_DIR/${CASE_BASE}.status"
CASE_COPY="$OUT_DIR/${CASE_NAME}"
POST_STATUS_COPY="$OUT_DIR/${CASE_BASE}.post"
DEBUGFS_DIR="/sys/kernel/debug/pkvm_fuzz"
DEBUGFS_CTRL="$DEBUGFS_DIR/control"
DEBUGFS_STATUS="$DEBUGFS_DIR/status"
PKVM_DEBUGFS_DIR="/sys/kernel/debug/pkvm"
PKVM_COVERAGE_SET="$PKVM_DEBUGFS_DIR/set_coverage"
PKVM_COVERAGE_RESET="$PKVM_DEBUGFS_DIR/coverage_reset"
PKVM_COVERAGE_BITMAP="$PKVM_DEBUGFS_DIR/coverage_bitmap"
COVERAGE_OUT="$OUT_DIR/${CASE_BASE}.coverage.bin"
COVERAGE_SIZE="${PKVM_FUZZ_COVERAGE_BITMAP_SIZE:-8192}"
SHARE_DIR="${PKVM_FUZZ_SHARE_DIR:-}"

detect_share_dir() {
    awk '$3 == "9p" && $1 == "host_share" { print $2; exit }' /proc/mounts
}

if [ -z "$SHARE_DIR" ]; then
    SHARE_DIR="$(detect_share_dir || true)"
fi

if [ -z "$SHARE_DIR" ]; then
    SHARE_DIR="/mnt/share"
    mkdir -p "$SHARE_DIR"
    mount -t 9p -o trans=virtio,version=9p2000.L host_share "$SHARE_DIR"
fi

if ! mountpoint -q /sys/kernel/debug; then
    mount -t debugfs debugfs /sys/kernel/debug
fi

cp "$CASE_PATH" "$CASE_COPY"
if [ "${PKVM_FUZZ_SKIP_BUILD:-0}" != "1" ]; then
    make -C "$SHARE_DIR/test" >/dev/null
fi

[ -f "$GUEST_IMAGE" ] || {
    echo "guest image not found: $GUEST_IMAGE" >&2
    exit 2
}
[ -e "$DEBUGFS_CTRL" ] || {
    echo "debugfs control node not found: $DEBUGFS_CTRL" >&2
    exit 2
}

cat "$CASE_PATH" >"$DEBUGFS_CTRL"
cat "$DEBUGFS_STATUS" >"$OUT_DIR/${CASE_BASE}.armed" 2>/dev/null || true
if [ -e "$PKVM_COVERAGE_SET" ]; then
    echo 1 >"$PKVM_COVERAGE_SET" 2>/dev/null || true
fi
if [ -e "$PKVM_COVERAGE_RESET" ]; then
    echo 1 >"$PKVM_COVERAGE_RESET" 2>/dev/null || true
fi

BEFORE_LINES="$(dmesg | wc -l | tr -d ' ')"
RC=0
if command -v timeout >/dev/null 2>&1; then
    timeout "$TIMEOUT_SECS" "$SHARE_DIR/test/vmm" --image "$GUEST_IMAGE" --max-exits "$MAX_EXITS" >"$STDOUT_LOG" 2>&1 || RC=$?
else
    "$SHARE_DIR/test/vmm" --image "$GUEST_IMAGE" --max-exits "$MAX_EXITS" >"$STDOUT_LOG" 2>&1 || RC=$?
fi
cat "$DEBUGFS_STATUS" >"$POST_STATUS_COPY" 2>/dev/null || true
dmesg | tail -n "+$((BEFORE_LINES + 1))" >"$DMESG_LOG" || true
if [ -e "$PKVM_COVERAGE_BITMAP" ]; then
    dd if="$PKVM_COVERAGE_BITMAP" of="$COVERAGE_OUT" bs="$COVERAGE_SIZE" count=1 2>/dev/null || \
        cat "$PKVM_COVERAGE_BITMAP" >"$COVERAGE_OUT" 2>/dev/null || true
fi

STATUS="ok"
if [ "$RC" -eq 124 ]; then
    STATUS="guest_timeout"
elif [ "$RC" -ne 0 ]; then
    STATUS="nonzero_exit"
fi

if grep -Eiq "BUG:|WARNING:|Oops:|panic|KASAN:|UBSAN:|general protection fault|soft lockup|hard LOCKUP" "$STDOUT_LOG" "$DMESG_LOG"; then
    STATUS="crash_signature"
fi

{
    echo "case=$CASE_NAME"
    echo "rc=$RC"
    echo "status=$STATUS"
    echo "guest_image=$GUEST_IMAGE"
    echo "timeout_secs=$TIMEOUT_SECS"
    echo "stdout=$STDOUT_LOG"
    echo "dmesg=$DMESG_LOG"
    echo "case_copy=$CASE_COPY"
    echo "debugfs_status=$OUT_DIR/${CASE_BASE}.armed"
    echo "debugfs_post=$POST_STATUS_COPY"
    echo "coverage_bitmap=$COVERAGE_OUT"
    echo "share_dir=$SHARE_DIR"
} >"$STATUS_LOG"

printf '%s\n' "$STATUS"
