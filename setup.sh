#!/usr/bin/env bash
# One-time setup (Linux / macOS). Everything stays inside this folder.
#   ./setup.sh --dfu path/to/firmware.dfu
# 1. checks Python 3.12+ (with tkinter)
# 2. locates or downloads portable Renode 1.17.1 (with optional SHA-256 verification)
# 3. creates .venv and installs capstone==5.0.9
# 4. builds the emulator's C# models (emu/build_peripherals.sh)
# 5. optionally builds emu/state from YOUR firmware.dfu (emu/make_state.py)
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
RENODE_VERSION="1.17.1"
DFU=""
SKIP_RENODE=0
RENODE_SHA256="${RENODE_SHA256:-}"

usage() {
    cat <<EOF
Usage: $0 [--dfu <path/to/firmware.dfu>] [--skip-renode] [--renode-sha256 <hex>]
EOF
}

while [[ $# -gt 0 ]]; do
    case "$1" in
        --dfu)
            [[ $# -ge 2 ]] || { echo "ERROR: --dfu requires a path" >&2; exit 2; }
            DFU="$2"
            shift 2
            ;;
        --skip-renode)
            SKIP_RENODE=1
            shift
            ;;
        --renode-sha256)
            [[ $# -ge 2 ]] || { echo "ERROR: --renode-sha256 requires a hex digest" >&2; exit 2; }
            RENODE_SHA256="$2"
            shift 2
            ;;
        -h|--help)
            usage
            exit 0
            ;;
        *)
            echo "ERROR: Unknown argument: $1" >&2
            usage >&2
            exit 2
            ;;
    esac
done

sha256_file() {
    local f="$1"
    if command -v sha256sum >/dev/null 2>&1; then
        sha256sum "$f" | awk '{print toupper($1)}'
    elif command -v shasum >/dev/null 2>&1; then
        shasum -a 256 "$f" | awk '{print toupper($1)}'
    else
        python3 -c 'import hashlib,sys; print(hashlib.sha256(open(sys.argv[1],"rb").read()).hexdigest().upper())' "$f"
    fi
}

download_file() {
    local url="$1"
    local out="$2"
    if command -v curl >/dev/null 2>&1; then
        curl -fSL --retry 3 -o "$out" "$url"
    elif command -v wget >/dev/null 2>&1; then
        wget -O "$out" "$url"
    else
        echo "ERROR: Neither curl nor wget found; cannot download $url" >&2
        exit 1
    fi
}

# 1. Check Python 3.12+ and tkinter
PY_SYS=""
for cand in python3 python3.12 python3.13; do
    if command -v "$cand" >/dev/null 2>&1; then
        if "$cand" -c 'import sys; sys.exit(0 if sys.version_info >= (3, 12) else 1)' 2>/dev/null; then
            PY_SYS="$(command -v "$cand")"
            break
        fi
    fi
done
if [[ -z "$PY_SYS" ]]; then
    echo "ERROR: Python 3.12+ is required on PATH." >&2
    exit 1
fi
if ! "$PY_SYS" -c 'import tkinter' 2>/dev/null; then
    echo "ERROR: Python ($PY_SYS) needs tkinter (e.g. install python3-tk on Linux or python-tk on macOS)." >&2
    exit 1
fi

# 2. Locate or download Renode 1.17.1
RENODE_LOCAL_DIR="$ROOT/tools/renode/renode_${RENODE_VERSION}-portable"
if [[ "$SKIP_RENODE" -eq 0 ]]; then
    if [[ -n "${RENODE_DIR:-}" && -x "$RENODE_DIR/renode" ]]; then
        echo "Using Renode from RENODE_DIR: $RENODE_DIR"
    elif [[ -x "$RENODE_LOCAL_DIR/renode" ]]; then
        echo "Using portable Renode: $RENODE_LOCAL_DIR"
    elif command -v renode >/dev/null 2>&1; then
        echo "Using Renode on PATH: $(command -v renode)"
    else
        OS_NAME="$(uname -s)"
        mkdir -p "$ROOT/tools/renode"
        case "$OS_NAME" in
            Linux)
                RENODE_URL="https://github.com/renode/renode/releases/download/v${RENODE_VERSION}/renode-${RENODE_VERSION}.linux-portable.tar.gz"
                ARCHIVE="$ROOT/tools/renode/renode-${RENODE_VERSION}.linux-portable.tar.gz"
                if [[ ! -f "$ARCHIVE" ]]; then
                    echo "Downloading $RENODE_URL"
                    download_file "$RENODE_URL" "$ARCHIVE"
                fi
                ACTUAL_SHA="$(sha256_file "$ARCHIVE")"
                if [[ -n "$RENODE_SHA256" ]]; then
                    EXPECTED_SHA="$(echo "$RENODE_SHA256" | tr '[:lower:]' '[:upper:]')"
                    if [[ "$ACTUAL_SHA" != "$EXPECTED_SHA" ]]; then
                        echo "ERROR: Renode archive SHA-256 mismatch: $ACTUAL_SHA (expected $EXPECTED_SHA)" >&2
                        exit 1
                    fi
                    echo "Verified Renode archive SHA-256: $ACTUAL_SHA"
                else
                    echo "Downloaded Renode archive SHA-256: $ACTUAL_SHA"
                    echo "Note: verify against the official Renode v${RENODE_VERSION} release checksums on GitHub, or pass --renode-sha256 <hex>."
                fi
                tar -xzf "$ARCHIVE" -C "$ROOT/tools/renode"
                if [[ ! -x "$RENODE_LOCAL_DIR/renode" ]]; then
                    echo "ERROR: renode executable not found under $RENODE_LOCAL_DIR after extraction" >&2
                    exit 1
                fi
                ;;
            Darwin)
                RENODE_URL="https://github.com/renode/renode/releases/download/v${RENODE_VERSION}/renode-${RENODE_VERSION}.osx-portable.dmg"
                echo "Renode was not found on PATH or in RENODE_DIR." >&2
                echo "On macOS, install Renode ${RENODE_VERSION} from:" >&2
                echo "  $RENODE_URL" >&2
                echo "Then either add 'renode' to PATH or export RENODE_DIR=/Applications/Renode.app/Contents/MacOS and re-run setup.sh." >&2
                exit 1
                ;;
            *)
                echo "ERROR: Unsupported OS '$OS_NAME'. Install Renode ${RENODE_VERSION} manually and set RENODE_DIR." >&2
                exit 1
                ;;
        esac
    fi
fi

# 3. Create .venv and install Python packages
VENV_PY="$ROOT/.venv/bin/python"
if [[ ! -x "$VENV_PY" ]]; then
    "$PY_SYS" -m venv "$ROOT/.venv"
fi
"$VENV_PY" -c 'import tkinter'
"$VENV_PY" -m pip install --quiet capstone==5.0.9
echo "Optional: keystone-engine==0.9.2 (GPL-2.0) is only needed for emu/tests/flash_selftest.py"

# 4. Build C# peripherals
bash "$ROOT/emu/build_peripherals.sh"

# 5. Optionally build emu/state from DFU
if [[ -n "$DFU" ]]; then
    "$VENV_PY" "$ROOT/emu/make_state.py" "$DFU" "$ROOT/emu/state"
    "$VENV_PY" "$ROOT/tools/scripts/dfuse_parse.py" "$DFU" "$ROOT/firmware/extracted" >/dev/null
else
    echo "No --dfu given: build a state later with  .venv/bin/python emu/make_state.py firmware.dfu emu/state"
fi

echo "Start the calculator with:  cd emu && ./start.sh"
