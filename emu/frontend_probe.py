"""Headless check of a running session: fetch frames, send keys, query the monitor.

  python frontend_probe.py [--frontend 4444] [--monitor 4445] steps...
Steps: wait <s> | key <Key> [ms] | shot <path> | frame | mon <command>
"""
import argparse
import socket
import sys
import time

W, H = 320, 240


def recv_exact(s, n):
    b = bytearray()
    while len(b) < n:
        c = s.recv(n - len(b))
        if not c:
            raise ConnectionError
        b += c
    return bytes(b)


def monitor(port, cmd):
    with socket.create_connection(("127.0.0.1", port), timeout=30) as m:
        time.sleep(0.3)
        m.sendall((cmd + "\n").encode())
        time.sleep(1.0)
        m.settimeout(1)
        out = b""
        try:
            while True:
                d = m.recv(65536)
                if not d:
                    break
                out += d
        except OSError:
            pass
        return out.decode(errors="replace")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--frontend", type=int, default=4444)
    ap.add_argument("--monitor", type=int, default=4445)
    ap.add_argument("steps", nargs="*")
    a = ap.parse_args()
    deadline = time.time() + 90
    while True:
        try:
            s = socket.create_connection(("127.0.0.1", a.frontend), timeout=10)
            break
        except OSError:
            if time.time() > deadline:
                sys.exit("front-end not reachable")
            time.sleep(0.5)
    steps = list(a.steps)
    i = 0
    while i < len(steps):
        st = steps[i]; i += 1
        if st == "wait":
            time.sleep(float(steps[i])); i += 1
        elif st == "key":
            k = steps[i]; i += 1
            ms = 100
            if i < len(steps) and steps[i].isdigit():
                ms = int(steps[i]); i += 1
            s.sendall(f"K {k} 1\n".encode()); time.sleep(ms / 1000); s.sendall(f"K {k} 0\n".encode())
        elif st == "frame":
            t0 = time.time(); s.sendall(b"F\n"); h = recv_exact(s, 5); recv_exact(s, W * H * 3)
            print(f"frame version={int.from_bytes(h[1:], 'little')} in {1000 * (time.time() - t0):.1f} ms")
        elif st == "shot":
            print(monitor(a.monitor, "lcd SaveScreenshot @" + steps[i].replace("\\", "/"))[-200:].strip()); i += 1
        elif st == "mon":
            print(monitor(a.monitor, steps[i])[-400:].strip()); i += 1


if __name__ == "__main__":
    main()
