"""Live viewer and keypad for the emulated NumWorks N0120.

Shows the LCD (from the LCD model's front-end server) and sends key presses/releases.
Power off saves the whole machine (RAM included, like the real calculator's stop mode)
through the Renode monitor, so the next start resumes where you left off.

  python viewer.py [--frontend 4444] [--monitor 4445] [--snapshot path] [--scale 2]

PC keyboard bindings:
  arrows -> arrows       Enter / KP_Enter -> EXE    Space -> OK          Escape -> Back
  Home -> Home           End -> On/Off              BackSpace / Delete -> Backspace
  0-9 . + - * / ( ) -> the matching keys            ^ -> x^y   , -> ,
  F1 Shift  F2 Alpha  F3 x,n,t  F4 var  F5 toolbox  F6 exp  F7 ln  F8 log  F9 i
  F10 sin  F11 cos  F12 tan   p -> pi   r -> sqrt   s -> x^2   e -> x10^x   a -> Ans
"""
import argparse
import re
import socket
import sys
import threading
import time
import tkinter as tk
from pathlib import Path

W, H = 320, 240
UI_FONT = "Segoe UI" if sys.platform == "win32" else "TkDefaultFont"

# (primary, shift, alpha, key name, row, column, column span) on the N0120 face.
# shift = yellow (2nd/Shift), alpha = blue (Alpha mode)
# Layout matches physical N0120: 10 rows x 6 cols, with navigation at top.
KEYPAD = [
    # row 0: Home, On/Off, Up, OK
    ("Home", "", "", "Home", 0, 0, 1), ("On/Off", "", "", "OnOff", 0, 1, 1),
    ("▲", "", "", "Up", 0, 3, 1), ("OK", "", "", "OK", 0, 5, 1),
    # row 1: Left, Right, Back
    ("◀", "", "", "Left", 1, 2, 1), ("▶", "", "", "Right", 1, 4, 1), ("Back", "", "", "Back", 1, 5, 1),
    # row 2: Down
    ("▼", "", "", "Down", 2, 3, 1),
    # row 3: shift, alpha, x,n,t, var, toolbox, backspace
    ("shift", "", "", "Shift", 3, 0, 1), ("alpha", "ALPHA", "", "Alpha", 3, 1, 1),
    ("x,n,t", "cut", ":", "XNT", 3, 2, 1),
    ("var", "copy", ";", "Var", 3, 3, 1),
    ("toolbox", "paste", "\"", "Toolbox", 3, 4, 1), ("⌫", "clear", "%", "Backspace", 3, 5, 1),
    # row 4: eˣ, ln, log, i, ,, xʸ
    ("eˣ", "[", "A", "Exp", 4, 0, 1), ("ln", "]", "B", "Ln", 4, 1, 1), ("log", "{", "C", "Log", 4, 2, 1),
    ("i", "}", "D", "Imaginary", 4, 3, 1), (",", "_", "E", "Comma", 4, 4, 1), ("xʸ", "→", "F", "Power", 4, 5, 1),
    # row 5: sin, cos, tan, π, √, x²
    ("sin", "asin", "G", "Sine", 5, 0, 1), ("cos", "acos", "H", "Cosine", 5, 1, 1), ("tan", "atan", "I", "Tangent", 5, 2, 1),
    ("π", "=", "J", "Pi", 5, 3, 1), ("√", "<", "K", "Sqrt", 5, 4, 1), ("x²", ">", "L", "Square", 5, 5, 1),
    # row 6: 7, 8, 9, (, )
    ("7", "", "M", "Seven", 6, 0, 1), ("8", "", "N", "Eight", 6, 1, 1), ("9", "", "O", "Nine", 6, 2, 1),
    ("(", "", "P", "LeftParenthesis", 6, 3, 1), (")", "", "Q", "RightParenthesis", 6, 4, 2),
    # row 7: 4, 5, 6, ×, ÷
    ("4", "", "R", "Four", 7, 0, 1), ("5", "", "S", "Five", 7, 1, 1), ("6", "", "T", "Six", 7, 2, 1),
    ("×", "", "U", "Multiplication", 7, 3, 1), ("÷", "", "V", "Division", 7, 4, 2),
    # row 8: 1, 2, 3, +, -
    ("1", "", "W", "One", 8, 0, 1), ("2", "", "X", "Two", 8, 1, 1), ("3", "", "Y", "Three", 8, 2, 1),
    ("+", "", "Z", "Plus", 8, 3, 1), ("−", "", "␣", "Minus", 8, 4, 2),
    # row 9: 0, ., ×10ˣ, Ans, EXE
    ("0", "", "?", "Zero", 9, 0, 1), (".", "", "!", "Dot", 9, 1, 1), ("×10ˣ", "", "", "EE", 9, 2, 1),
    ("Ans", "", "", "Ans", 9, 3, 1), ("EXE", "", "", "EXE", 9, 4, 2),
]

PC_KEYS = {
    "Left": "Left", "Right": "Right", "Up": "Up", "Down": "Down",
    "Return": "EXE", "KP_Enter": "EXE", "space": "OK", "Escape": "Back",
    "Home": "Home", "End": "OnOff", "BackSpace": "Backspace", "Delete": "Backspace",
    "0": "Zero", "1": "One", "2": "Two", "3": "Three", "4": "Four", "5": "Five",
    "6": "Six", "7": "Seven", "8": "Eight", "9": "Nine",
    "KP_0": "Zero", "KP_1": "One", "KP_2": "Two", "KP_3": "Three", "KP_4": "Four",
    "KP_5": "Five", "KP_6": "Six", "KP_7": "Seven", "KP_8": "Eight", "KP_9": "Nine",
    "period": "Dot", "KP_Decimal": "Dot", "plus": "Plus", "KP_Add": "Plus",
    "minus": "Minus", "KP_Subtract": "Minus", "asterisk": "Multiplication",
    "KP_Multiply": "Multiplication", "slash": "Division", "KP_Divide": "Division",
    "parenleft": "LeftParenthesis", "parenright": "RightParenthesis",
    "asciicircum": "Power", "comma": "Comma",
    "F1": "Shift", "F2": "Alpha", "F3": "XNT", "F4": "Var", "F5": "Toolbox",
    "F6": "Exp", "F7": "Ln", "F8": "Log", "F9": "Imaginary",
    "F10": "Sine", "F11": "Cosine", "F12": "Tangent",
    "p": "Pi", "r": "Sqrt", "s": "Square", "e": "EE", "a": "Ans",
}

_PROMPT_RE = re.compile(r"\((n0120|monitor)\)\s*$")
_TELNET_IAC_RE = re.compile(rb"\xff[\xfb-\xfe].|\xff.")
_ANSI_RE = re.compile(r"\x1b\[[0-9;?]*[A-Za-z]")


class Frontend:
    """Connection to the LCD model's front-end server (frames + keys)."""

    def __init__(self, port):
        self.port = port
        self.sock = None
        self.lock = threading.Lock()
        self._sock_lock = threading.Lock()
        self.latest = None  # (version, frame_bytes)
        self.connected = False
        self.alive = True

    def connect(self, timeout=60):
        deadline = time.time() + timeout
        while self.alive and time.time() < deadline:
            try:
                s = socket.create_connection(("127.0.0.1", self.port), timeout=5)
                s.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
                with self._sock_lock:
                    if not self.alive:
                        s.close()
                        return False
                    self.sock = s
                with self.lock:
                    self.connected = True
                return True
            except OSError:
                time.sleep(0.5)
        with self.lock:
            self.alive = False
        return False

    def close(self):
        with self.lock:
            self.alive = False
        with self._sock_lock:
            if self.sock is not None:
                try:
                    self.sock.close()
                except OSError:
                    pass
                self.sock = None

    @staticmethod
    def _recv_exact(sock, n):
        buf = bytearray()
        while len(buf) < n:
            chunk = sock.recv(n - len(buf))
            if not chunk:
                raise ConnectionError("front-end closed")
            buf += chunk
        return bytes(buf)

    def poll_frames(self, fps):
        period = 1.0 / max(1, fps)
        last_ver = None
        while self.alive:
            t0 = time.time()
            try:
                with self._sock_lock:
                    s = self.sock
                    if s is None:
                        break
                    req = b"F\n" if last_ver is None else f"F {last_ver}\n".encode()
                    s.sendall(req)
                    head = self._recv_exact(s, 5)
                    tag = head[0:1]
                    ver = int.from_bytes(head[1:5], "little")
                    if tag == b"F":
                        data = self._recv_exact(s, W * H * 3)
                    elif tag == b"U":
                        data = None
                    else:
                        raise ConnectionError(f"unexpected frame header: {head!r}")
                if data is not None:
                    with self.lock:
                        self.latest = (ver, data)
                    last_ver = ver
            except (OSError, ConnectionError):
                with self.lock:
                    self.alive = False
                return
            time.sleep(max(0.0, period - (time.time() - t0)))

    def key(self, name, down):
        with self._sock_lock:
            if self.sock is None:
                return
            try:
                self.sock.sendall(f"K {name} {1 if down else 0}\n".encode())
            except OSError:
                pass

    def set_usb(self, plugged):
        with self._sock_lock:
            if self.sock is None:
                raise OSError("front-end not connected")
            self.sock.sendall(f"U {1 if plugged else 0}\n".encode())

    def query_line(self, cmd):
        with self._sock_lock:
            if self.sock is None:
                raise OSError("front-end not connected")
            self.sock.sendall(cmd + b"\n")
            buf = bytearray()
            while not buf.endswith(b"\n"):
                c = self.sock.recv(1)
                if not c:
                    raise OSError("front-end closed")
                buf += c
            return buf.decode("ascii", errors="replace").strip()


def _clean_monitor_bytes(raw):
    stripped = _TELNET_IAC_RE.sub(b"", raw)
    text = stripped.decode("ascii", errors="replace")
    text = _ANSI_RE.sub("", text)
    return "".join(ch for ch in text if ch in ("\r", "\n") or 0x20 <= ord(ch) <= 0x7E)


def _monitor_connect(port, timeout=10.0):
    last_err = None
    for _ in range(10):
        try:
            return socket.create_connection(("127.0.0.1", port), timeout=timeout)
        except OSError as e:
            last_err = e
            time.sleep(0.2)
    raise last_err


def _read_until_prompt(sock, min_len=0, timeout=5.0, wait_eof=False):
    buf = bytearray()
    deadline = time.time() + timeout
    sock.settimeout(0.3)
    while time.time() < deadline:
        try:
            d = sock.recv(65536)
        except OSError:
            clean = _clean_monitor_bytes(bytes(buf))
            if not wait_eof and len(clean) >= min_len and _PROMPT_RE.search(clean):
                return clean
            continue
        if not d:
            break
        buf += d
        if not wait_eof:
            clean = _clean_monitor_bytes(bytes(buf))
            if len(clean) >= min_len and _PROMPT_RE.search(clean):
                return clean
    return _clean_monitor_bytes(bytes(buf))


def monitor_command(port, commands, timeout=10.0):
    """Send commands to the Renode monitor (telnet-style socket), waiting for prompt."""
    with _monitor_connect(port, timeout=max(5.0, timeout)) as s:
        _read_until_prompt(s, timeout=1.5)
        for c in commands:
            s.sendall((c + "\n").encode())
            is_quit = c.strip().lower() == "quit"
            _read_until_prompt(
                s,
                min_len=len(c.strip()) + 4,
                timeout=1.5 if is_quit else timeout,
                wait_eof=is_quit,
            )


def monitor_query(port, command, timeout=4.0):
    """Run one monitor command and return its cleaned text output."""
    with _monitor_connect(port, timeout=max(3.0, timeout)) as s:
        _read_until_prompt(s, timeout=1.5)
        s.sendall((command + "\n").encode())
        return _read_until_prompt(s, min_len=len(command.strip()) + 4, timeout=timeout)


class Viewer:
    def __init__(self, args):
        self.args = args
        self.fe = Frontend(args.frontend)
        self.root = tk.Tk()
        self.root.title("NumWorks N0120 (Renode)")
        self.root.configure(bg="#2b2b2b")
        self.root.resizable(True, True)
        self.scale = max(1, args.scale)

        self.screen_w = W * self.scale
        self.screen_h = H * self.scale

        container = tk.Frame(self.root, bg="#2b2b2b")
        container.pack(padx=12, pady=12)

        # Screen with subtle bezel frame
        screen_bezel = tk.Frame(container, bg="#1a1a1a", bd=0)
        screen_bezel.pack(pady=(0, 8))
        self.screen_frame = tk.Frame(screen_bezel, bg="black", bd=0, width=self.screen_w, height=self.screen_h)
        self.screen_frame.pack(padx=3, pady=3)
        self.screen_frame.pack_propagate(False)

        self.canvas = tk.Canvas(self.screen_frame, bg="black", bd=0, highlightthickness=0)
        self.canvas.pack(expand=True, fill="both")
        self.canvas.bind("<Configure>", self._on_screen_resize)
        self._canvas_image_id = None

        status_row = tk.Frame(container, bg="#2b2b2b")
        status_row.pack(pady=(0, 10), fill="x")
        self.status = tk.Label(status_row, text="connecting...", fg="#aaa", bg="#2b2b2b", font=(UI_FONT, 8))
        self.status.pack(side="left")

        hw_strip = tk.Frame(status_row, bg="#2b2b2b")
        hw_strip.pack(side="right")
        self.led_canvas = tk.Canvas(hw_strip, width=12, height=12, bg="#2b2b2b", bd=0, highlightthickness=0)
        self.led_canvas.pack(side="left", padx=(0, 5))
        self._led_oval = self.led_canvas.create_oval(1, 1, 11, 11, fill="#333333", outline="#555555")
        self.hw_label = tk.Label(hw_strip, text="", fg="#aaa", bg="#2b2b2b", font=(UI_FONT, 8))
        self.hw_label.pack(side="left")

        self._transient_status = None
        self._transient_after_id = None

        # Keypad frame - uniform 6-column grid, centered
        pad = tk.Frame(container, bg="#2b2b2b")
        pad.pack(pady=8)
        for c in range(6):
            pad.grid_columnconfigure(c, weight=1, uniform="key")
        for primary, shift, alpha, name, row, col, span in KEYPAD:
            is_digit_row = row >= 6
            bg = "#e8e8e8" if is_digit_row else "#cccccc"
            key_frame = tk.Frame(pad, bg=bg, relief="raised", bd=2)
            key_frame.grid(row=row, column=col, columnspan=span, padx=1, pady=1, sticky="nsew")
            key_frame.grid_rowconfigure(0, weight=0)
            key_frame.grid_rowconfigure(1, weight=1)
            key_frame.grid_columnconfigure(0, weight=1)
            key_frame.grid_columnconfigure(1, weight=1)
            if shift:
                tk.Label(key_frame, text=shift, bg=bg, fg="#cc8800",
                         font=(UI_FONT, 6)).grid(row=0, column=0, sticky="nw", padx=(2, 0), pady=(1, 0))
            if alpha:
                tk.Label(key_frame, text=alpha, bg=bg, fg="#0066cc",
                         font=(UI_FONT, 6)).grid(row=0, column=1, sticky="ne", padx=(0, 2), pady=(1, 0))
            tk.Label(key_frame, text=primary, bg=bg, fg="#111",
                     font=(UI_FONT, 10, "bold" if is_digit_row else "normal")).grid(
                row=1, column=0, columnspan=2, sticky="nsew", pady=(0, 2)
            )
            key_frame.bind("<ButtonPress-1>", lambda e, n=name, w=key_frame: self.press(n, w))
            key_frame.bind("<ButtonRelease-1>", lambda e, n=name, w=key_frame: self.release(n, w))
            for child in key_frame.winfo_children():
                child.bind("<ButtonPress-1>", lambda e, n=name, w=key_frame: self.press(n, w))
                child.bind("<ButtonRelease-1>", lambda e, n=name, w=key_frame: self.release(n, w))

        bar = tk.Frame(container, bg="#2b2b2b")
        bar.pack(pady=(8, 0))
        btn_style = {"font": (UI_FONT, 8), "bd": 1, "padx": 8, "pady": 3}
        tk.Button(bar, text="Screenshot", command=self.screenshot, **btn_style).pack(side="left", padx=4)
        self.usb_btn = tk.Button(bar, text="Plug USB cable", command=self.toggle_usb, **btn_style)
        self.usb_btn.pack(side="left", padx=4)
        self.usb_plugged = False
        tk.Button(bar, text="Power off", command=self.power_off, **btn_style).pack(side="left", padx=4)

        self.held = {}  # keycode -> calculator key name
        self._mouse_held = set()  # (name, widget)
        self.root.bind("<KeyPress>", self.on_key_down)
        self.root.bind("<KeyRelease>", self.on_key_up)
        self.root.bind("<FocusOut>", self.on_focus_out)
        self.root.protocol("WM_DELETE_WINDOW", self.power_off)
        self.photo = None
        self.shown_version = None
        self._powering_off = False
        self._stop_hw_poll = threading.Event()
        self._usb_busy = False
        self._usb_synced = False
        self._refresh_after_id = None
        self._shots_lock = threading.Lock()
        self._used_shots = set()

        def set_initial_size():
            self.root.update_idletasks()
            sw = self.root.winfo_screenwidth()
            sh = self.root.winfo_screenheight()
            keypad_w = pad.winfo_reqwidth()
            keypad_h = pad.winfo_reqheight()
            bar_h = bar.winfo_reqheight()
            min_h = self.screen_h + keypad_h + bar_h + 60
            if self.scale > 1 and min_h > sh - 60:
                self.scale = 1
                self.screen_w = W
                self.screen_h = H
                self.screen_frame.configure(width=self.screen_w, height=self.screen_h)
                self.shown_version = None
                self.root.update_idletasks()
                min_h = self.screen_h + keypad_h + bar_h + 60
            min_w = max(self.screen_w, keypad_w) + 24
            self.root.minsize(min_w, min_h)
            x = max(0, (sw - min_w) // 2)
            y = max(0, (sh - min_h) // 2)
            self.root.geometry(f"{min_w}x{min_h}+{x}+{y}")

        self.root.after(1, set_initial_size)

    def _on_screen_resize(self, event):
        """Re-center the rendered image inside the canvas without fighting pack_propagate."""
        if self._canvas_image_id is not None and event.width > 1 and event.height > 1:
            self.canvas.coords(self._canvas_image_id, event.width // 2, event.height // 2)

    def _current_conn_status(self):
        if self._powering_off:
            return "saving state..."
        with self.fe.lock:
            alive = self.fe.alive
            connected = self.fe.connected
        if not alive:
            return "emulator disconnected"
        if not connected:
            return "connecting..."
        return "running"

    def _update_status_label(self):
        text = self._transient_status if self._transient_status is not None else self._current_conn_status()
        self.status.configure(text=text)

    def _clear_transient_status(self):
        self._transient_status = None
        self._transient_after_id = None
        self._update_status_label()

    def set_status(self, msg, duration_ms=4000):
        if self._transient_after_id is not None:
            self.root.after_cancel(self._transient_after_id)
            self._transient_after_id = None
        self._transient_status = msg
        self.status.configure(text=msg)
        if duration_ms > 0:
            self._transient_after_id = self.root.after(duration_ms, self._clear_transient_status)

    def _ui(self, fn):
        try:
            if not self._powering_off:
                self.root.after(0, fn)
        except tk.TclError:
            pass

    def press(self, name, widget=None):
        if widget is not None:
            widget.configure(relief="sunken")
            self._mouse_held.add((name, widget))
        self.fe.key(name, True)

    def release(self, name, widget=None):
        if widget is not None:
            widget.configure(relief="raised")
            self._mouse_held.discard((name, widget))
        self.fe.key(name, False)

    def on_key_down(self, e):
        name = PC_KEYS.get(e.keysym)
        if name and e.keycode not in self.held:  # ignore OS auto-repeat
            self.held[e.keycode] = name
            self.press(name)

    def on_key_up(self, e):
        name = self.held.pop(e.keycode, None)
        if name:
            self.release(name)

    def on_focus_out(self, e):
        if e.widget is not self.root:
            return
        for name in list(self.held.values()):
            self.release(name)
        self.held.clear()
        for name, widget in list(self._mouse_held):
            self.release(name, widget)
        self._mouse_held.clear()

    def refresh(self):
        if self._powering_off:
            return
        with self.fe.lock:
            latest = self.fe.latest
            connected = self.fe.connected
        if connected and not self._usb_synced:
            self._usb_synced = True
            self._sync_usb_async()
        if latest is not None:
            ver, frame = latest
            if ver != self.shown_version:
                cw = self.canvas.winfo_width()
                ch = self.canvas.winfo_height()
                if cw > 1 and ch > 1:
                    ppm = b"P6 %d %d 255\n" % (W, H) + frame
                    img = tk.PhotoImage(data=ppm, format="PPM")
                    if self.scale != 1:
                        img = img.zoom(self.scale)
                    self.photo = img
                    self.canvas.delete("screen")
                    self._canvas_image_id = self.canvas.create_image(
                        cw // 2, ch // 2, image=img, anchor="center", tags="screen"
                    )
                    self.shown_version = ver
        self._update_status_label()
        self._refresh_after_id = self.root.after(15, self.refresh)

    def _query_usb_plugged(self):
        if self.args.qemu:
            out = self.fe.query_line(b"H")
            return "usb=1" in out
        out = monitor_query(self.args.monitor, "board UsbPlugged")
        return "True" in out.split("UsbPlugged", 1)[-1]

    def _apply_usb_state(self, plugged):
        self.usb_plugged = plugged
        self.usb_btn.configure(text="Unplug USB cable" if plugged else "Plug USB cable")

    def _parse_hardware_status(self, out):
        body = out.split("HardwareStatus", 1)[-1]
        led_m = re.search(
            r"\bled=(off|#[0-9A-Fa-f]{6}|\(\s*\d+\s*,\s*\d+\s*,\s*\d+\s*\))",
            body,
            re.IGNORECASE,
        )
        bat_m = re.search(r"\bbat=(\d+)", body)
        chg_m = re.search(r"\bchg=(\S+)", body)
        if led_m is None and bat_m is None:
            return None

        led_color = None
        if led_m is not None:
            raw_led = led_m.group(1)
            if raw_led.lower() == "off":
                led_color = "#333333"
            elif raw_led.startswith("#"):
                led_color = raw_led
            else:
                rgb = [max(0, min(255, int(x))) for x in re.findall(r"\d+", raw_led)]
                if len(rgb) == 3:
                    led_color = f"#{rgb[0]:02x}{rgb[1]:02x}{rgb[2]:02x}"

        hw_text = None
        if bat_m is not None:
            mv = int(bat_m.group(1))
            chg = bool(chg_m and chg_m.group(1).lower() in ("1", "true"))
            hw_text = f"{mv / 1000.0:.2f}V" + (" ⚡" if chg else "")

        return led_color, hw_text

    def _apply_hw_status(self, led_color, hw_text):
        if led_color is not None:
            self.led_canvas.itemconfigure(self._led_oval, fill=led_color)
        if hw_text is not None:
            self.hw_label.configure(text=hw_text)

    def _hw_poll_loop(self):
        while not self._stop_hw_poll.wait(1.5):
            if self._powering_off:
                break
            with self.fe.lock:
                alive = self.fe.alive
                connected = self.fe.connected
            if not alive:
                break
            if not connected:
                continue
            try:
                if self.args.qemu:
                    out = "HardwareStatus " + self.fe.query_line(b"H")
                else:
                    out = monitor_query(self.args.monitor, "board HardwareStatus", timeout=2.0)
            except OSError:
                continue
            if self._powering_off or self._stop_hw_poll.is_set():
                break
            parsed = self._parse_hardware_status(out)
            if parsed is not None:
                led_color, hw_text = parsed
                self._ui(lambda c=led_color, t=hw_text: self._apply_hw_status(c, t))
            if self.args.qemu and ("usb=1" in out or "usb=0" in out):
                plugged = "usb=1" in out
                if plugged != self.usb_plugged:
                    self._ui(lambda p=plugged: self._apply_usb_state(p))

    def _sync_usb_async(self):
        def worker():
            try:
                plugged = self._query_usb_plugged()
                self._ui(lambda: self._apply_usb_state(plugged))
            except OSError:
                pass
        threading.Thread(target=worker, daemon=True).start()

    def toggle_usb(self):
        if self._usb_busy or self._powering_off:
            return
        self._usb_busy = True

        def worker():
            try:
                plugged = self._query_usb_plugged()
                target = not plugged
                if self.args.qemu:
                    self.fe.set_usb(target)
                else:
                    monitor_command(self.args.monitor, ["board PlugUsb" if target else "board UnplugUsb"])
                self._ui(lambda: self._apply_usb_state(target))
            except OSError as e:
                err = str(e)
                self._ui(lambda: self.set_status(f"USB toggle failed: {err}"))
            finally:
                def done():
                    self._usb_busy = False
                self._ui(done)

        threading.Thread(target=worker, daemon=True).start()

    def _next_screenshot_path(self):
        screens_dir = Path(__file__).parent / "screens"
        screens_dir.mkdir(parents=True, exist_ok=True)
        stem = time.strftime("viewer_%Y%m%d_%H%M%S")
        with self._shots_lock:
            out = screens_dir / f"{stem}.png"
            n = 1
            while out.exists() or out in self._used_shots:
                out = screens_dir / f"{stem}-{n}.png"
                n += 1
            self._used_shots.add(out)
        return out

    def screenshot(self):
        if self._powering_off:
            return
        out = self._next_screenshot_path()

        def worker():
            try:
                if self.args.qemu:
                    import struct
                    import zlib
                    with self.fe.lock:
                        latest = self.fe.latest
                    if latest is None:
                        raise OSError("no frame received yet")
                    _, rgb = latest
                    raw = b"".join(b"\x00" + rgb[y * W * 3:(y + 1) * W * 3] for y in range(H))

                    def chunk(tag, data):
                        return struct.pack(">I", len(data)) + tag + data + struct.pack(">I", zlib.crc32(tag + data) & 0xFFFFFFFF)

                    png = (
                        b"\x89PNG\r\n\x1a\n"
                        + chunk(b"IHDR", struct.pack(">IIBBBBB", W, H, 8, 2, 0, 0, 0))
                        + chunk(b"IDAT", zlib.compress(raw, 6))
                        + chunk(b"IEND", b"")
                    )
                    out.write_bytes(png)
                else:
                    monitor_command(self.args.monitor, ["lcd SaveScreenshot @" + str(out).replace("\\", "/")])
                self._ui(lambda: self.set_status(f"saved {out.name}"))
            except OSError as e:
                err = str(e)
                self._ui(lambda: self.set_status(f"screenshot failed: {err}"))

        threading.Thread(target=worker, daemon=True).start()

    def _finish_power_off(self):
        if self._refresh_after_id is not None:
            try:
                self.root.after_cancel(self._refresh_after_id)
            except tk.TclError:
                pass
            self._refresh_after_id = None
        self.fe.close()
        try:
            self.root.destroy()
        except tk.TclError:
            pass

    def power_off(self):
        if self._powering_off:
            return
        self._powering_off = True
        self._stop_hw_poll.set()
        self._transient_status = None
        if self.args.qemu:
            self._finish_power_off()
            return
        self.status.configure(text="saving state...")
        snap = str(Path(self.args.snapshot).resolve()).replace("\\", "/")

        def worker():
            try:
                # Internal and external flash are written through to emu\state\*.bin by their
                # models, so a cold boot (-Cold) still sees what the firmware programmed.
                monitor_command(
                    self.args.monitor,
                    ["pause", 'host RemoveHostMachineElement "usb"', "Save @" + snap, "quit"],
                    timeout=30.0,
                )
            except OSError:
                pass
            finally:
                try:
                    self.root.after(0, self._finish_power_off)
                except tk.TclError:
                    self.fe.close()

        threading.Thread(target=worker, daemon=True).start()

    def _connect_and_poll(self):
        if not self.fe.connect():
            self._ui(lambda: self.set_status("could not reach the emulator", duration_ms=8000))
            return
        self.fe.poll_frames(self.args.fps)

    def run(self):
        threading.Thread(target=self._connect_and_poll, daemon=True).start()
        threading.Thread(target=self._hw_poll_loop, daemon=True).start()
        self.refresh()
        if self.args.autoclose:
            self.root.after(int(self.args.autoclose * 1000), self.power_off)
        self.root.mainloop()


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--frontend", type=int, default=4444)
    ap.add_argument("--monitor", type=int, default=4445)
    ap.add_argument("--snapshot", default=str(Path(__file__).parent / "state" / "snapshot.save"))
    ap.add_argument("--scale", type=int, default=2)
    ap.add_argument("--fps", type=int, default=40)
    ap.add_argument("--qemu", action="store_true", help="QEMU backend mode (uses frontend H/U commands)")
    ap.add_argument("--autoclose", type=float, default=0, help="test aid: power off after N seconds")
    Viewer(ap.parse_args()).run()


if __name__ == "__main__":
    main()
