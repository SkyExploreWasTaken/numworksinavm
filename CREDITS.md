# Credits and third-party notices

## Built on

- **Renode** by Antmicro: the emulation framework (https://github.com/renode/renode, MIT).
  The platform file `emu/stm32h7_n0120_base.repl` is derived from Renode's
  `platforms/cpus/stm32h7.repl` (renode-infrastructure / renode repositories, MIT, Copyright (c) 2010-2026 Antmicro), and
  `emu/peripherals/usb/N0120_DesignWare_USB_OTG*.cs` are modified copies of Renode's
  `DesignWare_USB_OTG` model from renode-infrastructure (MIT, Copyright (c) 2010-2026 Antmicro;
  the notice is kept in each file, changes are marked `N0120:`). The C# models compile against
  Renode's assemblies (renode-infrastructure is MIT); Renode itself is not redistributed here:
  `setup.ps1` downloads the official 1.17.1 portable release and checks its SHA-256. The Renode
  release ships its own third-party licences in its `licenses/` folder.

## Studied, not redistributed

- **NumWorks Epsilon** (https://github.com/numworks/epsilon): the public source was read to
  understand the USB stack, DFU interface, memory layout and board configuration. Its README
  states "Copyright: All rights reserved. NumWorks is a registered trademark." No Epsilon code,
  firmware image or binary is included in this repository; users supply their own firmware.dfu.
- **NumWorks engineering pages** (https://www.numworks.com/engineering/): hardware overview,
  schematics and part list of the original board (used for the LCD and keyboard behaviour).
- **STMicroelectronics** RM0468 (STM32H72x/73x reference manual) and datasheets: register
  semantics of the flash controller, OCTOSPI, ADC, OTG and timers. Not redistributed.
- **Sitronix ST7789V** LCD controller datasheet. Not redistributed.
- **Renesas/Adesto (AT25SF641) and other SPI NOR datasheets**: command set and typical timings
  of the external flash model. Not redistributed.
- **Linux USB/IP protocol** documentation (kernel.org) for `usbip_client.py`.

## Used as tools (not redistributed)

- **usbip-win2** by Vadim Grn and contributors (https://github.com/vadimgrn/usbip-win2): the
  Windows USB/IP client used to attach the VM (BSD-2-Clause per its LICENSE.txt;
  installed separately by the user, never bundled).
- **dfu-util** (https://dfu-util.sourceforge.net/, GPL-2.0-or-later): DFU client used by the
  connect/reinstall scripts and tests; installed separately.
- **Capstone** 5.0.9 (BSD-3-Clause, https://github.com/capstone-engine/capstone):
  optional Python package for `tools/scripts/disasm.py`.
- **Keystone** 0.9.2 (GPL-2.0): optional Python package, only used by
  `emu/tests/flash_selftest.py` to assemble a test routine; not imported by anything else.
- **IDA Pro** (Hex-Rays): used for analysis during development (tool credit only).
- **my.numworks.com** online updater (WebUSB): used to test the emulator's USB/DFU behaviour.

## Project

Created by SkyExploreWasTaken, with the code and documentation largely written by Anthropic's
Claude (AI-generated, reviewed and tested against the real firmware).
