#!/usr/bin/env bash
# Cross-platform test runner for the NumWorks N0120 Renode emulator.
set -euo pipefail

TESTS_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
EMU_DIR="$(cd "$TESTS_DIR/.." && pwd)"
ROOT="$(cd "$EMU_DIR/.." && pwd)"

INCLUDE_FIRMWARE_TESTS=0
STATE_DIR=""

usage() {
    cat <<EOF
Usage: $0 [--include-firmware-tests] [--state-dir <dir>]
EOF
}

while [[ $# -gt 0 ]]; do
    case "$1" in
        --include-firmware-tests) INCLUDE_FIRMWARE_TESTS=1; shift ;;
        --state-dir)
            [[ $# -ge 2 ]] || { echo "ERROR: --state-dir requires a path" >&2; exit 2; }
            STATE_DIR="$2"; shift 2 ;;
        -h|--help) usage; exit 0 ;;
        *) echo "ERROR: Unknown argument: $1" >&2; usage >&2; exit 2 ;;
    esac
done

PY_BIN="$ROOT/.venv/bin/python"
if [[ ! -x "$PY_BIN" ]]; then
    PY_BIN="$(command -v python3)"
fi

resolve_renode_bin() {
    if [[ -n "${RENODE_DIR:-}" && -x "$RENODE_DIR/renode" ]]; then
        echo "$RENODE_DIR/renode"
        return 0
    fi
    local local_bin="$ROOT/tools/renode/renode_1.17.1-portable/renode"
    if [[ -x "$local_bin" ]]; then
        echo "$local_bin"
        return 0
    fi
    if command -v renode >/dev/null 2>&1; then
        command -v renode
        return 0
    fi
    return 1
}

RESULT_NAMES=()
RESULT_STATUSES=()
RESULT_DETAILS=()
SKIP_REASON=""

run_step() {
    local name="$1"
    shift
    echo ""
    echo "=== $name ==="
    SKIP_REASON=""
    local status="PASS"
    local detail=""
    if "$@"; then
        if [[ -n "$SKIP_REASON" ]]; then
            status="SKIP"
            detail="$SKIP_REASON"
        fi
    else
        status="FAIL"
        detail="exit code $?"
        echo "ERROR: $name failed ($detail)" >&2
    fi
    RESULT_NAMES+=("$name")
    RESULT_STATUSES+=("$status")
    RESULT_DETAILS+=("$detail")
}

step_build_peripherals() {
    bash "$EMU_DIR/build_peripherals.sh"
}

step_python_py_compile() {
    local py_files=()
    local f base
    for f in "$EMU_DIR"/*.py; do
        [[ -f "$f" ]] || continue
        base="$(basename "$f")"
        case "$base" in
            hw_dump.py|perf_dump.py|state_dump.py) continue ;;
        esac
        py_files+=("$f")
    done
    for f in "$TESTS_DIR"/*.py; do
        [[ -f "$f" ]] || continue
        py_files+=("$f")
    done
    if [[ -d "$ROOT/tools/scripts" ]]; then
        for f in "$ROOT/tools/scripts"/*.py; do
            [[ -f "$f" ]] || continue
            py_files+=("$f")
        done
    fi
    "$PY_BIN" -m py_compile "${py_files[@]}"
    echo "Compiled ${#py_files[@]} Python 3 files"
}

step_flash_selftest() {
    if ! "$PY_BIN" -c "import keystone" >/dev/null 2>&1; then
        echo "SKIP: keystone not importable in Python environment"
        SKIP_REASON="keystone not installed"
        return 0
    fi
    local renode_bin
    renode_bin="$(resolve_renode_bin)" || {
        echo "ERROR: Renode not found" >&2
        return 1
    }
    "$PY_BIN" "$TESTS_DIR/flash_selftest.py" >/dev/null
    local work="$EMU_DIR/logs/selftest"
    rm -rf "$work"
    mkdir -p "$work"
    local script="$work/selftest.resc"
    {
        printf 'mach create "n0120"\n'
        printf 'machine LoadPlatformDescription @%s/emu/n0120.repl\n' "$ROOT"
        printf 'flashController AttachBackingFile @%s/intflash.bin\n' "$work"
        printf 'sysbus LoadBinary @%s/flash_selftest.bin 0x24000000\n' "$TESTS_DIR"
        printf 'cpu PC 0x24000001\n'
        printf 'emulation RunFor "2"\n'
        for o in $(seq 0 17); do
            local addr=$((0x24001000 + 4 * o))
            printf 'python "print(\x27RESULT 0x%%08X=0x%%08X\x27 %% (0x%08X, self.Machine.SystemBus.ReadDoubleWord(0x%08X)))"\n' "$addr" "$addr"
        done
        printf 'flashController Status\n'
        printf 'flashController Verify\n'
        printf 'quit\n'
    } > "$script"
    "$renode_bin" --console --disable-gui "$script" >"$work/out.txt" 2>&1
    "$PY_BIN" "$TESTS_DIR/flash_selftest.py" check "$work/out.txt"
}

step_peripherals_selftest() {
    "$PY_BIN" "$TESTS_DIR/peripherals_selftest.py" --no-build
}

copy_state_files() {
    local from="$1"
    local to="$2"
    if [[ ! -f "$from/extflash.bin" || ! -f "$from/intflash.bin" ]]; then
        echo "ERROR: Source state missing extflash.bin or intflash.bin in $from" >&2
        return 1
    fi
    rm -rf "$to"
    mkdir -p "$to"
    local f
    for f in extflash.bin intflash.bin intflash.opt device_uid.bin; do
        if [[ -f "$from/$f" ]]; then
            cp -f "$from/$f" "$to/$f"
        fi
    done
}

step_firmware_scenario_smoke() {
    local renode_bin
    renode_bin="$(resolve_renode_bin)" || return 1
    local smoke_dir="$EMU_DIR/logs/alltests_smoke"
    local cold_shot="$EMU_DIR/screens/alltests_cold.png"
    local resume_shot="$EMU_DIR/screens/alltests_resume.png"
    local snap="$smoke_dir/smoke.save"
    mkdir -p "$EMU_DIR/screens"
    cleanup_smoke() {
        rm -f "$cold_shot" "$resume_shot"
        rm -rf "$smoke_dir"
    }
    trap cleanup_smoke RETURN

    copy_state_files "$SRC_STATE" "$smoke_dir"
    local cold_resc="$smoke_dir/cold.resc"
    {
        printf '$root?=@%s\n' "$ROOT"
        printf '$state?=@%s\n' "$smoke_dir"
        printf 'include @%s/emu/boot.resc\n' "$ROOT"
        printf 'emulation RunFor "12"\n'
        printf 'kbd Tap "OK" 100\n'
        printf 'emulation RunFor "1"\n'
        printf 'lcd SaveScreenshot @%s\n' "$cold_shot"
        printf 'board LedRgb\n'
        printf 'Save @%s\n' "$snap"
        printf 'quit\n'
    } > "$cold_resc"
    "$renode_bin" --console --disable-gui "$cold_resc" >"$smoke_dir/cold_out.txt" 2>&1
    [[ -s "$cold_shot" ]] || { echo "ERROR: Cold-boot screenshot missing or empty: $cold_shot" >&2; return 1; }
    [[ -f "$snap" ]] || { echo "ERROR: Snapshot not created: $snap" >&2; return 1; }

    local resume_resc="$smoke_dir/resume.resc"
    {
        printf 'Load @%s\n' "$snap"
        printf 'mach set "n0120"\n'
        printf 'emulation RunFor "0.5"\n'
        printf 'lcd SaveScreenshot @%s\n' "$resume_shot"
        printf 'quit\n'
    } > "$resume_resc"
    "$renode_bin" --console --disable-gui "$resume_resc" >"$smoke_dir/resume_out.txt" 2>&1
    [[ -s "$resume_shot" ]] || { echo "ERROR: Resume screenshot missing or empty: $resume_shot" >&2; return 1; }
}

step_usb_harness_dfu_upload() {
    "$PY_BIN" "$TESTS_DIR/usb_harness.py" --state-src "$SRC_STATE" -- --dfu-status --upload 0x90030000 8192
}

step_live_frontend_probe() {
    local live_dir="$EMU_DIR/logs/alltests_live"
    local fe_port=4496
    local mon_port=4497
    local usb_port=3296
    cleanup_live() {
        "$PY_BIN" - "$mon_port" <<'PY' 2>/dev/null || true
import socket, sys
port = int(sys.argv[1])
with socket.create_connection(("127.0.0.1", port), timeout=1.0) as s:
    s.sendall(b"quit\n")
PY
        rm -rf "$live_dir"
    }
    trap cleanup_live RETURN

    copy_state_files "$SRC_STATE" "$live_dir"
    bash "$EMU_DIR/start.sh" --cold --no-viewer --state-dir "$live_dir" \
        --frontend-port "$fe_port" --monitor-port "$mon_port" --usbip-port "$usb_port"
    "$PY_BIN" "$EMU_DIR/frontend_probe.py" --frontend "$fe_port" --monitor "$mon_port" \
        wait 6 frame key OK frame mon quit
}

run_step "build_peripherals" step_build_peripherals
run_step "python_py_compile" step_python_py_compile
run_step "flash_selftest" step_flash_selftest
run_step "peripherals_selftest" step_peripherals_selftest

if [[ "$INCLUDE_FIRMWARE_TESTS" -eq 1 ]]; then
    if [[ -n "$STATE_DIR" ]]; then
        SRC_STATE="$(cd "$STATE_DIR" && pwd)"
    else
        SRC_STATE="$EMU_DIR/state"
    fi
    run_step "firmware_scenario_smoke" step_firmware_scenario_smoke
    run_step "usb_harness_dfu_upload" step_usb_harness_dfu_upload
    run_step "live_frontend_probe" step_live_frontend_probe
fi

echo ""
echo "=== Test Summary ==="
printf '%-28s %-8s %s\n' "Name" "Status" "Detail"
printf '%-28s %-8s %s\n' "----" "------" "------"
FAILED=0
for ((i = 0; i < ${#RESULT_NAMES[@]}; i++)); do
    printf '%-28s %-8s %s\n' "${RESULT_NAMES[$i]}" "${RESULT_STATUSES[$i]}" "${RESULT_DETAILS[$i]}"
    if [[ "${RESULT_STATUSES[$i]}" == "FAIL" ]]; then
        FAILED=$((FAILED + 1))
    fi
done

if [[ "$FAILED" -gt 0 ]]; then
    echo "$FAILED test(s) failed." >&2
    exit 1
fi
echo "All tests passed (${#RESULT_NAMES[@]} checks)."
exit 0
