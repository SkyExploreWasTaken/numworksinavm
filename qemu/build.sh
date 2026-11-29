#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT_DIR="$(cd "$SCRIPT_DIR/.." && pwd)"
QEMU_SRC="$ROOT_DIR/tools/qemu-src"
QEMU_BUILD="$ROOT_DIR/tools/qemu-build"
HW_DIR="$SCRIPT_DIR/hw"
BIN_DIR="$SCRIPT_DIR/bin"
ARM_DIR="$QEMU_SRC/hw/arm"

if [ ! -d "$QEMU_SRC" ]; then
    echo "QEMU source not found at $QEMU_SRC" >&2
    exit 1
fi

C_FILES=()
for f in "$HW_DIR"/*.c "$HW_DIR"/*.h; do
    [ -f "$f" ] || continue
    base="$(basename "$f")"
    cp -f "$f" "$ARM_DIR/$base"
    if [[ "$base" == *.c ]]; then
        C_FILES+=("'$base'")
    fi
done

MESON_LINE="arm_common_ss.add(when: 'CONFIG_N0120', if_true: files($(IFS=', '; echo "${C_FILES[*]}")))"
python3 - "$ARM_DIR/meson.build" "$ARM_DIR/Kconfig" "$MESON_LINE" <<'PY'
import re, sys
meson_path, kconfig_path, meson_line = sys.argv[1:4]
with open(meson_path, "r", encoding="utf-8") as f:
    text = f.read()
block = f"# N0120_QEMU_BEGIN\n{meson_line}\n# N0120_QEMU_END"
if re.search(r"# N0120_QEMU_BEGIN.*?# N0120_QEMU_END", text, re.S):
    new = re.sub(r"# N0120_QEMU_BEGIN.*?# N0120_QEMU_END", block, text, flags=re.S)
else:
    new = text.rstrip() + "\n\n" + block + "\n"
if new != text:
    with open(meson_path, "w", encoding="utf-8", newline="\n") as f:
        f.write(new)

with open(kconfig_path, "r", encoding="utf-8") as f:
    ktext = f.read()
if not re.search(r"^config N0120\b", ktext, re.M):
    kblock = "\nconfig N0120\n    bool\n    default y\n    depends on TCG && ARM\n    select ARM_V7M\n"
    with open(kconfig_path, "w", encoding="utf-8", newline="\n") as f:
        f.write(ktext.rstrip() + "\n" + kblock)
PY

if [ ! -f "$QEMU_BUILD/build.ninja" ]; then
    mkdir -p "$QEMU_BUILD"
    (cd "$QEMU_BUILD" && "$QEMU_SRC/configure" --target-list=arm-softmmu --enable-sdl --disable-docs --disable-werror)
fi

ninja -C "$QEMU_BUILD" qemu-system-arm
mkdir -p "$BIN_DIR"
cp -f "$QEMU_BUILD/qemu-system-arm" "$BIN_DIR/qemu-system-arm"
echo "Built $BIN_DIR/qemu-system-arm"
