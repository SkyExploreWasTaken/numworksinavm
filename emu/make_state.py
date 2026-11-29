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
import zlib
from pathlib import Path

INT_BASE, INT_SIZE = 0x08000000, 0x100000
EXT_BASE, EXT_SIZE = 0x90000000, 0x800000


def dfuse_elements(path):
    data = Path(path).read_bytes()
    if len(data) < 11 + 16:
        raise SystemExit(f"{path}: file too short ({len(data)} bytes) to be a DfuSe file")
    sig, ver, image_size, n_targets = struct.unpack_from("<5sBIB", data, 0)
    if sig != b"DfuSe":
        raise SystemExit(f"{path}: not a DfuSe file (bad prefix signature {sig!r})")
    payload_end = len(data) - 16
    bcd_dev, pid, vid, bcd_dfu, ucsig, slen, crc = struct.unpack_from("<HHHH3sBI", data, payload_end)
    if ucsig != b"UFD" or slen != 16:
        raise SystemExit(f"{path}: bad DFU suffix (signature={ucsig!r}, length={slen})")
    calc_crc = (zlib.crc32(data[:-4]) ^ 0xFFFFFFFF) & 0xFFFFFFFF
    if calc_crc != crc:
        raise SystemExit(f"{path}: DFU CRC32 mismatch (file=0x{crc:08X}, computed=0x{calc_crc:08X})")

    off = 11
    out = []
    for t in range(n_targets):
        if off + 274 > payload_end:
            raise SystemExit(f"{path}: truncated target {t} header at offset {off}")
        tsig, alt, named, name, tsize, nel = struct.unpack_from("<6sBI255sII", data, off)
        if tsig != b"Target":
            raise SystemExit(f"{path}: bad target signature {tsig!r} at offset {off}")
        off += 274
        for e in range(nel):
            if off + 8 > payload_end:
                raise SystemExit(f"{path}: truncated element {e} header in target {t} at offset {off}")
            addr, size = struct.unpack_from("<II", data, off)
            off += 8
            if off + size > payload_end:
                raise SystemExit(f"{path}: element {e} in target {t} overflows payload (off={off}, size={size}, end={payload_end})")
            out.append((addr, data[off:off + size]))
            off += size
    if off != payload_end:
        raise SystemExit(f"{path}: unconsumed bytes after targets (parsed to {off}, expected {payload_end})")
    return out


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("dfu")
    ap.add_argument("state")
    ap.add_argument("--overlay", nargs=2, action="append", default=[], metavar=("ADDR", "FILE"))
    ap.add_argument("--uid", help="unique ID as 24 hex digits (12 bytes, as stored in memory)")
    ap.add_argument("--force", action="store_true", help="overwrite an existing state")
    a = ap.parse_args()

    if a.uid is not None:
        try:
            uid = bytes.fromhex(a.uid)
        except ValueError:
            raise SystemExit("--uid must be 24 hex digits")
        if len(uid) != 12:
            raise SystemExit("--uid must be 24 hex digits")
    else:
        uid = os.urandom(12)

    state = Path(a.state)
    existing = [f for f in ("extflash.bin", "intflash.bin", "snapshot.save") if (state / f).exists()]
    if existing and not a.force:
        raise SystemExit(f"{state} already holds a state ({', '.join(existing)}; use --force to overwrite)")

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

    state.mkdir(parents=True, exist_ok=True)
    for name in ("intflash.opt", "snapshot.save", "snapshot.save.dll-sha256"):
        if (state / name).exists():
            (state / name).unlink()
    (state / "intflash.bin").write_bytes(intf)
    (state / "extflash.bin").write_bytes(ext)
    (state / "device_uid.bin").write_bytes(uid)
    for addr, blob in elements:
        if addr in (EXT_BASE, EXT_BASE + 0x400000) and len(blob) > 0x20:
            ver = blob[12:20].split(b"\0", 1)[0].decode("ascii", "replace")
            print(f"  slot at 0x{addr:08X}: Epsilon {ver}")
    print(f"state written to {state}")


if __name__ == "__main__":
    main()
