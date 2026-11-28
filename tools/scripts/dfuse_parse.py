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
    out = Path(outdir)
    out.mkdir(parents=True, exist_ok=True)

    sig, ver, image_size, n_targets = struct.unpack_from("<5sBIB", data, 0)
    print(f"Prefix: signature={sig!r} version={ver} image_size={image_size} targets={n_targets}")
    off = 11
    for t in range(n_targets):
        tsig, alt, named, name, tsize, nel = struct.unpack_from("<6sBI255sII", data, off)
        name = name.split(b"\0", 1)[0].decode("ascii", "replace")
        print(f"Target {t}: signature={tsig!r} alt={alt} named={named} name={name!r} size={tsize} elements={nel}")
        off += 274
        for e in range(nel):
            addr, size = struct.unpack_from("<II", data, off)
            off += 8
            blob = data[off:off + size]
            off += size
            dest = out / f"0x{addr:08X}.bin"
            dest.write_bytes(blob)
            print(f"  Element {e}: address=0x{addr:08X} size={size} (0x{size:X}) end=0x{addr + size:08X} "
                  f"sha256={hashlib.sha256(blob).hexdigest()} -> {dest.name}")

    bcd_dev, pid, vid, bcd_dfu, ucsig, slen, crc = struct.unpack_from("<HHHH3sBI", data, len(data) - 16)
    calc = crc_dfu(data[:-4])
    print(f"Suffix: bcdDevice=0x{bcd_dev:04X} idProduct=0x{pid:04X} idVendor=0x{vid:04X} bcdDFU=0x{bcd_dfu:04X} "
          f"signature={ucsig!r} length={slen} crc=0x{crc:08X} computed=0x{calc:08X} "
          f"{'OK' if calc == crc else 'MISMATCH'}")
    print(f"Parsed up to offset {off}; file size {len(data)} (prefix+targets should end at {len(data) - 16})")


if __name__ == "__main__":
    main(sys.argv[1], sys.argv[2])
