"""Boots the emulated N0120 headless with Renode's USB/IP server, plugs the USB cable and
runs usbip_client.py against it (no driver, no Windows device: the client speaks USB/IP).

  python tests/usb_harness.py [--fastboot] [--boot-seconds 12] [-- <usbip_client args>]
Uses its own state copy (emu/logs/usbtest) and ports (monitor 4455, USB/IP 3250).
"""
import argparse, os, pathlib, shutil, socket, subprocess, sys, time

EMU = pathlib.Path(__file__).resolve().parent.parent
ROOT = EMU.parent
RENODE = (
    pathlib.Path(os.environ["RENODE_DIR"]) / "renode.exe"
    if os.environ.get("RENODE_DIR")
    else ROOT / "tools/renode/renode_1.17.1-portable/renode.exe"
)


def monitor(port, cmds, wait=0.5):
    with socket.create_connection(("127.0.0.1", port), timeout=30) as s:
        time.sleep(0.3)
        out = b""
        for c in cmds:
            s.sendall((c + "\n").encode())
            time.sleep(wait)
        s.settimeout(1)
        try:
            while True:
                d = s.recv(65536)
                if not d:
                    break
                out += d
        except OSError:
            pass
        return out.decode(errors="replace")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--fastboot", action="store_true")
    ap.add_argument("--boot-seconds", type=float, default=12)
    ap.add_argument("--hold", default="", help="key held during reset (e.g. Six for recovery/DFU mode test)")
    ap.add_argument("--mon", type=int, default=4455)
    ap.add_argument("--usbip", type=int, default=3250)
    ap.add_argument("--debug-usb", action="store_true")
    ap.add_argument("--no-plug", action="store_true", help="leave the USB cable unplugged")
    ap.add_argument("--no-client", action="store_true", help="do not run usbip_client.py")
    ap.add_argument("--keep", action="store_true", help="leave Renode running")
    ap.add_argument("--reuse", action="store_true", help="reuse existing emu/logs/usbtest state files instead of copying fresh")
    ap.add_argument("--state-src", default=str(EMU / "state"), help="source state folder to copy from")
    ap.add_argument("client", nargs=argparse.REMAINDER)
    a = ap.parse_args()
    if not RENODE.exists():
        raise FileNotFoundError(f"Renode not found at {RENODE} (set RENODE_DIR to override)")
    state_src = pathlib.Path(a.state_src)
    work = EMU / "logs/usbtest"
    if not a.reuse:
        shutil.rmtree(work, ignore_errors=True)
    work.mkdir(parents=True, exist_ok=True)
    for f in ("extflash.bin", "intflash.bin", "intflash.opt", "device_uid.bin"):
        src = state_src / f
        if src.exists() and (not a.reuse or not (work / f).exists()):
            shutil.copy(src, work / f)
    r = ROOT.as_posix()
    lines = [f"$root?=@{r}", f"$state?=@{work.as_posix()}", f"logFile @{work.as_posix()}/renode.log true",
             f"include @{r}/emu/boot.resc"]
    if a.fastboot:
        lines.append(f"include @{r}/emu/fastboot.resc")
    if a.hold:
        lines.append(f'kbd Press "{a.hold}"')
        lines.append("board PlugUsb")
    if a.debug_usb:
        lines.append("logLevel 0 sysbus.usb1")
    lines += [f'emulation CreateUSBIPServer {a.usbip} "usb"', "host.usb Register sysbus.usb1", "start"]
    script = work / "harness.resc"
    script.write_text("\n".join(lines) + "\n")
    subprocess.run(["pwsh", "-NoProfile", "-File", str(EMU / "build_peripherals.ps1")], check=True, capture_output=True)
    rc = 1
    with open(work / "stdout.txt", "wb") as out_f:
        proc = subprocess.Popen([str(RENODE), "--disable-gui", "--port", str(a.mon), str(script)],
                                stdout=out_f, stderr=out_f)
        try:
            time.sleep(a.boot_seconds)
            if not a.hold and not a.no_plug:
                print(monitor(a.mon, ["board PlugUsb"]).splitlines()[-1:])
                time.sleep(3)
            monitor(a.mon, ["lcd SaveScreenshot @" + (EMU / "screens/usb_harness.png").as_posix()])
            rc = 0 if a.no_client else subprocess.run([sys.executable, str(EMU / "usbip_client.py"), "--port", str(a.usbip)] + [x for x in a.client if x != "--"],
                                timeout=300).returncode
        finally:
            if a.keep:
                print("Renode left running, monitor port", a.mon)
            else:
                try:
                    monitor(a.mon, ["quit"])
                except OSError:
                    pass
                try:
                    proc.wait(15)
                except subprocess.TimeoutExpired:
                    proc.kill()
    return rc


if __name__ == "__main__":
    sys.exit(main())
