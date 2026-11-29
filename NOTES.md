# Additional notes for the NumWorks N0120 emulator

This file collects details that are referenced from code and scripts but don't fit in the main documentation.

## Firewall rule for Renode ports

Renode binds its USB/IP server (default 3240) and monitor (default 4445) to `0.0.0.0` (all interfaces) with no option to change this. The LCD front-end server (4444) already listens on `127.0.0.1` only.

To prevent the VM from being reachable from the network, create an inbound block rule for `renode.exe` on TCP 3240 and 4445:

```powershell
# Run as Administrator
New-NetFirewallRule -DisplayName "Renode USB/IP + monitor (block inbound)" `
    -Direction Inbound -Action Block -Protocol TCP -LocalPort 3240,4445 `
    -Program "C:\path\to\numworksinavm\tools\renode\renode_1.17.1-portable\renode.exe"
```

`connect-usb.ps1` checks for this rule and warns if it's missing (loopback traffic is not filtered, so local attach still works).

---

## Keyboard matrix wiring (from `n0120.repl` and `N0120_KeyboardAdc.cs`)

The N0120 has a plain 9×6 matrix (no diodes), so ghosting is faithful.

- **Rows** (driven low one at a time via GPIOA): pins 1, 0, 2, 3, 6, 7, 8, 10, 15 (row 0..8)
- **Columns** (read via GPIOC, EXTI lines 1-6 on both edges): pins 1..6 (col 0..5)
- **Key index** = row × 6 + col (as in Epsilon `ion/keys.inc`); OnOff = row 1, col 2
- Pin tables found in bootloader (`0x0800AE60` rows, `0x0800B574` columns) and kernel (`0x900095E6`, `0x90008D22`)
- Kernel scan loop at `0x90002258` drives one row low through ODR and reads GPIOC.IDR

### Columns 1/2 via ADC3 (bootloader and kernel)

With the board revision in pseudo-OTP (`0x0807FA00`) below `0x1A4` (blank = 0 here), the kernel and bootloader read columns 1 and 2 (PC2/PC3) through ADC3 channels 0/1. A reading below `0x400` means "pressed". This is why Up/Down did nothing before the ADC model was added.

---

## Board glue: USB cable, power/display/LED, and OTG model fix-ups

- **VBUS sense** on PA9: `N0120_Board.cs` exposes `PlugUsb` / `UnplugUsb` monitor commands that toggle a GPIO line the USB OTG model reads as VBUS.
- **Battery voltage** (`BatteryMillivolts`, default `4000`, clamped `2500`–`4500` mV): feeds `ADC1` (`STM32H7_ADC1` at `0x40022000`, 16-bit, `ISR.LDORDY`, `PCSEL`) channel 9 (`PB0`), scaled as `BatteryMillivolts * 65535 / 5000` (2.5 V reference, 1/2 divider).
- **Charger status** (`IsCharging`, `SetCharging(bool)`, `ClearChargingOverride()`): drives `PC10` (active low) and merges bit 10 into `GPIOC.IDR` via `MergePortCIdr` in `boot.resc`. Follows `UsbPlugged` by default unless overridden.
- **Backlight pulse dimming** (`BacklightLevel`, `PulseBacklight(count)`): monitors `PD3` via `OnPortDWrite` on `gpioPortD`. Short low pulses (`< 2000` us) step `BacklightLevel` down modulo 16; holding `PD3` low for `>= 5000` us turns the backlight off (level 0), and waking from a long low (`>= 2000` us) restores level 15. Updates `lcd.BacklightLevel`.
- **RGB LED readout** (`LedRgb()`): reads `TIM3` (`0x40000400`) PWM mode 2 (`CR1`, `ARR`, `CCR1`–`CCR3`) and returns `"off"` or `"(r, g, b)"` (0–255).
- **96-bit unique device ID** (`AttachUniqueIdFile`, `UniqueId`): loads or creates a 12-byte `device_uid.bin` per state and writes it to `0x1FF1E800`–`0x1FF1E808`.
- The USB OTG model (`peripherals/usb/N0120_DesignWare_USB_OTG*.cs`) is a fork of Renode's DesignWare model with fixes for the Epsilon USB stack (bootloader and kernel share it, `ion/src/device/shared/usb/stack`):

  1. **Control IN data stage ends on wLength bytes OR a short packet/ZLP**. Renode waited for exactly wLength, so any host asking for more than the descriptor size (Windows/libusb ask 255 for strings, WebUSB GET_URL) hung.
  2. **Requests without data** (SET_CONFIGURATION, SET_INTERFACE, ...) go through Renode's IN path: the model now consumes the device's status-stage IN ZLP there, instead of sending a bogus OUT ZLP and leaving the IN ZLP to be read as the next request's data.
  3. **CNAK on an IN endpoint re-notifies the host** (the firmware writes EPENA, then CNAK).
  4. **DIEPTSIZ.PKTCNT** is a real field that counts down as packets leave (Ion's `writePacket` refuses to queue while it is non-zero).
  5. **Asynchronous XFRC ordering (`UsbPacketPacing`)**. Synchronously, the host read the packet inside the firmware's FIFO write and set XFRC, which the firmware then cleared (W1C) as the previous completion: uploads stopped after 2 packets. With the fast default `UsbPacketPacing false`, IN packets go to the host immediately while any overlapping XFRC completion is deferred cleanly until the firmware acknowledges the previous one. Setting `usb1 UsbPacketPacing true` restores per-packet wire-time pacing (bytes / 1.5 MB/s).
  6. **The OUT data stage is split into 64-byte packets** (Renode wrote a 2048-byte DFU block as one packet, which the endpoint dropped), and the held-OUT-packet queue is locked (the USB/IP thread and the CPU thread duplicated packets).

---

## USB OTG HS device mode (see ARCHITECTURE.md for full details)

- Renode 1.17.1 ships a USB/IP server: `emulation CreateUSBIPServer <port> "usb"`, then `host.usb Register sysbus.usb1` (done by `start.ps1`, port 3240).
- `usbip_client.py` is a user-space USB/IP client: no driver, nothing installed.
- Verified descriptors match the real calculator: 0483:A291, bcdDevice 0x0120, "NumWorks" / "NumWorks Calculator" / serial, one configuration, interface 0 alt 0 `@Flash/0x90030000/61*064Kg,64*064Kg`, alt 1 `@SRAM/0x24000000/01*220Ke`, DFU functional descriptor (attrs 0x03, 2048, DFU 1.00), 29-byte BOS with WebUSB capability, landing page https://my.numworks.com, GET_STATUS 00 00.
- DFU: GETSTATUS, DfuSe set-address + upload (8 KB at 0x90030000 = flash image), erase + download (4 KB at 0x907E0000, read back identical, written through to `extflash.bin`).
- Recovery mode (Six held at reset): bootloader enumerates with `@Flash/0x90000000/08*004Kg,01*032Kg,63*064Kg,64*064Kg` and `@SRAM/0x24000000/01*128Ke`; screen shows "numworks.com/rescue".

---

## FastBoot flag (breaks fidelity)

`run.ps1 -FastBoot` / `scenario.ps1 -FastBoot` / `start.ps1 -FastBoot` include `fastboot.resc`. It makes `0x08007F04` (the bootloader's slot signature check: SHA-512 + Ed25519 in software, 141M instructions) return immediately: 1 for slot A, 0 for slot B — the results the real check produced on this image.

**This breaks fidelity.** A modified or unsigned image would still boot, so never use it for signature or jailbreak testing. It exists only to iterate faster, and since the LPTIM fix it saves only ~1.5 s.

---

## Reinstall-samever.ps1 facts (checked 2026-11-28)

- Bootloader rule (26.4.0 bootloader, `0x080091E4-0x08009344`): check slot A, check slot B; if both are valid it compares the version strings and boots the higher one; with equal versions it boots slot A. So after a same-version reinstall the calculator keeps running slot A and the next update targets slot B again; it never flips to B unless B has a higher version or A is invalid. This is the real bootloader code, so the real calculator behaves the same.
- What the website wrote for 26.4.0 → 26.4.1: the slot that was not running (slot B, `0x90400000-0x9057C05F`), `0x903F0000` erased; a read-back (UPLOAD) of the written data; set address `0x08000000` + zero-length DNLOAD (leave); after the reboot it wrote data back through the SRAM alternate setting (presumably the calculator's RAM storage: scripts/settings it had read before) and the firmware wrote its persisting bytes (device name "Ma calculatrice") at `0x907F0000`.
- Not reproduced by the script: the website's data backup/restore through the SRAM alternate setting (RAM storage, scripts). After a reinstall the calculator reboots, so RAM content (scripts, settings) is lost unless the host restores it, which the website does and this script does not.

---

## Automated tests

- `emu/tests/run_all_tests.ps1` runs the automated emulator test suite (including `emu/tests/run_selftest.ps1`).