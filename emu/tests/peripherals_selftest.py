"""Firmware-free self-test for N0120 custom Renode peripherals (no keystone required).

Tests STM32H7_LPTIM, N0120_OctoSpiFlash, N0120_Keyboard + STM32H73x_ADC3,
N0120_ST7789V (+ TCP frontend), and N0120_Board + STM32H7_ADC1 on a bare
n0120.repl machine via Renode's monitor socket.
"""
import argparse
import os
import pathlib
import re
import shutil
import socket
import subprocess
import sys
import time

EMU = pathlib.Path(__file__).resolve().parent.parent
ROOT = EMU.parent
WORK = EMU / "logs/periph_selftest"

_ANSI_RE = re.compile(r"\x1b\[[0-9;?]*[A-Za-z]")
_PROMPT_RE = re.compile(r"\(n0120\)\s*$")
_HEX_RE = re.compile(r"0x[0-9A-Fa-f]+")


def default_renode():
    exe_name = "renode.exe" if sys.platform == "win32" else "renode"
    env_dir = os.environ.get("RENODE_DIR")
    if env_dir:
        return pathlib.Path(env_dir) / exe_name
    portable = ROOT / "tools/renode/renode_1.17.1-portable" / exe_name
    if portable.exists():
        return portable
    which = shutil.which("renode") or shutil.which("renode.exe")
    if which:
        return pathlib.Path(which)
    return portable


def recv_exact(sock, n):
    buf = bytearray()
    while len(buf) < n:
        chunk = sock.recv(n - len(buf))
        if not chunk:
            raise ConnectionError("socket closed before receiving expected bytes")
        buf += chunk
    return bytes(buf)


class MonitorClient:
    """Synchronous TCP client for Renode's monitor prompt."""

    def __init__(self, port, timeout=30.0):
        deadline = time.time() + timeout
        last_err = None
        while time.time() < deadline:
            try:
                self.sock = socket.create_connection(("127.0.0.1", port), timeout=10.0)
                break
            except OSError as e:
                last_err = e
                time.sleep(0.25)
        else:
            raise TimeoutError(f"Could not connect to Renode monitor on port {port}: {last_err}")
        self.sock.settimeout(15.0)
        self._read_until_prompt()
        # Wait until the .resc startup script has finished (cpu IsHalted true is the last line).
        deadline = time.time() + timeout
        while time.time() < deadline:
            if self.cmd("cpu IsHalted").strip().lower() == "true":
                return
            time.sleep(0.1)
        raise TimeoutError("Timed out waiting for periph_selftest.resc startup to finish")

    def close(self):
        try:
            self.sock.close()
        except OSError:
            pass

    def _read_until_prompt(self, required_substring=None, timeout=30.0):
        buf = bytearray()
        deadline = time.time() + timeout
        while time.time() < deadline:
            try:
                chunk = self.sock.recv(65536)
            except socket.timeout:
                text = _ANSI_RE.sub("", buf.decode("utf-8", errors="replace"))
                if _PROMPT_RE.search(text) and (required_substring is None or required_substring in text):
                    return text
                continue
            if not chunk:
                break
            buf += chunk
            text = _ANSI_RE.sub("", buf.decode("utf-8", errors="replace"))
            if _PROMPT_RE.search(text) and (required_substring is None or required_substring in text):
                return text
        text = _ANSI_RE.sub("", buf.decode("utf-8", errors="replace"))
        raise TimeoutError(f"Timed out waiting for Renode monitor prompt. Tail: {text[-200:]!r}")

    def cmd(self, command, timeout=30.0):
        self.sock.sendall((command + "\n").encode("utf-8"))
        raw = self._read_until_prompt(required_substring=command, timeout=timeout)
        lines = raw.splitlines()
        for idx, line in enumerate(lines):
            if command in line:
                lines = lines[idx + 1:]
                break
        if lines and _PROMPT_RE.search(lines[-1]):
            lines = lines[:-1]
        return "\n".join(lines).strip()

    def read_u32(self, addr):
        out = self.cmd(f"sysbus ReadDoubleWord 0x{addr:08X}")
        m = _HEX_RE.search(out)
        if not m:
            raise AssertionError(f"Expected hex value from ReadDoubleWord(0x{addr:08X}), got: {out!r}")
        return int(m.group(0), 16)

    def write_u32(self, addr, val):
        self.cmd(f"sysbus WriteDoubleWord 0x{addr:08X} 0x{val:08X}")

    def read_u16(self, addr):
        out = self.cmd(f"sysbus ReadWord 0x{addr:08X}")
        m = _HEX_RE.search(out)
        if not m:
            raise AssertionError(f"Expected hex value from ReadWord(0x{addr:08X}), got: {out!r}")
        return int(m.group(0), 16)

    def write_u16(self, addr, val):
        self.cmd(f"sysbus WriteWord 0x{addr:08X} 0x{val:04X}")

    def read_u8(self, addr):
        out = self.cmd(f"sysbus ReadByte 0x{addr:08X}")
        m = _HEX_RE.search(out)
        if not m:
            raise AssertionError(f"Expected hex value from ReadByte(0x{addr:08X}), got: {out!r}")
        return int(m.group(0), 16)

    def write_u8(self, addr, val):
        self.cmd(f"sysbus WriteByte 0x{addr:08X} 0x{val:02X}")


def check(cond, msg):
    if not cond:
        raise AssertionError(msg)


def test_lptim(mon):
    base = 0x58002400
    ISR, ICR, IER, CR, CMP, ARR, CNT = 0x00, 0x04, 0x08, 0x10, 0x14, 0x18, 0x1C

    mon.cmd("lptimer2 Reset")
    mon.write_u32(base + IER, 0)
    mon.write_u32(base + ARR, 9)
    mon.write_u32(base + CMP, 5)
    mon.write_u32(base + ICR, 0x7F)
    mon.write_u32(base + CR, 0x05)  # ENABLE (bit 0) | CNTSTRT (bit 2)

    isr0 = mon.read_u32(base + ISR)
    check((isr0 & 0x03) == 0, f"LPTIM2 t=0 ISR=0x{isr0:X}, expected CMPM==0 and ARRM==0")

    mon.cmd('emulation RunFor "0.001"')  # 1 ms @ 120 MHz >> 10 ticks (ARR+1)
    isr1 = mon.read_u32(base + ISR)
    check((isr1 & 0x02) != 0, f"LPTIM2 after RunFor ISR=0x{isr1:X}, expected ARRM (bit 1) set")
    check((isr1 & 0x01) != 0, f"LPTIM2 after RunFor ISR=0x{isr1:X}, expected CMPM (bit 0) set")

    mon.cmd("lptimer2 Reset")
    isr_rst = mon.read_u32(base + ISR)
    cnt_rst = mon.read_u32(base + CNT)
    check(isr_rst == 0 and cnt_rst == 0, f"LPTIM2 after Reset ISR=0x{isr_rst:X} CNT=0x{cnt_rst:X}, expected 0")


def test_octospi(mon):
    base = 0x52005000
    CR, SR, FCR, DLR, AR, DR, PSMKR, PSMAR, CCR, IR = (
        0x000, 0x020, 0x024, 0x040, 0x048, 0x050, 0x080, 0x088, 0x100, 0x110
    )
    ext_base = 0x90000000

    def cmd_nodata(opcode):
        mon.write_u32(base + FCR, 0x1B)
        mon.write_u32(base + CR, 0x00000000)  # FMODE=0
        mon.write_u32(base + CCR, 0x00000001)  # IMODE=1, ADMODE=0, DMODE=0
        mon.write_u32(base + IR, opcode)

    def read_reg_u8(opcode):
        mon.write_u32(base + FCR, 0x1B)
        mon.write_u32(base + CR, 0x10000000)  # FMODE=1
        mon.write_u32(base + DLR, 0)           # 1 byte
        mon.write_u32(base + CCR, 0x01000001)  # IMODE=1, ADMODE=0, DMODE=1
        mon.write_u32(base + IR, opcode)
        return mon.read_u8(base + DR)

    # 1. WREN (0x06) + page program (0x02) wrapping within 256-byte page
    cmd_nodata(0x06)
    sr1 = read_reg_u8(0x05)
    check((sr1 & 0x02) == 0x02, f"RDSR1 after WREN=0x{sr1:02X}, expected WEL (0x02)")

    mon.write_u32(base + FCR, 0x1B)
    mon.write_u32(base + CR, 0x00000000)   # FMODE=0
    mon.write_u32(base + DLR, 3)            # 4 bytes
    mon.write_u32(base + CCR, 0x01000101)  # IMODE=1, ADMODE=1, DMODE=1
    mon.write_u32(base + IR, 0x02)         # Page Program
    mon.write_u32(base + AR, 0x000000FE)   # wraps at 0xFF -> 0x00, 0x01
    mon.write_u32(base + DR, 0x44332211)

    b_fe = mon.read_u8(ext_base + 0xFE)
    b_ff = mon.read_u8(ext_base + 0xFF)
    b_00 = mon.read_u8(ext_base + 0x00)
    b_01 = mon.read_u8(ext_base + 0x01)
    b_100 = mon.read_u8(ext_base + 0x100)
    check(
        (b_fe, b_ff, b_00, b_01, b_100) == (0x11, 0x22, 0x33, 0x44, 0xFF),
        f"Page wrap mismatch: got ({b_fe:#x}, {b_ff:#x}, {b_00:#x}, {b_01:#x}, {b_100:#x})",
    )

    # 2. Wait for PageProgramMs (0.4 ms) and verify AND-only programming
    mon.cmd('emulation RunFor "0.001"')
    cmd_nodata(0x06)
    mon.write_u32(base + FCR, 0x1B)
    mon.write_u32(base + CR, 0x00000000)
    mon.write_u32(base + DLR, 0)            # 1 byte
    mon.write_u32(base + CCR, 0x01000101)
    mon.write_u32(base + IR, 0x02)
    mon.write_u32(base + AR, 0x000000FE)
    mon.write_u8(base + DR, 0xA5)           # 0x11 & 0xA5 == 0x01
    b_fe_and = mon.read_u8(ext_base + 0xFE)
    check(b_fe_and == 0x01, f"AND-only program at 0xFE: got 0x{b_fe_and:02X}, expected 0x01")
    mon.cmd('emulation RunFor "0.001"')

    # 3. Volatile WREN (0x50) allows WRSR (0x01)
    cmd_nodata(0x50)
    mon.write_u32(base + FCR, 0x1B)
    mon.write_u32(base + CR, 0x00000000)
    mon.write_u32(base + DLR, 0)
    mon.write_u32(base + CCR, 0x01000001)  # IMODE=1, ADMODE=0, DMODE=1
    mon.write_u32(base + IR, 0x01)         # WRSR
    mon.write_u8(base + DR, 0x1C)
    mon.cmd('emulation RunFor "0.002"')    # WriteStatusMs = 1 ms
    sr1_wrsr = read_reg_u8(0x05)
    check(sr1_wrsr == 0x1C, f"WRSR after 0x50 volatile WREN: got SR1=0x{sr1_wrsr:02X}, expected 0x1C")

    # Restore SR1=0x00
    cmd_nodata(0x50)
    mon.write_u32(base + FCR, 0x1B)
    mon.write_u32(base + CR, 0x00000000)
    mon.write_u32(base + DLR, 0)
    mon.write_u32(base + CCR, 0x01000001)
    mon.write_u32(base + IR, 0x01)
    mon.write_u8(base + DR, 0x00)
    mon.cmd('emulation RunFor "0.002"')

    # 4. 4K erase (0x20) restores 0xFF and OR-mode auto-polling matches WIP==0
    cmd_nodata(0x06)
    mon.write_u32(base + FCR, 0x1B)
    mon.write_u32(base + CR, 0x00000000)
    mon.write_u32(base + CCR, 0x00000101)  # IMODE=1, ADMODE=1, DMODE=0
    mon.write_u32(base + IR, 0x20)         # 4K Sector Erase (45 ms busy)
    mon.write_u32(base + AR, 0x00000000)

    check(
        mon.read_u8(ext_base + 0xFE) == 0xFF and mon.read_u8(ext_base + 0x00) == 0xFF,
        "4K erase did not restore 0xFF in extFlash",
    )

    # Start OR-mode (PMM=1, APMS=1, FMODE=2) auto-polling for WIP==0
    mon.write_u32(base + FCR, 0x1B)
    mon.write_u32(base + DLR, 0)
    mon.write_u32(base + PSMKR, 0x01)
    mon.write_u32(base + PSMAR, 0x00)
    mon.write_u32(base + CR, (2 << 28) | (1 << 23) | (1 << 22))
    mon.write_u32(base + CCR, 0x01000001)
    mon.write_u32(base + IR, 0x05)

    sr_busy = mon.read_u32(base + SR)
    check((sr_busy & 0x08) == 0, f"Auto-poll matched prematurely while WIP=1: SR=0x{sr_busy:X}")
    check((sr_busy & 0x20) != 0, f"Expected BUSY=1 during auto-polling: SR=0x{sr_busy:X}")

    mon.cmd('emulation RunFor "0.05"')  # 50 ms > 45 ms SectorErase4KMs
    sr_done = mon.read_u32(base + SR)
    check((sr_done & 0x08) != 0, f"OR-mode auto-poll did not set SMF after WIP==0: SR=0x{sr_done:X}")
    check((sr_done & 0x02) != 0, f"OR-mode auto-poll did not set TCF after APMS match: SR=0x{sr_done:X}")
    check((sr_done & 0x20) == 0, f"Expected BUSY=0 after match: SR=0x{sr_done:X}")
    polled_sr1 = mon.read_u8(base + DR)
    check((polled_sr1 & 0x01) == 0, f"Polled SR1=0x{polled_sr1:02X}, expected WIP==0")

    # 5. Multi-sector write/verify/erase near the end of the 8 MB chip (0x7F0000, 0x7F1000)
    def program_u32(addr, val):
        cmd_nodata(0x06)
        mon.write_u32(base + FCR, 0x1B)
        mon.write_u32(base + CR, 0x00000000)
        mon.write_u32(base + DLR, 3)
        mon.write_u32(base + CCR, 0x01000101)
        mon.write_u32(base + IR, 0x02)
        mon.write_u32(base + AR, addr)
        mon.write_u32(base + DR, val)
        mon.cmd('emulation RunFor "0.001"')

    def erase_sector(opcode, addr, run_s):
        cmd_nodata(0x06)
        mon.write_u32(base + FCR, 0x1B)
        mon.write_u32(base + CR, 0x00000000)
        mon.write_u32(base + CCR, 0x00000101)
        mon.write_u32(base + IR, opcode)
        mon.write_u32(base + AR, addr)
        mon.cmd(f'emulation RunFor "{run_s}"')

    program_u32(0x7F0000, 0xCAFEBABE)
    program_u32(0x7F1000, 0xDEADBEEF)
    check(mon.read_u32(ext_base + 0x7F0000) == 0xCAFEBABE, "extFlash 0x7F0000 program mismatch")
    check(mon.read_u32(ext_base + 0x7F1000) == 0xDEADBEEF, "extFlash 0x7F1000 program mismatch")

    # 4K erase at 0x7F0000 must erase 0x7F0000 without touching 0x7F1000
    erase_sector(0x20, 0x7F0000, "0.05")
    check(mon.read_u32(ext_base + 0x7F0000) == 0xFFFFFFFF, "4K erase at 0x7F0000 did not restore 0xFFFFFFFF")
    check(mon.read_u32(ext_base + 0x7F1000) == 0xDEADBEEF, "4K erase at 0x7F0000 clobbered 0x7F1000")

    # Re-program 0x7F0000, then 64K block erase (0xD8) at 0x7F0000 must erase both sectors
    program_u32(0x7F0000, 0x12345678)
    check(mon.read_u32(ext_base + 0x7F0000) == 0x12345678, "extFlash 0x7F0000 re-program mismatch")
    erase_sector(0xD8, 0x7F0000, "0.16")
    check(mon.read_u32(ext_base + 0x7F0000) == 0xFFFFFFFF, "64K erase at 0x7F0000 did not erase 0x7F0000")
    check(mon.read_u32(ext_base + 0x7F1000) == 0xFFFFFFFF, "64K erase at 0x7F0000 did not erase 0x7F1000")
    sr1_end = read_reg_u8(0x05)
    check((sr1_end & 0x01) == 0, f"64K erase WIP still set: SR1=0x{sr1_end:02X}")


def test_keyboard_and_adc3(mon):
    gpio_a = 0x58020000
    gpio_c = 0x58020800
    adc3 = 0x58026000
    MODER, IDR, BSRR = 0x00, 0x10, 0x18
    ADC_CR, ADC_SQR1, ADC_DR = 0x08, 0x30, 0x40

    mon.cmd("kbd ReleaseAll")
    # Make PA1 (row 0, pin 1 -> bits [3:2]) output (0b01), all other row pins non-output.
    mon.write_u32(gpio_a + MODER, 0x00000004)
    # Test BSRR set-over-reset priority on PA1: both BR1 (bit 17) and BS1 (bit 1) set -> PA1 stays HIGH.
    mon.write_u32(gpio_a + BSRR, (1 << (16 + 1)) | (1 << 1))
    mon.cmd('kbd Press "Up"')  # row 0, col 1 (PC2 = ADC3 ch 0)

    idr_high = mon.read_u32(gpio_c + IDR)
    check((idr_high & (1 << 2)) != 0, f"BSRR set-over-reset failed: PC2 went low (IDR=0x{idr_high:X})")

    # Now drive PA1 LOW using BSRR reset bit (BR1 = bit 17)
    mon.write_u32(gpio_a + BSRR, 1 << (16 + 1))
    idr_low = mon.read_u32(gpio_c + IDR)
    check((idr_low & (1 << 2)) == 0, f"Expected PC2 low via GPIOC.IDR when Up pressed: IDR=0x{idr_low:X}")
    merged = int(mon.cmd("kbd MergeIdr 0xFFFFFFFF").strip(), 0)
    check((merged & (1 << 2)) == 0, f"Expected PC2 low via kbd MergeIdr: 0x{merged:X}")

    # Configure ADC3 for 2-rank sequence: SQ1=ch0 (PC2), SQ2=ch1 (PC3)
    mon.write_u32(adc3 + ADC_CR, 0x00000001)  # ADEN=1, DEEPPWD=0
    mon.write_u32(adc3 + ADC_SQR1, (1 << 12) | (0 << 6) | 1)  # L=1 (2 ranks), SQ1=0, SQ2=1

    mon.write_u32(adc3 + ADC_CR, 0x00000005)  # ADEN | ADSTART
    ch0_up = mon.read_u16(adc3 + ADC_DR)
    ch1_up = mon.read_u16(adc3 + ADC_DR)
    check(ch0_up < 0x400, f"ADC3 ch0 with Up pressed=0x{ch0_up:X}, expected < 0x400")
    check(ch1_up >= 0x400, f"ADC3 ch1 with Up only=0x{ch1_up:X}, expected >= 0x400")

    # Press Down (row 0, col 2 = PC3 = ADC3 ch1) instead of Up
    mon.cmd("kbd ReleaseAll")
    mon.cmd('kbd Press "Down"')
    mon.write_u32(adc3 + ADC_CR, 0x00000005)
    ch0_dn = mon.read_u16(adc3 + ADC_DR)
    ch1_dn = mon.read_u16(adc3 + ADC_DR)
    check(ch0_dn >= 0x400, f"ADC3 ch0 with Down only=0x{ch0_dn:X}, expected >= 0x400")
    check(ch1_dn < 0x400, f"ADC3 ch1 with Down pressed=0x{ch1_dn:X}, expected < 0x400")

    # Diode-less ghosting: drive ONLY row 0 low, press 3 corners of (row 0, row 2) x (col 1, col 2):
    # Up (r0,c1), Alpha (r2,c1), XNT (r2,c2). Down (r0,c2) is NOT pressed, yet col 2 (PC3) must go low!
    mon.cmd("kbd ReleaseAll")
    mon.cmd('kbd Press "Up"')
    mon.cmd('kbd Press "Alpha"')
    mon.cmd('kbd Press "XNT"')
    idr_ghost = mon.read_u32(gpio_c + IDR)
    check((idr_ghost & (1 << 2)) == 0, f"Ghosting test: expected col 1 (PC2) low, IDR=0x{idr_ghost:X}")
    check((idr_ghost & (1 << 3)) == 0, f"Ghosting test: expected 4th corner col 2 (PC3) low, IDR=0x{idr_ghost:X}")
    check((idr_ghost & (1 << 4)) != 0, f"Ghosting test: unrelated col 3 (PC4) should stay high, IDR=0x{idr_ghost:X}")

    mon.write_u32(adc3 + ADC_CR, 0x00000005)
    _ = mon.read_u16(adc3 + ADC_DR)
    ch1_ghost = mon.read_u16(adc3 + ADC_DR)
    check(ch1_ghost < 0x400, f"Ghosting test: ADC3 ch1=0x{ch1_ghost:X}, expected < 0x400")
    mon.cmd("kbd ReleaseAll")


def test_lcd_and_frontend(mon, frontend_port):
    cmd_addr = 0x60000000
    data_addr = 0x60020000

    log_rects = mon.cmd("lcd LogRects").strip()
    check(log_rects.lower() == "false", f"Expected lcd LogRects default False, got {log_rects!r}")

    # SLPOUT (0x11), INVON (0x21), DISPON (0x29)
    mon.write_u16(cmd_addr, 0x0011)
    mon.write_u16(cmd_addr, 0x0021)
    mon.write_u16(cmd_addr, 0x0029)

    # CASET (0x2A): xs=1, xe=2; RASET (0x2B): ys=3, ye=4
    mon.write_u16(cmd_addr, 0x002A)
    for b in (0x00, 0x01, 0x00, 0x02):
        mon.write_u16(data_addr, b)
    mon.write_u16(cmd_addr, 0x002B)
    for b in (0x00, 0x03, 0x00, 0x04):
        mon.write_u16(data_addr, b)

    pixels = [0xF800, 0x07E0, 0x001F, 0xFFFF]
    mon.write_u16(cmd_addr, 0x002C)  # RAMWR
    for px in pixels:
        mon.write_u16(data_addr, px)

    # SWRESET (0x01) must preserve GRAM
    mon.write_u16(cmd_addr, 0x0001)
    mon.write_u16(cmd_addr, 0x002A)
    for b in (0x00, 0x01, 0x00, 0x02):
        mon.write_u16(data_addr, b)
    mon.write_u16(cmd_addr, 0x002B)
    for b in (0x00, 0x03, 0x00, 0x04):
        mon.write_u16(data_addr, b)
    mon.write_u16(cmd_addr, 0x002E)  # RAMRD
    _ = mon.read_u16(data_addr)      # dummy read
    readback = [mon.read_u16(data_addr) for _ in range(4)]
    check(readback == pixels, f"GRAM not preserved across SWRESET: got {[hex(x) for x in readback]}")

    # Re-enable display for frontend frame check
    mon.write_u16(cmd_addr, 0x0011)
    mon.write_u16(cmd_addr, 0x0021)
    mon.write_u16(cmd_addr, 0x0029)

    mon.cmd(f"lcd StartFrontendServer {frontend_port}")
    try:
        with socket.create_connection(("127.0.0.1", frontend_port), timeout=10.0) as fe:
            fe.settimeout(10.0)
            fe.sendall(b"F\n")
            hdr = recv_exact(fe, 5)
            check(hdr[0:1] == b"F", f"Expected 'F' header, got {hdr!r}")
            ver = int.from_bytes(hdr[1:5], "little")
            check(ver >= 4, f"Expected frame version >= 4, got {ver}")
            frame = recv_exact(fe, 320 * 240 * 3)
            check(len(frame) == 320 * 240 * 3, f"Unexpected frame payload size {len(frame)}")

            fe.sendall(f"F {ver}\n".encode("ascii"))
            hdr2 = recv_exact(fe, 5)
            check(len(hdr2) == 5 and hdr2[0:1] == b"U", f"Expected 5-byte 'U' header, got {hdr2!r}")
            ver2 = int.from_bytes(hdr2[1:5], "little")
            check(ver2 == ver, f"Expected unchanged version {ver}, got {ver2}")
    finally:
        mon.cmd("lcd StopFrontendServer")


def test_board_and_adc1(mon):
    gpio_a_idr = 0x58020010
    gpio_c_idr = 0x58020810
    adc1 = 0x40022000
    ADC_ISR, ADC_CR, ADC_PCSEL, ADC_SQR1, ADC_DR = 0x00, 0x08, 0x1C, 0x30, 0x40

    # PlugUsb -> PA9=1, IsCharging=True, PC10=0 (active low)
    mon.cmd("board PlugUsb")
    pa9_in = (mon.read_u32(gpio_a_idr) >> 9) & 1
    pc10_in = (mon.read_u32(gpio_c_idr) >> 10) & 1
    chg_in = mon.cmd("board IsCharging").strip().lower()
    check(pa9_in == 1, f"PlugUsb: expected PA9=1, got {pa9_in}")
    check(chg_in == "true", f"PlugUsb: expected IsCharging=True, got {chg_in!r}")
    check(pc10_in == 0, f"PlugUsb: expected PC10=0 (active low), got {pc10_in}")

    hs_plugged = mon.cmd("board HardwareStatus")
    for key in ("led=", "bat=", "chg=", "usb=", "bl="):
        check(key in hs_plugged, f"HardwareStatus missing {key!r}: {hs_plugged!r}")
    check(re.search(r"\busb=(1|true)\b", hs_plugged, re.I) is not None,
          f"HardwareStatus after PlugUsb expected usb=1: {hs_plugged!r}")
    check(re.search(r"\bchg=(1|true)\b", hs_plugged, re.I) is not None,
          f"HardwareStatus after PlugUsb expected chg=1: {hs_plugged!r}")

    # N0120_Board.Reset() preserves PA9 / UsbPlugged state
    mon.cmd("board Reset")
    pa9_after_rst = (mon.read_u32(gpio_a_idr) >> 9) & 1
    plugged_after_rst = mon.cmd("board UsbPlugged").strip().lower()
    check(pa9_after_rst == 1 and plugged_after_rst == "true",
          f"Reset while plugged: PA9={pa9_after_rst}, UsbPlugged={plugged_after_rst}")

    # UnplugUsb -> PA9=0, IsCharging=False, PC10=1
    mon.cmd("board UnplugUsb")
    pa9_out = (mon.read_u32(gpio_a_idr) >> 9) & 1
    pc10_out = (mon.read_u32(gpio_c_idr) >> 10) & 1
    chg_out = mon.cmd("board IsCharging").strip().lower()
    check(pa9_out == 0, f"UnplugUsb: expected PA9=0, got {pa9_out}")
    check(chg_out == "false", f"UnplugUsb: expected IsCharging=False, got {chg_out!r}")
    check(pc10_out == 1, f"UnplugUsb: expected PC10=1, got {pc10_out}")

    hs_unplugged = mon.cmd("board HardwareStatus")
    check(re.search(r"\busb=(0|false)\b", hs_unplugged, re.I) is not None,
          f"HardwareStatus after UnplugUsb expected usb=0: {hs_unplugged!r}")
    check(re.search(r"\bchg=(0|false)\b", hs_unplugged, re.I) is not None,
          f"HardwareStatus after UnplugUsb expected chg=0: {hs_unplugged!r}")

    mon.cmd("board Reset")
    pa9_unplugged_rst = (mon.read_u32(gpio_a_idr) >> 9) & 1
    check(pa9_unplugged_rst == 0, f"Reset while unplugged: expected PA9=0, got {pa9_unplugged_rst}")

    # BatteryMillivolts updates ADC1 ch 9 reading (16-bit, PCSEL + LDORDY) and HardwareStatus
    mon.write_u32(adc1 + ADC_CR, 0x10000001)  # ADVREGEN=1, DEEPPWD=0, ADEN=1
    isr1 = mon.read_u32(adc1 + ADC_ISR)
    check((isr1 & 0x1001) == 0x1001, f"ADC1 ISR=0x{isr1:X}, expected LDORDY (0x1000) and ADRDY (0x01)")
    mon.write_u32(adc1 + ADC_PCSEL, 1 << 9)
    mon.write_u32(adc1 + ADC_SQR1, 9 << 6)    # L=0 (1 rank), SQ1=ch 9

    for mv in (4000, 3000):
        mon.cmd(f"board BatteryMillivolts {mv}")
        mon.write_u32(adc1 + ADC_CR, 0x10000005)  # ADVREGEN | ADEN | ADSTART
        got = mon.read_u16(adc1 + ADC_DR)
        expected = (mv * 65535) // 5000
        check(got == expected, f"BatteryMillivolts {mv}: ADC1 ch9 got {got}, expected {expected}")
        hs_bat = mon.cmd("board HardwareStatus")
        check(re.search(rf"\bbat={mv}\b", hs_bat) is not None,
              f"HardwareStatus after BatteryMillivolts {mv} missing bat={mv}: {hs_bat!r}")

    # TIM3 solid RGB LED readback + TIM1 TRGO blink-gate
    tim3, tim1 = 0x40000400, 0x40010000
    TIM_CR1, TIM_SMCR, TIM_CNT, TIM_ARR = 0x00, 0x08, 0x24, 0x2C
    TIM_CCR1, TIM_CCR2, TIM_CCR3 = 0x34, 0x38, 0x3C

    mon.write_u32(tim3 + TIM_SMCR, 0)
    mon.write_u32(tim3 + TIM_ARR, 254)
    mon.write_u32(tim3 + TIM_CCR1, 0)    # R = 255
    mon.write_u32(tim3 + TIM_CCR2, 127)  # G = 128
    mon.write_u32(tim3 + TIM_CCR3, 255)  # B = 0
    mon.write_u32(tim3 + TIM_CR1, 1)     # CEN = 1
    rgb_solid = mon.cmd("board LedRgb").strip()
    check(rgb_solid == "(255, 128, 0)", f"TIM3 solid LedRgb: got {rgb_solid!r}, expected '(255, 128, 0)'")
    hs_led = mon.cmd("board HardwareStatus")
    led_m = re.search(r"\bled=([^\s]+)", hs_led)
    check(led_m is not None and led_m.group(1).lower() != "off",
          f"HardwareStatus expected lit LED, got {hs_led!r}")

    # Enable TIM1 TRGO blink-gate (TIM3.SMCR SMS=5, TIM1.CR1.CEN=1, CCR1=10, CNT=15 -> off)
    mon.write_u32(tim1 + TIM_CR1, 1)
    mon.write_u32(tim1 + TIM_CCR1, 10)
    mon.write_u32(tim1 + TIM_CNT, 15)
    mon.write_u32(tim3 + TIM_SMCR, 5)
    rgb_gated = mon.cmd("board LedRgb").strip()
    check(rgb_gated == "off", f"TIM1 TRGO blink-gate LedRgb: got {rgb_gated!r}, expected 'off'")

    # Clean up timer state
    mon.write_u32(tim3 + TIM_CR1, 0)
    mon.write_u32(tim3 + TIM_SMCR, 0)
    mon.write_u32(tim1 + TIM_CR1, 0)

    # EXTI_CPUEMR1 (0x58000084) shadow RMW persistence (OnOff=0, VBUS=9, charge=10 -> 0x601)
    exti_cpuemr1 = 0x58000084
    mon.write_u32(exti_cpuemr1, 0x00000001)
    mon.write_u32(exti_cpuemr1, mon.read_u32(exti_cpuemr1) | 0x00000200)
    mon.write_u32(exti_cpuemr1, mon.read_u32(exti_cpuemr1) | 0x00000400)
    emr1 = mon.read_u32(exti_cpuemr1)
    check(emr1 == 0x00000601, f"EXTI_CPUEMR1 RMW got 0x{emr1:X}, expected 0x601")

    # BacklightLevel change bumps LCD frontend version so F <ver> pushes updated frame
    mon.cmd("lcd StartFrontendServer 4494")
    with socket.create_connection(("127.0.0.1", 4494), timeout=5) as s:
        s.sendall(b"F\n")
        head = recv_exact(s, 5)
        check(head[:1] == b"F", f"Expected F header, got {head[:1]!r}")
        _ = recv_exact(s, 320 * 240 * 3)
        ver0 = int.from_bytes(head[1:5], "little")
        mon.cmd("lcd BacklightLevel 0")
        s.sendall(f"F {ver0}\n".encode())
        head2 = recv_exact(s, 5)
        check(head2[:1] == b"F", f"Expected F after BacklightLevel=0, got {head2[:1]!r}")
        _ = recv_exact(s, 320 * 240 * 3)
    mon.cmd("lcd BacklightLevel 15")
    mon.cmd("lcd StopFrontendServer")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--mon", type=int, default=4495)
    ap.add_argument("--frontend", type=int, default=4494)
    ap.add_argument("--renode", default=str(default_renode()))
    ap.add_argument("--no-build", action="store_true", help="skip build_peripherals.ps1")
    a = ap.parse_args()

    renode_exe = pathlib.Path(a.renode)
    if not renode_exe.exists():
        raise FileNotFoundError(f"Renode not found at {renode_exe} (set RENODE_DIR to override)")

    if not a.no_build:
        subprocess.run(["pwsh", "-NoProfile", "-File", str(EMU / "build_peripherals.ps1")], check=True, capture_output=True)

    shutil.rmtree(WORK, ignore_errors=True)
    WORK.mkdir(parents=True, exist_ok=True)
    ext_bin = WORK / "temp_extflash.bin"
    resc = WORK / "periph_selftest.resc"
    r = ROOT.as_posix()
    resc.write_text("\n".join([
        'mach create "n0120"',
        f"machine LoadPlatformDescription @{r}/emu/n0120.repl",
        f"octospi1 AttachBackingFile @{ext_bin.as_posix()}",
        "logLevel 3",
        'sysbus SetHookAfterPeripheralRead gpioPortC "value = self.GetMachine()[\'sysbus.board\'].MergePortCIdr(self.GetMachine()[\'sysbus.kbd\'].MergeIdr(value)) if offset == 0x10 else value"',
        'sysbus SetHookBeforePeripheralWrite gpioPortA "self.GetMachine()[\'sysbus.kbd\'].OnRowPortWrite(offset, value)"',
        'sysbus SetHookBeforePeripheralWrite gpioPortD "self.GetMachine()[\'sysbus.board\'].OnPortDWrite(offset, value)"',
        'sysbus SetHookAfterPeripheralRead exti "value = self.GetMachine()[\'sysbus.board\'].OnExtiRead(offset, value)"',
        'sysbus SetHookBeforePeripheralWrite exti "self.GetMachine()[\'sysbus.board\'].OnExtiWrite(offset, value)"',
        "cpu IsHalted true",
        "",
    ]), encoding="utf-8")

    tests = [
        ("STM32H7_LPTIM", test_lptim),
        ("N0120_OctoSpiFlash", test_octospi),
        ("N0120_Keyboard+ADC3", test_keyboard_and_adc3),
        ("N0120_ST7789V+Frontend", lambda m: test_lcd_and_frontend(m, a.frontend)),
        ("N0120_Board+ADC1", test_board_and_adc1),
    ]
    failures = 0
    try:
        with open(WORK / "stdout.txt", "wb") as out_f:
            proc = subprocess.Popen(
                [str(renode_exe), "--disable-gui", "--port", str(a.mon), str(resc)],
                stdout=out_f,
                stderr=out_f,
            )
            mon = None
            try:
                mon = MonitorClient(a.mon)
                for name, fn in tests:
                    try:
                        fn(mon)
                        print(f"PASS {name}")
                    except Exception as exc:
                        failures += 1
                        print(f"FAIL {name}: {exc}")
            finally:
                if mon is not None:
                    try:
                        mon.cmd("quit", timeout=5.0)
                    except Exception:
                        pass
                    mon.close()
                try:
                    proc.wait(timeout=15)
                except subprocess.TimeoutExpired:
                    proc.kill()
                    proc.wait(timeout=5)
    finally:
        shutil.rmtree(WORK, ignore_errors=True)

    print("ALL PASS" if failures == 0 else f"{failures} FAILURE(S)")
    return 0 if failures == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
