#!/usr/bin/env bash
# Starts the emulated N0120 in Renode (headless) plus the live viewer window.
# "Power off" in the viewer saves the whole machine to emu/state/snapshot.save; the next
# start resumes from it (RAM kept, as in the real calculator's stop mode). --cold ignores it.
set -euo pipefail

EMU_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$EMU_DIR/.." && pwd)"

COLD=0
FAST_BOOT=0
NO_VIEWER=0
REAL_FLASH_TIMING=0
STATE_DIR=""
FRONTEND_PORT=4444
MONITOR_PORT=4445
SCALE=2
AUTO_CLOSE=0
USBIP_PORT=3240

usage() {
    cat <<EOF
Usage: $0 [options]
  --cold                 Ignore saved snapshot (cold boot)
  --fast-boot            Skip slot signature check (breaks fidelity)
  --real-flash-timing    Use datasheet flash program/erase timings (default: 10%)
  --no-viewer            Start Renode headless only and return
  --state-dir <dir>      State folder (default: emu/state)
  --scale <int>          Viewer scale factor (default: 2)
  --monitor-port <port>  Renode monitor TCP port (default: 4445)
  --frontend-port <port> LCD frontend TCP port (default: 4444)
  --usbip-port <port>    Renode USB/IP TCP port (default: 3240)
  --auto-close <sec>     Power off (save state) after N seconds (default: 0 = off)
EOF
}

while [[ $# -gt 0 ]]; do
    case "$1" in
        --cold) COLD=1; shift ;;
        --fast-boot) FAST_BOOT=1; shift ;;
        --real-flash-timing) REAL_FLASH_TIMING=1; shift ;;
        --no-viewer) NO_VIEWER=1; shift ;;
        --state-dir)
            [[ $# -ge 2 ]] || { echo "ERROR: --state-dir requires a path" >&2; exit 2; }
            STATE_DIR="$2"; shift 2 ;;
        --scale)
            [[ $# -ge 2 ]] || { echo "ERROR: --scale requires an integer" >&2; exit 2; }
            SCALE="$2"; shift 2 ;;
        --monitor-port)
            [[ $# -ge 2 ]] || { echo "ERROR: --monitor-port requires a port" >&2; exit 2; }
            MONITOR_PORT="$2"; shift 2 ;;
        --frontend-port)
            [[ $# -ge 2 ]] || { echo "ERROR: --frontend-port requires a port" >&2; exit 2; }
            FRONTEND_PORT="$2"; shift 2 ;;
        --usbip-port)
            [[ $# -ge 2 ]] || { echo "ERROR: --usbip-port requires a port" >&2; exit 2; }
            USBIP_PORT="$2"; shift 2 ;;
        --auto-close)
            [[ $# -ge 2 ]] || { echo "ERROR: --auto-close requires a number" >&2; exit 2; }
            AUTO_CLOSE="$2"; shift 2 ;;
        -h|--help) usage; exit 0 ;;
        *) echo "ERROR: Unknown argument: $1" >&2; usage >&2; exit 2 ;;
    esac
done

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
    echo "ERROR: Renode not found (checked RENODE_DIR, $local_bin, and PATH)." >&2
    return 1
}

sha256_file_upper() {
    local f="$1"
    if command -v sha256sum >/dev/null 2>&1; then
        sha256sum "$f" | awk '{print toupper($1)}'
    elif command -v shasum >/dev/null 2>&1; then
        shasum -a 256 "$f" | awk '{print toupper($1)}'
    else
        python3 -c 'import hashlib,sys; print(hashlib.sha256(open(sys.argv[1],"rb").read()).hexdigest().upper())' "$f"
    fi
}

RENODE_BIN="$(resolve_renode_bin)"

PYTHON_BIN="$ROOT/.venv/bin/python"
if [[ ! -x "$PYTHON_BIN" ]]; then
    PYTHON_BIN="$(command -v python3)"
fi

LOGS_DIR="$EMU_DIR/logs"
if [[ -z "$STATE_DIR" ]]; then
    STATE_DIR="$EMU_DIR/state"
fi
mkdir -p "$LOGS_DIR" "$STATE_DIR"
STATE_DIR="$(cd "$STATE_DIR" && pwd)"
SNAPSHOT="$STATE_DIR/snapshot.save"

bash "$EMU_DIR/build_peripherals.sh" >/dev/null

# Snapshot compatibility check via N0120Peripherals.dll SHA-256
DLL_PATH="$EMU_DIR/peripherals/bin/N0120Peripherals.dll"
DLL_HASH="$(sha256_file_upper "$DLL_PATH")"
HASH_FILE="${SNAPSHOT}.dll-sha256"
if [[ "$COLD" -eq 0 && -f "$SNAPSHOT" ]]; then
    SAVED_HASH=""
    if [[ -f "$HASH_FILE" ]]; then
        SAVED_HASH="$(tr -d '[:space:]' < "$HASH_FILE" | tr '[:lower:]' '[:upper:]')"
    fi
    if [[ "$SAVED_HASH" != "$DLL_HASH" ]]; then
        ASIDE="$STATE_DIR/snapshot.incompatible-$(date +%Y%m%d-%H%M%S).save"
        mv -f "$SNAPSHOT" "$ASIDE"
        rm -f "$HASH_FILE"
        echo "WARNING: Saved state was made with other emulator models and can't be resumed; moved to $ASIDE. Cold boot (RAM content is lost, flash is kept)." >&2
    fi
fi

if [[ ! -f "$STATE_DIR/extflash.bin" || ! -f "$STATE_DIR/intflash.bin" ]]; then
    echo "ERROR: No calculator state in $STATE_DIR. Create one from a firmware file: $PYTHON_BIN $EMU_DIR/make_state.py <firmware.dfu> \"$STATE_DIR\"" >&2
    exit 1
fi

START_MARKER="$(mktemp)"
cleanup_marker() { rm -f "$START_MARKER"; }

SCRIPT="$LOGS_DIR/start_generated.resc"
{
    printf '$root?=@%s\n' "$ROOT"
    printf '$state?=@%s\n' "$STATE_DIR"
    printf 'logFile @%s/emu/logs/session.log true\n' "$ROOT"
    if [[ "$COLD" -eq 0 && -f "$SNAPSHOT" ]]; then
        echo "Resuming from $SNAPSHOT" >&2
        printf 'Load @%s\n' "$SNAPSHOT"
        printf 'mach set "n0120"\n'
    else
        echo "Cold boot" >&2
        printf 'include @%s/emu/boot.resc\n' "$ROOT"
        if [[ "$FAST_BOOT" -eq 1 ]]; then
            printf 'include @%s/emu/fastboot.resc\n' "$ROOT"
        fi
    fi
    if [[ "$REAL_FLASH_TIMING" -eq 1 ]]; then
        FLASH_TIMING=100
    else
        FLASH_TIMING=10
    fi
    printf 'octospi1 BusyTimePercent %s\n' "$FLASH_TIMING"
    printf 'flashController BusyTimePercent %s\n' "$FLASH_TIMING"
    printf 'emulation CreateUSBIPServer %s "usb"\n' "$USBIP_PORT"
    printf 'host.usb Register sysbus.usb1\n'
    printf 'lcd StartFrontendServer %s\n' "$FRONTEND_PORT"
    printf 'start\n'
} > "$SCRIPT"

"$RENODE_BIN" --disable-gui --port "$MONITOR_PORT" "$SCRIPT" \
    >"$LOGS_DIR/renode_stdout.txt" 2>"$LOGS_DIR/renode_stderr.txt" &
RENODE_PID=$!

sleep 0.2
if ! kill -0 "$RENODE_PID" 2>/dev/null; then
    wait "$RENODE_PID" || EC=$?
    cleanup_marker
    echo "ERROR: Renode exited immediately (code ${EC:-1}). See $LOGS_DIR/renode_stdout.txt and $LOGS_DIR/renode_stderr.txt" >&2
    exit 1
fi

if [[ "$NO_VIEWER" -eq 1 ]]; then
    cleanup_marker
    echo "Renode started without the viewer (PID $RENODE_PID, monitor port $MONITOR_PORT)."
    exit 0
fi

cleanup_all() {
    if kill -0 "$RENODE_PID" 2>/dev/null; then
        for _ in $(seq 1 30); do
            kill -0 "$RENODE_PID" 2>/dev/null || break
            sleep 0.5
        done
        if kill -0 "$RENODE_PID" 2>/dev/null; then
            kill -9 "$RENODE_PID" 2>/dev/null || true
        fi
    fi
    wait "$RENODE_PID" 2>/dev/null || true
    if [[ -f "$SNAPSHOT" && "$SNAPSHOT" -nt "$START_MARKER" ]]; then
        printf '%s\n' "$DLL_HASH" > "$HASH_FILE"
    fi
    cleanup_marker
}
trap cleanup_all EXIT

"$PYTHON_BIN" "$EMU_DIR/viewer.py" \
    --frontend "$FRONTEND_PORT" \
    --monitor "$MONITOR_PORT" \
    --snapshot "$SNAPSHOT" \
    --scale "$SCALE" \
    --autoclose "$AUTO_CLOSE"
