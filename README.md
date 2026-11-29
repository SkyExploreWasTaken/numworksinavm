# numworksinavm: a NumWorks N0120 calculator in a virtual machine

A full-system emulator of the NumWorks N0120 graphing calculator (STM32H7 + external NOR
flash + ST7789V LCD + keyboard matrix + USB OTG), built on [Renode](https://renode.io). It runs
the **unmodified** NumWorks bootloader and firmware from a `.dfu` file: the bootloader really
verifies the firmware signature, the kernel and apps run, the screen and keypad work, and the
calculator shows up on Windows as a real USB device, so that `dfu-util` and the official online
updater (my.numworks.com, WebUSB) can talk to it.

It is meant for testing things you would otherwise do on a real calculator (firmware updates,
DFU tools, apps) without risking the real one.

**What it is not**: not the official NumWorks simulator, not a re-implementation of the
calculator's software, not cycle-accurate (see "Timing" below). It is not affiliated with,
endorsed by or supported by NumWorks. "NumWorks" is a registered trademark of NumWorks SAS.

**No firmware is included.** You need your own `firmware.dfu` for the N0120 (from NumWorks).
The repository contains only the emulator: hardware models, scripts and documentation.

## Requirements

- **Windows**: Windows 10/11 x64, PowerShell 7 (`pwsh`), Python 3.12 from python.org (with Tcl/Tk).
  - Renode 1.17.1 portable (downloaded and checked by `setup.ps1`; ~117 MB).
  - dfu-util 0.11 (downloaded and checked by `setup.ps1`; ~1.9 MB).
  - Optional, only to attach the VM to Windows as a USB device: [usbip-win2](https://github.com/vadimgrn/usbip-win2)
    (installs a signed kernel driver, admin rights).
- **Linux / macOS**: `bash`, Python 3.12+ with `tkinter` (`python3-tk` / `python-tk`), Renode 1.17.1 portable (downloaded by `setup.sh` on Linux, or via `RENODE_DIR` / `PATH` on macOS), and a C# compiler (`csc`, `mcs`, or `dotnet`).

## Quick start (from just a .dfu)

Windows (PowerShell 7):

```powershell
.\setup.ps1 -Dfu C:\path\to\firmware.dfu   # Renode, dfu-util, venv, build models, build emu\state from .dfu
cd emu
.\start.ps1                                  # window with the screen and a clickable keypad
```

Linux / macOS (`bash`):

```bash
./setup.sh --dfu /path/to/firmware.dfu       # Renode, venv, build models, build emu/state from .dfu
cd emu
./start.sh                                   # window with the screen and a clickable keypad
```

`emu\make_state.py <firmware.dfu> <folder>` builds a calculator state from the .dfu alone:
internal flash with the bootloader, an 8 MB external flash with both firmware slots, and a
random unique ID (the USB serial number). The first boot then does what a new calculator does
(the bootloader programs its pseudo-OTP and option bytes). No dump of a real calculator is needed.

- "Power off" in the window saves the machine (RAM included) to `emu\state\snapshot.save`; the
  next `start.ps1` resumes from it. `start.ps1 -Cold` is the reset button.
- Several states can coexist: `start.ps1 -StateDir <folder>`.
- Headless/scripted runs: `run.ps1` / `run.sh`, `scenario.ps1 -Steps 'run 4','tap OK','shot home'`.
- Live viewer (`emu/viewer.py`): uses conditional frame polling (`F <lastVer>` on the LCD front-end so pixels are only sent when the screen changes), displays Shift (yellow) and Alpha (blue) legends on the clickable keypad, and polls `board HardwareStatus` to render live hardware indicators (RGB LED with `TIM1` blink-gate + `TIM3` PWM, battery voltage, and `PC10` charging status).
- Board hardware models cover battery voltage (`ADC1` ch 9 / `BatteryMillivolts`), charger status (`PC10` / `IsCharging`), backlight pulse dimming (`PD3` / `BacklightLevel`), and RGB LED PWM readout (`TIM1` blink-gate + `TIM3` PWM via `LedRgb` and `HardwareStatus`).
- Automated tests: `emu/tests/run_all_tests.ps1` (Windows) and `emu/tests/run_all_tests.sh` (Linux/macOS) run the emulator test suite locally and in GitHub Actions CI. Setting `NUMWORKS_EMAIL` and `NUMWORKS_PASSWORD` repository secrets enables the Windows CI job to fetch the `.dfu` ephemerally and run `-IncludeFirmwareTests`.

## USB to Windows (optional)

With usbip-win2 installed and **the real calculator unplugged** (dfu-util is already in `tools\dfu-util`):

```powershell
cd emu
.\connect-usb.cmd          # starts the VM if needed, plugs the virtual cable, attaches it, checks Windows + dfu-util
.\disconnect-usb.cmd       # detaches (.\disconnect-usb.ps1 -StopVM also powers the VM off)
.\reinstall-samever.ps1    # reinstall the same firmware version, the way an update does
```

Then the calculator appears as "NumWorks Calculator" (VID 0483, PID A291); `dfu-util -l` and
the NumWorks online updater work with it. A watcher re-attaches it within about a second when
it reboots (end of an update), as a real calculator would re-enumerate.

**Safety**: the VM's USB/IP server and Renode monitor listen on all network interfaces
(Renode has no option to change that): block inbound TCP 3240 and 4445 for `renode.exe` in the
Windows firewall. Never attach the VM while a real calculator is plugged in if both use the
same serial number (`connect-usb` refuses to). Everything else in this project only reads or
writes files inside its own folder.

## QEMU Backend (Fast Mode)

For full-speed execution of 3rd-party `.nwa` apps and fast ~0.5 s cold boots, an experimental native-JIT **QEMU `v11.1.4` (`cortex-m7`, `-machine n0120`)** backend is included under [`qemu/`](qemu/README.md), complete with ST7789V LCD + `emu/viewer.py` frontend, keypad, `OnOff` STOP-mode suspend/wake, and DesignWare USB OTG HS + loopback-only (`127.0.0.1`) USB/IP v1.1.1 server.

See [qemu/README.md](qemu/README.md) for setup, build, launch, and test instructions.

## Timing (fidelity)

Behaviour is faithful; timing is close but not cycle-exact. By default, flash program/erase
busy times run at 10% of the datasheet values (the firmware still waits for them; it just waits
less) and USB packets are not paced like a real cable. Measured: a full 8 MB DFU read takes
7.6 s on the VM vs 9.3 s on a real calculator, and the online update completes in about the
same time as on a real one. `start.ps1 -RealFlashTiming` restores datasheet flash timing.
See docs/ARCHITECTURE.md ("DFU update speed", "Read timings").

## Documentation

- [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md): everything: platform, memory map, boot flow,
  every hardware model and why it exists, state/snapshot design, USB/IP and DFU flow, the bugs
  found and fixed, timing measurements, known gaps, tests.
- [docs/USB.md](docs/USB.md): usbip-win2 install, firewall rule, attach/detach, Zadig fix for
  `LIBUSB_ERROR_NOT_SUPPORTED`, uninstall.
- [NOTES.md](NOTES.md): details referenced from code/scripts (firewall rule, keyboard wiring,
  board glue/USB OTG fixes, FastBoot flag, reinstall facts).
- [CREDITS.md](CREDITS.md): credits and third-party licences.

## Licence

The code in this repository is MIT-licensed (see [LICENSE](LICENSE)); `emu/peripherals/usb/` and
`emu/stm32h7_n0120_base.repl` are derived from Renode's MIT-licensed files and keep Antmicro's
copyright notice. See CREDITS.md.
