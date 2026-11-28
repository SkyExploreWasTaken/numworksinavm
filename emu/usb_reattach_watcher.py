"""Re-attaches the emulated calculator to Windows as soon as it is back after a reset.

When the calculator resets itself (end of an update, bootloader update, ...) the VM drops the
USB/IP connection so that Windows sees an unplug. usbip-win2 re-attaches by itself, but only
after its own retry delay (~30 s measured), which is far longer than a real calculator takes
to come back (1-2 s) and long enough for the NumWorks website to give up. This watcher notices
the drop within ~0.3 s, cancels usbip-win2's pending automatic attempts for that device and
attaches again at once; the VM holds the import request until its USB stack is up, so the
attach completes as soon as the calculator is enumerable.

  python usb_reattach_watcher.py [--port 3240] [--busid 1-0] [--log file]
Started/stopped by connect-usb.ps1 / disconnect-usb.ps1 (pid in emu/logs/usb_reattach_watcher.pid).
"""
import argparse, os, re, subprocess, sys, time

USBIP = r"C:\Program Files\USBip\usbip.exe"


def attached(port, busid):
    try:
        out = subprocess.run([USBIP, "port"], capture_output=True, text=True, timeout=20).stdout
    except subprocess.TimeoutExpired:
        return True  # unknown: do nothing this round
    return f"127.0.0.1:{port}/{busid}" in out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--port", type=int, default=3240)
    ap.add_argument("--busid", default="1-0")
    ap.add_argument("--log", default=None)
    ap.add_argument("--interval", type=float, default=0.3)
    ap.add_argument("--pidfile", default=None, help="write this process's PID here (the venv launcher has another PID)")
    a = ap.parse_args()
    if a.pidfile:
        with open(a.pidfile, "w") as f:
            f.write(str(os.getpid()))
    logf = open(a.log, "a", buffering=1) if a.log else sys.stdout

    def log(msg):
        logf.write(time.strftime("%H:%M:%S ") + msg + "\n")

    log(f"watching usbip 127.0.0.1:{a.port}/{a.busid} (pid {os.getpid()})")
    was = attached(a.port, a.busid)
    while True:
        now = attached(a.port, a.busid)
        if was and not now:
            t0 = time.time()
            log("calculator left the bus (USB/IP connection dropped): re-attaching")
            subprocess.run([USBIP, "-t", str(a.port), "attach", "-r", "127.0.0.1", "-b", a.busid, "--stop"],
                           capture_output=True, text=True, timeout=20)
            for attempt in range(1, 61):
                r = subprocess.run([USBIP, "-t", str(a.port), "attach", "-r", "127.0.0.1", "-b", a.busid, "--once"],
                                   capture_output=True, text=True, timeout=120)
                out = (r.stdout + r.stderr).strip()
                if "successfully attached" in out or attached(a.port, a.busid):
                    log(f"re-attached after {time.time() - t0:.1f} s (attempt {attempt}): {out}")
                    break
                log(f"attempt {attempt}: {out}")
                time.sleep(0.5)
            now = attached(a.port, a.busid)
        was = now
        time.sleep(a.interval)


if __name__ == "__main__":
    main()
