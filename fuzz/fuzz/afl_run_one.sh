#!/bin/sh
set -eu

if [ "$#" -ne 2 ]; then
    echo "usage: $0 <afl-case-path> <out-dir>" >&2
    exit 2
fi

ROOT="$(CDPATH= cd -- "$(dirname "$0")/.." && pwd)"
CASE_INPUT="$1"
OUT_DIR="$2"

SSH_USER="${PKVM_FUZZ_SSH_USER:-root}"
SSH_PORT="${PKVM_FUZZ_SSH_PORT:-2222}"
SSH_KEY="${PKVM_FUZZ_SSH_KEY:-}"
SSH_TIMEOUT="${PKVM_FUZZ_SSH_TIMEOUT:-40}"
GUEST_TIMEOUT="${PKVM_FUZZ_GUEST_TIMEOUT:-20}"
MAX_EXITS="${PKVM_FUZZ_MAX_EXITS:-256}"
GUEST_IMAGE_REMOTE="${PKVM_FUZZ_GUEST_IMAGE_REMOTE:-/mnt/share/test/guest}"
SHARE_DIR_REMOTE="${PKVM_FUZZ_SHARE_DIR_REMOTE:-/mnt/share}"
SSH_OPTS="-o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -o ConnectTimeout=5 -p $SSH_PORT"

if [ -n "$SSH_KEY" ]; then
    SSH_OPTS="$SSH_OPTS -i $SSH_KEY"
fi

mkdir -p "$OUT_DIR"
chmod 0777 "$OUT_DIR" 2>/dev/null || true
CASE_NAME="afl-$PPID-$$.case"
LOCAL_CASE="$ROOT/fuzz/afl/tmp/$CASE_NAME"
LOCAL_REMOTE_OUT="$ROOT/fuzz/afl/remote-out/$CASE_NAME"
REMOTE_CASE="$SHARE_DIR_REMOTE/fuzz/afl/tmp/$CASE_NAME"
REMOTE_OUT="$SHARE_DIR_REMOTE/fuzz/afl/remote-out/$CASE_NAME"
REMOTE_TMP="/tmp/pkvm-afl-$CASE_NAME"

mkdir -p "$(dirname "$LOCAL_CASE")" "$LOCAL_REMOTE_OUT"
chmod 0777 "$ROOT/fuzz/afl" "$ROOT/fuzz/afl/tmp" \
    "$ROOT/fuzz/afl/remote-out" "$LOCAL_REMOTE_OUT" 2>/dev/null || true
cp -f "$CASE_INPUT" "$LOCAL_CASE"
chmod 0666 "$LOCAL_CASE" 2>/dev/null || true

make -C "$ROOT/test" >/dev/null

REMOTE_CMD="
set -eu
rm -rf '$REMOTE_TMP'
mkdir -p '$REMOTE_TMP'
mount -t debugfs debugfs /sys/kernel/debug 2>/dev/null || true
if [ -e /sys/kernel/debug/pkvm/set_coverage ]; then
    echo 1 > /sys/kernel/debug/pkvm/set_coverage 2>/dev/null || true
fi
if [ -e /sys/kernel/debug/pkvm/coverage_reset ]; then
    echo 1 > /sys/kernel/debug/pkvm/coverage_reset 2>/dev/null || true
fi
rc=0
status=\$(PKVM_FUZZ_SHARE_DIR='$SHARE_DIR_REMOTE' PKVM_FUZZ_SKIP_BUILD=1 PKVM_FUZZ_COVERAGE_BITMAP_SIZE='8192' sh '$SHARE_DIR_REMOTE/fuzz/host_run_case.sh' '$REMOTE_CASE' '$GUEST_IMAGE_REMOTE' '$REMOTE_TMP' '$MAX_EXITS' '$GUEST_TIMEOUT') || rc=\$?
printf '%s\n' \"\$status\" > '$REMOTE_TMP/afl.status'
printf '%s\n' \"\$rc\" > '$REMOTE_TMP/afl.rc'
if [ -e /sys/kernel/debug/pkvm/coverage_bitmap ]; then
    dd if=/sys/kernel/debug/pkvm/coverage_bitmap of='$REMOTE_TMP/coverage_bitmap' bs=8192 count=1 2>/dev/null || \
        cat /sys/kernel/debug/pkvm/coverage_bitmap > '$REMOTE_TMP/coverage_bitmap' 2>/dev/null || true
fi
chmod -R a+rX '$REMOTE_TMP' 2>/dev/null || true
su -s /bin/sh yyi -c 'mkdir -p \"'$REMOTE_OUT'\" && cp -f \"'$REMOTE_TMP'\"/* \"'$REMOTE_OUT'\"/' 2>/dev/null || true
exit 0
"

rc=0
if command -v timeout >/dev/null 2>&1; then
    timeout "$SSH_TIMEOUT" ssh $SSH_OPTS "$SSH_USER@127.0.0.1" "$REMOTE_CMD" >"$OUT_DIR/ssh.stdout" 2>"$OUT_DIR/ssh.stderr" || rc=$?
else
    ssh $SSH_OPTS "$SSH_USER@127.0.0.1" "$REMOTE_CMD" >"$OUT_DIR/ssh.stdout" 2>"$OUT_DIR/ssh.stderr" || rc=$?
fi

cp -f "$LOCAL_REMOTE_OUT/afl.status" "$OUT_DIR/status" 2>/dev/null || true
cp -f "$LOCAL_REMOTE_OUT/afl.rc" "$OUT_DIR/remote.rc" 2>/dev/null || true
cp -f "$LOCAL_REMOTE_OUT/coverage_bitmap" "$OUT_DIR/coverage_bitmap" 2>/dev/null || true
cp -f "$LOCAL_REMOTE_OUT"/*.stdout.log "$OUT_DIR/stdout.log" 2>/dev/null || true
cp -f "$LOCAL_REMOTE_OUT"/*.dmesg.log "$OUT_DIR/dmesg.log" 2>/dev/null || true
cp -f "$LOCAL_REMOTE_OUT"/*.armed "$OUT_DIR/armed" 2>/dev/null || true
cp -f "$LOCAL_REMOTE_OUT"/*.post "$OUT_DIR/post" 2>/dev/null || true
cp -f "$LOCAL_REMOTE_OUT"/*.coverage.bin "$OUT_DIR/case_coverage.bin" 2>/dev/null || true

if [ "$rc" -ne 0 ]; then
    echo "infrastructure_error" >"$OUT_DIR/status"
    echo "$rc" >"$OUT_DIR/remote.rc"
fi

if [ "${PKVM_AFL_KEEP_ARTIFACTS:-0}" != "1" ]; then
    rm -f "$LOCAL_CASE"
    rm -rf "$LOCAL_REMOTE_OUT"
fi

exit 0
