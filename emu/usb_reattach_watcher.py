"""Re-attaches the emulated calculator to Windows as soon as it is back after a reset.

When the calculator resets itself (end of an update, bootloader update, ...) the VM drops the
USB/IP connection so that Windows sees an unplug. usbip-win2 re-attaches by itself, but only
after its own retry delay (~30 s measured), which is far longer than a real calculator takes
to come back (1-2 s) and long enough for the NumWorks website to give up. This watcher notices
the drop within ~0.3 s, cancels usbip-win2's pending automatic attempts for that device and
attaches again at once; the VM holds the import request until its USB stack is up, so the
attach completes as soon as the calculator is enumerable.

  python usb_reattach_watcher.py [--port 3240] [--monitor 4445] [--busid 1-0] [--log file]
Started/stopped by connect-usb.ps1 / disconnect-usb.ps1 (pid in emu/logs/usb_reattach_watcher.pid).
"""
import argparse
import os
import re
import socket
import subprocess
import sys
import time
from pathlib import Path

DEFAULT_USBIP = r"C:\Program Files\USBip\usbip.exe"
_PROMPT_RE = re.compile(r"\((n0120|monitor)\)\s*$")
_ANSI_RE = re.compile(r"\x1b\[[0-9;?]*[A-Za-z]")


def attached(usbip_exe, port, busid):
    """Return True if target is attached, False if not, or None if status could not be queried."""
    try:
        out = subprocess.run([usbip_exe, "port"], capture_output=True, text=True, timeout=20).stdout
    except (subprocess.TimeoutExpired, OSError):
        return None
    pat = re.compile(rf"127\.0\.0\.1:{port}/{re.escape(busid)}(?:\b|$)")
    return bool(pat.search(out))


def vm_usb_plugged(monitor_port):
    """Query Renode monitor: True if UsbPlugged, False if explicitly unplugged, None if unreachable."""
    s = None
    for _ in range(3):
        try:
            s = socket.create_connection(("127.0.0.1", monitor_port), timeout=2.0)
            break
        except OSError:
            time.sleep(0.25)
    if s is None:
        return None
    try:
        s.settimeout(0.3)
        try:
            s.recv(65536)
        except OSError:
            pass
        s.sendall(b"board UsbPlugged\n")
        buf = bytearray()
        deadline = time.time() + 2.5
        while time.time() < deadline:
            try:
                d = s.recv(65536)
            except OSError:
                text = _ANSI_RE.sub("", buf.decode("ascii", errors="replace"))
                if _PROMPT_RE.search(text):
                    break
                continue
            if not d:
                break
            buf += d
            text = _ANSI_RE.sub("", buf.decode("ascii", errors="replace"))
            if _PROMPT_RE.search(text):
                break
        text = _ANSI_RE.sub("", buf.decode("ascii", errors="replace"))
        tail = text.split("UsbPlugged", 1)[-1]
        if "False" in tail:
            return False
        if "True" in tail:
            return True
        return None
    except OSError:
        return None
    finally:
        try:
            s.close()
        except OSError:
            pass


def vm_usb_plugged_qemu(frontend_port):
    """Query QEMU LCD frontend (H command): True if usb=1, False if usb=0, None if unreachable."""
    s = None
    try:
        s = socket.create_connection(("127.0.0.1", frontend_port), timeout=2.0)
        s.settimeout(2.0)
        s.sendall(b"H\n")
        buf = bytearray()
        while not buf.endswith(b"\n"):
            c = s.recv(1)
            if not c:
                return None
            buf += c
        line = buf.decode("ascii", errors="replace")
        if "usb=1" in line:
            return True
        if "usb=0" in line:
            return False
        return None
    except OSError:
        return None
    finally:
        if s is not None:
            try:
                s.close()
            except OSError:
                pass


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--port", type=int, default=3240)
    ap.add_argument("--monitor", type=int, default=4445)
    ap.add_argument("--frontend", type=int, default=4444)
    ap.add_argument("--qemu", action="store_true")
    ap.add_argument("--busid", default="1-0")
    ap.add_argument("--usbip", default=DEFAULT_USBIP)
    ap.add_argument("--log", default=None)
    ap.add_argument("--interval", type=float, default=0.3)
    ap.add_argument("--pidfile", default=None, help="write this process's PID here (the venv launcher has another PID)")
    a = ap.parse_args()

    if a.pidfile:
        Path(a.pidfile).write_text(str(os.getpid()))
    logf = open(a.log, "a", buffering=1) if a.log else sys.stdout

    def log(msg):
        logf.write(time.strftime("%H:%M:%S ") + msg + "\n")

    def check_plugged():
        return vm_usb_plugged_qemu(a.frontend) if a.qemu else vm_usb_plugged(a.monitor)

    try:
        log(f"watching usbip 127.0.0.1:{a.port}/{a.busid} (pid {os.getpid()}, {'frontend ' + str(a.frontend) if a.qemu else 'monitor ' + str(a.monitor)})")
        was = attached(a.usbip, a.port, a.busid)
        last_mon_check = time.time()
        mon_down_count = 0

        while True:
            now = attached(a.usbip, a.port, a.busid)
            if now is None:
                time.sleep(a.interval)
                continue

            if was is None:
                # Startup saw a timeout; initialize once we get a definitive reading.
                was = now

            if was and not now:
                plugged = check_plugged()
                if plugged is None:
                    log("Renode monitor unreachable after USB drop; exiting cleanly")
                    return
                if plugged is False:
                    log("virtual USB cable unplugged (board UsbPlugged=False); exiting cleanly")
                    return

                t0 = time.time()
                log("calculator left the bus (USB/IP connection dropped): re-attaching")
                try:
                    subprocess.run(
                        [a.usbip, "-t", str(a.port), "attach", "-r", "127.0.0.1", "-b", a.busid, "--stop"],
                        capture_output=True, text=True, timeout=20,
                    )
                except (subprocess.TimeoutExpired, OSError) as e:
                    log(f"--stop failed: {e}")

                for attempt in range(1, 61):
                    plugged_now = check_plugged()
                    if plugged_now is None:
                        log("Renode monitor gone during re-attach; exiting cleanly")
                        return
                    if plugged_now is False:
                        log("virtual USB cable unplugged during re-attach; exiting cleanly")
                        return
                    try:
                        r = subprocess.run(
                            [a.usbip, "-t", str(a.port), "attach", "-r", "127.0.0.1", "-b", a.busid, "--once"],
                            capture_output=True, text=True, timeout=120,
                        )
                        out = (r.stdout + r.stderr).strip()
                    except (subprocess.TimeoutExpired, OSError) as e:
                        out = str(e)
                    if "successfully attached" in out or attached(a.usbip, a.port, a.busid) is True:
                        log(f"re-attached after {time.time() - t0:.1f} s (attempt {attempt}): {out}")
                        break
                    log(f"attempt {attempt}: {out}")
                    time.sleep(0.5)
                checked = attached(a.usbip, a.port, a.busid)
                if checked is not None:
                    now = checked
                last_mon_check = time.time()
                mon_down_count = 0

            elif time.time() - last_mon_check >= 5.0:
                last_mon_check = time.time()
                plugged = check_plugged()
                if plugged is False:
                    log("virtual USB cable unplugged (board UsbPlugged=False); exiting cleanly")
                    return
                if plugged is None:
                    mon_down_count += 1
                    if mon_down_count >= 3:
                        log("Renode monitor unreachable; exiting cleanly")
                        return
                else:
                    mon_down_count = 0

            was = now
            time.sleep(a.interval)
    finally:
        if a.pidfile:
            try:
                p = Path(a.pidfile)
                if p.exists() and p.read_text().strip() == str(os.getpid()):
                    p.unlink()
            except OSError:
                pass
        if a.log:
            try:
                logf.close()
            except OSError:
                pass


if __name__ == "__main__":
    main()
