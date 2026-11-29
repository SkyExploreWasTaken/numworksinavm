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
            raise ConnectionError("front-end closed")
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


def need_arg(steps, i, step_name):
    if i >= len(steps):
        raise SystemExit(f"step '{step_name}' is missing an argument")
    return steps[i], i + 1


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--frontend", type=int, default=4444)
    ap.add_argument("--monitor", type=int, default=4445)
    ap.add_argument("steps", nargs="*")
    a = ap.parse_args()
    deadline = time.time() + 90
    s = None
    while True:
        try:
            s = socket.create_connection(("127.0.0.1", a.frontend), timeout=10)
            break
        except OSError:
            if time.time() > deadline:
                sys.exit("front-end not reachable")
            time.sleep(0.5)

    with s:
        steps = list(a.steps)
        i = 0
        while i < len(steps):
            st = steps[i]
            i += 1
            if st == "wait":
                arg, i = need_arg(steps, i, st)
                time.sleep(float(arg))
            elif st == "key":
                k, i = need_arg(steps, i, st)
                ms = 100
                if i < len(steps) and steps[i].isdigit():
                    ms = int(steps[i])
                    i += 1
                s.sendall(f"K {k} 1\n".encode())
                time.sleep(ms / 1000.0)
                s.sendall(f"K {k} 0\n".encode())
            elif st == "frame":
                t0 = time.time()
                s.sendall(b"F\n")
                h = recv_exact(s, 5)
                tag = h[0:1]
                if tag == b"F":
                    recv_exact(s, W * H * 3)
                elif tag != b"U":
                    raise SystemExit(f"unexpected frame reply header: {h!r}")
                print(f"frame ({chr(h[0])}) version={int.from_bytes(h[1:], 'little')} in {1000 * (time.time() - t0):.1f} ms")
            elif st == "shot":
                path, i = need_arg(steps, i, st)
                print(monitor(a.monitor, "lcd SaveScreenshot @" + path.replace("\\", "/"))[-200:].strip())
            elif st == "mon":
                cmd, i = need_arg(steps, i, st)
                print(monitor(a.monitor, cmd)[-400:].strip())
            else:
                raise SystemExit(f"unknown step: {st!r}")


if __name__ == "__main__":
    main()
