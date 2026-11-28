"""Tiny Thumb disassembler helper for the N0120 internal-flash bootloader.

  disasm.py at <addr> [len]        disassemble a range
  disasm.py callers <target>       list BL call sites to target with context
"""
import sys
import capstone

import os
from pathlib import Path
ROOT = Path(__file__).resolve().parents[2]
EXT = os.environ.get("DISASM_IMAGE", "int")
if EXT == "ext":
    BASE = 0x90000000
    b = bytearray(open(ROOT / "firmware/extracted/0x90000000.bin", "rb").read())
    d = open(os.environ.get("DISASM_EXT_OVERLAY", ROOT / "firmware/extracted/0x90000000.bin"), "rb").read()[0x30000:]
    b = bytes(b[:0x30000]) + d
else:
    BASE = 0x08000000
    b = open(ROOT / "firmware/extracted/0x08000000.bin", "rb").read()
md = capstone.Cs(capstone.CS_ARCH_ARM, capstone.CS_MODE_THUMB | capstone.CS_MODE_MCLASS)
md.skipdata = True


def show(ins):
    for x in ins:
        print(f"{x.address:#x} {x.mnemonic} {x.op_str}")


cmd = sys.argv[1]
if cmd == "at":
    a = int(sys.argv[2], 16)
    n = int(sys.argv[3], 16) if len(sys.argv) > 3 else 0x40
    show(md.disasm(b[a - BASE:a - BASE + n], a))
elif cmd == "callers":
    t = int(sys.argv[2], 16)
    ins = list(md.disasm(b, BASE))
    for k, i in enumerate(ins):
        if i.mnemonic in ("bl", "b.w", "b") and i.op_str == f"#{t:#x}":
            show(ins[k - 8:k + 4])
            print("---")
