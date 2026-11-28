"""Compare a memory dump against extracted DfuSe elements over their overlapping address ranges.

Usage: python compare_dump.py <dump.bin> <dump_base_hex> <extracted_dir>
"""
import sys
from pathlib import Path


def main(dump_path: str, base_hex: str, ext_dir: str) -> None:
    dump = Path(dump_path).read_bytes()
    base = int(base_hex, 16)
    end = base + len(dump)
    print(f"Dump {Path(dump_path).name}: 0x{base:08X}-0x{end:08X} ({len(dump)} bytes)")
    for f in sorted(Path(ext_dir).glob("0x*.bin")):
        addr = int(f.stem, 16)
        elem = f.read_bytes()
        lo, hi = max(addr, base), min(addr + len(elem), end)
        if lo >= hi:
            print(f"{f.name}: 0x{addr:08X}-0x{addr + len(elem):08X} no overlap with dump")
            continue
        a = elem[lo - addr:hi - addr]
        b = dump[lo - base:hi - base]
        diffs = [i for i in range(len(a)) if a[i] != b[i]]
        head = f"{f.name}: overlap 0x{lo:08X}-0x{hi:08X} ({hi - lo} bytes)"
        if not diffs:
            print(f"{head}: IDENTICAL")
        else:
            first, last = diffs[0], diffs[-1]
            print(f"{head}: {len(diffs)} differing bytes; first at 0x{lo + first:08X} "
                  f"(element+0x{lo - addr + first:X}), last at 0x{lo + last:08X} (element+0x{lo - addr + last:X})")
            print(f"    dfu  @first: {a[first:first + 16].hex(' ')}")
            print(f"    dump @first: {b[first:first + 16].hex(' ')}")
        if lo > addr:
            print(f"    note: element bytes 0x{addr:08X}-0x{lo:08X} lie before the dump (not readable via alt 0)")
    # What lies in the dump outside any element
    tail_ff = sum(1 for x in dump if x == 0xFF)
    print(f"Dump bytes equal to 0xFF overall: {tail_ff} of {len(dump)}")


if __name__ == "__main__":
    main(sys.argv[1], sys.argv[2], sys.argv[3])
