"""Summarize a Renode run: final PC and unhandled peripheral accesses grouped by address."""
import re
from collections import defaultdict
from pathlib import Path

logs = Path(__file__).parent / "logs"
log = (logs / "run.log").read_text(errors="replace").splitlines()
out = (logs / "stdout.txt").read_text(errors="replace")

pat = re.compile(r"\[cpu: (0x[0-9A-F]+)\](?: \(tag: '([^']*)'\))? (Read|Write)(\w+) (?:from|to) non existing peripheral at (0x[0-9A-F]+)(?:, value (0x[0-9A-F]+))?.*?(?:\((\d+)\))?$")
acc = defaultdict(lambda: {"count": 0, "pcs": set(), "values": set()})
other = defaultdict(int)
for line in log:
    m = pat.search(line)
    if m:
        pc, tag, op, width, addr, val, rep = m.groups()
        k = (addr, tag or "", op + width)
        acc[k]["count"] += int(rep) if rep else 1
        acc[k]["pcs"].add(pc)
        if val:
            acc[k]["values"].add(val)
    elif "[WARNING]" in line or "[ERROR]" in line:
        other[re.sub(r"^\S+\s+", "", re.sub(r"\(\d+\)$", "", line)).strip()] += 1

regs = {}
state_pc_lines = re.findall(r"^STATE\s+(PC=0x[0-9A-Fa-f]+.*)$", out, re.M)
state_reg_lines = re.findall(r"^STATE\s+(R0=0x[0-9A-Fa-f]+.*)$", out, re.M)
if state_pc_lines:
    for k, v in re.findall(r"(\w+)=(0x[0-9A-Fa-f]+)", state_pc_lines[-1]):
        regs[k] = v
if state_reg_lines:
    for k, v in re.findall(r"(\w+)=(0x[0-9A-Fa-f]+)", state_reg_lines[-1]):
        regs[k] = v

if "PC" in regs:
    print("Final PC:", regs["PC"])
    for reg in ("R0", "R1", "R2", "R3", "R4", "R5", "R6", "SP", "LR"):
        if reg in regs:
            print(f"  {reg} = {regs[reg]}")
else:
    pcm = re.findall(r"^(0x[0-9A-Fa-f]+)\s*$", out, re.M)
    print("Final PC:", pcm[-1] if pcm else "?")
    for reg in ("R0", "R1", "R2", "R3", "R4", "R5", "R6", "SP", "LR"):
        m = re.search(rf"^\|\s*{reg}\s*\|\s*\d+\s*\|\s*(0x[0-9A-F]+)", out, re.M)
        if m:
            print(f"  {reg} = {m.group(1)}")

print("\nUnhandled accesses (address, tag, op, count, PCs, written values):")
for (addr, tag, op), d in sorted(acc.items()):
    vals = sorted(d["values"])
    print(f"  {addr} {tag:14} {op:16} x{d['count']:<8} pcs={','.join(sorted(d['pcs']))}"
          + (f" values={','.join(vals[:6])}{'...' if len(vals) > 6 else ''}" if vals else ""))
print("\nOther warnings/errors:")
for k, v in sorted(other.items(), key=lambda x: -x[1])[:40]:
    print(f"  x{v} {k[:200]}")
