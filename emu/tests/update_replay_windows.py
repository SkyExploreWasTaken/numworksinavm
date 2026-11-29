"""Website-style update through the real Windows USB stack (usbip-win2 + dfu-util), on a copy
of a state: attach the VM, `dfu-util -a 0 -s 0x90400000:leave -D <image>` (erase + write +
leave = the calculator resets itself), then check that Windows sees the calculator go away
and come back (VID 0483 PID A291) and that `dfu-util -l` lists it again.

  python tests/update_replay_windows.py --state-src <folder> --image <slot image>
Own work folder emu/logs/update_replay_win, monitor 4475, USB/IP 3270. Detaches and stops
the test VM at the end.
"""
import argparse, os, pathlib, re, shutil, subprocess, sys, time

EMU = pathlib.Path(__file__).resolve().parent.parent
ROOT = EMU.parent
sys.path.insert(0, str(EMU / "tests"))
from usb_harness import monitor  # noqa: E402

USBIP = r"C:\Program Files\USBip\usbip.exe"
DFU = os.environ.get("DFU_UTIL_EXE") or str(ROOT / "tools/dfu-util/dfu-util-0.11-binaries/win64/dfu-util.exe")


def mon(port, cmds, wait=0.6):
    return re.sub(r"\x1b\[[0-9;]*m", "", monitor(port, cmds, wait)).encode("ascii", "replace").decode()


def present():
    ps = ("Get-PnpDevice -PresentOnly -ErrorAction SilentlyContinue | Where-Object { $_.InstanceId -match 'VID_0483&PID_A291' } "
          "| ForEach-Object { $_.Status }")
    out = subprocess.run(["pwsh", "-NoProfile", "-Command", ps], capture_output=True, text=True, timeout=60).stdout.split()
    return "OK" in out


def run(cmd, timeout):
    p = subprocess.run(cmd, capture_output=True, text=True, timeout=timeout)
    return p.returncode, (p.stdout + p.stderr).strip()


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
    ap.add_argument("--mon", type=int, default=4475)
    ap.add_argument("--usbip", type=int, default=3270)
    ap.add_argument("--extra", action="append", default=[], help="extra monitor commands after boot.resc")
    a = ap.parse_args()
    work = EMU / "logs/update_replay_win"
    shutil.rmtree(work, ignore_errors=True)
    work.mkdir(parents=True)
    for f in ("extflash.bin", "intflash.bin", "intflash.opt", "device_uid.bin"):
        if (pathlib.Path(a.state_src) / f).exists():
            shutil.copy(pathlib.Path(a.state_src) / f, work / f)
    r = ROOT.as_posix()
    (work / "replay.resc").write_text("\n".join([
        f"$root?=@{r}", f"$state?=@{work.as_posix()}", f"logFile @{work.as_posix()}/renode.log true",
        f"include @{r}/emu/boot.resc",
        'cpu AddHook 0x08007F04 "self.ErrorLog(\'SLOTCHECK r0=0x%X\' % self.GetRegister(0).RawValue)"',
        f'emulation CreateUSBIPServer {a.usbip} "usb"', "host.usb Register sysbus.usb1", "board PlugUsb"] + a.extra + ["start", ""]))
    t0 = time.time()
    T = lambda: f"[{time.time() - t0:5.0f}s]"
    port = None
    result = "FAIL"
    with open(work / "stdout.txt", "wb") as out_f:
        proc = subprocess.Popen([a.renode, "--disable-gui", "--port", str(a.mon), str(work / "replay.resc")],
                                stdout=out_f, stderr=out_f)
        try:
            for _ in range(90):
                time.sleep(1)
                try:
                    if "ready=True" in mon(a.mon, ["usb1 UsbState"], 0.4):
                        break
                except OSError:
                    pass
            print(T(), "VM USB ready; attaching through usbip-win2")
            code, out = run([USBIP, "-t", str(a.usbip), "attach", "-r", "127.0.0.1", "-b", "1-0"], 120)
            print(T(), out)
            m = re.search(r"port (\d+)", out)
            port = m.group(1) if m else None
            for _ in range(30):
                if present():
                    break
                time.sleep(1)
            print(T(), "Windows lists 0483:A291:", present())
            print(T(), run([DFU, "-l"], 60)[1].count("Found DFU"), "DFU alt(s) listed")
            print(T(), "dfu-util write + leave (like the website)...")
            code, out = run([DFU, "-a", "0", "-s", f"{a.addr}:leave", "-D", a.image], 900)
            print(T(), "dfu-util exit", code, "|", " / ".join(l for l in out.splitlines()[-4:]))
            # Watch the device go away and come back.
            seen_gone = False
            back = False
            for _ in range(120):
                p = present()
                if not p and not seen_gone:
                    seen_gone = True
                    print(T(), "Windows: calculator disconnected")
                if p and seen_gone:
                    back = True
                    print(T(), "Windows: calculator connected again")
                    break
                time.sleep(1)
            listing = run([DFU, "-l"], 60)[1] if back else ""
            for l in listing.splitlines():
                if "Found DFU" in l:
                    print(T(), l.strip())
            both = "@Flash/0x90" in listing and "@SRAM/0x24000000" in listing
            out = mon(a.mon, ["cpu PC", f"lcd SaveScreenshot @{work.as_posix()}/after.png"])
            pcs = [l.strip() for l in out.splitlines() if l.strip().startswith("0x")]
            checks = (work / "renode.log").read_text(errors="replace").count("SLOTCHECK")
            print(T(), "slot checks:", checks, "PC:", pcs)
            result = "PASS" if (seen_gone and back and both) else "FAIL"
            print("RESULT:", result, f"(gone={seen_gone}, back={back}, dfu-util lists both alts={both})")
        finally:
            if port:
                print(run([USBIP, "detach", "-p", port], 60)[1])
            try:
                mon(a.mon, ["quit"])
            except OSError:
                pass
            try:
                proc.wait(20)
            except subprocess.TimeoutExpired:
                proc.kill()
    return 0 if result == "PASS" else 1


if __name__ == "__main__":
    sys.exit(main())
