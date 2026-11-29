#!/usr/bin/env bash
# Runs the N0120 emulation headless for <seconds> of emulated time.
# Output: emu/logs/run.log (Renode log) and emu/logs/stdout.txt (monitor output, incl. state dumps).
set -euo pipefail

EMU_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$EMU_DIR/.." && pwd)"

SECONDS_ARG="2"
FAST_BOOT=0
STATE_DIR=""
EXTRA_CMDS=()
AFTER_CMDS=()
POS_SET=0

usage() {
    cat <<EOF
Usage: $0 [seconds] [--fast-boot] [--state-dir <dir>] [--extra <cmd>] [--after <cmd>]
EOF
}

while [[ $# -gt 0 ]]; do
    case "$1" in
        --fast-boot) FAST_BOOT=1; shift ;;
        --state-dir)
            [[ $# -ge 2 ]] || { echo "ERROR: --state-dir requires a path" >&2; exit 2; }
            STATE_DIR="$2"; shift 2 ;;
        --extra)
            [[ $# -ge 2 ]] || { echo "ERROR: --extra requires a command" >&2; exit 2; }
            EXTRA_CMDS+=("$2"); shift 2 ;;
        --after)
            [[ $# -ge 2 ]] || { echo "ERROR: --after requires a command" >&2; exit 2; }
            AFTER_CMDS+=("$2"); shift 2 ;;
        -h|--help) usage; exit 0 ;;
        -*)
            echo "ERROR: Unknown argument: $1" >&2
            usage >&2
            exit 2
            ;;
        *)
            if [[ "$POS_SET" -eq 0 ]]; then
                SECONDS_ARG="$1"
                POS_SET=1
                shift
            else
                echo "ERROR: Unexpected positional argument: $1" >&2
                usage >&2
                exit 2
            fi
            ;;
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

RENODE_BIN="$(resolve_renode_bin)"

bash "$EMU_DIR/build_peripherals.sh" >/dev/null

LOGS_DIR="$EMU_DIR/logs"
mkdir -p "$LOGS_DIR"
SCRIPT="$LOGS_DIR/run_generated.resc"

{
    printf '$root?=@%s\n' "$ROOT"
    printf 'logFile @%s/emu/logs/run.log true\n' "$ROOT"
    if [[ -n "$STATE_DIR" ]]; then
        mkdir -p "$STATE_DIR"
        STATE_ABS="$(cd "$STATE_DIR" && pwd)"
        printf '$state?=@%s\n' "$STATE_ABS"
    fi
    printf 'include @%s/emu/boot.resc\n' "$ROOT"
    if [[ "$FAST_BOOT" -eq 1 ]]; then
        printf 'include @%s/emu/fastboot.resc\n' "$ROOT"
    fi
    for cmd in "${EXTRA_CMDS[@]+"${EXTRA_CMDS[@]}"}"; do
        printf '%s\n' "$cmd"
    done
    for ((i = 0; i < SECONDS_ARG; i++)); do
        printf 'emulation RunFor "1"\n'
        printf 'include @%s/emu/state_dump.py\n' "$ROOT"
    done
    for cmd in "${AFTER_CMDS[@]+"${AFTER_CMDS[@]}"}"; do
        printf '%s\n' "$cmd"
    done
    printf 'quit\n'
} > "$SCRIPT"

"$RENODE_BIN" --console --disable-gui "$SCRIPT" >"$LOGS_DIR/stdout.txt" 2>&1
