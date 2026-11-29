"""Parse a DfuSe (.dfu) file and extract each element to <outdir>/<address>.bin.

Usage: python dfuse_parse.py <file.dfu> <outdir>
"""
import hashlib
import struct
import sys
import zlib
from pathlib import Path


def crc_dfu(data: bytes) -> int:
    # DFU suffix CRC: standard CRC32 without final XOR
    return (zlib.crc32(data) ^ 0xFFFFFFFF) & 0xFFFFFFFF


def main(path: str, outdir: str) -> None:
    data = Path(path).read_bytes()
    if len(data) < 11 + 16:
        raise SystemExit(f"{path}: file too short ({len(data)} bytes) to be a DfuSe file")
    payload_end = len(data) - 16

    sig, ver, image_size, n_targets = struct.unpack_from("<5sBIB", data, 0)
    if sig != b"DfuSe":
        raise SystemExit(f"{path}: bad DfuSe prefix signature {sig!r}")
    bcd_dev, pid, vid, bcd_dfu, ucsig, slen, crc = struct.unpack_from("<HHHH3sBI", data, payload_end)
    if ucsig != b"UFD" or slen != 16:
        raise SystemExit(f"{path}: bad DFU suffix (signature={ucsig!r}, length={slen})")

    out = Path(outdir)
    out.mkdir(parents=True, exist_ok=True)
    print(f"Prefix: signature={sig!r} version={ver} image_size={image_size} targets={n_targets}")

    seen_addrs = set()
    off = 11
    for t in range(n_targets):
        if off + 274 > payload_end:
            raise SystemExit(f"{path}: truncated target {t} header at offset {off}")
        tsig, alt, named, raw_name, tsize, nel = struct.unpack_from("<6sBI255sII", data, off)
        if tsig != b"Target":
            raise SystemExit(f"{path}: bad Target signature {tsig!r} at offset {off}")
        name = raw_name.split(b"\0", 1)[0].decode("ascii", "replace")
        print(f"Target {t}: signature={tsig!r} alt={alt} named={named} name={name!r} size={tsize} elements={nel}")
        off += 274
        for e in range(nel):
            if off + 8 > payload_end:
                raise SystemExit(f"{path}: truncated element {e} header in target {t} at offset {off}")
            addr, size = struct.unpack_from("<II", data, off)
            off += 8
            if off + size > payload_end:
                raise SystemExit(f"{path}: element {e} in target {t} overflows payload (off={off}, size={size}, end={payload_end})")
            blob = data[off:off + size]
            off += size
            if addr in seen_addrs:
                dest = out / f"0x{addr:08X}_t{t}_e{e}.bin"
                print(f"  warning: duplicate target address 0x{addr:08X}; writing to {dest.name} instead", file=sys.stderr)
            else:
                seen_addrs.add(addr)
                dest = out / f"0x{addr:08X}.bin"
            dest.write_bytes(blob)
            print(f"  Element {e}: address=0x{addr:08X} size={size} (0x{size:X}) end=0x{addr + size:08X} "
                  f"sha256={hashlib.sha256(blob).hexdigest()} -> {dest.name}")

    calc = crc_dfu(data[:-4])
    print(f"Suffix: bcdDevice=0x{bcd_dev:04X} idProduct=0x{pid:04X} idVendor=0x{vid:04X} bcdDFU=0x{bcd_dfu:04X} "
          f"signature={ucsig!r} length={slen} crc=0x{crc:08X} computed=0x{calc:08X} "
          f"{'OK' if calc == crc else 'MISMATCH'}")
    print(f"Parsed up to offset {off}; file size {len(data)} (prefix+targets should end at {payload_end})")
    if calc != crc:
        sys.exit(1)
    if off != payload_end:
        print(f"error: parsed offset {off} != expected payload end {payload_end}", file=sys.stderr)
        sys.exit(1)


if __name__ == "__main__":
    main(sys.argv[1], sys.argv[2])
