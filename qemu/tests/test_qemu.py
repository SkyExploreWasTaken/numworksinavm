"""Automated end-to-end tests for the QEMU NumWorks N0120 backend."""

from __future__ import annotations

import argparse
import os
import shutil
import socket
import subprocess
import sys
import tempfile
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
QEMU_EXE = ROOT / "qemu" / "bin" / "qemu-system-arm.exe"
USBIP_CLIENT = ROOT / "emu" / "usbip_client.py"


def _connect_frontend(port: int, timeout: float = 5.0) -> socket.socket:
    deadline = time.perf_counter() + timeout
    while time.perf_counter() < deadline:
        try:
            sock = socket.create_connection(("127.0.0.1", port), timeout=2.0)
            sock.settimeout(2.0)
            return sock
        except OSError:
            time.sleep(0.02)
    raise AssertionError(f"frontend port {port} did not open within {timeout}s")


def _recv_exact(sock: socket.socket, n: int) -> bytes:
    buf = bytearray()
    while len(buf) < n:
        chunk = sock.recv(n - len(buf))
        if not chunk:
            raise EOFError("frontend socket closed")
        buf.extend(chunk)
    return bytes(buf)


def _get_frame(sock: socket.socket) -> tuple[int, bytes]:
    sock.sendall(b"F\n")
    hdr = _recv_exact(sock, 5)
    assert hdr[0:1] == b"F", f"unexpected frame tag {hdr!r}"
    ver = int.from_bytes(hdr[1:5], "little")
    pix = _recv_exact(sock, 320 * 240 * 3)
    return ver, pix


def _get_status(sock: socket.socket) -> str:
    sock.sendall(b"S\n")
    buf = bytearray()
    while not buf.endswith(b"\n"):
        c = sock.recv(1)
        if not c:
            raise EOFError("status socket closed")
        buf.extend(c)
    return buf.decode().strip()


def _get_hw_status(sock: socket.socket) -> str:
    sock.sendall(b"H\n")
    buf = bytearray()
    while not buf.endswith(b"\n"):
        c = sock.recv(1)
        if not c:
            raise EOFError("hw status socket closed")
        buf.extend(c)
    return buf.decode().strip()


def _press_key(sock: socket.socket, name: str, hold_s: float = 0.06) -> None:
    sock.sendall(f"K {name} 1\n".encode())
    time.sleep(hold_s)
    sock.sendall(f"K {name} 0\n".encode())
    time.sleep(0.25)


def _launch_qemu(
    state_dir: Path,
    *,
    frontend_port: int = 4494,
    usbip_port: int = 0,
    usb: bool = False,
) -> subprocess.Popen[bytes]:
    state_fwd = str(state_dir).replace("\\", "/")
    mach = (
        f"n0120,state-dir={state_fwd},frontend-port={frontend_port},"
        f"usbip-port={usbip_port}"
    )
    if usb:
        mach += ",usb=on"
    return subprocess.Popen(
        [str(QEMU_EXE), "-M", mach, "-display", "none"],
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
    )


def _wait_booted(sock: socket.socket, t0: float, timeout: float = 5.0) -> tuple[float, int, bytes]:
    while time.perf_counter() - t0 < timeout:
        ver, pix = _get_frame(sock)
        if ver > 0 and any(b != 0 for b in pix):
            return time.perf_counter() - t0, ver, pix
        time.sleep(0.03)
    raise AssertionError(f"QEMU did not render a non-blank frame within {timeout}s")


def test_boot_and_speed(src_state: Path) -> None:
    with tempfile.TemporaryDirectory(prefix="qemu_boot_") as tmp:
        state_dir = Path(tmp) / "state"
        shutil.copytree(src_state, state_dir)
        t0 = time.perf_counter()
        proc = _launch_qemu(state_dir, frontend_port=4494, usbip_port=0, usb=False)
        try:
            with _connect_frontend(4494) as sock:
                boot_s, ver, _ = _wait_booted(sock, t0, timeout=5.0)
                st = _get_status(sock)
                hw = _get_hw_status(sock)
                assert "bl=15" in st, f"expected bl=15, got {st}"
                assert "led=" in hw and "bat=" in hw and "usb=" in hw, (
                    f"unexpected H status: {hw}"
                )
                assert boot_s < 5.0, f"boot too slow: {boot_s:.3f}s"
                print(f"[PASS] test_boot_and_speed: booted in {boot_s:.3f}s (ver={ver}, {st}, {hw})")
        finally:
            proc.terminate()
            proc.wait(timeout=5)


def test_keypad_and_onoff(src_state: Path) -> None:
    with tempfile.TemporaryDirectory(prefix="qemu_kbd_") as tmp:
        state_dir = Path(tmp) / "state"
        shutil.copytree(src_state, state_dir)
        t0 = time.perf_counter()
        proc = _launch_qemu(state_dir, frontend_port=4494, usbip_port=0, usb=False)
        try:
            with _connect_frontend(4494) as sock:
                _wait_booted(sock, t0)
                time.sleep(0.15)
                ver0, pix0 = _get_frame(sock)
                _press_key(sock, "OK")
                _press_key(sock, "OK")
                ver1, pix1 = _get_frame(sock)
                assert ver1 > ver0 and pix1 != pix0, "OK x2 did not update screen"

                _press_key(sock, "OnOff")
                time.sleep(0.3)
                st_susp = _get_status(sock)
                assert "on=0 sleep=1" in st_susp and "bl=0" in st_susp, (
                    f"expected suspended state, got {st_susp}"
                )

                _press_key(sock, "OnOff")
                time.sleep(0.4)
                ver2, _ = _get_frame(sock)
                st_wake = _get_status(sock)
                assert "on=1 sleep=0" in st_wake and "bl=15" in st_wake, (
                    f"expected awake state, got {st_wake}"
                )
                assert ver2 > ver1, "framebuffer did not update after wake"
                print(f"[PASS] test_keypad_and_onoff: OKx2 + OnOff suspend/wake verified ({st_wake})")
        finally:
            proc.terminate()
            proc.wait(timeout=5)


def test_usb_dfu_upload(src_state: Path) -> None:
    with tempfile.TemporaryDirectory(prefix="qemu_usb_") as tmp:
        tmp_path = Path(tmp)
        state_dir = tmp_path / "state"
        shutil.copytree(src_state, state_dir)
        upload_out = tmp_path / "upload.bin"
        t0 = time.perf_counter()
        proc = _launch_qemu(state_dir, frontend_port=4494, usbip_port=3294, usb=True)
        try:
            with _connect_frontend(4494) as sock:
                _wait_booted(sock, t0)
            time.sleep(0.5)
            res = subprocess.run(
                [
                    sys.executable,
                    str(USBIP_CLIENT),
                    "--port",
                    "3294",
                    "--dfu-status",
                    "--upload",
                    "0x90030000",
                    "8192",
                    "--out",
                    str(upload_out),
                ],
                capture_output=True,
                text=True,
                timeout=15,
            )
            assert res.returncode == 0, f"usbip_client failed: {res.stdout}\n{res.stderr}"
            uploaded = upload_out.read_bytes()
            expected = (state_dir / "extflash.bin").read_bytes()[0x30000:0x32000]
            assert uploaded == expected, "DFU upload mismatch vs extflash.bin @ 0x30000"
            print("[PASS] test_usb_dfu_upload: 8192-byte DFU upload matched extflash.bin")
        finally:
            proc.terminate()
            proc.wait(timeout=5)


def test_usb_hotplug(src_state: Path) -> None:
    with tempfile.TemporaryDirectory(prefix="qemu_hotplug_") as tmp:
        state_dir = Path(tmp) / "state"
        shutil.copytree(src_state, state_dir)
        t0 = time.perf_counter()
        proc = _launch_qemu(state_dir, frontend_port=4494, usbip_port=3294, usb=False)
        try:
            with _connect_frontend(4494) as sock:
                _wait_booted(sock, t0)

                r0 = subprocess.run(
                    [sys.executable, str(USBIP_CLIENT), "--port", "3294", "--dfu-status"],
                    capture_output=True,
                    text=True,
                    timeout=10,
                )
                assert r0.returncode != 0 and "0 device(s) exported" in r0.stdout, (
                    f"expected 0 devices before hotplug, got rc={r0.returncode} {r0.stdout}"
                )

                sock.sendall(b"U 1\n")
                time.sleep(0.6)
                r1 = subprocess.run(
                    [sys.executable, str(USBIP_CLIENT), "--port", "3294", "--dfu-status"],
                    capture_output=True,
                    text=True,
                    timeout=10,
                )
                assert r1.returncode == 0 and "1 device(s) exported" in r1.stdout, (
                    f"expected USB enumeration after U 1, got rc={r1.returncode} {r1.stdout} {r1.stderr}"
                )

                sock.sendall(b"U 0\n")
                time.sleep(0.4)
                r2 = subprocess.run(
                    [sys.executable, str(USBIP_CLIENT), "--port", "3294", "--dfu-status"],
                    capture_output=True,
                    text=True,
                    timeout=10,
                )
                assert r2.returncode != 0 and "0 device(s) exported" in r2.stdout, (
                    f"expected 0 devices after U 0, got rc={r2.returncode} {r2.stdout}"
                )
                print("[PASS] test_usb_hotplug: U 1 / U 0 hotplug attach & detach verified")
        finally:
            proc.terminate()
            proc.wait(timeout=5)


def test_dfu_leave_reboot(src_state: Path) -> None:
    sys.path.insert(0, str(ROOT / "emu"))
    import usbip_client as uc  # type: ignore

    with tempfile.TemporaryDirectory(prefix="qemu_leave_") as tmp:
        state_dir = Path(tmp) / "state"
        shutil.copytree(src_state, state_dir)
        t0 = time.perf_counter()
        proc = _launch_qemu(state_dir, frontend_port=4494, usbip_port=3294, usb=True)
        try:
            with _connect_frontend(4494) as sock:
                _wait_booted(sock, t0)
            time.sleep(0.4)
            with uc.Device("127.0.0.1", 3294, "1-1") as dev:
                dev.control_out(0x00, 9, 1, 0)
                dev.control_out(0x01, 11, 0, 0)
                dev.control_out(0x21, 1, 0, 0, b"")
                uc.dfu_getstatus(dev)
                try:
                    uc.dfu_getstatus(dev)
                except Exception:
                    pass

            time.sleep(1.5)
            with _connect_frontend(4494) as sock:
                st = _get_status(sock)
                assert "on=1 sleep=0" in st and "bl=15" in st, (
                    f"expected awake display after DFU leave reboot, got {st}"
                )
            devs = uc.devlist("127.0.0.1", 3294)
            assert len(devs) == 1 and devs[0]["vid"] == 0x0483 and devs[0]["pid"] == 0xA291, (
                f"expected 0483:a291 re-enumeration after reboot, got {devs}"
            )
            print("[PASS] test_dfu_leave_reboot: SYSRESETREQ reboot & USB re-enumeration verified")
        finally:
            proc.terminate()
            proc.wait(timeout=5)


def test_sram_storage_roundtrip(src_state: Path) -> None:
    """Verify OP_REQ_IMPORT without prior devlist and WebDFU alt=1 SRAM upload/download."""
    import struct

    sys.path.insert(0, str(ROOT / "emu"))
    import usbip_client as uc  # type: ignore

    def dfu_status(dev: object) -> tuple[int, int, int]:
        st, d = dev.control_in(0xA1, 3, 0, 0, 6)  # type: ignore[attr-defined]
        assert st == 0, f"GETSTATUS failed: {st}"
        return d[4], struct.unpack_from("<I", d, 1)[0] & 0xFFFFFF, d[0]

    def dfu_set_addr(dev: object, addr: int) -> None:
        st, _ = dev.control_out(0x21, 1, 0, 0, b"\x21" + struct.pack("<I", addr))  # type: ignore[attr-defined]
        assert st == 0, f"setAddress(0x{addr:08x}) failed: {st}"
        _, poll, _ = dfu_status(dev)
        if poll:
            time.sleep(poll / 1000.0)
        _, _, status = dfu_status(dev)
        assert status == 0, f"setAddress status={status}"

    def webdfu_upload(dev: object, addr: int, length: int, alt: int) -> bytes:
        assert dev.control_out(0x01, 11, alt, 0, b"")[0] == 0  # type: ignore[attr-defined]
        dfu_set_addr(dev, addr)
        assert dev.control_out(0x21, 6, 0, 0, b"")[0] == 0  # type: ignore[attr-defined]
        out = bytearray()
        block = 2
        while len(out) < length:
            chunk_sz = min(2048, length - len(out))
            st, d = dev.control_in(0xA1, 2, block, 0, chunk_sz)  # type: ignore[attr-defined]
            assert st == 0, f"DFU_UPLOAD alt={alt} block={block} failed: {st}"
            out.extend(d)
            if len(d) < chunk_sz:
                break
            block += 1
        assert dev.control_out(0x21, 6, 0, 0, b"")[0] == 0  # type: ignore[attr-defined]
        assert dev.control_out(0x01, 11, 0, 0, b"")[0] == 0  # type: ignore[attr-defined]
        return bytes(out)

    with tempfile.TemporaryDirectory(prefix="qemu_sram_") as tmp:
        state_dir = Path(tmp) / "state"
        shutil.copytree(src_state, state_dir)
        t0 = time.perf_counter()
        proc = _launch_qemu(state_dir, frontend_port=4494, usbip_port=3294, usb=True)
        try:
            with _connect_frontend(4494) as sock:
                _wait_booted(sock, t0)
            time.sleep(0.4)

            # Connect directly via OP_REQ_IMPORT without calling uc.devlist() first.
            with uc.Device("127.0.0.1", 3294, "1-1") as dev:
                st, desc = dev.descriptor(1, 0, 18)
                assert st == 0 and len(desc) == 18, (
                    f"first DEV_DESC without devlist failed: st={st} len={len(desc)}"
                )

                slot_info = webdfu_upload(dev, 0x24000000, 16, 1)
                magic, _, u_hdr = struct.unpack_from("<III", slot_info, 0)
                assert magic == 0xEFEEDBBA, f"unexpected SlotInfo magic: 0x{magic:08x}"

                uhdr = webdfu_upload(dev, u_hdr, 48, 0)
                vals = struct.unpack_from("<12I", uhdr, 0)
                s_idx = next(i for i, v in enumerate(vals) if 0x24000000 <= v < 0x24080000)
                storage_addr, storage_size = vals[s_idx], vals[s_idx + 1]

                storage = webdfu_upload(dev, storage_addr, storage_size + 8, 1)
                t_start = struct.unpack_from(">I", storage, 0)[0]
                t_end = struct.unpack_from(">I", storage, len(storage) - 4)[0]
                assert t_start == 0xBADD0BEE and t_end == 0xBADD0BEE, (
                    f"unexpected storage tags: 0x{t_start:08x} 0x{t_end:08x}"
                )

                assert dev.control_out(0x01, 11, 1, 0, b"")[0] == 0
                assert dev.control_out(0x21, 6, 0, 0, b"")[0] == 0
                payload = storage[4:-4]
                for off in range(0, len(payload), 2048):
                    dfu_set_addr(dev, storage_addr + 4 + off)
                    assert dev.control_out(0x21, 1, 2, 0, payload[off : off + 2048])[0] == 0
                    _, poll, _ = dfu_status(dev)
                    if poll:
                        time.sleep(poll / 1000.0)
                    _, _, status = dfu_status(dev)
                    assert status == 0, f"storage download status={status}"
                assert dev.control_out(0x21, 6, 0, 0, b"")[0] == 0
                assert dev.control_out(0x01, 11, 0, 0, b"")[0] == 0

            print("[PASS] test_sram_storage_roundtrip: OP_REQ_IMPORT & alt=1 SRAM storage roundtrip verified")
        finally:
            proc.terminate()
            proc.wait(timeout=5)


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument(
        "--state-dir",
        type=Path,
        default=ROOT / "state_26.4.0_clean",
        help="Source state directory (copied to temp dir; never modified).",
    )
    args = ap.parse_args()
    if not QEMU_EXE.is_file():
        raise SystemExit(f"QEMU binary missing at {QEMU_EXE}; run qemu\\build.ps1 first.")
    if not args.state_dir.is_dir():
        raise SystemExit(f"State directory not found: {args.state_dir}")

    test_boot_and_speed(args.state_dir)
    test_keypad_and_onoff(args.state_dir)
    test_usb_dfu_upload(args.state_dir)
    test_usb_hotplug(args.state_dir)
    test_dfu_leave_reboot(args.state_dir)
    test_sram_storage_roundtrip(args.state_dir)
    print("ALL 6 QEMU N0120 TESTS PASSED.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
