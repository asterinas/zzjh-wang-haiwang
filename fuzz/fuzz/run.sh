#!/bin/sh
set -eu

ROOT="$(CDPATH= cd -- "$(dirname "$0")/.." && pwd)"
FUZZ_DIR="$ROOT/fuzz"
CORPUS_DIR="${PKVM_FUZZ_CORPUS:-$FUZZ_DIR/corpus}"
OUT_ROOT="${PKVM_FUZZ_OUT:-$FUZZ_DIR/out}"
RUN_ID="${PKVM_FUZZ_RUN_ID:-$(date +%Y%m%d-%H%M%S)}"
RUN_DIR="$OUT_ROOT/$RUN_ID"
SSH_USER="${PKVM_FUZZ_SSH_USER:-root}"
SSH_PORT="${PKVM_FUZZ_SSH_PORT:-2222}"
SSH_KEY="${PKVM_FUZZ_SSH_KEY:-}"
MAX_EXITS="${PKVM_FUZZ_MAX_EXITS:-256}"
START_HOST="${PKVM_FUZZ_START_HOST:-0}"
SSH_TIMEOUT="${PKVM_FUZZ_SSH_TIMEOUT:-40}"
GUEST_TIMEOUT="${PKVM_FUZZ_GUEST_TIMEOUT:-20}"
GUEST_IMAGE_REMOTE="${PKVM_FUZZ_GUEST_IMAGE_REMOTE:-/mnt/share/test/guest}"
SHARE_DIR_REMOTE="${PKVM_FUZZ_SHARE_DIR_REMOTE:-/mnt/share}"
SSH_WAIT_RETRIES="${PKVM_FUZZ_SSH_WAIT_RETRIES:-60}"
SSH_WAIT_INTERVAL="${PKVM_FUZZ_SSH_WAIT_INTERVAL:-5}"
RESTART_ON_HANG="${PKVM_FUZZ_RESTART_ON_HANG:-1}"
KEEP_GOING="${PKVM_FUZZ_KEEP_GOING:-1}"
QEMU_SNAPSHOT="${PKVM_FUZZ_QEMU_SNAPSHOT:-0}"
MONITOR_SOCKET="${PKVM_FUZZ_MONITOR_SOCKET:-$ROOT/qemu-monitor-socket}"
RESTART_WAIT_RETRIES="${PKVM_FUZZ_RESTART_WAIT_RETRIES:-30}"
RESTART_WAIT_INTERVAL="${PKVM_FUZZ_RESTART_WAIT_INTERVAL:-1}"
FUZZ_SUDO="${PKVM_FUZZ_SUDO:-sudo}"
COVERAGE_ENABLE="${PKVM_FUZZ_COVERAGE_ENABLE:-1}"
COVERAGE_BITMAP_SIZE="${PKVM_FUZZ_COVERAGE_BITMAP_SIZE:-8192}"
SSH_OPTS="-o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -o ConnectTimeout=5 -p $SSH_PORT"

if [ -n "$SSH_KEY" ]; then
    SSH_OPTS="$SSH_OPTS -i $SSH_KEY"
fi

mkdir -p "$RUN_DIR" \
    "$RUN_DIR/queue" \
    "$RUN_DIR/crashes" \
    "$RUN_DIR/hangs" \
    "$RUN_DIR/artifacts" \
    "$RUN_DIR/restarts"

if [ "$COVERAGE_ENABLE" = "1" ]; then
    RUN_COVERAGE_UNION="$RUN_DIR/coverage.union.bin"
    dd if=/dev/zero of="$RUN_COVERAGE_UNION" bs="$COVERAGE_BITMAP_SIZE" count=1 >/dev/null 2>&1
fi

python3 "$FUZZ_DIR/make_corpus.py" >/dev/null
make -C "$ROOT/test" >/dev/null

timestamp() {
    date '+%Y-%m-%d %H:%M:%S'
}

log() {
    printf '[%s] %s\n' "$(timestamp)" "$*"
}

latest_host_log() {
    ls -1t "$OUT_ROOT"/host-*.log 2>/dev/null | head -n 1
}

copy_case_to_bucket() {
    case_path="$1"
    bucket="$2"
    case_name="$(basename "$case_path")"
    cp -f "$case_path" "$RUN_DIR/$bucket/$case_name"
}

copy_case_artifacts() {
    case_name="$1"
    case_base="${case_name%.*}"
    dest="$RUN_DIR/artifacts/$case_base"
    mkdir -p "$dest"
    for suffix in stdout.log dmesg.log status armed post case coverage.bin coverage.stats; do
        src="$RUN_DIR/${case_base}.${suffix}"
        if [ -f "$src" ]; then
            cp -f "$src" "$dest/"
        fi
    done
    host_log="$(latest_host_log)"
    if [ -n "${host_log:-}" ] && [ -f "$host_log" ]; then
        cp -f "$host_log" "$dest/host.log"
    fi
    if [ -f "$ROOT/serial.log" ]; then
        cp -f "$ROOT/serial.log" "$dest/serial.log" 2>/dev/null || true
    fi
    if [ -f "$RUN_DIR/runner.stderr" ]; then
        cp -f "$RUN_DIR/runner.stderr" "$dest/runner.stderr" 2>/dev/null || true
    fi
}

coverage_stats() {
    case_base="$1"
    cov_file="$RUN_DIR/${case_base}.coverage.bin"
    stats_file="$RUN_DIR/${case_base}.coverage.stats"

    if [ "$COVERAGE_ENABLE" != "1" ] || [ ! -f "$cov_file" ] || [ ! -f "$RUN_COVERAGE_UNION" ]; then
        printf 'new_bits=0\ntotal_bits=0\nnew_bytes=0\n' >"$stats_file"
        return 0
    fi

    python3 - "$RUN_COVERAGE_UNION" "$cov_file" "$stats_file" <<'PY'
import pathlib
import sys

union_path = pathlib.Path(sys.argv[1])
case_path = pathlib.Path(sys.argv[2])
stats_path = pathlib.Path(sys.argv[3])

union = bytearray(union_path.read_bytes())
case = bytearray(case_path.read_bytes())

if len(case) < len(union):
    case.extend(b"\x00" * (len(union) - len(case)))
elif len(union) < len(case):
    union.extend(b"\x00" * (len(case) - len(union)))

new_bits = 0
new_bytes = 0
total_bits = 0

for i, b in enumerate(case):
    total_bits += int(b).bit_count()
    delta = b & (~union[i] & 0xFF)
    if delta:
        new_bytes += 1
        new_bits += int(delta).bit_count()
        union[i] |= b

union_path.write_bytes(union)
stats_path.write_text(f"new_bits={new_bits}\ntotal_bits={total_bits}\nnew_bytes={new_bytes}\n")
print(f"{new_bits} {total_bits} {new_bytes}")
PY
}

case_field() {
    case_path="$1"
    key="$2"
    awk -F= -v key="$key" '$1 == key { gsub(/^[ \t]+|[ \t]+$/, "", $2); print $2; exit }' "$case_path"
}

func_name() {
    case "$1" in
        0) echo fake_pkvm_check_processor_compat ;;
        1) echo fake_pkvm_enable_virtualization_cpu ;;
        2) echo fake_pkvm_disable_virtualization_cpu ;;
        3) echo fake_pkvm_emergency_disable_virtualization_cpu ;;
        4) echo fake_pkvm_has_emulated_msr ;;
        5) echo fake_pkvm_vm_init ;;
        6) echo fake_pkvm_vm_destroy ;;
        7) echo fake_pkvm_vcpu_create ;;
        8) echo fake_pkvm_vcpu_free ;;
        9) echo fake_pkvm_vcpu_reset ;;
        10) echo fake_pkvm_prepare_switch_to_guest ;;
        11) echo fake_pkvm_vcpu_load ;;
        12) echo fake_pkvm_vcpu_put ;;
        13) echo fake_pkvm_update_exception_bitmap ;;
        14) echo fake_pkvm_get_feature_msr ;;
        15) echo fake_pkvm_get_msr ;;
        16) echo fake_pkvm_set_msr ;;
        17) echo fake_pkvm_get_segment_base ;;
        18) echo fake_pkvm_get_segment ;;
        19) echo fake_pkvm_set_segment ;;
        20) echo fake_pkvm_get_cpl ;;
        21) echo fake_pkvm_get_cs_db_l_bits ;;
        22) echo fake_pkvm_is_valid_cr0 ;;
        23) echo fake_pkvm_set_cr0 ;;
        24) echo fake_pkvm_post_set_cr3 ;;
        25) echo fake_pkvm_is_valid_cr4 ;;
        26) echo fake_pkvm_set_cr4 ;;
        27) echo fake_pkvm_set_efer ;;
        28) echo fake_pkvm_get_idt ;;
        29) echo fake_pkvm_set_idt ;;
        30) echo fake_pkvm_get_gdt ;;
        31) echo fake_pkvm_set_gdt ;;
        32) echo fake_pkvm_set_dr7 ;;
        33) echo fake_pkvm_sync_dirty_debug_regs ;;
        34) echo fake_pkvm_cache_reg ;;
        35) echo fake_pkvm_get_rflags ;;
        36) echo fake_pkvm_set_rflags ;;
        37) echo fake_pkvm_get_if_flag ;;
        38) echo fake_pkvm_flush_tlb_all ;;
        39) echo fake_pkvm_flush_tlb_current ;;
        40) echo fake_pkvm_flush_tlb_gva ;;
        41) echo fake_pkvm_flush_tlb_guest ;;
        42) echo fake_pkvm_vcpu_pre_run ;;
        43) echo fake_pkvm_vcpu_run ;;
        44) echo fake_pkvm_handle_exit ;;
        45) echo fake_pkvm_skip_emulated_instruction ;;
        46) echo fake_pkvm_update_emulated_instruction ;;
        47) echo fake_pkvm_set_interrupt_shadow ;;
        48) echo fake_pkvm_get_interrupt_shadow ;;
        49) echo fake_pkvm_inject_irq ;;
        50) echo fake_pkvm_inject_nmi ;;
        51) echo fake_pkvm_inject_exception ;;
        52) echo fake_pkvm_cancel_injection ;;
        53) echo fake_pkvm_interrupt_allowed ;;
        54) echo fake_pkvm_nmi_allowed ;;
        55) echo fake_pkvm_get_nmi_mask ;;
        56) echo fake_pkvm_set_nmi_mask ;;
        57) echo fake_pkvm_enable_nmi_window ;;
        58) echo fake_pkvm_enable_irq_window ;;
        59) echo fake_pkvm_update_cr8_intercept ;;
        60) echo fake_pkvm_set_virtual_apic_mode ;;
        61) echo fake_pkvm_set_apic_access_page_addr ;;
        62) echo fake_pkvm_refresh_apicv_exec_ctrl ;;
        63) echo fake_pkvm_load_eoi_exitmap ;;
        64) echo fake_pkvm_hwapic_irr_update ;;
        65) echo fake_pkvm_hwapic_isr_update ;;
        66) echo fake_pkvm_sync_pir_to_irr ;;
        67) echo fake_pkvm_get_exit_info ;;
        68) echo fake_pkvm_vcpu_after_set_cpuid ;;
        69) echo fake_pkvm_has_vmx_wbinvd_exit ;;
        70) echo fake_pkvm_get_l2_tsc_offset ;;
        71) echo fake_pkvm_get_l2_tsc_multiplier ;;
        72) echo fake_pkvm_write_tsc_offset ;;
        73) echo fake_pkvm_write_tsc_multiplier ;;
        74) echo fake_pkvm_load_mmu_pgd ;;
        75) echo fake_pkvm_check_intercept ;;
        76) echo fake_pkvm_setup_mce ;;
        77) echo fake_pkvm_check_emulate_instruction ;;
        78) echo fake_pkvm_apic_init_signal_blocked ;;
        79) echo fake_pkvm_migrate_timers ;;
        80) echo fake_pkvm_msr_filter_changed ;;
        81) echo fake_pkvm_complete_emulated_msr ;;
        82) echo fake_pkvm_update_cpuid_runtime ;;
        83) echo fake_pkvm_smi_allowed ;;
        84) echo fake_pkvm_enter_smm ;;
        85) echo fake_pkvm_leave_smm ;;
        86) echo fake_pkvm_enable_smi_window ;;
        *) echo unknown ;;
    esac
}

wait_for_ssh() {
    i=0
    while [ "$i" -lt "$SSH_WAIT_RETRIES" ]; do
        if ssh $SSH_OPTS "$SSH_USER@127.0.0.1" "true" >/dev/null 2>&1; then
            return 0
        fi
        i=$((i + 1))
        sleep "$SSH_WAIT_INTERVAL"
    done
    return 1
}

start_host() {
    log "starting pkvm host"
    PKVM_QEMU_SNAPSHOT="$QEMU_SNAPSHOT" make -C "$ROOT" pkvm-run-bg >/dev/null
}

stop_host() {
    log "stopping pkvm host"
    make -C "$ROOT" pkvm-stop >/dev/null || true
}

restart_host() {
    reason="$1"
    stamp="$(date +%Y%m%d-%H%M%S)"
    printf '%s reason=%s\n' "$stamp" "$reason" >>"$RUN_DIR/restarts/history.log"
    stop_host
    wait_for_condition "monitor socket disappears" failure monitor_alive \
        "$RESTART_WAIT_RETRIES" "$RESTART_WAIT_INTERVAL" || true
    wait_for_condition "ssh port closes" failure port_open \
        "$RESTART_WAIT_RETRIES" "$RESTART_WAIT_INTERVAL" || true
    start_host
    wait_for_condition "monitor socket appears" success monitor_alive \
        "$RESTART_WAIT_RETRIES" "$RESTART_WAIT_INTERVAL" || true
    wait_for_condition "ssh port opens" success port_open \
        "$RESTART_WAIT_RETRIES" "$RESTART_WAIT_INTERVAL" || true
    wait_for_ssh
    printf '%s action=restart-ok\n' "$stamp" >>"$RUN_DIR/restarts/history.log"
}

run_remote_case() {
    case_name="$1"
    remote_case="$SHARE_DIR_REMOTE/fuzz/corpus/$case_name"
    remote_out="$SHARE_DIR_REMOTE/fuzz/out/$RUN_ID"
    remote_cmd="PKVM_FUZZ_SHARE_DIR='$SHARE_DIR_REMOTE' PKVM_FUZZ_COVERAGE_BITMAP_SIZE='$COVERAGE_BITMAP_SIZE' sh '$SHARE_DIR_REMOTE/fuzz/host_run_case.sh' '$remote_case' '$GUEST_IMAGE_REMOTE' '$remote_out' '$MAX_EXITS' '$GUEST_TIMEOUT'"
    if command -v timeout >/dev/null 2>&1; then
        timeout "$SSH_TIMEOUT" ssh $SSH_OPTS "$SSH_USER@127.0.0.1" "$remote_cmd"
    else
        ssh $SSH_OPTS "$SSH_USER@127.0.0.1" "$remote_cmd"
    fi
}

ssh_alive() {
    ssh $SSH_OPTS "$SSH_USER@127.0.0.1" "true" >/dev/null 2>&1
}

monitor_alive() {
    if [ ! -S "$MONITOR_SOCKET" ]; then
        return 1
    fi
    if command -v socat >/dev/null 2>&1; then
        "$FUZZ_SUDO" sh -c \
            "printf 'info status\n' | timeout 3 socat - UNIX-CONNECT:'$MONITOR_SOCKET' 2>/dev/null | grep -m1 'VM status:' >/dev/null"
        return $?
    fi
    if command -v nc >/dev/null 2>&1; then
        "$FUZZ_SUDO" sh -c \
            "printf 'info status\n' | timeout 3 nc -U '$MONITOR_SOCKET' 2>/dev/null | grep -m1 'VM status:' >/dev/null"
        return $?
    fi
    return 2
}

port_open() {
    if command -v nc >/dev/null 2>&1; then
        nc -z 127.0.0.1 "$SSH_PORT" >/dev/null 2>&1
        return $?
    fi
    if command -v socat >/dev/null 2>&1; then
        timeout 2 socat - TCP:127.0.0.1:"$SSH_PORT",connect-timeout=1 >/dev/null 2>&1
        return $?
    fi
    return 2
}

wait_for_condition() {
    description="$1"
    mode="$2"
    probe="$3"
    retries="$4"
    interval="$5"
    i=0

    while [ "$i" -lt "$retries" ]; do
        rc=0
        "$probe" || rc=$?
        case "$mode" in
            success)
                if [ "$rc" -eq 0 ]; then
                    return 0
                fi
                ;;
            failure)
                if [ "$rc" -ne 0 ]; then
                    return 0
                fi
                ;;
            *)
                printf 'invalid wait mode=%s for %s\n' "$mode" "$description" >>"$RUN_DIR/runner.stderr"
                return 2
                ;;
        esac
        sleep "$interval"
        i=$((i + 1))
    done

    printf 'wait timeout: %s\n' "$description" >>"$RUN_DIR/runner.stderr"
    return 1
}

if [ "$START_HOST" = "1" ]; then
    start_host
fi

wait_for_ssh
: >"$RUN_DIR/runner.stderr"

SUMMARY="$RUN_DIR/summary.txt"
touch "$SUMMARY"

find "$CORPUS_DIR" -maxdepth 1 -type f -name '*.case' | sort | while IFS= read -r case_path; do
    case_name="$(basename "$case_path")"
    case_id="$(case_field "$case_path" case_id || true)"
    func_id="$(case_field "$case_path" func_id || case_field "$case_path" func || true)"
    [ -n "$func_id" ] || func_id="?"
    [ -n "$case_id" ] || case_id="?"
    func_label="$(func_name "$func_id")"
    case_base="${case_name%.*}"
    copy_case_to_bucket "$case_path" queue
    log "running case=$case_name case_id=$case_id func_id=$func_id func=$func_label"
    rc=0
    : >"$RUN_DIR/runner.stderr"
    status="$(run_remote_case "$case_name" 2>>"$RUN_DIR/runner.stderr")" || rc=$?

    if [ "$rc" -eq 124 ]; then
        monitor_rc=1
        monitor_alive || monitor_rc=$?
        if [ "$monitor_rc" -eq 0 ]; then
            status="guest_hang"
        elif [ "$monitor_rc" -eq 2 ]; then
            status="host_timeout"
            printf 'monitor_probe=unavailable socket=%s\n' "$MONITOR_SOCKET" >>"$RUN_DIR/runner.stderr"
        else
            status="qemu_dead"
        fi
    elif [ "$rc" -ne 0 ] && [ -z "${status:-}" ]; then
        if ssh_alive; then
            status="remote_error"
        else
            monitor_rc=1
            monitor_alive || monitor_rc=$?
            if [ "$monitor_rc" -eq 0 ]; then
                status="host_unreachable"
            elif [ "$monitor_rc" -eq 2 ]; then
                status="host_unreachable"
                printf 'monitor_probe=unavailable socket=%s\n' "$MONITOR_SOCKET" >>"$RUN_DIR/runner.stderr"
            else
                status="qemu_dead"
            fi
        fi
    fi

    cov_new_bits=0
    cov_total_bits=0
    cov_new_bytes=0
    if [ "$COVERAGE_ENABLE" = "1" ]; then
        stats="$(coverage_stats "$case_base" || true)"
        if [ -n "${stats:-}" ]; then
            cov_new_bits="$(printf '%s' "$stats" | awk '{print $1}')"
            cov_total_bits="$(printf '%s' "$stats" | awk '{print $2}')"
            cov_new_bytes="$(printf '%s' "$stats" | awk '{print $3}')"
        fi
    fi

    case "$status" in
        ok)
            ;;
        guest_timeout|guest_hang|host_timeout|host_unreachable|qemu_dead)
            copy_case_to_bucket "$case_path" hangs
            copy_case_artifacts "$case_name"
            if [ "$RESTART_ON_HANG" = "1" ]; then
                restart_host "$status:$case_name"
            fi
            ;;
        crash_signature|nonzero_exit|remote_error)
            copy_case_to_bucket "$case_path" crashes
            copy_case_artifacts "$case_name"
            if [ "$RESTART_ON_HANG" = "1" ] && [ "$status" != "remote_error" ]; then
                restart_host "$status:$case_name"
            fi
            ;;
        *)
            copy_case_artifacts "$case_name"
            ;;
    esac

    printf '%s case_id=%s func_id=%s func=%s status=%s cov_new_bits=%s cov_total_bits=%s cov_new_bytes=%s\n' \
        "$case_name" "$case_id" "$func_id" "$func_label" "$status" \
        "$cov_new_bits" "$cov_total_bits" "$cov_new_bytes" | tee -a "$SUMMARY"

    if [ "$KEEP_GOING" != "1" ] && [ "$status" != "ok" ]; then
        log "stopping after first non-ok status=$status case=$case_name"
        break
    fi
done

printf 'results=%s\n' "$RUN_DIR"
