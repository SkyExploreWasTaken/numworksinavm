#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT_DIR="$(cd "$SCRIPT_DIR/.." && pwd)"
QEMU_BIN="$SCRIPT_DIR/bin/qemu-system-arm"

STATE_DIR="${STATE_DIR:-$ROOT_DIR/emu/state}"
FRONTEND_PORT="${FRONTEND_PORT:-4444}"
USBIP_PORT="${USBIP_PORT:-3240}"
MONITOR_PORT="${MONITOR_PORT:-4445}"
SCALE="${SCALE:-2}"
USB_PLUGGED="${USB_PLUGGED:-0}"

if [ ! -x "$QEMU_BIN" ]; then
    echo "QEMU binary not found at $QEMU_BIN. Run qemu/build.sh first." >&2
    exit 1
fi

MACH="n0120,state-dir=$STATE_DIR,frontend-port=$FRONTEND_PORT,usbip-port=$USBIP_PORT,flash-time-pct=10"
if [ "$USB_PLUGGED" = "1" ]; then
    MACH="$MACH,usb=on"
fi

mkdir -p "$SCRIPT_DIR/logs"
"$QEMU_BIN" -M "$MACH" -display none -monitor "tcp:127.0.0.1:$MONITOR_PORT,server=on,wait=off" \
    >"$SCRIPT_DIR/logs/qemu_stdout.txt" 2>"$SCRIPT_DIR/logs/qemu_stderr.txt" &
QEMU_PID=$!
trap 'kill "$QEMU_PID" 2>/dev/null || true' EXIT

PY="${ROOT_DIR}/.venv/bin/python"
[ -x "$PY" ] || PY="python3"
"$PY" "$ROOT_DIR/emu/viewer.py" --qemu --frontend "$FRONTEND_PORT" --monitor "$MONITOR_PORT" --scale "$SCALE"
