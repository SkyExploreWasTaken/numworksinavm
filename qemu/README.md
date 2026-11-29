# QEMU N0120 Backend (Cortex-M7 Fast Mode)

A native-JIT QEMU `v11.1.4` machine (`-machine n0120`, `cortex-m7`) for the NumWorks N0120 (`STM32H730`), designed for full-speed execution of unmodified firmware and 3rd-party `.nwa` external apps alongside the existing [Renode](https://renode.io) backend in `emu/`.

## Measured Performance vs Renode
- **Boot to first LCD frame**: **~0.5–0.9 s** on QEMU (vs ~7–10 s on Renode).
- **Compute & 3rd-party `.nwa` apps**: `2^1000` evaluation + render completes in **0.18 s** under QEMU TCG x86_64 JIT instead of per-instruction C# interpretation.

## Hardware Models (`qemu/hw/`)
- `n0120_machine.c` / `n0120.h`: STM32H730 memory map (ITCM/DTCM/AXI SRAM/SRAM1-4/BKPRAM/SysROM/UID), Cortex-M7 (`init-nsvtor`), and catch-all regions.
- `n0120_rcc_pwr.c`: RCC, PWR, SYSCFG, VREFBUF, EXTI (with `WFE` wake for `OnOff` STOP mode), LPTIM1–5, TIM1/TIM3, FMC, RTC, RNG, CRS, and hardware CRC (`0x58024C00`).
- `n0120_flash.c`: RM0468 Internal Flash (`0x08000000`) + OCTOSPI1 8 MB NOR (`0x90000000`) backed by `state-dir`.
- `n0120_lcd.c`: ST7789V LCD (`0x60000000`), `QemuConsole` (optional `-NativeSdl`), 60 Hz TE, and loopback-only (`127.0.0.1`) TCP frontend (`F`, `K`, `S`, `U 0|1`) compatible with `emu/viewer.py`.
- `n0120_gpio_kbd_adc.c`: GPIOA–K, 9×6 diode-less keypad matrix, ADC1/ADC3, PD3 backlight, PA9 VBUS, and PC10 charging status.
- `n0120_usb_otg.c` / `n0120_usbip.c`: DesignWare USB OTG HS (`0x40040000`, NVIC 77) + built-in loopback-only (`127.0.0.1`) USB/IP v1.1.1 server.

## Setup, Build & Usage (100% Project-Local)

All build tools live inside `tools/msys64/` and `tools/qemu-src/` (no system-wide installation).

```powershell
# 1. Install portable MSYS2 UCRT64 toolchain (once)
pwsh -NoProfile -ExecutionPolicy Bypass -File qemu\setup_toolchain.ps1

# 2. Build qemu/bin/qemu-system-arm.exe
pwsh -NoProfile -ExecutionPolicy Bypass -File qemu\build.ps1

# 3. Launch with the Tk viewer (or add -UsbPlugged for USB/IP on 127.0.0.1:3240)
pwsh -NoProfile -ExecutionPolicy Bypass -File qemu\start.ps1
pwsh -NoProfile -ExecutionPolicy Bypass -File qemu\start.ps1 -UsbPlugged

# 3b. Attach/detach to Windows via usbip-win2 (same flow as emu/connect-usb.ps1)
pwsh -NoProfile -ExecutionPolicy Bypass -File qemu\connect-usb.ps1
pwsh -NoProfile -ExecutionPolicy Bypass -File qemu\disconnect-usb.ps1 -StopVM

# 3c. Linux / macOS
./qemu/build.sh
./qemu/start.sh

# 4. Run headless for N seconds
pwsh -NoProfile -ExecutionPolicy Bypass -File qemu\run.ps1 -Seconds 5
```

## Automated Tests

```powershell
.\.venv\Scripts\python.exe qemu\tests\test_qemu.py --state-dir <path-to-state>
```

Tests run against temporary copies of `--state-dir` and verify boot speed, keypad navigation, `OnOff` suspend/wake, USB/IP DFU flash upload, and runtime `U 1` / `U 0` USB hotplug.

## Security
Both the LCD/keypad frontend (`127.0.0.1:4444` by default) and the USB/IP v1.1.1 server (`127.0.0.1:3240` by default) bind **strictly to loopback (`127.0.0.1`)**.
