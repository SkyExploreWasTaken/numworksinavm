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
import socket
import threading
import time
import tkinter as tk
from pathlib import Path

W, H = 320, 240

# (primary, shift, alpha, key name, row, column, column span) on the N0120 face.
# shift = yellow (2nd/Shift), alpha = blue (Alpha mode)
# Layout matches physical N0120: 10 rows × 6 cols, with navigation at top
# Based on official Epsilon keyboard mappings
KEYPAD = [
    # row 0: Home, On/Off, (gap), Up, OK
    ("Home", "", "", "Home", 0, 0, 1), ("On/Off", "", "", "OnOff", 0, 1, 1),
    ("", "", "", "None", 0, 2, 1), ("▲", "", "", "Up", 0, 3, 1), ("OK", "", "", "OK", 0, 5, 1),
    # row 1: (gap), (gap), Left, (gap), Right, Back
    ("", "", "", "None", 1, 0, 1), ("", "", "", "None", 1, 1, 1),
    ("◀", "", "", "Left", 1, 2, 1), ("", "", "", "None", 1, 3, 1), ("▶", "", "", "Right", 1, 4, 1), ("Back", "", "", "Back", 1, 5, 1),
    # row 2: (gap), (gap), (gap), Down, (gap), (gap)
    ("", "", "", "None", 2, 0, 1), ("", "", "", "None", 2, 1, 1),
    ("", "", "", "None", 2, 2, 1), ("▼", "", "", "Down", 2, 3, 1), ("", "", "", "None", 2, 4, 1), ("", "", "", "None", 2, 5, 1),
    # row 3: shift, alpha, x,n/t, var, toolbox, backspace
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


class Frontend:
    """Connection to the LCD model's front-end server (frames + keys)."""

    def __init__(self, port):
        self.port = port
        self.sock = None
        self.lock = threading.Lock()
        self.frame = None
        self.version = None
        self.alive = True

    def connect(self, timeout=60):
        deadline = time.time() + timeout
        while time.time() < deadline:
            try:
                self.sock = socket.create_connection(("127.0.0.1", self.port), timeout=5)
                self.sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
                return True
            except OSError:
                time.sleep(0.5)
        return False

    def _recv_exact(self, n):
        buf = bytearray()
        while len(buf) < n:
            chunk = self.sock.recv(n - len(buf))
            if not chunk:
                raise ConnectionError("front-end closed")
            buf += chunk
        return bytes(buf)

    def poll_frames(self, fps):
        period = 1.0 / fps
        while self.alive:
            t0 = time.time()
            try:
                with self.lock:
                    self.sock.sendall(b"F\n")
                    head = self._recv_exact(5)
                    data = self._recv_exact(W * H * 3)
                self.version = int.from_bytes(head[1:5], "little")
                self.frame = data
            except (OSError, ConnectionError):
                self.alive = False
                return
            time.sleep(max(0.0, period - (time.time() - t0)))

    def key(self, name, down):
        try:
            with self.lock:
                self.sock.sendall(f"K {name} {1 if down else 0}\n".encode())
        except OSError:
            pass


def monitor_command(port, commands, wait=1.0):
    """Send commands to the Renode monitor (telnet-style socket)."""
    with socket.create_connection(("127.0.0.1", port), timeout=30) as s:
        time.sleep(0.3)
        for c in commands:
            s.sendall((c + "\n").encode())
            time.sleep(wait)
        try:
            s.settimeout(2)
            s.recv(65536)
        except OSError:
            pass


def monitor_query(port, command, timeout=3.0):
    """Run one monitor command and return its text output."""
    with socket.create_connection(("127.0.0.1", port), timeout=timeout) as s:
        time.sleep(0.3)
        try:
            s.settimeout(0.3)
            s.recv(65536)  # banner / telnet negotiation
        except OSError:
            pass
        s.sendall((command + "\n").encode())
        out = b""
        end = time.time() + timeout
        s.settimeout(0.3)
        while time.time() < end:
            try:
                d = s.recv(65536)
            except OSError:
                if out:
                    break
                continue
            if not d:
                break
            out += d
        return out.decode(errors="replace")


class Viewer:
    def __init__(self, args):
        self.args = args
        self.fe = Frontend(args.frontend)
        self.root = tk.Tk()
        self.root.title("NumWorks N0120 (Renode)")
        self.root.configure(bg="#2b2b2b")
        self.root.resizable(True, True)
        self.scale = args.scale

        # Fixed screen size at configured scale (e.g. 640x480 at scale=2)
        self.screen_w = 320 * self.scale
        self.screen_h = 240 * self.scale

        # Main container - does NOT expand, just holds content centered
        container = tk.Frame(self.root, bg="#2b2b2b")
        container.pack(padx=12, pady=12)

        # Screen with subtle bezel frame
        screen_bezel = tk.Frame(container, bg="#1a1a1a", bd=0)
        screen_bezel.pack(pady=(0, 8))
        # Screen frame - FIXED size, maintains 4:3
        self.screen_frame = tk.Frame(screen_bezel, bg="black", bd=0, width=self.screen_w, height=self.screen_h)
        self.screen_frame.pack(padx=3, pady=3)
        self.screen_frame.pack_propagate(False)  # don't shrink

        # Canvas fills screen_frame, centers image
        self.canvas = tk.Canvas(self.screen_frame, bg="black", bd=0, highlightthickness=0)
        self.canvas.pack(expand=True, fill="both")
        # Force 4:3 aspect ratio on screen_frame when user resizes window
        self.screen_frame.bind("<Configure>", self._on_screen_resize)
        self._canvas_image_id = None

        # Status label (below screen)
        self.status = tk.Label(container, text="connecting...", fg="#aaa", bg="#2b2b2b", font=("Segoe UI", 8))
        self.status.pack(pady=(0, 10))

        # Keypad frame - natural width, centered
        pad = tk.Frame(container, bg="#2b2b2b")
        pad.pack(pady=8)
        for primary, shift, alpha, name, row, col, span in KEYPAD:
            if name == "None":
                continue  # empty cell in navigation area
            is_digit_row = row >= 6
            bg = "#e8e8e8" if is_digit_row else "#cccccc"
            # Key frame with raised border
            key_frame = tk.Frame(pad, bg=bg, relief="raised", bd=2)
            key_frame.grid(row=row, column=col, columnspan=span, padx=1, pady=1, sticky="nsew")
            # 2-row layout: top row has shift (left) + alpha (right), bottom row has primary (center)
            key_frame.grid_rowconfigure(0, weight=0)  # shift/alpha row
            key_frame.grid_rowconfigure(1, weight=1)  # primary
            key_frame.grid_columnconfigure(0, weight=1)  # shift left
            key_frame.grid_columnconfigure(1, weight=1)  # alpha right
            # Shift label (tiny, yellow, top-left)
            if shift:
                tk.Label(key_frame, text=shift, bg=bg, fg="#cc8800",
                         font=("Segoe UI", 6)).grid(row=0, column=0, sticky="nw", padx=(2, 0), pady=(1, 0))
            # Alpha label (tiny, blue, top-right)
            if alpha:
                tk.Label(key_frame, text=alpha, bg=bg, fg="#0066cc",
                         font=("Segoe UI", 6)).grid(row=0, column=1, sticky="ne", padx=(0, 2), pady=(1, 0))
            # Primary label (large, black, center bottom)
            tk.Label(key_frame, text=primary, bg=bg, fg="#111",
                     font=("Segoe UI", 10, "bold" if is_digit_row else "normal")).grid(row=1, column=0, columnspan=2, sticky="nsew", pady=(0, 2))
            # Make frame clickable
            key_frame.bind("<ButtonPress-1>", lambda e, n=name: self.press(n))
            key_frame.bind("<ButtonRelease-1>", lambda e, n=name: self.release(n))
            for child in key_frame.winfo_children():
                child.bind("<ButtonPress-1>", lambda e, n=name: self.press(n))
                child.bind("<ButtonRelease-1>", lambda e, n=name: self.release(n))

        # Button bar - natural width, centered
        bar = tk.Frame(container, bg="#2b2b2b")
        bar.pack(pady=(8, 0))
        btn_style = {"font": ("Segoe UI", 8), "bd": 1, "padx": 8, "pady": 3}
        tk.Button(bar, text="Screenshot", command=self.screenshot, **btn_style).pack(side="left", padx=4)
        self.usb_btn = tk.Button(bar, text="Plug USB cable", command=self.toggle_usb, **btn_style)
        self.usb_btn.pack(side="left", padx=4)
        self.usb_plugged = False
        tk.Button(bar, text="Power off", command=self.power_off, **btn_style).pack(side="left", padx=4)

        self.held = set()
        self.root.bind("<KeyPress>", self.on_key_down)
        self.root.bind("<KeyRelease>", self.on_key_up)
        self.root.protocol("WM_DELETE_WINDOW", self.power_off)
        self.photo = None
        self.shown_version = None

        # Let everything measure, then set window size to fit exactly
        # Defer until window is mapped so measurements are accurate
        def set_initial_size():
            self.root.update_idletasks()
            keypad_w = pad.winfo_reqwidth()
            keypad_h = pad.winfo_reqheight()
            bar_h = bar.winfo_reqheight()
            min_w = max(self.screen_w, keypad_w) + 24
            min_h = self.screen_h + keypad_h + bar_h + 60
            self.root.minsize(min_w, min_h)
            self.root.geometry(f"{min_w}x{min_h}")
            # Force position center screen
            self.root.update_idletasks()
            sw = self.root.winfo_screenwidth()
            sh = self.root.winfo_screenheight()
            x = (sw - min_w) // 2
            y = (sh - min_h) // 2
            self.root.geometry(f"+{x}+{y}")

        self.root.after(1, set_initial_size)

    def _on_screen_resize(self, event):
        """Maintain 4:3 aspect ratio for the screen frame and re-center image."""
        # Only act on screen_frame resize (not canvas)
        if event.widget != self.screen_frame:
            return
        # Constrain to 4:3
        w = event.width
        h = event.height
        target_h = w * 3 // 4
        target_w = h * 4 // 3

        if h > target_h:
            new_h = target_h
            new_w = w
        elif w > target_w:
            new_w = target_w
            new_h = h
        else:
            new_w, new_h = w, h

        if new_w != w or new_h != h:
            self.screen_frame.configure(width=new_w, height=new_h)
            # Re-center image on canvas
            if self.photo is not None and self._canvas_image_id is not None:
                cw = self.canvas.winfo_width()
                ch = self.canvas.winfo_height()
                if cw > 1 and ch > 1:
                    self.canvas.coords(self._canvas_image_id, cw // 2, ch // 2)

    def press(self, name, widget=None):
        if widget is not None:
            widget.configure(relief="sunken")
        self.fe.key(name, True)

    def release(self, name, widget=None):
        if widget is not None:
            widget.configure(relief="raised")
        self.fe.key(name, False)

    def on_key_down(self, e):
        name = PC_KEYS.get(e.keysym)
        if name and e.keysym not in self.held:  # ignore OS auto-repeat
            self.held.add(e.keysym)
            self.press(name)

    def on_key_up(self, e):
        name = PC_KEYS.get(e.keysym)
        if name and e.keysym in self.held:
            self.held.discard(e.keysym)
            self.release(name)

    def refresh(self):
        if self.fe.frame is not None and self.fe.version != self.shown_version:
            ppm = b"P6 %d %d 255\n" % (W, H) + self.fe.frame
            img = tk.PhotoImage(data=ppm, format="PPM")
            if self.scale != 1:
                img = img.zoom(self.scale)
            self.photo = img
            # Draw centered on canvas
            self.canvas.delete("screen")
            cw = self.canvas.winfo_width()
            ch = self.canvas.winfo_height()
            if cw > 1 and ch > 1:
                self._canvas_image_id = self.canvas.create_image(cw // 2, ch // 2, image=img, anchor="center", tags="screen")
            self.shown_version = self.fe.version
        self.status.configure(text="running" if self.fe.alive else "emulator disconnected")
        self.root.after(15, self.refresh)

    def sync_usb(self):
        """Read the virtual cable state (it may have been changed by connect-usb.ps1 or a resumed snapshot)."""
        try:
            self.usb_plugged = "True" in monitor_query(self.args.monitor, "board UsbPlugged").split("UsbPlugged", 1)[-1]
            self.usb_btn.configure(text="Unplug USB cable" if self.usb_plugged else "Plug USB cable")
        except OSError:
            pass

    def toggle_usb(self):
        self.sync_usb()
        self.usb_plugged = not self.usb_plugged
        try:
            monitor_command(self.args.monitor, ["board PlugUsb" if self.usb_plugged else "board UnplugUsb"], wait=0.3)
            self.usb_btn.configure(text="Unplug USB cable" if self.usb_plugged else "Plug USB cable")
        except OSError as e:
            self.status.configure(text=f"USB toggle failed: {e}")

    def screenshot(self):
        out = Path(__file__).parent / "screens" / time.strftime("viewer_%Y%m%d_%H%M%S.png")
        try:
            monitor_command(self.args.monitor, ["lcd SaveScreenshot @" + str(out).replace("\\", "/")], wait=0.5)
            self.status.configure(text=f"saved {out.name}")
        except OSError as e:
            self.status.configure(text=f"screenshot failed: {e}")

    def power_off(self):
        self.status.configure(text="saving state...")
        self.root.update()
        snap = str(Path(self.args.snapshot)).replace("\\", "/")
        try:
            # Internal and external flash are written through to emu\state\*.bin by their
            # models, so a cold boot (-Cold) still sees what the firmware programmed.
            monitor_command(self.args.monitor, ["pause", 'host RemoveHostMachineElement "usb"',
                                                "Save @" + snap, "quit"], wait=2.0)
        except OSError:
            pass
        self.fe.alive = False
        self.root.destroy()

    def run(self):
        self.root.after(1500, self.sync_usb)
        if not self.fe.connect():
            self.status.configure(text="could not reach the emulator")
        else:
            threading.Thread(target=self.fe.poll_frames, args=(self.args.fps,), daemon=True).start()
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
    ap.add_argument("--autoclose", type=float, default=0, help="test aid: power off after N seconds")
    Viewer(ap.parse_args()).run()


if __name__ == "__main__":
    main()





