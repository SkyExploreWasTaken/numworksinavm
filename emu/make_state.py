"""Builds a fresh emulated-calculator state folder from a NumWorks firmware .dfu file.

  python make_state.py <firmware.dfu> <state folder> [--overlay ADDR FILE ...] [--uid HEX24]

Result (all that boot.resc needs):
  intflash.bin    1 MB internal flash bank: erased (0xFF) with the .dfu's 0x08000000 element
                  (bootloader) at the start
  extflash.bin    8 MB external NOR flash: erased (0xFF) with every 0x90xxxxxx element at its
                  address (slot A 0x90000000, slot B 0x90400000, the persisting-bytes blocks)
  device_uid.bin  12-byte STM32 unique ID (USB serial number source): random unless --uid

Option bytes (intflash.opt) are not written: the flash controller creates factory defaults
(RDP level 0, no write protection) on first start, and the bootloader programs them and the
pseudo-OTP on its first boot, like on a new calculator.
--overlay places a raw image at an address (e.g. a dump of your own calculator's external
flash: --overlay 0x90030000 my_dump.bin). Nothing like that is needed to boot.
"""
import argparse
import os
import struct
import sys
from pathlib import Path

INT_BASE, INT_SIZE = 0x08000000, 0x100000
EXT_BASE, EXT_SIZE = 0x90000000, 0x800000


def dfuse_elements(path):
    data = Path(path).read_bytes()
    sig, ver, image_size, n_targets = struct.unpack_from("<5sBIB", data, 0)
    if sig != b"DfuSe":
        raise SystemExit(f"{path}: not a DfuSe file")
    off = 11
    out = []
    for _ in range(n_targets):
        tsig, alt, named, name, tsize, nel = struct.unpack_from("<6sBI255sII", data, off)
        if tsig != b"Target":
            raise SystemExit(f"{path}: bad target signature at {off}")
        off += 274
        for _ in range(nel):
            addr, size = struct.unpack_from("<II", data, off)
            out.append((addr, data[off + 8: off + 8 + size]))
            off += 8 + size
    return out


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("dfu")
    ap.add_argument("state")
    ap.add_argument("--overlay", nargs=2, action="append", default=[], metavar=("ADDR", "FILE"))
    ap.add_argument("--uid", help="unique ID as 24 hex digits (12 bytes, as stored in memory)")
    ap.add_argument("--force", action="store_true", help="overwrite an existing state")
    a = ap.parse_args()

    state = Path(a.state)
    if (state / "extflash.bin").exists() and not a.force:
        raise SystemExit(f"{state} already holds a state (use --force to overwrite)")
    state.mkdir(parents=True, exist_ok=True)
    intf = bytearray(b"\xff" * INT_SIZE)
    ext = bytearray(b"\xff" * EXT_SIZE)

    def place(addr, blob, what):
        if INT_BASE <= addr and addr + len(blob) <= INT_BASE + INT_SIZE:
            intf[addr - INT_BASE: addr - INT_BASE + len(blob)] = blob
        elif EXT_BASE <= addr and addr + len(blob) <= EXT_BASE + EXT_SIZE:
            ext[addr - EXT_BASE: addr - EXT_BASE + len(blob)] = blob
        else:
            raise SystemExit(f"{what} at 0x{addr:08X} (+{len(blob)}) is outside both flashes")
        print(f"  {what}: 0x{addr:08X} +0x{len(blob):X}")

    elements = dfuse_elements(a.dfu)
    print(f"{a.dfu}: {len(elements)} element(s)")
    for addr, blob in elements:
        place(addr, blob, "element")
    if not any(INT_BASE <= addr < INT_BASE + INT_SIZE for addr, _ in elements):
        print("warning: the .dfu has no internal-flash (bootloader) element; the state will not boot", file=sys.stderr)
    for addr, f in a.overlay:
        place(int(addr, 0), Path(f).read_bytes(), f"overlay {f}")

    for name in ("intflash.opt", "snapshot.save", "snapshot.save.dll-sha256"):
        if (state / name).exists():
            (state / name).unlink()
    (state / "intflash.bin").write_bytes(intf)
    (state / "extflash.bin").write_bytes(ext)
    uid = bytes.fromhex(a.uid) if a.uid else os.urandom(12)
    if len(uid) != 12:
        raise SystemExit("--uid must be 24 hex digits")
    (state / "device_uid.bin").write_bytes(uid)
    for addr, blob in elements:
        if addr in (EXT_BASE, EXT_BASE + 0x400000) and len(blob) > 0x20:
            ver = blob[12:20].split(b"\0", 1)[0].decode("ascii", "replace")
            print(f"  slot at 0x{addr:08X}: Epsilon {ver}")
    print(f"state written to {state}")


if __name__ == "__main__":
    main()
