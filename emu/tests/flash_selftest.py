"""Builds a small Thumb-2 routine that exercises the internal flash controller model
(unlock, sector erase, program, FW, INCERR, WRPERR via option bytes, STRBERR, wrong key)
and a Renode script that runs it on a bare N0120 machine. Results land at 0x24001000.

  python flash_selftest.py   (writes flash_selftest.bin; run_selftest.ps1 generates emu/logs/selftest/selftest.resc and runs it)
"""
import keystone, pathlib, sys
ASM = r"""
ldr r0,=0x52002000
ldr r7,=0x24001000
ldr r1,=0x45670123
str r1,[r0,#4]
ldr r1,=0xCDEF89AB
str r1,[r0,#4]
ldr r1,[r0,#0xc]
str r1,[r7,#0]
ldr r1,=0x324
str r1,[r0,#0xc]
orr r1,r1,#0x80
str r1,[r0,#0xc]
ldr r2,[r0,#0x10]
str r2,[r7,#4]
w1: ldr r2,[r0,#0x10]
tst r2,#4
bne w1
str r2,[r7,#8]
mov r1,#0x10000
str r1,[r0,#0x14]
ldr r1,=0x22
str r1,[r0,#0xc]
ldr r3,=0x08060000
mov r4,#0
ldr r5,=0x11111111
loop: mul r6,r5,r4
str r6,[r3,r4,lsl #2]
add r4,#1
cmp r4,#8
bne loop
ldr r2,[r3,#4]
str r2,[r7,#0xc]
w2: ldr r2,[r0,#0x10]
tst r2,#4
bne w2
str r2,[r7,#0x10]
ldr r2,[r3,#4]
str r2,[r7,#0x14]
ldr r6,=0xAABBCCDD
str r6,[r3,#0x20]
ldr r2,[r0,#0x10]
str r2,[r7,#0x18]
ldr r1,=0x62
str r1,[r0,#0xc]
w3: ldr r2,[r0,#0x10]
tst r2,#4
bne w3
ldr r2,[r3,#0x20]
str r2,[r7,#0x1c]
ldr r2,[r3,#0x24]
str r2,[r7,#0x20]
str r6,[r3,#0x40]
str r6,[r3,#0x60]
ldr r2,[r0,#0x10]
str r2,[r7,#0x24]
ldr r2,[r3,#0x60]
str r2,[r7,#0x28]
ldr r1,=0x1FEF0000
str r1,[r0,#0x14]
ldr r1,=0x08192A3B
str r1,[r0,#8]
ldr r1,=0x4C5D6E7F
str r1,[r0,#8]
mov r1,#0xF7
str r1,[r0,#0x3c]
mov r1,#2
str r1,[r0,#0x18]
w4: ldr r2,[r0,#0x1c]
tst r2,#1
bne w4
ldr r2,[r0,#0x38]
str r2,[r7,#0x2c]
str r6,[r3,#0x80]
ldr r2,[r0,#0x10]
str r2,[r7,#0x30]
ldr r2,[r3,#0x80]
str r2,[r7,#0x34]
ldr r1,=0x1FEF0000
str r1,[r0,#0x14]
mov r1,#0xFF
str r1,[r0,#0x3c]
mov r1,#2
str r1,[r0,#0x18]
w5: ldr r2,[r0,#0x1c]
tst r2,#1
bne w5
mov r1,#1
str r1,[r0,#0x18]
strb r6,[r3,#0xA0]
strb r6,[r3,#0xA0]
ldr r2,[r0,#0x10]
str r2,[r7,#0x38]
ldr r1,=0x1FEF0000
str r1,[r0,#0x14]
mov r1,#0x20
str r1,[r0,#0xc]
mov r1,#1
str r1,[r0,#0xc]
ldr r2,[r0,#0xc]
str r2,[r7,#0x3c]
ldr r1,=0x12345678
str r1,[r0,#4]
ldr r1,=0x45670123
str r1,[r0,#4]
ldr r1,=0xCDEF89AB
str r1,[r0,#4]
ldr r2,[r0,#0xc]
str r2,[r7,#0x40]
ldr r1,=0x600DF00D
str r1,[r7,#0x44]
done: b done
"""
EXPECT = [  # (offset, expected, what)
    (0x00, 0x00000030, "CR after unlock (PSIZE=3, LOCK=0)"),
    (0x04, 0x00000005, "SR right after START: BSY|QW"),
    (0x08, 0x00010000, "SR after erase: EOP"),
    (0x0C, 0xFFFFFFFF, "flash word not visible before programming completes"),
    (0x10, 0x00010000, "SR after program: EOP"),
    (0x14, 0x11111111, "programmed word 1"),
    (0x18, 0x00010002, "SR with partial buffer: WBNE (+EOP)"),
    (0x1C, 0xAABBCCDD, "FW-programmed partial word"),
    (0x20, 0xFFFFFFFF, "rest of FW word stays erased"),
    (0x24, 0x00210000, "SR after store into another flash word: INCERR (+EOP)"),
    (0x28, 0xFFFFFFFF, "discarded store is undone in the array"),
    (0x2C, 0x000000F7, "WPSN_CUR after OPTSTART"),
    (0x30, 0x00020000, "SR after store into protected sector: WRPERR"),
    (0x34, 0xFFFFFFFF, "protected word unchanged"),
    (0x38, 0x00080000, "SR after writing the same byte twice: STRBERR"),
    (0x3C, 0x00000001, "CR after lock"),
    (0x40, 0x00000001, "CR still locked after a wrong key sequence"),
    (0x44, 0x600DF00D, "routine completed"),
]
here = pathlib.Path(__file__).resolve().parent
ks = keystone.Ks(keystone.KS_ARCH_ARM, keystone.KS_MODE_THUMB)
code, _ = ks.asm(ASM, 0x24000000)
(here / "flash_selftest.bin").write_bytes(bytes(code))
if len(sys.argv) > 1 and sys.argv[1] == "check":
    import re
    out = open(sys.argv[2], encoding="utf-8", errors="replace").read().replace("\0", "")
    vals = {int(a, 16) - 0x24001000: int(v, 16) for a, v in re.findall(r"RESULT (0x[0-9A-Fa-f]+)=(0x[0-9A-Fa-f]+)", out)}
    bad = 0
    for off, exp, what in EXPECT:
        got = vals.get(off)
        ok = got == exp
        bad += not ok
        print(f"{'PASS' if ok else 'FAIL'} +0x{off:02X} {what}: got {got if got is None else hex(got)} expected {exp:#x}")
    print("ALL PASS" if not bad else f"{bad} FAILURE(S)")
    sys.exit(1 if bad else 0)
print(f"{len(code)} bytes")
