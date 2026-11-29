"""Tiny Thumb disassembler helper for the N0120 internal-flash bootloader.

  disasm.py at <addr> [len]        disassemble a range
  disasm.py callers <target>       list BL call sites to target with context
"""
import os
import sys
from pathlib import Path
import capstone

ROOT = Path(__file__).resolve().parents[2]
EXT = os.environ.get("DISASM_IMAGE", "int")
if EXT == "ext":
    BASE = 0x90000000
    with open(ROOT / "firmware/extracted/0x90000000.bin", "rb") as f:
        b = bytearray(f.read())
    overlay = os.environ.get("DISASM_EXT_OVERLAY")
    if overlay:
        overlay_path = Path(overlay)
        with open(overlay_path, "rb") as f:
            data = f.read()
        if "0x90030000" in overlay_path.name:
            d = data
        else:
            d = data[0x30000:] if len(data) > 0x30000 else data
        b = bytes(b[:0x30000]) + d
    else:
        b = bytes(b)
else:
    BASE = 0x08000000
    with open(ROOT / "firmware/extracted/0x08000000.bin", "rb") as f:
        b = f.read()

md = capstone.Cs(capstone.CS_ARCH_ARM, capstone.CS_MODE_THUMB | capstone.CS_MODE_MCLASS)
md.skipdata = True


def show(ins):
    for x in ins:
        print(f"{x.address:#x} {x.mnemonic} {x.op_str}")


if len(sys.argv) < 3:
    raise SystemExit("Usage: disasm.py at <addr> [len] | callers <target>")

cmd = sys.argv[1]
if cmd == "at":
    a = int(sys.argv[2], 16)
    n = int(sys.argv[3], 16) if len(sys.argv) > 3 else 0x40
    if a < BASE or a - BASE >= len(b):
        raise SystemExit(f"address 0x{a:08X} out of range (base 0x{BASE:08X}, size 0x{len(b):X})")
    show(md.disasm(b[a - BASE:a - BASE + n], a))
elif cmd == "callers":
    t = int(sys.argv[2], 16)
    ins = list(md.disasm(b, BASE))
    for k, i in enumerate(ins):
        if i.mnemonic in ("bl", "bl.w", "b.w", "b") and i.op_str == f"#{t:#x}":
            show(ins[max(0, k - 8):k + 4])
            print("---")
else:
    raise SystemExit(f"Unknown command: {cmd!r}")
