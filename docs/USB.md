# USB attachment to Windows (usbip-win2)

This is the only part of the project that requires a system-wide install (a kernel driver) and administrator rights. Everything else stays inside the project folder.

## Install usbip-win2

1. Download **usbip-win2 0.9.8.1** from the official release:
   <https://github.com/vadimgrn/usbip-win2/releases/tag/v.0.9.8.1>
   - File: `USBip-0.9.8.1-x64.exe`
   - SHA-256: `38cad6d4432b52d5bb9409d9ad03b72fdffc4ada4cd3a48fbeca1a2752a8518a`
   - Authenticode: valid, "Cloudyne Systems (Scheibling Consulting AB)" EV certificate (GlobalSign)

2. Run the installer (UAC prompt). It installs to `C:\Program Files\USBip\`:
   - `usbip.exe` CLI, `wusbip.exe` GUI, `devnode.exe`, `libusbip.dll`, uninstaller
   - Driver packages `usbip2_ude.inf` (USB class, virtual host controller) and `usbip2_filter.inf` (extension/filter)
   - Provider: USBIP-WIN2, version 12.1.30.403, signed by Microsoft Windows Hardware Compatibility Publisher
   - Device: "USBip 3.X Emulated Host Controller" (`ROOT\USB\0000`)
   - Uninstall entry: "USBip 0.9.8.1"
   - No reboot needed

## Firewall rule (recommended)

Renode binds its USB/IP server (3240) and monitor (4445) to `0.0.0.0` with no option to change this. Create an inbound block rule so the VM is not reachable from the network:

```powershell
# Run as Administrator
New-NetFirewallRule -DisplayName "Renode USB/IP + monitor (block inbound)" `
    -Direction Inbound -Action Block -Protocol TCP -LocalPort 3240,4445 `
    -Program "C:\path\to\numworksinavm\tools\renode\renode_1.17.1-portable\renode.exe"
```

Loopback traffic is not filtered, so local attach still works.

## Usage

With the VM running (`cd emu; .\start.ps1`) and the USB cable plugged in (click "Plug USB cable" in the viewer, or run `board PlugUsb` in the Renode monitor):

```powershell
# List exported devices
& 'C:\Program Files\USBip\usbip.exe' list -r 127.0.0.1

# Attach (shows "successfully attached to port 1")
& 'C:\Program Files\USBip\usbip.exe' attach -r 127.0.0.1 -b 1-0

# List attached ports
& 'C:\Program Files\USBip\usbip.exe' port

# Detach
& 'C:\Program Files\USBip\usbip.exe' detach -p 1
```

Or use the one-click scripts from `emu\`:
- `connect-usb.cmd` / `.\connect-usb.ps1` — starts VM if needed, plugs cable, attaches, verifies Windows + dfu-util
- `disconnect-usb.cmd` / `.\disconnect-usb.ps1` — detaches; add `-StopVM` to also power off the VM

### Requirements for attach to work

- The **real calculator must be unplugged** (`make_state.py` generates a random 96-bit `device_uid.bin` per state and `boot.resc` attaches it via `board AttachUniqueIdFile $state/device_uid.bin` so each VM state has its own USB serial number, unless `--uid` was used to import a real UID — in which case both would report the same serial; `connect-usb` refuses if any real calculator is present).
- The virtual USB cable must be plugged (`board PlugUsb`) and the firmware's USB stack must be ready (`usb1 UsbState` shows `ready=True`). A cold boot takes ~10 s.
- The `usbip attach` command must be run after the cable is plugged and the firmware has soft-connected. Attaching while the cable is unplugged hangs the USB/IP server forever.

## Troubleshooting: dfu-util LIBUSB_ERROR_NOT_SUPPORTED

If `dfu-util -l` shows `LIBUSB_ERROR_NOT_SUPPORTED` or "Cannot open DFU device" but Windows Device Manager shows "NumWorks Calculator" with status OK:

Windows installed a generic driver that blocks libusb from accessing the DFU interface. Fix:

1. Download **Zadig**: <https://zadig.akeo.ie/>
2. Run Zadig (UAC prompt)
3. Options → "List All Devices"
4. Select **"NumWorks Calculator"** (VID 0483, PID A291) from the dropdown
5. Choose **"WinUSB"** or **"libusbK"** as the driver
6. Click **"Install Driver"**
7. Run `connect-usb.cmd` again

After this, `dfu-util -l` should show both alternate settings:
- `@Flash/0x90030000/61*064Kg,64*064Kg`
- `@SRAM/0x24000000/01*220Ke`

## Uninstall usbip-win2

1. Settings → Apps → "USBip 0.9.8.1" → Uninstall (or run `"C:\Program Files\USBip\unins000.exe"`)
2. If driver packages remain:
   ```powershell
   pnputil /enum-drivers
   pnputil /delete-driver oemNN.inf /uninstall
   ```
   (run for the two USBIP-WIN2 entries, admin required)
3. Remove firewall rule:
   ```powershell
   Remove-NetFirewallRule -DisplayName "Renode USB/IP + monitor (block inbound)"
   ```
   (admin required)

## Safety notes

- `make_state.py` generates a random 96-bit `device_uid.bin` per state (unique per VM state), and `boot.resc` attaches it via `board AttachUniqueIdFile $state/device_uid.bin` (if missing, a new random ID is generated on boot). Still, never attach the VM while a real calculator with the **same** serial number is plugged in (for example, if you imported a real calculator's UID via `--uid` or copied `device_uid.bin`).
- With the default `UsbPacketPacing false`, a full 8 MB flash read takes ~7.6 s (vs ~9.3 s on a real calculator). Only the optional paced mode (`usb1 UsbPacketPacing true`, 1.5 MB/s wire pacing plus per-packet host synchronization) takes minutes.
- The USB/IP server and monitor are only accessible from the local machine if the firewall rule above is active.