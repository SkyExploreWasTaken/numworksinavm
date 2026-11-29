"""Replays a NumWorks-website-style firmware update against the VM, on a copy of a state.

Like the online updater in normal (kernel) DFU mode: erase the inactive slot's sectors,
write the new image there with DfuSe (set address + 2 KB block 2, like dfu-util), then
"leave" (zero-length DNLOAD + GETSTATUS -> manifest -> the kernel resets the calculator).
Afterwards it checks that the VM comes back by itself: reset, bootloader, new slot, screen.

  python tests/update_replay.py --state-src <folder with extflash.bin/intflash.bin[/intflash.opt]>
                                --image <file> --addr 0x90400000 [--renode <renode.exe>]
Uses its own work folder (emu/logs/update_replay), monitor port 4465 and USB/IP port 3260.
"""
import argparse, os, pathlib, shutil, struct, subprocess, sys, time

EMU = pathlib.Path(__file__).resolve().parent.parent
ROOT = EMU.parent
sys.path.insert(0, str(EMU))
sys.path.insert(0, str(EMU / "tests"))
import usbip_client as uc  # noqa: E402
from usb_harness import monitor  # noqa: E402


def mon(port, cmds, wait=0.6):
    import re
    return re.sub(r"\x1b\[[0-9;]*m", "", monitor(port, cmds, wait)).encode("ascii", "replace").decode()


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--state-src", required=True)
    ap.add_argument("--image", required=True)
    ap.add_argument("--addr", default="0x90400000")
    ap.add_argument(
        "--renode",
        default=str(pathlib.Path(os.environ["RENODE_DIR"]) / "renode.exe")
        if os.environ.get("RENODE_DIR")
        else str(ROOT / "tools/renode/renode_1.17.1-portable/renode.exe"),
    )
    ap.add_argument("--mon", type=int, default=4465)
    ap.add_argument("--usbip", type=int, default=3260)
    ap.add_argument("--boot-seconds", type=float, default=14)
    ap.add_argument("--advance", action="store_true", help="emulation SetAdvanceImmediately true")
    ap.add_argument("--extra", action="append", default=[], help="extra monitor commands after boot.resc")
    ap.add_argument("--blank", action="append", default=[], help="64 KB block address to write blank (erased) before the image, e.g. 0x907F0000")
    ap.add_argument("--state-out", default=None, help="copy the resulting state folder here")
    ap.add_argument("--settle", type=float, default=25, help="seconds to wait after leave")
    a = ap.parse_args()
    work = EMU / "logs/update_replay"
    shutil.rmtree(work, ignore_errors=True)
    work.mkdir(parents=True)
    for f in ("extflash.bin", "intflash.bin", "intflash.opt", "device_uid.bin"):
        if (pathlib.Path(a.state_src) / f).exists():
            shutil.copy(pathlib.Path(a.state_src) / f, work / f)
    img = pathlib.Path(a.image).read_bytes()
    addr = int(a.addr, 0)
    r = ROOT.as_posix()
    (work / "replay.resc").write_text("\n".join([
        f"$root?=@{r}", f"$state?=@{work.as_posix()}", f"logFile @{work.as_posix()}/renode.log true",
        f"include @{r}/emu/boot.resc",
        'cpu AddHook 0x08007F04 "self.ErrorLog(\'SLOTCHECK r0=0x%X\' % self.GetRegister(0).RawValue)"',
        f'emulation CreateUSBIPServer {a.usbip} "usb"', "host.usb Register sysbus.usb1"] + a.extra
        + (["emulation SetAdvanceImmediately true"] if a.advance else []) + ["start", ""]))
    t0 = time.time()
    ok = False
    with open(work / "stdout.txt", "wb") as out_f:
        proc = subprocess.Popen([a.renode, "--disable-gui", "--port", str(a.mon), str(work / "replay.resc")],
                                stdout=out_f, stderr=out_f)
        try:
            time.sleep(a.boot_seconds)
            print(mon(a.mon, ["board PlugUsb"])[-40:])
            devs = uc.devlist("127.0.0.1", a.usbip)
            dev = uc.Device("127.0.0.1", a.usbip, devs[0]["busid"])
            log = lambda m: None
            for blk in a.blank:
                print(f"[{time.time()-t0:5.0f}s] blank 64 KB at {blk}")
                uc.dfuse_download(dev, int(blk, 0), bytes([0xFF]) * 0x10000)
            print(f"[{time.time()-t0:5.0f}s] writing {len(img)} bytes to 0x{addr:08X}")
            tw = time.time()
            print(mon(a.mon, ["emulation GetTimeSourceInfo"])[-260:])
            uc.dfuse_download(dev, addr, img)
            print(mon(a.mon, ["emulation GetTimeSourceInfo"])[-260:])
            print(f"[{time.time()-t0:5.0f}s] written in {time.time()-tw:.0f}s; leave (zero-length DNLOAD + GETSTATUS)")
            dev.control_out(0x21, 1, 0, 0, b"\x21" + struct.pack("<I", addr))   # set address = jump target
            uc.dfu_wait_idle(dev, log)
            dev.control_out(0x21, 1, 2, 0, b"")                                  # DNLOAD wLength 0 -> manifest
            try:
                st, s = dev.control_in(0xA1, 3, 0, 0, 6)                          # GETSTATUS -> dfuMANIFEST, leave+reset
                print("  GETSTATUS after leave:", st, s.hex())
            except Exception as e:
                print("  GETSTATUS after leave:", type(e).__name__, e)
            time.sleep(a.settle)
            out = mon(a.mon, ["cpu PC", "cpu VectorTableOffset", f"lcd SaveScreenshot @{work.as_posix()}/after_update.png",
                              "flashController Status"])
            print(out[-900:])
            # Sample PC a few times (a single read can land on an exception-return pseudo-address).
            pcs = []
            for _ in range(6):
                o = mon(a.mon, ["cpu PC"], 0.4)
                pcs += [int(l.strip(), 16) for l in o.splitlines() if l.strip().startswith("0x")]
                time.sleep(0.5)
            print("PC samples:", [hex(x) for x in pcs])
            lo = addr & 0xFFC00000
            pc = next((x for x in pcs if lo <= x < lo + 0x400000), pcs[-1] if pcs else None)
            # The host side, like the website: the calculator must enumerate again after its reboot.
            try:
                devs = uc.devlist("127.0.0.1", a.usbip)
                dev2 = uc.Device("127.0.0.1", a.usbip, devs[0]["busid"])
                st, dd = dev2.descriptor(1, 0, 18)
                print("re-enumerated after reboot: device descriptor", st, dd.hex(" "))
                st, s6 = dev2.control_in(0xA1, 3, 0, 0, 6)
                print("DFU GETSTATUS after reboot:", st, s6.hex())
                reenum = st == 0 and len(dd) == 18
            except Exception as e:
                print("re-enumeration failed:", type(e).__name__, e)
                reenum = False
            logtxt = (work / "renode.log").read_text(errors="replace")
            checks = [l for l in logtxt.splitlines() if "SLOTCHECK" in l]
            print("slot checks:", len(checks), [c.split("SLOTCHECK")[1].strip() for c in checks])
            ok = pc is not None and lo <= pc < lo + 0x400000 and len(checks) >= 2 and reenum
            print("RESULT:", f"PASS (came back by itself, running the slot at 0x{lo:08X})" if ok else f"FAIL (pc={pc})")
        finally:
            try:
                mon(a.mon, ["quit"])
            except OSError:
                pass
            try:
                proc.wait(15)
            except subprocess.TimeoutExpired:
                proc.kill()
            if a.state_out:
                out = pathlib.Path(a.state_out)
                out.mkdir(parents=True, exist_ok=True)
                for f in ("extflash.bin", "intflash.bin", "intflash.opt", "device_uid.bin", "after_update.png", "renode.log"):
                    if (work / f).exists():
                        shutil.copy(work / f, out / f)
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
