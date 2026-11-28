"""Minimal user-space USB/IP client (no drivers) to talk to Renode's USB/IP server.

Enumerates the emulated calculator's USB device and runs control transfers, so the
firmware's USB stack can be tested without exposing a device to Windows.

  python usbip_client.py [--host 127.0.0.1] [--port 3240] [--dfu-status]
"""
import argparse
import socket
import struct
import sys

VERSION = 0x0111


def recv_exact(s, n):
    b = bytearray()
    while len(b) < n:
        c = s.recv(n - len(b))
        if not c:
            raise ConnectionError("USB/IP server closed the connection")
        b += c
    return bytes(b)


def parse_device(raw):
    path = raw[0:256].split(b"\0", 1)[0].decode()
    busid = raw[256:288].split(b"\0", 1)[0].decode()
    busnum, devnum, speed, vid, pid, bcd, dcls, dsub, dproto, cfg, ncfg, nif = struct.unpack(">IIIHHHBBBBBB", raw[288:312])
    return dict(path=path, busid=busid, busnum=busnum, devnum=devnum, speed=speed, vid=vid, pid=pid,
                bcdDevice=bcd, cls=dcls, subcls=dsub, proto=dproto, config=cfg, nconfigs=ncfg, ninterfaces=nif)


def devlist(host, port):
    with socket.create_connection((host, port), timeout=10) as s:
        s.sendall(struct.pack(">HHI", VERSION, 0x8005, 0))
        ver, code, status, n = struct.unpack(">HHII", recv_exact(s, 12))
        devs = []
        for _ in range(n):
            d = parse_device(recv_exact(s, 312))
            d["interfaces"] = [struct.unpack(">BBBx", recv_exact(s, 4)) for _ in range(d["ninterfaces"])]
            devs.append(d)
        return devs


class Device:
    def __init__(self, host, port, busid):
        self.s = socket.create_connection((host, port), timeout=10)
        self.s.sendall(struct.pack(">HHI", VERSION, 0x8003, 0) + busid.encode().ljust(32, b"\0"))
        ver, code, status = struct.unpack(">HHI", recv_exact(self.s, 8))
        if status != 0:
            raise RuntimeError(f"import failed, status {status}")
        self.info = parse_device(recv_exact(self.s, 312))
        self.devid = (self.info["busnum"] << 16) | self.info["devnum"]
        self.seq = 0

    def submit(self, ep, direction_in, setup=b"\0" * 8, data=b"", length=0):
        self.seq += 1
        buflen = length if direction_in else len(data)
        hdr = struct.pack(">IIIII", 1, self.seq, self.devid, 1 if direction_in else 0, ep)
        hdr += struct.pack(">IIIII", 0, buflen, 0, 0, 0) + setup
        self.s.sendall(hdr + (b"" if direction_in else data))
        rep = recv_exact(self.s, 48)
        cmd, seq, devid, direction, rep_ep, status, actual = struct.unpack(">IIIIIiI", rep[:28])
        payload = recv_exact(self.s, actual) if direction_in and actual else b""
        return status, payload

    def control_in(self, bmRequestType, bRequest, wValue, wIndex, wLength):
        setup = struct.pack("<BBHHH", bmRequestType, bRequest, wValue, wIndex, wLength)
        return self.submit(0, True, setup, length=wLength)

    def control_out(self, bmRequestType, bRequest, wValue, wIndex, data=b""):
        setup = struct.pack("<BBHHH", bmRequestType, bRequest, wValue, wIndex, len(data))
        return self.submit(0, False, setup, data=data)

    def descriptor(self, dtype, index=0, length=255, lang=0):
        return self.control_in(0x80, 6, (dtype << 8) | index, lang, length)

    def string(self, index, lang=0x0409):
        if index == 0:
            return None
        # Renode's USB/IP server waits for exactly wLength bytes (no short-packet end), so
        # ask for the 2-byte header first, then for bLength.
        st, h = self.descriptor(3, index, 2, lang)
        if st != 0 or len(h) < 2:
            return f"<error {st}>"
        st, d = self.descriptor(3, index, h[0], lang)
        return d[2:].decode("utf-16-le", errors="replace") if st == 0 and len(d) >= 2 else f"<error {st}>"


def dump_config(dev, cfg):
    total = struct.unpack("<H", cfg[2:4])[0]
    i = 0
    while i < len(cfg):
        blen, btype = cfg[i], cfg[i + 1]
        d = cfg[i:i + blen]
        if btype == 2:
            print(f"  CONFIG total={total} interfaces={d[4]} value={d[5]} attrs=0x{d[7]:02X} maxpower={d[8] * 2}mA")
        elif btype == 4:
            print(f"  INTERFACE {d[2]} alt {d[3]} eps={d[4]} class={d[5]:02X}/{d[6]:02X}/{d[7]:02X} name={dev.string(d[8])!r}")
        elif btype == 5:
            print(f"    ENDPOINT 0x{d[2]:02X} attrs={d[3]} maxpacket={struct.unpack('<H', d[4:6])[0]}")
        elif btype == 0x21:
            attrs, detach, xfer = d[2], struct.unpack("<H", d[3:5])[0], struct.unpack("<H", d[5:7])[0]
            ver = struct.unpack("<H", d[7:9])[0] if blen >= 9 else 0
            print(f"    DFU FUNCTIONAL attrs=0x{attrs:02X} detach={detach}ms transfer={xfer} bcdDFU=0x{ver:04X}")
        else:
            print(f"  descriptor type 0x{btype:02X} len {blen}: {d.hex(' ')}")
        if blen == 0:
            break
        i += blen


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--host", default="127.0.0.1")
    ap.add_argument("--port", type=int, default=3240)
    ap.add_argument("--dfu-status", action="store_true")
    ap.add_argument("--upload", nargs=2, metavar=("ADDR", "LEN"), help="DfuSe upload (read) from alt 0, e.g. 0x90030000 4096")
    ap.add_argument("--out", default=None, help="file to write the uploaded bytes to")
    ap.add_argument("--download", nargs=2, metavar=("ADDR", "FILE"), help="DfuSe download (erase + write) to alt 0, e.g. 0x907E0000 pattern.bin")
    a = ap.parse_args()
    devs = devlist(a.host, a.port)
    print(f"{len(devs)} device(s) exported")
    for d in devs:
        print(f"  busid={d['busid']} {d['vid']:04x}:{d['pid']:04x} bcdDevice={d['bcdDevice']:04x} speed={d['speed']} "
              f"class={d['cls']:02X} configs={d['nconfigs']} interfaces={d['interfaces']}")
    if not devs:
        return 1
    dev = Device(a.host, a.port, devs[0]["busid"])
    st, dd = dev.descriptor(1, 0, 18)
    print(f"DEVICE descriptor status={st}: {dd.hex(' ')}")
    if len(dd) >= 18:
        bcdusb, cls, sub, proto, mps, vid, pid, bcd, imf, ipr, isn, ncfg = struct.unpack("<HBBBBHHHBBBB", dd[2:18])
        print(f"  USB {bcdusb:04x} class {cls:02X}/{sub:02X}/{proto:02X} ep0 {mps} VID:PID {vid:04x}:{pid:04x} bcdDevice {bcd:04x}")
        print(f"  manufacturer={dev.string(imf)!r} product={dev.string(ipr)!r} serial={dev.string(isn)!r} configs={ncfg}")
    st, cfg = dev.descriptor(2, 0, 9)
    if st == 0 and len(cfg) >= 4:
        total = struct.unpack("<H", cfg[2:4])[0]
        st, cfg = dev.descriptor(2, 0, total)
        print(f"CONFIGURATION descriptor status={st} ({len(cfg)} bytes)")
        dump_config(dev, cfg)
    st, bos = dev.descriptor(0x0F, 0, 5)
    if st == 0 and len(bos) >= 4:
        st, bos = dev.descriptor(0x0F, 0, struct.unpack("<H", bos[2:4])[0])
    print(f"BOS descriptor status={st} ({len(bos)} bytes): {bos.hex(' ')}")
    i = 5
    while i + 3 <= len(bos):
        blen = bos[i]
        if blen >= 24 and bos[i + 2] == 5:  # platform capability
            uuid = bos[i + 4:i + 20]
            if uuid.hex() == "38b60834a909a0478bfda0768815b665":
                ver, vendor_code, landing = struct.unpack("<HBB", bos[i + 20:i + 24])
                st2, url = dev.control_in(0xC0, vendor_code, landing, 2, 255)  # WebUSB GET_URL
                scheme = {0: "http://", 1: "https://"}.get(url[2] if len(url) > 2 else -1, "")
                print(f"  WebUSB bcdVersion={ver:04x} bVendorCode={vendor_code} iLandingPage={landing} "
                      f"url={scheme + url[3:].decode(errors='replace') if st2 == 0 and len(url) > 3 else f'<status {st2}>'}")
        if blen == 0:
            break
        i += blen
    st, ds = dev.control_in(0x80, 0, 0, 0, 2)
    print(f"Device status: status={st} {ds.hex(' ')}")
    if a.dfu_status:
        print("SET_CONFIGURATION 1 ->", dev.control_out(0x00, 9, 1, 0)[0])
        st, s = dev.control_in(0xA1, 3, 0, 0, 6)  # DFU_GETSTATUS
        print(f"DFU_GETSTATUS status={st}: {s.hex(' ')}")
    if a.download:
        addr, data = int(a.download[0], 0), open(a.download[1], "rb").read()
        dfuse_download(dev, addr, data)
        print(f"DfuSe download 0x{addr:08X} +{len(data)}: done")
    if a.upload:
        addr, length = int(a.upload[0], 0), int(a.upload[1], 0)
        data = dfuse_upload(dev, addr, length)
        print(f"DfuSe upload 0x{addr:08X} +{length}: got {len(data)} bytes, first 16: {data[:16].hex(' ')}")
        if a.out:
            open(a.out, "wb").write(data)
    return 0


def dfu_getstatus(dev):
    st, s = dev.control_in(0xA1, 3, 0, 0, 6)
    return s[0], s[4]  # bStatus, bState


def dfuse_upload(dev, addr, length, block=2048):
    block = int(__import__("os").environ.get("DFU_BLOCK", block))
    """DfuSe read: set the address pointer (DNLOAD block 0, cmd 0x21), then UPLOAD blocks 2..n."""
    log = lambda m: print("  dfuse:", m, flush=True)
    log("set config"); dev.control_out(0x00, 9, 1, 0)            # SET_CONFIGURATION 1
    log("set interface"); dev.control_out(0x01, 11, 0, 0)           # SET_INTERFACE 0, alt 0 (external flash)
    log("set address"); dev.control_out(0x21, 1, 0, 0, b"\x21" + struct.pack("<I", addr))  # DFU_DNLOAD: set address
    for _ in range(10):
        status, state = dfu_getstatus(dev); log(f"getstatus {status} state {state}")
        if state in (2, 5):                    # dfuIDLE / dfuDNLOAD-IDLE
            break
    dev.control_out(0x21, 6, 0, 0)            # DFU_ABORT -> dfuIDLE
    out = bytearray()
    blocknum = 2
    while len(out) < length:
        n = min(block, length - len(out))
        log(f"upload block {blocknum}"); st, d = dev.control_in(0xA1, 2, blocknum, 0, n)
        if st != 0:
            raise RuntimeError(f"UPLOAD failed at block {blocknum}: status {st}")
        out += d
        blocknum += 1
    dev.control_out(0x21, 6, 0, 0)
    return bytes(out)


def dfu_wait_idle(dev, log):
    for _ in range(200):
        status, state = dfu_getstatus(dev)
        log(f"getstatus {status} state {state}")
        if status != 0:
            raise RuntimeError(f"DFU error status {status} in state {state}")
        if state in (2, 5):
            return state
    raise RuntimeError("DFU device stayed busy")


def dfuse_download(dev, addr, data, block=2048):
    """DfuSe write: erase each 64 KB page touched, set the address pointer, DNLOAD blocks 2..n."""
    log = lambda m: print("  dfuse:", m, flush=True)
    dev.control_out(0x00, 9, 1, 0)
    dev.control_out(0x01, 11, 0, 0)
    for page in range(addr & ~0xFFFF, addr + len(data), 0x10000):
        log(f"erase 0x{page:08X}"); dev.control_out(0x21, 1, 0, 0, b"A" + struct.pack("<I", page))
        dfu_wait_idle(dev, log)
    # Like dfu-util: set the address pointer before every chunk and always send it as block 2.
    # (Epsilon's DFU resets its pointer to 0 on the GETSTATUS after a write, so blocks 3.. of
    # one address-pointer session land at 0x800, 0x1000, ... and fail with errTARGET.)
    for i in range(0, len(data), block):
        log(f"set address 0x{addr + i:08X}"); dev.control_out(0x21, 1, 0, 0, b"!" + struct.pack("<I", addr + i))
        dfu_wait_idle(dev, log)
        log(f"download chunk {i // block}"); dev.control_out(0x21, 1, 2, 0, data[i:i + block])
        dfu_wait_idle(dev, log)
    dev.control_out(0x21, 6, 0, 0)


if __name__ == "__main__":
    sys.exit(main())



