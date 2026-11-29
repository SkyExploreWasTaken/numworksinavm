# Architecture and engineering notes

This is the project's engineering log, kept close to how it was written while the emulator was
built: sections are roughly in the order the work happened, newer sections near the end, and the
"Known gaps" list at the very end. Folder names such as `..\state_backup_*` or
`..\state_websitetest*` were local state copies on the original author's machine; they are not
part of the repository (see README.md for how to build your own state from a firmware.dfu).
Device serial numbers have been removed.

# N0120 emulation in Renode: notes

Renode 1.17.1 portable lives in `tools\renode\renode_1.17.1-portable\`; nothing is installed system-wide.
The unmodified bootloader (internal flash) verifies the slot signatures, then boots the real 26.4.0 firmware.
The screen renders, and keys can be pressed from the monitor or from scripts.

## Quick start (PowerShell, from `emu\`)

Interactive: the live window with a clickable keypad. "Power off" saves the state, and the next start resumes from it:

```powershell
.\start.ps1            # resume from emu\state\snapshot.save if present, otherwise cold boot
.\start.ps1 -Cold      # cold boot (like the reset button: RAM content such as scripts is lost)
```

Scripted / headless:

```powershell
.\run.ps1 5                       # 5 emulated seconds, state dump each second
.\run.ps1 5 -FastBoot             # skips the signature check (breaks fidelity, see below)
.\scenario.ps1 -Steps 'run 4','shot lang','tap OK','run 1.5','tap OK','run 2','shot home'
```

Scenario steps: `run <s>`, `tap <Key> [ms]`, `press <Key>`, `release <Key>`, `shot <name>` (written to `emu\screens\<name>.png`), `state`, and `mon <raw monitor command>`.
Key names: Left Up Down Right OK Back Home OnOff Shift Alpha XNT Var Toolbox Backspace Exp Ln Log Imaginary Comma Power Sine Cosine Tangent Pi Sqrt Square Seven Eight Nine LeftParenthesis RightParenthesis Four Five Six Multiplication Division One Two Three Plus Minus Zero Dot EE Ans EXE.

Monitor commands: `lcd SaveScreenshot @path.png`, `lcd Status`, `lcd DumpRects @file`, `kbd Press "OK"`, `kbd Release "OK"`, `kbd Tap "OK" 100`, `kbd Status`, `adc3 SetChannelValue <ch> <value>`.

## Live viewer, persistence and "power off"

- `start.ps1` starts Renode headless: monitor on 127.0.0.1:4445, and the LCD model's front-end server on 127.0.0.1:4444 (`lcd StartFrontendServer 4444`). It then opens `viewer.py`, a tkinter window from the venv: the LCD at 2x, the N0120 keypad (click = press, release = release), and PC key bindings (arrows; Enter = EXE; Space = OK; Esc = Back; Backspace; digits and operators; F1-F12 = shift, alpha, x,n,t, var, toolbox, exp, ln, log, i, sin, cos, tan; see the viewer.py header).
- Emulation runs paced to host time: idle WFI time passes in real time. Measured 12.372 s virtual vs 12.372 s host. A frame fetch takes ~1 ms; the viewer polls at 40 fps and redraws only when pixels changed.
- **Persistence model** (matches the real device). Epsilon keeps settings and scripts in RAM; only the device name and exam-mode bytes are written to external flash (`shared/ion/src/device/userland/drivers/persisting_bytes.cpp`). The real calculator keeps scripts across "off" because off is a stop mode with RAM retained, and loses them on a reset. So the VM:
  - writes every external-flash program/erase through to `emu\state\extflash.bin` (OCTOSPI model);
  - on "Power off", saves the whole machine (RAM, CPU, peripherals) as a Renode snapshot, `emu\state\snapshot.save`. Renode keeps the previous one as `snapshot.save.1`;
  - on start, resumes from the snapshot. `-Cold` = reset button.
- Verified: created `emu.py` in the Python app, saved, loaded in a new Renode process, and `emu.py` was still listed (`screens\py6_list.png`, `screens\py8_script_still_there.png`).
- Snapshots across processes need fixed assembly names. Renode's `include @x.cs` compiles to a random assembly name, so `build_peripherals.ps1` compiles `peripherals\*.cs` with Renode's bundled Roslyn into `peripherals\bin\N0120Peripherals.dll` and copies it into the Renode folder (Renode loads assemblies from there at start-up). `run.ps1`, `scenario.ps1` and `start.ps1` rebuild it when a source changes.
- Snapshot-safety rules for the models: no scheduled lambdas (pending events use `LimitTimer`); OS handles (`FileStream`, `TcpListener`) are `[Transient]` and reopened after load.

## External flash: OCTOSPI1 + NOR chip (`peripherals\N0120_OctoSpiFlash.cs`)

- Controller at 0x52005000, with the RM0468 register subset the firmware uses: CR (FMODE, ABORT, interrupt enables, APMS/PMM), DCR1, SR (TEF/TCF/FTF/SMF/TOF/BUSY/FLEVEL), FCR, DLR, AR, DR (8/16/32-bit), PSMKR/PSMAR, CCR, TCR, IR. Modes: indirect write, indirect read, automatic status polling (re-evaluated when the chip leaves WIP, via a timer), and memory-mapped. IRQ -> NVIC 92.
- Chip: SR1/SR2/SR3, WEL (auto-cleared), WIP with datasheet-typical times (page program 0.4 ms, 4K erase 45 ms, 32K 120 ms, 64K 150 ms, chip 3 s). Program is AND-only, wraps inside the 256-byte page; erase sets 0xFF; reset 66/99; AB; read commands 03/0B/3B/6B/BB/EB/E7/0C/EC; program 02/32/12/34; erase 20/52/D8/DC/60/C7; WRSR 01/31/11; 9F returns `JedecId` (default 0x1F8917).
- Observed at boot: 66 99 66 99 AB 06 31 (QE in SR2), then 05 polled ~480 times during the 1 ms WRSR busy, then memory-mapped mode. The firmware never sends 9F, so the chip identity is not checked; the default ID is a placeholder.
- The memory-mapped window (0x90000000, 8 MB) is still a MappedMemory, so the CPU executes from it at full speed. It is the chip's array: every modification goes through the chip model and the backing file. Known difference: a CPU store into the window, or a read while the controller is not in memory-mapped mode, isn't faulted as it would be on hardware.

## Internal flash: FLASH controller (`peripherals\N0120_FlashController.cs`)

Replaces Renode's `STM32H7_FlashController` (which let any CPU store land in flash and ignored protection).

- Registers (RM0468, single bank): ACR, KEYR, OPTKEYR, CR, SR, CCR, OPTCR, OPTSR_CUR/PRG, OPTCCR, PRAR, SCAR, WPSN, BOOT, OPTSR2 (_CUR/_PRG pairs).
- Unlock: KEY1/KEY2 (0x45670123, 0xCDEF89AB), option keys 0x08192A3B/0x4C5D6E7F. A wrong sequence locks the register until reset. CR/OPTCR/_PRG writes are ignored while locked.
- Programming: with CR.PG=1 a CPU memory-access hook (installed only while PG=1; it is slow) captures stores into the 32-byte write buffer (WBNE). A full flash word, or CR.FW, queues it (QW, BSY for `ProgramMicroseconds`, default 20 us). Then bits are cleared (AND) in the array, EOP is set and the word is written to `state\intflash.bin`. Errors: PGSERR (PG cleared with a partial buffer, START without SER/BER, store while an error is pending), WRPERR (sector protected in WPSN_CUR), INCERR (store into another flash word), STRBERR (same byte twice). Faulty stores are discarded.
- A raw CPU store reaches the MappedMemory before the hook sees it, so the model keeps a "committed" copy of the array and undoes such bytes on the next hook call, register access or completion. Reads never show unprogrammed data for more than a few instructions.
- Erase: SER+SNB+START (128 KB sector, `SectorEraseMilliseconds` = 500), BER+START or OPTCR.MER (bank, 2000 ms). Protected sectors give WRPERR.
- Option bytes: OPTSTART copies the _PRG registers to _CUR after `OptionChangeMilliseconds` (OPT_BUSY meanwhile) and saves them to `state\intflash.opt` (they live in flash on the real chip). RDP 1 -> 0 mass-erases; leaving level 2 is refused (OPTCHANGEERR).
- Interrupts: CR enables at the SR bit positions -> NVIC 4.
- What the firmware does with it on first boot: the bootloader programs the pseudo-OTP at 0x0807FA00 (bytes `60 FE`) and 0x0807FA20 (+3: `3F`) with sector 3 temporarily unprotected (WPSN=0x08), then sets RDP=0x00 (level 1), WPSN=0x00 (all sectors protected) and BOOT_CUR=0x08000800. Later boots find the OTP written and the options set, and write nothing.
- Monitor: `flashController Status`, `flashController Verify` (compares the array with the committed copy; catches stores made with PG=0, which the model cannot see), `flashController Verify true` (also restores). Timings and `LogOperations` are properties.
- Persistence: `boot.resc` calls `flashController AttachBackingFile $state/intflash.bin`. If the file exists it overrides the image loaded from the .dfu (a 512 KB file only replaces the start of the 1 MB bank); otherwise it is created. The scripts no longer `DumpBinary` the flash on save.
- `$state` (default `emu\state`) can be set before `include boot.resc` to run against another state folder (the tests do).
- Snapshot safety: busy time is a `LimitTimer`, files are opened per write, collections are plain Lists, and the hook is only re-installed after load when PG was set (touching the system bus in `[PostDeserialization]` made Load fail with "incompatible snapshot").
- Self test: `tests\run_selftest.ps1` runs a Thumb-2 routine (`tests\flash_selftest.py`, assembled with keystone from the venv) on a bare machine: unlock, erase, program, FW, INCERR, WRPERR via option bytes, STRBERR, lock, wrong key. 18/18 checks pass.

## USB: OTG HS device (`peripherals\usb\N0120_DesignWare_USB_OTG*.cs`) and USB/IP

Fork of Renode's DesignWare model, changes marked `N0120:`. Renode 1.17.1 ships a USB/IP server: `emulation CreateUSBIPServer <port> "usb"`, then `host.usb Register sysbus.usb1` (done by `start.ps1`, port 3240). `usbip_client.py` is a user-space USB/IP client: no driver, nothing installed.

Fixes made for the Epsilon USB stack (bootloader and kernel share it, `ion/src/device/shared/usb/stack`):
- A control IN data stage ends on wLength bytes **or a short packet/ZLP**. Renode waited for exactly wLength, so any host asking for more than the descriptor size (Windows and libusb ask 255 for strings, WebUSB GET_URL) hung.
- Requests without data (SET_CONFIGURATION, SET_INTERFACE, ...) go through Renode's IN path: the model now consumes the device's status-stage IN ZLP there, instead of sending a bogus OUT ZLP and leaving the IN ZLP to be read as the next request's data.
- CNAK on an IN endpoint re-notifies the host (the firmware writes EPENA, then CNAK).
- DIEPTSIZ.PKTCNT is a real field that counts down as packets leave (Ion's `writePacket` refuses to queue while it is non-zero).
- The host is told a packet is ready one wire-time later (bytes / 1.5 MB/s) instead of synchronously. Synchronously, the host read the packet inside the firmware's FIFO write and set XFRC, which the firmware then cleared (W1C) as the previous completion: uploads stopped after 2 packets.
- The OUT data stage is split into 64-byte packets (Renode wrote a 2048-byte DFU block as one packet, which the endpoint dropped), and the held-OUT-packet queue is locked (the USB/IP thread and the CPU thread duplicated packets).

Verified with `tests\usb_harness.py` (own state copy in `logs\usbtest`, monitor 4455, USB/IP 3250):
- Normal mode, cable plugged (`board PlugUsb`): 0483:A291, bcdDevice 0x0120, "NumWorks" / "NumWorks Calculator" / serial <serial>, one configuration, interface 0 alt 0 `@Flash/0x90030000/61*064Kg,64*064Kg`, alt 1 `@SRAM/0x24000000/01*220Ke`, DFU functional descriptor (attrs 0x03, 2048, DFU 1.00), 29-byte BOS with the WebUSB capability, landing page https://my.numworks.com, GET_STATUS 00 00. All identical to the real calculator (`dfu-util -l` and `lsusb -v` on the device, 2026-11-28).
- DFU: GETSTATUS, DfuSe set-address + upload (8 KB at 0x90030000 = flash image), erase + download (4 KB at 0x907E0000, read back identical, written through to `extflash.bin`).
- Recovery mode (Six held at reset): the bootloader's stack enumerates with `@Flash/0x90000000/08*004Kg,01*032Kg,63*064Kg,64*064Kg` and `@SRAM/0x24000000/01*128Ke`; the screen shows "numworks.com/rescue" (`screens\usb_harness.png`).
- Save after USB traffic (pause, `host RemoveHostMachineElement "usb"`, Save) and Load in a new process work.
- Epsilon quirk (same on hardware): after a DfuSe set-address, the GETSTATUS that follows the first written block resets the address pointer to 0, so DNLOAD blocks 3+ of one pointer fail with errTARGET. dfu-util sets the address before every chunk and always uses block 2; `usbip_client.py --download` does the same.

Usage (Renode running via `start.ps1`, cable plugged from the viewer or with `board PlugUsb`):

```powershell
..\.venv\Scripts\python.exe usbip_client.py --dfu-status
..\.venv\Scripts\python.exe usbip_client.py --upload 0x90030000 65536 --out dump.bin
..\.venv\Scripts\python.exe tests\usb_harness.py -- --upload 0x90030000 8192 --out logs\usbtest\upload.bin
```

### Attaching the emulated calculator to Windows (usbip-win2, installed 2026-11-28)

Installed by the owner (admin, UAC) after approval; this is the only system-wide component of the project.
- Package: usbip-win2 **0.9.8.1**, `USBip-0.9.8.1-x64.exe` from the official release https://github.com/vadimgrn/usbip-win2/releases/tag/v.0.9.8.1. SHA-256 `38cad6d4432b52d5bb9409d9ad03b72fdffc4ada4cd3a48fbeca1a2752a8518a` (matches the digest GitHub lists). Authenticode: valid, "Cloudyne Systems (Scheibling Consulting AB)" EV certificate (GlobalSign). Copy kept in `tools\usbip-win2\download\`.
- Installed: `C:\Program Files\USBip\` (`usbip.exe` CLI, `wusbip.exe` GUI, `devnode.exe`, `libusbip.dll`, uninstaller); driver packages `usbip2_ude.inf` (USB class, virtual host controller) and `usbip2_filter.inf` (extension/filter), provider USBIP-WIN2, version 12.1.30.403, signed by Microsoft Windows Hardware Compatibility Publisher; device "USBip 3.X Emulated Host Controller" (`ROOT\USB\0000`). Uninstall entry "USBip 0.9.8.1". No reboot was needed.
- Firewall (added by the owner): inbound **block** rule "Renode USB/IP + monitor (block inbound)", TCP 3240 and 4445, program `tools\renode\renode_1.17.1-portable\renode.exe`. Renode binds USB/IP and the monitor to 0.0.0.0 with no option to change it (`SocketServerProvider` uses `IPAddress.Any`); the LCD front-end (4444) already listens on 127.0.0.1 only. Loopback traffic is not filtered, so local attach still works. Harness ports (4455, 3250) are not covered by the rule.

Use (VM running via `start.ps1`, USB cable plugged in the viewer; the real calculator unplugged, since both report serial <serial>):

```powershell
& 'C:\Program Files\USBip\usbip.exe' list -r 127.0.0.1
& 'C:\Program Files\USBip\usbip.exe' attach -r 127.0.0.1 -b 1-0
& 'C:\Program Files\USBip\usbip.exe' port
& 'C:\Program Files\USBip\usbip.exe' detach -p 1
```

Verified 2026-11-28 (test state, `tests\usb_harness.py --keep --usbip 3240`): attach "successfully attached to port 1" (High Speed); Device Manager shows "NumWorks Calculator", `USB\VID_0483&PID_A291\<SERIAL>`, status OK (the WinUSB binding of the real calculator applies); `dfu-util -l` lists alt 0 `@Flash/0x90030000/61*064Kg,64*064Kg` and alt 1 `@SRAM/0x24000000/01*220Ke`, ver=0120, serial <serial>, same as the real device; `dfu-util -a 0 -s 0x90030000:8192 -U` read 8192 bytes identical to the flash image. The my.numworks.com WebUSB check was not done (it needs Chrome's device-chooser click by a person).

Uninstall: Settings > Apps > "USBip 0.9.8.1" > Uninstall (or run `"C:\Program Files\USBip\unins000.exe"`), then if the driver packages remain: `pnputil /enum-drivers` and `pnputil /delete-driver oemNN.inf /uninstall` for the two USBIP-WIN2 entries (admin). Firewall rule: `Remove-NetFirewallRule -DisplayName "Renode USB/IP + monitor (block inbound)"` (admin).

Other notes:
- The VM reports the real calculator's serial number: don't attach it while the real one is plugged in, or change the unique ID that `boot.resc` writes at 0x1FF1E800.
- Control transfers are paced at 1.5 MB/s plus emulation time; reading the whole 8 MB flash takes minutes.

### One-click connection: `connect-usb.cmd` / `disconnect-usb.cmd`

Double-click `emu\connect-usb.cmd` (or run `.\connect-usb.ps1 [-Headless]`). It does, in order, stopping with a clear message at the first failure:
1. prerequisites: `C:\Program Files\USBip\usbip.exe`, the "USBip 3.X Emulated Host Controller" present and OK, the firewall rule (warning only), and **no real calculator plugged in** (any present `VID_0483&PID_A291`/`DF11` device that is not below the USBip host controller stops the script);
2. starts the VM if the monitor (127.0.0.1:4445) does not answer: `start.ps1` with its window, or `-NoViewer` with `-Headless`; waits for the USB/IP server (3240);
3. plugs the virtual USB cable (`board PlugUsb`) if needed and waits until `usb1 UsbState` shows the firmware soft-connected (up to 120 s, a cold boot takes ~10 s);
4. detaches any stale `usbip` port, then `usbip attach -r 127.0.0.1 -b 1-0` (3 tries; self-elevates with a UAC prompt only if usbip reports an access error, which did not happen here);
5. checks that Windows lists `VID_0483&PID_A291` with status OK and that `dfu-util -l` shows both alternate settings, then prints PASS or FAIL with the failing step. Transcript: `emu\logs\connect-usb-<date>.log`.

`disconnect-usb.cmd` / `.\disconnect-usb.ps1` detaches every usbip port; `-StopVM` also powers the VM off like the viewer (pause, remove the USB/IP host, Save to `state\snapshot.save`, quit) and records the DLL hash for the next resume. `-StateDir <folder>` on all three scripts (and on `start.ps1`) runs against another state folder (tests use `emu\logs\conntest`).

Tested 2026-11-28 (test state copy): cold boot headless -> PASS; VM already running and attached -> stale port detached, re-attached, PASS (twice); `disconnect-usb.ps1 -StopVM` -> detached, state saved, Renode stopped; resume from that snapshot through `connect-usb.cmd -Headless` -> PASS.

### Why the owner's manual attach failed (2026-11-28) and what changed

- The VM starts with the virtual USB cable unplugged. While it is unplugged (or the firmware has not started its USB stack), any USB/IP request (`usbip attach`, even `usbip list`) asks the device for its descriptors. Renode's USB/IP server is single-threaded and waits for each answer forever; the SETUP went into an EP0 that the firmware later flushed, so the server hung for good and nothing could attach until Renode was restarted. Plugging the cable afterwards did not help.
- Fixes in the USB model: host requests are now held until the device is connected and the firmware has handled the bus reset (it cleared USBRST and ENUMDNE), plus 10 ms; every soft-connect (replug, firmware re-entering USB) resets the bus for the attached host (before, only the first one did); a new SETUP discards data the firmware had queued for an abandoned transfer. That last one was a crash: after `usbip detach` + attach, a 1-byte leftover was decoded as the device descriptor and the exception killed Renode. Monitor: `usb1 UsbState`.
- The viewer's "Plug USB cable" button now reads the real cable state (it can be changed by the scripts or come back from a snapshot).
- `start.ps1` has `-NoViewer` and `-StateDir`.

### Snapshots and model changes

A Renode snapshot only loads with the exact model DLL it was saved with: adding or changing fields in any C# model makes Load fail with "This snapshot is incompatible". `start.ps1` now records the DLL hash next to the snapshot (`state\snapshot.save.dll-sha256`). On a mismatch (or a snapshot without a hash file) it moves the snapshot aside as `state\snapshot.incompatible-<date>.save` and cold-boots: RAM contents (Python scripts, settings) are lost, but both flashes are kept. The snapshot saved before the 2026-11-28 USB/flash changes is in that situation.

## Resets and the boot address (fixed 2026-11-28)

- On the chip, every reset (power-on, NRST, SYSRESETREQ, watchdog) fetches the initial SP/PC from BOOT_ADD0 << 16, latched from FLASH_BOOT_CURR (BOOT pin low). The N0120 option bytes give BOOT_ADD0 = 0x0800, i.e. 0x08000000.
- Before the fix, `boot.resc` set `cpu VectorTableOffset 0x08000000` once. Renode's Cortex-M resets VTOR to 0 on a reset, so after any software reset the CPU loaded SP/PC from the empty ITCM at 0 and locked up (PC 0xEFFFFFFE): black screen.
- Fix: `N0120_FlashController.ApplyBootAddress()` sets `cpu InitVectorTableOffset` (applied by Renode at every reset) to BOOT_ADD0 << 16. It runs when the option bytes are loaded and after every OPTSTART (it takes effect at the next reset, as on the chip). `flashController BootAddress` shows it. The CPU property is part of the snapshot.
- Test: SYSRESETREQ (`sysbus WriteDoubleWord 0xE000ED0C 0x05FA0004`) on a running copy: PC back in the bootloader (0x0800xxxx), VTOR 0x08000000, then the kernel and the screen again.

## Incident: the NumWorks website update (2026-11-28 18:42-18:48)

The owner ran the official online updater (my.numworks.com, WebUSB/DFU) against the attached VM. Diagnosis (backup with SHA-256s: `..\state_backup_updatefail_20261128-185118`):
- The update itself succeeded. It wrote Epsilon **26.4.1** (commit 8cfe798) completely into slot B (0x90400000-0x9057C05F) and erased slot A's persisting-bytes sector (0x903F0000). Slot A and every other block were unchanged. On its first boot, 26.4.1 replaced the bootloader in internal flash (14803 bytes differ from 26.4.0; pseudo-OTP and option bytes unchanged) through the flash controller model, as on hardware.
- Then the updater makes the calculator leave DFU and reset. The VM died at that reset (boot-address bug above), so the updater stalled waiting for the device. The next cold boot died again when 26.4.1 reset itself after updating the bootloader. A Renode left stuck in `Load` of the snapshot saved during the stall (pid 292452, no machine loaded) then kept port 4445 and the DLL busy, so later starts and `connect-usb.ps1` talked to a VM-less Renode: black screen even after deleting `snapshot.save`.
- The state is a valid, updated 26.4.1 calculator: booted headless (with the reset fix) it shows the language picker. Nothing had to be restored.
- `connect-usb.ps1` now retries monitor connections (the viewer holds the single monitor connection for a moment on each button) and stops with a clear message (PID included) if a Renode on the monitor port has no machine loaded. `disconnect-usb.ps1` retries too.
- `tests\update_replay.py` replays the website flow on a copy of a state through `usbip_client.py`: erase + DfuSe write of a slot image, leave (zero-length DNLOAD + GETSTATUS -> manifest -> reset), then checks that the VM comes back by itself (slot checks, PC in the new slot, screenshot).

### USB reconnect after the calculator resets itself (done 2026-11-28 22:15)
- When the enumerated device leaves the bus (chip reset, firmware soft-disconnect, virtual cable unplugged), the USB model closes the Renode USB/IP client connection (`DropFromBus` in `N0120_DesignWare_USB_OTG.cs`, property `usb1 DropHostOnDisconnect`, default true). usbip-win2 then re-attaches by itself (its default automatic attach attempts), the re-import waits until the firmware has brought USB back up, and Windows sees an unplug and a new enumeration. Before, the host kept a stale session after the calculator rebooted itself and never saw it come back (what the website waits for at the end of an update).
- Tested on a copy of the pre-update state with `tests\update_replay_windows.py` (separate ports, test build in a copy of Renode): usbip attach, `dfu-util -a 0 -s 0x90400000:leave -D <26.4.1 slot B image>`, then Windows: calculator disconnected at 84 s, connected again at 114 s without a manual re-attach; `dfu-util -l` lists both alts again (alt 0 now `@Flash/0x90000000/08*004Kg,01*032Kg,63*064Kg/0x90430000/61*064Kg`: 26.4.1 running from slot B exposes slot A as the writable one); 3 boots by itself; PASS. dfu-util prints "Error during download get_status" after the leave request: the calculator resets right after it, the same message the Epsilon source mentions for real hardware.
- Installed for the real VM (DLL SHA-256 starting 9fd42493). `emu\state` was backed up first to `..\state_backup_before_connecttest_20261128-221224`. A full `connect-usb.ps1 -Headless` run on the real state: cold boot into 26.4.1, attach, Windows "NumWorks Calculator" OK, `dfu-util -l` both alts, PASS. Then `disconnect-usb.ps1 -StopVM`: detached, state saved to `state\snapshot.save` (with its DLL hash), Renode stopped. The next start resumes that 26.4.1 session.

### Website update test 1 (26.4.0 -> 26.4.1, 2026-11-28 22:27-22:30) and the re-attach watcher

- On a fresh 26.4.0 copy (`..\state_websitetest_20261128-222626`) the NumWorks website ran to 100%, then showed "Une erreur est survenue". The update itself was complete: slot B byte-identical to 26.4.1, 0x903F0000 erased, internal flash = the 26.4.1 bootloader, VM running 26.4.1 and enumerated. Windows saw two re-attaches (System log, usbip2_ude) at 22:29:15 and 22:29:46: one after the leave/reset, one after 26.4.1's bootloader update reset.
- Cause: after the VM drops the USB/IP connection on a reset, usbip-win2 retries the attach only after ~30 s (measured 31.5 s, `tests\reset_reattach_timing.py`; usbip-win2 has no documented setting for this). A real calculator is back in 1-2 s, so the site gave up.
- Fix: `usb_reattach_watcher.py` polls `usbip port` every 0.3 s; when the attachment disappears it cancels usbip-win2's pending attempts (`attach --stop`) and attaches at once (`attach --once`); the VM holds that import until its USB is up. Measured: re-attached 0.6-0.7 s after the reset, and `dfu-util -l` already answers 1.6 s after the reset (26.4.1 layout). `connect-usb.ps1` starts it (PID in `logs\usb_reattach_watcher.pid`, log `logs\usb_reattach_watcher.log`); `disconnect-usb.ps1` stops it before detaching.
- `usb1 LogSetupPackets true` (plus `logLevel 1 usb1`) logs every SETUP from the host with a timestamp in `logs\session.log`, to time a DFU update (last block, leave). New DLL SHA-256 starting c59489c6; this makes the 26.4.1 snapshot saved at 22:12 in `emu\state` incompatible: the next normal start sets it aside and cold-boots into 26.4.1 (flash kept, RAM lost; `emu\state` was backed up to `..\state_backup_before_websitetest_20261128-222534`).
- Test 2 prepared: fresh 26.4.0 copy `..\state_websitetest2_20261128-224019`, VM running with viewer, attached, watcher on, SETUP logging on.

### Website update test 2 (22:41-22:46) and the leave/GETSTATUS fix

- Timeline from the SETUP log: update started 22:41:57 (DNLOAD set-address/erase), blocks downloaded until 22:43:28.49, read-back (UPLOAD) 22:42:06-22:43:29.77, then ABORT, GETSTATE, set address 0x08000000, GETSTATUS x2, zero-length DNLOAD (leave) 22:43:29.821, GETSTATUS 22:43:29.823, USB/IP link closed 22:43:29.826 (soft-disconnect), watcher re-attached 22:43:32.0, Windows re-enumerated normally (descriptors, MS OS vendor requests, WebUSB URL, SET_CONFIGURATION). Chrome: `LEAVE failed at address 8000000 --> Poll until failed --> Get status failed --> controlTransferIn failed` (22:43:58). Only one USB drop was visible (no second one for the bootloader rewrite).
- Cause: the model sent the status stage (OUT ZLP) to the firmware before handing the GETSTATUS data to the host. Epsilon leaves DFU and resets right after that status stage (idleCallback -> leaveDFUAndReset, after 1 ms), so the link was closed before the answer was sent. On a real bus the host only sends the status stage after receiving the data.
- Fix: the data stage is delivered to the host first, then the status stage is sent; and the USB/IP socket is closed `usb1 DropDelayMilliseconds` (300) after the device leaves the bus, so already-queued replies go out. Test (`tests\update_replay_windows.py`, copy of the 26.4.0 state, test Renode): `dfu-util -s 0x90400000:leave -D` exits 0 with "Transitioning to dfuMANIFEST state" (no more get_status error); the calculator leaves and comes back; PASS. Installed DLL SHA-256 starting 87deaa19.
- Test 3 prepared: fresh 26.4.0 copy `..\state_websitetest3_20261128-224735`, VM with viewer, attached, watcher on, SETUP logging on.

### Official website update: PASS end to end (test 3, 2026-11-28 22:47-22:50)

- On a fresh 26.4.0 copy (`..\state_websitetest3_20261128-224735`) the official my.numworks.com update ended on "Félicitations, vos calculatrices sont désormais à jour !" (4/4), no error. Afterwards: one USB drop (soft-disconnect 22:50:04.78, link closed 300 ms later), watcher re-attached 1.8 s later, Windows lists NumWorks Calculator OK, `dfu-util -l` shows the 26.4.1 layout, the screen shows "THE CALCULATOR IS CONNECTED" with 26.4.1 running from slot B, slot B byte-identical to the 26.4.1 image, 0x903F0000 erased, internal flash = the 26.4.1 bootloader. State saved in that folder.
- What it took (all in this file above): reset boot address from the option bytes (no black screen after a reset); USB drop + re-enumeration when the calculator leaves the bus; re-attach watcher (~1-2 s instead of usbip-win2's ~30 s); GETSTATUS answer delivered before the status stage plus a 300 ms close delay (the root cause of "Une erreur est survenue": the answer to the last GETSTATUS was lost when the calculator reset).

How the owner runs the update herself (real calculator unplugged):
1. Double-click `emu\connect-usb.cmd` and wait for "PASS" (it starts the VM with its window, plugs the virtual cable, attaches it to Windows and starts the re-attach watcher). Leave the window open or close it, the VM keeps running.
2. In Chrome or Edge open https://my.numworks.com/devices/upgrade#/start, click through, and pick "NumWorks Calculator" in the browser's USB device list. Keep the VM window open during the update.
3. When the page says the calculator is up to date, double-click `emu\disconnect-usb.cmd` (detach only), or run `.\disconnect-usb.ps1 -StopVM` in `emu` to also power the VM off and save its state.
- Note: `emu\state` still holds the 26.4.1 snapshot saved at 22:12 with an older DLL; the next normal start sets it aside and cold-boots into 26.4.1 (flash kept, RAM lost). To update from 26.4.0 again, use a copy of `..\state_backup_20261128` with `connect-usb.ps1 -StateDir <copy>`.

### DFU update speed (2026-11-28 23:00)

Measured (test 3 SETUP log, Renode time-source info, replays on copies of the 26.4.0 state):
- Website: ~33 ms per 2 KB DNLOAD cycle, ~40 ms per 2 KB UPLOAD (read-back) block. UPLOAD cost = one time-source synchronisation per 64-byte IN packet (~1 ms of host time each on Windows).
- During the write, virtual time advanced 6.9 s while host time advanced 34 s (load ~5): the firmware busy-polls the external flash while it programs (0.4 ms/page) and erases (150 ms per 64 KB), and that polling is expensive to emulate. That was the main cost.
- Reboot after the update is ~1.6-2.2 s to USB back in Windows (signature check ~0.8 s here); the re-attach watcher adds ~0.6-1.8 s.

Changes (DLL SHA-256 starting 53fe253c):
- Flash busy times scaled to 10% (`octospi1 BusyTimePercent 10`, `flashController BusyTimePercent 10`; integers because the monitor parses decimals with the host's French culture, "0.1" became 0). Set by `boot.resc` `$flashTimePercent` and by `start.ps1` after a cold boot or a resume. Program/erase still set WIP/QW and the firmware still polls until done; only the virtual duration is shorter. `start.ps1 -RealFlashTiming` restores datasheet times.
- USB fast path (`usb1 UsbPacketPacing false`, default): IN packets and control-transfer completions go to the host at once instead of through time-source synchronisation; XFRC ordering is kept by deferring a completion that overlaps the previous, not yet acknowledged one (as on the wire). `true` restores the old pacing.
- `usb1 UsbIpNoDelay` (default true): TCP_NODELAY on the USB/IP socket.
- Tried and rejected: `emulation SetAdvanceImmediately true` (idle time skipped: firmware timers ran ahead and the device vanished during the test); a 1 ms global quantum (slower).

Before -> after (1.5 MB 26.4.1 slot image, write phase): Python usbip client 47 s -> 36 s with the USB fast path alone (flash 100%) -> 11 s with flash at 10% (virtual 6.9 s -> 1.7 s); dfu-util through Windows 65 s -> 50 s (dfu-util sleeps ~15 ms per status poll on Windows, which caps it). All replays PASS (leave answered, calculator back in Windows, 26.4.1 running).

### Website speed run (2026-11-28 23:15, `..\state_speedtest_20261128-231036`)

- Official my.numworks.com update 26.4.0 -> 26.4.1: success ("Félicitations...", 4/4) about 35 s after the click.
- Phases (SETUP log): first DFU request 23:15:50.19; downloads and read-back of the 845 blocks; leave (zero-length DNLOAD + GETSTATUS) 23:16:19.03; USB drop 23:16:19.04; device ready again 23:16:22.21 (watcher re-attached after 2.6 s); then the site restores data through the SRAM alternate setting until 23:16:23.45. First request -> leave: **28.8 s** (test 3 before the speed changes: 89.8 s, about 3.1x faster).
- After: slot B byte-identical to 26.4.1, 0x903F0000 erased, internal flash = 26.4.1 bootloader, Windows lists NumWorks Calculator, `dfu-util -l` shows the 26.4.1 layout, screen "THE CALCULATOR IS CONNECTED". State saved in that folder.

Fidelity impact of the speed settings (defaults in `boot.resc`, `start.ps1`, `connect-usb.ps1`):
- Flash program/erase busy times are 10% of datasheet values (`BusyTimePercent 10` on `octospi1` and `flashController`): operations complete 10x sooner in emulated time; everything else (status bits, polling, results) is unchanged. Use `start.ps1 -RealFlashTiming` (or `octospi1 BusyTimePercent 100` / `flashController BusyTimePercent 100`) to measure firmware behaviour with real flash timing.
- USB IN packets reach the host without per-packet wire-time pacing (`usb1 UsbPacketPacing false`); `usb1 UsbPacketPacing true` restores the paced behaviour (slower, same results).
- `usb1 LogSetupPackets true` with `logLevel 1 usb1` timestamps host requests in `logs\session.log` (off by default).

### Same-version reinstall (26.4.0 over 26.4.0) and emu\state back to 26.4.0 (2026-11-28 23:40)

- The owner's real calculator stays on 26.4.0. `emu\state` is again the pristine 26.4.0 device (copy of `..\state_backup_20261128`, no snapshot: the next start cold-boots 26.4.0). The 26.4.1 state it held is in `..\state_backup_26.4.1_20261128-233809` (SHA256SUMS). `..\state_26.4.0_clean` is another pristine copy for `start.ps1 -StateDir`.
- What the website wrote for 26.4.0 -> 26.4.1 (flash diffs + SETUP log): the slot that was not running (slot B, 0x90400000-0x9057C05F), 0x903F0000 erased; a read-back (UPLOAD) of the written data; set address 0x08000000 + zero-length DNLOAD (leave); after the reboot it wrote data back through the SRAM alternate setting (presumably the calculator's RAM storage: scripts/settings it had read before) and the firmware wrote its persisting bytes (device name "Ma calculatrice") at 0x907F0000. The DFU payloads are not logged, so the exact SRAM addresses are inferred, not measured.
- `reinstall-samever.ps1`: one click, connects the VM if needed (refuses if a real calculator is plugged in), finds the running slot from the DFU string (`@Flash/0x90030000/...` = running A; `@Flash/0x90000000/.../0x90430000/...` = running B), writes the .dfu's blank 64 KB block for the target side and the 26.4.0 image of the OTHER slot with dfu-util, then leave; waits for the calculator to come back. Test (26.4.0 copy, Windows path): written in 52.6 s, back after 54.7 s, PASS, slot B byte-identical to the 26.4.0 slot B element. Python-client runs 1 and 2 (`tests\update_replay.py --blank 0x907F0000`): same results, run 2 byte-identical to run 1, internal flash unchanged (same bootloader version: no rewrite).
- Bootloader rule (26.4.0 bootloader, 0x080091E4-0x08009344): check slot A, check slot B; if both are valid it compares the version strings and boots the higher one; with equal versions it boots slot A. So after a same-version reinstall the calculator keeps running slot A and the next update targets slot B again; it never flips to B unless B has a higher version or A is invalid. This is the real bootloader code, so the real calculator behaves the same.
- Not reproduced by the script: the website's data backup/restore through the SRAM alternate setting (RAM storage, scripts). After a reinstall the calculator reboots, so RAM content (scripts, settings) is lost unless the host restores it, which the website does and this script does not.

### Read timings, real calculator vs VM (2026-11-28 23:26-23:36, `tests\dfu_read_timing.ps1`, results in `..\dumps\timing\`)

| dfu-util read | real calculator | VM, default (fast) | VM, `UsbPacketPacing true` + flash 100% |
|---|---|---|---|
| `dfu-util -l` | 0.040 s | 0.043 s | 0.056 s |
| external flash 0x90030000 + 8,192,000 B | 9.28 s (862 KB/s) | 7.5-7.7 s (~1050 KB/s) | 120.1-120.6 s (66 KB/s) |
| first 1 MB | 1.26 s (815 KB/s) | 1.10 s (933 KB/s) | 22.8 s (45 KB/s) |
| SRAM 0x24000000 + 220 KB | 0.36 s (~610 KB/s) | 0.31-0.33 s (~690 KB/s) | 4.3-4.6 s (~50 KB/s) |

- Same descriptor strings, version 0120 and serial. Real flash read identical to the earlier device dump (calculator unchanged); VM reads match the VM's own flash file.
- The default VM is ~1.2x faster than the real calculator for reads (no wire time per packet). The "paced" mode is ~13x slower than the real one (one emulator time synchronisation per 64-byte packet, ~1 ms of host time each on Windows), so it is not a realistic setting: keep `UsbPacketPacing false`.
- Cannot be compared without writing to the real calculator: erase/program times, a full update, leave/reboot and re-enumeration after a reset. Safe ways: time a boot with a stopwatch from the reset button to the first screen, and time re-enumeration by unplugging/replugging the cable while watching `dfu-util -l` (both read-only).

### Status after the fixes (2026-11-28 19:05)

- Reset fix: built and installed (`N0120Peripherals.dll`, SHA-256 starting f60e7e52 in `peripherals\bin` and in the Renode folder). Tested on copies: SYSRESETREQ while running (bootloader runs again, screen back), cold boot (26.4.1 from slot B, language picker), save + load in a new Renode process, and SYSRESETREQ after that resume.
- `connect-usb.ps1` / `disconnect-usb.ps1`: monitor retries and the no-machine check done; the check was tested against the stuck Renode (it printed its PID). (At 19:05, a full attach run with the new version was still pending; completed later at 22:15 above.)
- Website-style replay (`tests\update_replay.py`, from the pre-update backup `..\state_backup_20261128`): the first run wrote 26.4.1 to slot B, the VM went through three boots by itself (update reset, then 26.4.1 rewrote the bootloader and reset again) and ended on "THE CALCULATOR IS CONNECTED"; its PASS check was too strict (one PC read hit an exception-return value). Second run: the VM again came back by itself into 26.4.1 (6 slot checks = 3 boots, PC samples all in slot B), but the USB/IP re-enumeration check timed out: after the calculator resets itself, the device does not come back on the existing USB/IP export. Resolved by the USB reconnect change above. The Python replay keeps one USB/IP session open, so it can't show the reconnect: use `tests\update_replay_windows.py` instead.
- `emu\state` = the updated calculator (26.4.1 in slot B, 26.4.1 bootloader, option bytes unchanged), identical to the backup `..\state_backup_updatefail_20261128-185118`. There is no `snapshot.save`, so the next `start.ps1` (or `connect-usb.cmd`) cold-boots into 26.4.1 (language picker, settings reset by the update). Nothing is running and nothing is attached.

## Files

| File | Purpose |
|---|---|
| `stm32h7_n0120_base.repl` | Copy of Renode's `platforms/cpus/stm32h7.repl`, minus the parts the N0120 redefines (adc3, lptimer1-5, qspi, sramBank1, the VREF tag) |
| `n0120.repl` | N0120 board: VREFBUF stub, external flash, LPTIMs, LCD, keyboard, ADC3 |
| `boot.resc` | Compiles the C# models, builds the machine, loads the images, installs the hooks |
| `fastboot.resc` | Optional: skips the slot signature check (see below) |
| `peripherals\STM32H7_LPTIM.cs` | Low-power timer model |
| `peripherals\N0120_ST7789V.cs` | LCD controller model |
| `peripherals\N0120_KeyboardAdc.cs` | Keyboard matrix, H72x/H73x ADC3, CPU-clock helper |
| `start.ps1`, `start.sh`, `viewer.py` | Interactive session: Renode + live window, power off/resume |
| `run.ps1`, `run.sh`, `scenario.ps1` | Headless runners (`scenario.ps1 -Resume <snapshot>`, step `save <name>`) |
| `build_peripherals.ps1`, `build_peripherals.sh` | Compiles `peripherals\*.cs` to a stable DLL (needed for snapshots) |
| `tests\run_all_tests.ps1`, `tests\run_all_tests.sh` | Cross-platform test suite runner (build, `py_compile`, self-tests, optional firmware tests) |
| `frontend_probe.py` | Headless client for a running session (frames, keys, monitor commands) |
| `peripherals\N0120_OctoSpiFlash.cs` | OCTOSPI1 + NOR flash chip, persistent |
| `peripherals\N0120_FlashController.cs` | Internal flash controller (program/erase/option bytes), persistent |
| `peripherals\usb\`, `peripherals\N0120_Board.cs` | USB OTG HS device (DesignWare fork); USB cable (VBUS on PA9) |
| `usbip_client.py` | User-space USB/IP client: descriptors, WebUSB URL, DFU status/upload/download |
| `tests\run_selftest.ps1`, `tests\flash_selftest.py` | Internal flash controller self test |
| `tests\usb_harness.py` | Boots headless with USB/IP, plugs the cable, runs `usbip_client.py` |
| `tests\update_replay.py` | Replays a website-style firmware update (DFU write, leave, reset) on a copy of a state |
| `connect-usb.cmd/.ps1`, `disconnect-usb.cmd/.ps1` | One-click attach of the VM to Windows (usbip-win2) and detach / power off |
| `hw_dump.py` | Monitor script: GPIO / clock / timer / ADC configuration dump |
| `state\` | `extflash.bin`, `intflash.bin` + `intflash.opt` (flash contents, option bytes), `snapshot.save` (powered-off machine) |
| `state_dump.py`, `perf_dump.py`, `summarize.py` | Diagnostics (run inside the monitor / over logs) |
| `hooks_debug.resc` | Old PC hooks at the bootloader's decision points (debug only) |
| `..\tools\scripts\disasm.py` | Capstone helper (`at <addr> [len]`, `callers <addr>`). Set `DISASM_IMAGE=ext` for external flash |
| `..\docs\` | ST7789V datasheet and NumWorks schematic (older STM32F730 board; used for LCD and keyboard behaviour only) |

## Memory image (historical: initial bring-up before `make_state.py` and `N0120_OctoSpiFlash`)

Originally, before `make_state.py` and `N0120_OctoSpiFlash` were added, the machine booted from manual binary extracts:

- `0x08000000`: `firmware\extracted\0x08000000.bin` (bootloader from the 26.4.0 .dfu)
- `0x90000000`: `firmware\extracted\0x90000000.bin` (slot A from the .dfu), overlaid from `0x90030000` with `dumps\extflash_0x90030000.bin` (real device content: slot B, persisting bytes, ...)
- External flash was a plain 8 MB MappedMemory stand-in for the OCTOSPI memory-mapped window.

Current setup: `emu\make_state.py` builds `intflash.bin`, `extflash.bin`, and `device_uid.bin` directly from a `.dfu` file, and `N0120_FlashController` + `N0120_OctoSpiFlash` back both flashes persistently.

## Root cause of the slow signature check (fixed)

Symptom: the bootloader's slot check (`0x08007F04`: SHA-512 + Ed25519 in software, 141M instructions) took ~95 s of real time.

- Measured: the whole machine ran at ~1.4 MIPS. A bare loop in the same Renode ran at ~100 MIPS, and the same check started on a freshly reset machine took 1.3 s.
- Ruled out: peripheral logging, the MPU, FPU, stack placement, global quantum.
- Cause: the bootloader starts LPTIM2 as a free-running PWM (`CR=ENABLE|CNTSTRT`, `ARR=9`, `PRESC=/2`, no interrupts). Renode's `STM32L0_LpTimer` keeps a LimitTimer clock entry with a ~10-tick period, so the time framework had to synchronise ~3 million times per emulated second.
- Fix: `peripherals\STM32H7_LPTIM.cs` only keeps a clock entry while an interrupt (ARRM/CMPM) or a one-shot needs it. Otherwise CNT is derived from virtual time on read. CMPOK/ARROK are set on CMP/ARR writes.
- Result: the real boot, including the genuine check, takes ~7 s of real time. A full scripted session (boot, onboarding, open the Python app) takes ~17 s.

## Fast-boot (off by default)

`run.ps1 -FastBoot` / `scenario.ps1 -FastBoot` include `fastboot.resc`. It makes `0x08007F04` return immediately: 1 for slot A, 0 for slot B, the results the real check produced on this image.
**This breaks fidelity.** A modified or unsigned image would still boot, so never use it for signature or jailbreak testing. It exists only to iterate faster, and since the LPTIM fix it saves only ~1.5 s.

## Models and stubs

| Where | What | Why / evidence |
|---|---|---|
| LPTIM1-5 | `STM32H7_LPTIM.cs` | See root cause above |
| ADC3 `0x58026000` | `STM32H73x_ADC3` (in `N0120_KeyboardAdc.cs`) | H72x/H73x ADC3 is a 12-bit IP without PCSEL. Renode's H743 ADC never finished conversions, so the firmware spun on EOC/ADSTART. Conversions complete instantly; regular sequences (SQR1-4) advance on each DR read; ADCAL completes instantly; 16-bit DR reads supported. Channels 0/1 (PC2/PC3) report the keyboard columns, others return `DefaultValue` (0xFFF) or `SetChannelValue` |
| LCD, FMC bank 1 | `N0120_ST7789V.cs` | Commands at `0x60000000`, data at `0x60020000` (A16 = D/C). GRAM 240x320 RGB565. CASET/RASET/RAMWR/RAMWRC/RAMRD, MADCTL (MV swaps axes, then MX/MY mirror the physical axes), COLMOD, SLPIN/OUT, DISPON/OFF, INVON/OFF, TEON/TEOFF, RDDID (0x85 0x85 0x52). Commands seen: 01 04 11 21 29 2A 2B 2C 2E 35 36 3A C6. The panel is IPS: the firmware sends INVON to get normal colours, so INVON shows GRAM as-is. Visible 320x240 pixel (x, y) = GRAM column y, row 319-x (checked against the firmware's drawing calls: it draws rectangles with MADCTL 0x00 and glyphs with 0xA0) |
| TE -> PB1 | LCD model GPIO | 60 Hz, high 1/16 of the frame, active after TEON. Replaces the old "toggle PB1 on every read" stub. Bootloader `0x080070BC` waits for its edges |
| Keyboard | `N0120_Keyboard` (in `N0120_KeyboardAdc.cs`) | Rows = GPIOA pins `1,0,2,3,6,7,8,10,15` (row 0..8). Columns = GPIOC pins `1..6` (EXTI lines 1-6, both edges). Key = row*6+col, as in Epsilon `ion/keys.inc` (OnOff = row 1 col 2). Pin tables found in the bootloader (`0x0800AE60` rows, `0x0800B574` columns) and the kernel (`0x900095E6`, `0x90008D22`); the kernel's scan loop (`0x90002258`) drives one row low at a time through ODR and reads GPIOC.IDR. Plain matrix without diodes, modelled as a connectivity graph, so ghosting is faithful. A row counts as driven low when MODER=01 and ODR=0. Column levels are pushed into GPIOC on every GPIOA write (before-write hook), so EXTI edges happen when hardware would make them. GPIOC.IDR reads are merged with the matrix state (after-read hook) |
| Columns 1/2 via ADC | keyboard + ADC3 | With the board revision in pseudo-OTP (`0x0807FA00`) below 0x1A4 (blank = 0 here), kernel and bootloader read columns 1 and 2 (PC2/PC3) through ADC3 channels 0/1 ("pressed" < 0x400). This is why Up/Down did nothing before the ADC model |
| SysTick clock | `nvic` before-write hook + `kbd CpuHz()` | The kernel switches CPU clock between active (D1CPRE=/1) and idle (D1CPRE=/512, 540 MHz PLL) and rewrites SysTick RVR each time (67499 / 124, CLKSOURCE=1). Renode's RCC maps D1CPRE=1111 to /256 instead of /512. Only CPU/8 makes both reload values mean ~1 ms (1.000 kHz active, 1.05 kHz idle), and that's what the firmware's UI timing needs: at CPU rate a 100 ms tap auto-repeated 6 times. The hook sets SysTick = CpuHz()/8, computed from RCC CR/CFGR/D1CFGR/PLLCKSELR/PLL1DIVR, whenever SysTick CSR/RVR is written. Open question: why CLKSOURCE=1 behaves like /8 here |
| VREFBUF `0x58003C00` | Python stub, CSR reads 0x0B (VRR) | Bootloader polls VRR |
| SYSCFG CCCSR `+0x20` | read hook, READY bit 8 | Compensation-cell poll |
| USB1 OTG GUSBCFG `+0x0C` | read hook, PHYSEL bit 6 kept | Renode's DWC model drops it |
| kbd bus slot `0x5FFFFFF0` | 4 bytes, reads 0 | Renode only names bus-registered peripherals; it behaves like unmapped space |

## Recovery/DFU decision (for reference)

`0x08008014` decides normal boot vs USB recovery. With board revision < 0x1A4 it converts ADC3 channels 0 and 1 (= keyboard columns 1/2 while a row is driven): a low reading means "key held", which enters USB DFU mode (waits for enumeration, then `svc #1` sleep after 30 s). With the keyboard model this now follows the actual keys held at reset.

## Verified (2026-11-28)

- Real boot (no fast-boot): slot A check returns 1 after 149.6M instructions, slot B returns 0, then the firmware starts and shows the language picker.
- Onboarding: language picker (Up/Down move one row per tap), country, home screen.
- Calculation app: `1+2×3` EXE gives 7.
- Home grid navigation, then the Python app (script list + "Python shell").
- Screenshots: `screens\real_00_lang.png`, `real_01_home.png`, `real_02_python.png` (no fast-boot); `01_home.png` ... `07_python_app.png` (fast-boot).

## Known gaps / next steps

- Storage-full behaviour is not verified yet (filling storage through USB DFU writes or the online tools would be faster than the keypad editor).
- The real device's pseudo-OTP content is unknown (not readable over normal-mode DFU); the VM's comes from its own first boot (`60 FE` at 0x0807FA00).
- Flash ECC errors, the flash CRC unit, the 1 KB OTP area (PG_OTP) and read-while-write stalls are not modelled.
- Battery, charging, backlight and LED (hardware findings from kernel 26.4.0, and what is now modelled vs remaining):
  - **Implemented** in `N0120_Board.cs` + `n0120.repl` + `boot.resc`:
    - **Battery voltage**: `adc1` (`STM32H7_ADC1` at `0x40022000`, 16-bit, `ISR.LDORDY`, `PCSEL`) channel 9 (`PB0`) is driven by `board.BatteryMillivolts` (default `4000` mV, clamped `2500`–`4500`, raw `mV * 65535 / 5000` for the 2.5 V reference + 1/2 divider).
    - **Charging**: `PC10` (active low, `isCharging = !PC10`) is driven by `board.IsCharging` (defaults to `UsbPlugged`, overridable via `SetCharging`/`ClearChargingOverride`) and merged into `GPIOC.IDR` reads by `MergePortCIdr`.
    - **VBUS**: `PA9` (`board PlugUsb` / `UnplugUsb`).
    - **Backlight**: `board.OnPortDWrite` hooks `gpioPortD` writes to `PD3` (pulse dimming: short low pulses `< 2000` us step `BacklightLevel` down mod 16; long low `>= 5000` us turns off to level 0; waking from a long low `>= 2000` us restores level 15) and updates `lcd.BacklightLevel`.
    - **RGB LED & HardwareStatus**: `board.LedRgb()` reads `TIM3` (`0x40000400`) PWM mode 2 (`CR1`, `ARR`, `CCR1`–`CCR3`) gated by `TIM1` (`OC1REF` blink-gate) and returns `"off"` or `"(r, g, b)"`; `board.HardwareStatus()` exposes the combined RGB LED, battery voltage (`BatteryMillivolts`), `PC10` charging (`IsCharging`), and backlight state for `viewer.py` hardware indicators.
  - **Remaining gaps**: `viewer.py` does not yet render live backlight dimming on the LCD canvas itself.
  - `hw_dump.py` (run with `include @emu/hw_dump.py` in the monitor) prints the GPIO, clock-enable, timer and ADC configuration; `adc3 Stats` counts conversions per channel.
- Differential testing against the real calculator (same inputs, compare screens/USB answers) is not set up.
- Only EP0 (DFU/WebUSB control) has been exercised over USB.
- The ST7789V model handles 16 bpp writes only (COLMOD 0x55/0x05, which is what the firmware uses).
- Unhandled accesses remaining in the bootloader: OCTOSPI1, CRS, DMAMUX2. Renode also logs GPIO OTYPER bits as unhandled (open-drain isn't modelled; the keyboard model doesn't need it).

## Reliability & fidelity hardening pass (2026-11-29)

- **LPTIM lazy ISR** (`peripherals\STM32H7_LPTIM.cs`): evaluates `ISR` and counter state lazily (`SyncLazyState`/`RebaseLazyState` on `ISR`/`ICR`/`PRESC` accesses) instead of firing periodic timer ticks when interrupts are disabled.
- **Internal flash & OCTOSPI fixes** (`peripherals\N0120_FlashController.cs`, `peripherals\N0120_OctoSpiFlash.cs`): `EnsureHookSynced()` and bounds-checked dirty flash-word tracking in `FlashController`; `IDisposable` backing-file cleanup, 8/16-bit register access support, abort/reset state cleanup, and `DLR` IRQ updates in `OctoSpiFlash`.
- **USB OTG thread-safety + EP0 STALL** (`peripherals\usb\N0120_DesignWare_USB_OTG*.cs`): added `pendingHostLock` and `fifoLock` synchronization between the USB/IP host thread and CPU thread, clean endpoint and setup-wrapper resets, a `MaxPendingOutPackets` (256) queue cap, immediate `SNAK` `inNakEffectiveFlag` handling, and `STALL` handshake state/events (`IsStalled`, `ClearStall`, `Stalled`) so stalled control transfers abort cleanly instead of hanging.
- **Battery, charging, backlight, and LED models** (`peripherals\N0120_Board.cs`, `n0120.repl`, `peripherals\N0120_ST7789V.cs`, `boot.resc`): added `STM32H7_ADC1` ch 9 battery voltage, `PC10` active-low charger state, `PD3` pulse-dimming backlight level tracking, `TIM1` blink-gate + `TIM3` PWM RGB LED readout (`LedRgb`), and `board HardwareStatus`.
- **H730 `.repl` cleanup** (`stm32h7_n0120_base.repl`, `n0120.repl`): cleaned up base STM32H7 platform definitions for the N0120 STM32H730 layout.
- **Conditional LCD frame polling + viewer improvements** (`peripherals\N0120_ST7789V.cs`, `viewer.py`): frontend `F <lastVer>` command returns `'U'` + version when unchanged instead of resending the full RGB frame; `viewer.py` adds Shift (yellow) and Alpha (blue) keypad legends, live hardware indicators (`board HardwareStatus` for RGB LED with `TIM1` blink-gate + `TIM3` PWM, battery voltage, and `PC10` charging), non-blocking monitor/USB/screenshot workers, resize centering, and focus-out key release.
- **Cross-platform shell scripts & CI** (`setup.sh`, `emu\build_peripherals.sh`, `emu\start.sh`, `emu\run.sh`, `emu\tests\run_all_tests.sh`, `emu\tests\peripherals_selftest.py`, `emu\tests\run_all_tests.ps1`, `.github\workflows\ci.yml`): added POSIX `bash` scripts for Linux/macOS alongside the Windows PowerShell scripts, and added an `ubuntu-syntax` CI job (`bash -n` + `python3 -m py_compile`) alongside the `windows` job.


