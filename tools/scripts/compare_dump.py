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
    intervals = []
    for f in sorted(Path(ext_dir).glob("0x*.bin")):
        try:
            addr = int(f.stem, 16)
        except ValueError:
            continue
        elem = f.read_bytes()
        lo, hi = max(addr, base), min(addr + len(elem), end)
        if lo >= hi:
            print(f"{f.name}: 0x{addr:08X}-0x{addr + len(elem):08X} no overlap with dump")
            continue
        intervals.append((lo - base, hi - base))
        a = elem[lo - addr:hi - addr]
        b = dump[lo - base:hi - base]
        head = f"{f.name}: overlap 0x{lo:08X}-0x{hi:08X} ({hi - lo} bytes)"
        if a == b:
            print(f"{head}: IDENTICAL")
        else:
            diff_count = sum(1 for x, y in zip(a, b) if x != y)
            first = next(i for i in range(len(a)) if a[i] != b[i])
            last = next(i for i in range(len(a) - 1, -1, -1) if a[i] != b[i])
            print(f"{head}: {diff_count} differing bytes; first at 0x{lo + first:08X} "
                  f"(element+0x{lo - addr + first:X}), last at 0x{lo + last:08X} (element+0x{lo - addr + last:X})")
            print(f"    dfu  @first: {a[first:first + 16].hex(' ')}")
            print(f"    dump @first: {b[first:first + 16].hex(' ')}")
        if lo > addr:
            print(f"    note: element bytes 0x{addr:08X}-0x{lo:08X} lie before the dump (not readable via alt 0)")

    # What lies in the dump outside any element
    merged = []
    for s, e in sorted(intervals):
        if merged and s <= merged[-1][1]:
            merged[-1] = (merged[-1][0], max(merged[-1][1], e))
        else:
            merged.append((s, e))
    outside_ff = 0
    outside_total = 0
    pos = 0
    for s, e in merged:
        if pos < s:
            outside_ff += dump.count(0xFF, pos, s)
            outside_total += s - pos
        pos = e
    if pos < len(dump):
        outside_ff += dump.count(0xFF, pos, len(dump))
        outside_total += len(dump) - pos

    print(f"Dump bytes equal to 0xFF overall: {dump.count(0xFF)} of {len(dump)}")
    print(f"Dump bytes outside elements equal to 0xFF: {outside_ff} of {outside_total}")


if __name__ == "__main__":
    main(sys.argv[1], sys.argv[2], sys.argv[3])
