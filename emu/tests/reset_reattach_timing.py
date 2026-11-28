"""Measures how long Windows takes to see the emulated calculator again after it resets itself.

Boots a copy of a state on separate ports (monitor 4485, USB/IP 3280), attaches it with
usbip-win2, triggers SYSRESETREQ, and timestamps: reset, USB/IP connection dropped (Renode
log), device ready again (Renode log), Windows lists VID_0483&PID_A291 again.
  python tests/reset_reattach_timing.py --state-src <folder> [--watcher]
--watcher runs tests/../usb_reattach_watcher.py for the test port during the measurement.
"""
import argparse, pathlib, re, shutil, subprocess, sys, time

EMU = pathlib.Path(__file__).resolve().parent.parent
ROOT = EMU.parent
sys.path.insert(0, str(EMU / "tests"))
from usb_harness import monitor  # noqa: E402

USBIP = r"C:\Program Files\USBip\usbip.exe"


def mon(port, cmds, wait=0.5):
    return re.sub(r"\x1b\[[0-9;]*m", "", monitor(port, cmds, wait)).encode("ascii", "replace").decode()


def present():
    ps = ("@(Get-PnpDevice -PresentOnly -ErrorAction SilentlyContinue | Where-Object { $_.InstanceId -match 'VID_0483&PID_A291' -and $_.Status -eq 'OK' }).Count")
    out = subprocess.run(["pwsh", "-NoProfile", "-Command", ps], capture_output=True, text=True, timeout=60).stdout.strip()
    return out not in ("", "0")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--state-src", required=True)
    ap.add_argument("--mon", type=int, default=4485)
    ap.add_argument("--usbip", type=int, default=3280)
    ap.add_argument("--watcher", action="store_true")
    ap.add_argument("--resets", type=int, default=2)
    a = ap.parse_args()
    work = EMU / "logs/reset_timing"
    shutil.rmtree(work, ignore_errors=True)
    work.mkdir(parents=True)
    for f in ("extflash.bin", "intflash.bin", "intflash.opt"):
        if (pathlib.Path(a.state_src) / f).exists():
            shutil.copy(pathlib.Path(a.state_src) / f, work / f)
    r = ROOT.as_posix()
    (work / "t.resc").write_text("\n".join([
        f"$root?=@{r}", f"$state?=@{work.as_posix()}", f"logFile @{work.as_posix()}/renode.log true",
        f"include @{r}/emu/boot.resc", "logLevel 1 usb1",
        f'emulation CreateUSBIPServer {a.usbip} "usb"', "host.usb Register sysbus.usb1", "board PlugUsb", "start", ""]))
    renode = subprocess.Popen([str(ROOT / "tools/renode/renode_1.17.1-portable/renode.exe"), "--disable-gui", "--port", str(a.mon), str(work / "t.resc")],
                              stdout=open(work / "stdout.txt", "wb"), stderr=subprocess.STDOUT)
    watcher = None
    port = None
    try:
        for _ in range(90):
            time.sleep(1)
            try:
                if "ready=True" in mon(a.mon, ["usb1 UsbState"], 0.3):
                    break
            except OSError:
                pass
        out = subprocess.run([USBIP, "-t", str(a.usbip), "attach", "-r", "127.0.0.1", "-b", "1-0"], capture_output=True, text=True, timeout=120).stdout
        m = re.search(r"port (\d+)", out)
        port = m.group(1) if m else None
        print("attached:", out.strip())
        while not present():
            time.sleep(0.5)
        if a.watcher:
            watcher = subprocess.Popen([sys.executable, str(EMU / "usb_reattach_watcher.py"), "--port", str(a.usbip), "--log", str(work / "watcher.log")])
        for n in range(a.resets):
            time.sleep(3)
            t0 = time.time()
            mon(a.mon, ["sysbus WriteDoubleWord 0xE000ED0C 0x05FA0004"], 0.2)
            # What Windows/dfu-util see, once per second for 20 s after the reset.
            dfu = str(ROOT / "tools/dfu-util/dfu-util-0.11-binaries/win64/dfu-util.exe")
            while time.time() - t0 < 20:
                o = subprocess.run([dfu, "-l"], capture_output=True, text=True, timeout=30).stdout
                alt0 = re.search(r'alt=0, name="([^"]*)"', o)
                print(f"  +{time.time() - t0:4.1f} s  pnp={present()}  dfu alt0={alt0.group(1) if alt0 else None}")
                time.sleep(0.5)
        log = (work / "renode.log").read_text(errors="replace")
        for l in log.splitlines():
            if "left the bus" in l or "ready for the host" in l:
                print("  renode:", l.strip()[:160])
    finally:
        if watcher:
            watcher.terminate()
        if port:
            subprocess.run([USBIP, "detach", "-p", port], capture_output=True, timeout=60)
        else:
            # the watcher may have re-attached on another port
            o = subprocess.run([USBIP, "port"], capture_output=True, text=True, timeout=60).stdout
            for m in re.finditer(r"Port (\d+):[^\n]*\n(?:[^\n]*\n){0,1}\s*-> usbip://127\.0\.0\.1:%d/" % a.usbip, o):
                subprocess.run([USBIP, "detach", "-p", m.group(1)], capture_output=True, timeout=60)
        o = subprocess.run([USBIP, "port"], capture_output=True, text=True, timeout=60).stdout
        for m in re.finditer(r"Port (\d+):", o):
            blk = o[m.start(): o.find("Port", m.end()) if o.find("Port", m.end()) > 0 else len(o)]
            if f":{a.usbip}/" in blk:
                subprocess.run([USBIP, "detach", "-p", m.group(1)], capture_output=True, timeout=60)
        try:
            mon(a.mon, ["quit"])
        except OSError:
            pass
        try:
            renode.wait(20)
        except subprocess.TimeoutExpired:
            renode.kill()


if __name__ == "__main__":
    main()
