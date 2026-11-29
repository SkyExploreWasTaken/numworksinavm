"""Measures how long Windows takes to see the emulated calculator again after it resets itself.

Boots a copy of a state on separate ports (monitor 4485, USB/IP 3280), attaches it with
usbip-win2, triggers SYSRESETREQ, and timestamps: reset, USB/IP connection dropped (Renode
log), device ready again (Renode log), Windows lists VID_0483&PID_A291 again.
  python tests/reset_reattach_timing.py --state-src <folder> [--watcher]
--watcher runs tests/../usb_reattach_watcher.py for the test port during the measurement.
"""
import argparse, os, pathlib, re, shutil, subprocess, sys, time

EMU = pathlib.Path(__file__).resolve().parent.parent
ROOT = EMU.parent
sys.path.insert(0, str(EMU / "tests"))
from usb_harness import monitor  # noqa: E402

USBIP = r"C:\Program Files\USBip\usbip.exe"
RENODE = (
    pathlib.Path(os.environ["RENODE_DIR"]) / "renode.exe"
    if os.environ.get("RENODE_DIR")
    else ROOT / "tools/renode/renode_1.17.1-portable/renode.exe"
)
DFU = os.environ.get("DFU_UTIL_EXE") or str(ROOT / "tools/dfu-util/dfu-util-0.11-binaries/win64/dfu-util.exe")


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
    if not RENODE.exists():
        raise FileNotFoundError(f"Renode not found at {RENODE} (set RENODE_DIR to override)")
    work = EMU / "logs/reset_timing"
    shutil.rmtree(work, ignore_errors=True)
    work.mkdir(parents=True)
    for f in ("extflash.bin", "intflash.bin", "intflash.opt", "device_uid.bin"):
        if (pathlib.Path(a.state_src) / f).exists():
            shutil.copy(pathlib.Path(a.state_src) / f, work / f)
    r = ROOT.as_posix()
    (work / "t.resc").write_text("\n".join([
        f"$root?=@{r}", f"$state?=@{work.as_posix()}", f"logFile @{work.as_posix()}/renode.log true",
        f"include @{r}/emu/boot.resc", "logLevel 1 usb1",
        f'emulation CreateUSBIPServer {a.usbip} "usb"', "host.usb Register sysbus.usb1", "board PlugUsb", "start", ""]))
    watcher = None
    port = None
    ok = False
    with open(work / "stdout.txt", "wb") as out_f:
        renode = subprocess.Popen([str(RENODE), "--disable-gui", "--port", str(a.mon), str(work / "t.resc")],
                                  stdout=out_f, stderr=out_f)
        try:
            usb_ready = False
            for _ in range(90):
                time.sleep(1)
                try:
                    if "ready=True" in mon(a.mon, ["usb1 UsbState"], 0.3):
                        usb_ready = True
                        break
                except OSError:
                    pass
            out = subprocess.run([USBIP, "-t", str(a.usbip), "attach", "-r", "127.0.0.1", "-b", "1-0"], capture_output=True, text=True, timeout=120).stdout
            m = re.search(r"port (\d+)", out)
            port = m.group(1) if m else None
            print("attached:", out.strip())
            initial_pnp = False
            for _ in range(60):
                if present():
                    initial_pnp = True
                    break
                time.sleep(0.5)
            if a.watcher:
                watcher = subprocess.Popen([
                    sys.executable, str(EMU / "usb_reattach_watcher.py"),
                    "--port", str(a.usbip), "--monitor", str(a.mon), "--log", str(work / "watcher.log"),
                ])
            reset_reattached = []
            for n in range(a.resets):
                time.sleep(3)
                t0 = time.time()
                mon(a.mon, ["sysbus WriteDoubleWord 0xE000ED0C 0x05FA0004"], 0.2)
                # Sample present() every 0.25 s for the first 5 s (without running dfu-util -l
                # on every tick) so sub-second re-attaches are caught and timed accurately.
                saw_drop = False
                saw_back = False
                saw_alt0_after_5s = False
                while time.time() - t0 < 20:
                    tick_start = time.time()
                    elapsed = tick_start - t0
                    pnp = present()
                    alt0 = None
                    if not pnp:
                        saw_drop = True
                    elif saw_drop or elapsed >= 5.0:
                        o = subprocess.run([DFU, "-l"], capture_output=True, text=True, timeout=30).stdout
                        alt0 = re.search(r'alt=0, name="([^"]*)"', o)
                        if not alt0:
                            saw_drop = True
                        elif saw_drop:
                            saw_back = True
                        elif elapsed >= 5.0 and alt0.group(1):
                            saw_alt0_after_5s = True
                    alt0_str = alt0.group(1) if alt0 else ("(skipped)" if elapsed < 5.0 and not saw_drop else None)
                    print(f"  +{time.time() - t0:4.2f} s  pnp={pnp}  dfu alt0={alt0_str}")
                    if saw_back or saw_alt0_after_5s:
                        break
                    interval = 0.25 if elapsed < 5.0 else 0.5
                    time.sleep(max(0.0, interval - (time.time() - tick_start)))
                reset_reattached.append(saw_back or saw_alt0_after_5s)
            log = (work / "renode.log").read_text(errors="replace")
            left_count = 0
            ready_count = 0
            for l in log.splitlines():
                if "left the bus" in l:
                    left_count += 1
                    print("  renode:", l.strip()[:160])
                elif "ready for the host" in l:
                    ready_count += 1
                    print("  renode:", l.strip()[:160])
            reattached_ok = sum(1 for r_ok in reset_reattached if r_ok)
            ok = (
                usb_ready
                and initial_pnp
                and left_count >= a.resets
                and ready_count >= a.resets + 1
                and reattached_ok == a.resets
            )
            print(
                f"RESULT: {'PASS' if ok else 'FAIL'} "
                f"(usb_ready={usb_ready}, initial_pnp={initial_pnp}, "
                f"reattached={reattached_ok}/{a.resets}, left_bus={left_count}, ready_host={ready_count})"
            )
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
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
