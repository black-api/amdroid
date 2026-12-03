#!/usr/bin/env python3
"""deskscreen.py — the PC end of am-droid's Second Screen.

Grabs a region of this computer's X display with ffmpeg, sends it to am-droid as JPEG
frames, and applies the pointer and keys am-droid sends back. The laptop becomes a real
second monitor: you can click and type on it.

    ./tools/deskscreen.py                  # serve the whole screen on :8643
    ./tools/deskscreen.py --extend         # make the X screen wider and serve the new half
    ./tools/deskscreen.py --test           # no desktop needed: a moving test pattern
    ./tools/deskscreen.py --size 1366x768 --offset 1920,0

Then, on the laptop (text shell, Ctrl+Alt+2):

    screen 192.168.1.20          # this computer's address, port 8643

Protocol (little-endian; see src/kernel/netscreen.c):
    host -> guest   0x82 info:  u16 w, u16 h
                    0x81 frame: u32 len + JPEG
    guest -> host   0x01 move i16 dx, i16 dy    0x02 abs u16 x, u16 y (0..65535)
                    0x03 buttons u8             0x04 key u8        0x05 wheel i16
"""
import argparse
import os
import queue
import shutil
import socket
import subprocess
import sys
import threading

MSG_INFO = 0x82
MSG_FRAME = 0x81
IN_MOVE = 0x01
IN_ABS = 0x02
IN_BUTTONS = 0x03
IN_KEY = 0x04
IN_WHEEL = 0x05

SOI = b"\xff\xd8"
EOI = b"\xff\xd9"


def which_ip():
    """This machine's address on the network the laptop will reach us from."""
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    try:
        s.connect(("10.255.255.255", 1))          # no packet is sent
        return s.getsockname()[0]
    except OSError:
        return "127.0.0.1"
    finally:
        s.close()


def mm(px):
    """The millimetre size xrandr wants for a pixel size (at 96 dpi)."""
    return max(1, round(px * 25.4 / 96))


def extend_screen(w, h, base_w):
    """Make the X screen wider by 'w' and report the region to capture."""
    if not shutil.which("xrandr"):
        sys.exit("--extend needs xrandr")
    out = subprocess.run(["xrandr", "--query"], capture_output=True, text=True).stdout
    current = None
    for line in out.splitlines():
        if " current " in line:
            current = line.split("current")[1].split(",")[0].strip().split()[0]
            break
    if not current:
        sys.exit("--extend: cannot read the current screen size from xrandr")
    cur_w, cur_h = (int(v) for v in current.split("x"))
    total_w = cur_w + w
    r = subprocess.run(["xrandr", "--fb", f"{total_w}x{cur_h}"], capture_output=True, text=True)
    if r.returncode != 0:
        sys.exit("--extend: the display would not grow:\n" + (r.stderr or r.stdout).strip()
                 + "\n(Try `xrandr --listmonitors`. On Wayland a compositor must provide the\n"
                   "extra display instead - see the README.)")
    print(f"  screen is now {total_w}x{cur_h}; capturing the new {w}x{cur_h} at +{cur_w}+0")
    print(f"  undo with:  xrandr --fb {cur_w}x{cur_h}")
    return f"{cur_w},0", f"{w}x{cur_h}"


class Frames(threading.Thread):
    """Runs ffmpeg and keeps only the newest complete JPEG."""

    def __init__(self, cmd, q):
        super().__init__(daemon=True)
        self.cmd = cmd
        self.q = q
        self.stop = False

    def run(self):
        p = subprocess.Popen(self.cmd, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL)
        buf = b""
        try:
            while not self.stop:
                chunk = p.stdout.read(65536)
                if not chunk:
                    break
                buf += chunk
                while True:
                    a = buf.find(SOI)
                    if a < 0:
                        buf = b""
                        break
                    b = buf.find(EOI, a + 2)
                    if b < 0:
                        buf = buf[a:]
                        break
                    jpg = buf[a:b + 2]
                    buf = buf[b + 2:]
                    try:
                        self.q.get_nowait()          # a newer frame wins
                    except queue.Empty:
                        pass
                    self.q.put(jpg)
        finally:
            p.kill()


class Input(threading.Thread):
    """Applies what the laptop sends, with xdotool."""

    KEYS = {0x08: "BackSpace", 0x09: "Tab", 0x0D: "Return", 0x1B: "Escape"}

    def __init__(self, conn, offx, offy, w, h, display, enabled=True):
        super().__init__(daemon=True)
        self.conn = conn
        self.offx, self.offy, self.w, self.h = offx, offy, w, h
        self.env = dict(os.environ, DISPLAY=display)
        self.enabled = enabled and shutil.which("xdotool") is not None
        self.buttons = 0
        self.pending = [0, 0]
        self.stop = False

    def xdo(self, *args):
        try:
            subprocess.run(["xdotool", *args], env=self.env, timeout=2,
                           stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        except (OSError, subprocess.SubprocessError):
            pass

    def flush_move(self):
        dx, dy = self.pending
        self.pending = [0, 0]
        if dx or dy:
            self.xdo("mousemove_relative", "--", str(dx), str(dy))

    def apply(self, msg):
        t = msg[0]
        if t == IN_MOVE and len(msg) >= 5:
            self.pending[0] += int.from_bytes(msg[1:3], "little", signed=True)
            self.pending[1] += int.from_bytes(msg[3:5], "little", signed=True)
        elif t == IN_ABS and len(msg) >= 5:
            x = int.from_bytes(msg[1:3], "little") / 65535 * (self.w - 1)
            y = int.from_bytes(msg[3:5], "little") / 65535 * (self.h - 1)
            self.pending = [0, 0]
            self.xdo("mousemove", "--", str(self.offx + int(x)), str(self.offy + int(y)))
        elif t == IN_BUTTONS and len(msg) >= 2:
            want = msg[1]
            for bit, button in ((1, "1"), (2, "3"), (4, "2")):
                was, now = self.buttons & bit, want & bit
                if now and not was:
                    self.xdo("mousedown", button)
                elif was and not now:
                    self.xdo("mouseup", button)
            self.buttons = want
        elif t == IN_WHEEL and len(msg) >= 3:
            steps = int.from_bytes(msg[1:3], "little", signed=True)
            if steps:
                self.xdo("click", "--repeat", str(min(abs(steps), 10)),
                         "5" if steps > 0 else "4")
        elif t == IN_KEY and len(msg) >= 2:
            c = msg[1]
            name = self.KEYS.get(c)
            if name:
                self.xdo("key", name)
            elif 32 <= c < 127:
                self.xdo("type", "--clearmodifiers", "--delay", "0", "--", chr(c))

    def run(self):
        buf = b""
        try:
            while not self.stop:
                chunk = self.conn.recv(4096)
                if not chunk:
                    break
                buf += chunk
                while buf:
                    t = buf[0]
                    n = {IN_MOVE: 5, IN_ABS: 5, IN_BUTTONS: 2, IN_KEY: 2, IN_WHEEL: 3}.get(t)
                    if n is None:
                        buf = buf[1:]
                        continue
                    if len(buf) < n:
                        break
                    msg, buf = buf[:n], buf[n:]
                    if self.enabled:
                        self.apply(msg)
        except OSError:
            pass


def main():
    ap = argparse.ArgumentParser(description="Send this computer's screen to am-droid.")
    ap.add_argument("--bind", default="0.0.0.0")
    ap.add_argument("--port", type=int, default=8643)
    ap.add_argument("--display", default=os.environ.get("DISPLAY", ":0"))
    ap.add_argument("--size", default=None, help="capture size, e.g. 1366x768")
    ap.add_argument("--offset", default="0,0", help="capture origin on the X screen")
    ap.add_argument("--fps", type=int, default=12)
    ap.add_argument("--quality", type=int, default=10, help="ffmpeg -q:v (2 best, 31 worst; 10 keeps frames small)")
    ap.add_argument("--extend", action="store_true", help="grow the X screen and serve the new part")
    ap.add_argument("--test", action="store_true", help="serve a test pattern instead of the desktop")
    ap.add_argument("--no-input", action="store_true", help="show the screen, ignore its input")
    args = ap.parse_args()

    offset = args.offset
    size = args.size
    if args.extend:
        w, h = (int(v) for v in (size or "1366x768").split("x"))
        offset, size = extend_screen(w, h, 0)
    if not size:
        out = subprocess.run(["xrandr", "--query"], capture_output=True, text=True).stdout
        for line in out.splitlines():
            if " current " in line:
                cur = line.split("current")[1].split(",")[0].strip().split()[0]
                size = cur
                break
        size = size or "1280x720"
    w, h = (int(v) for v in size.split("x"))
    offx, offy = (int(v) for v in offset.split(","))

    if args.test:
        src = ["-f", "lavfi", "-i", f"testsrc2=size={w}x{h}:rate={args.fps}"]
    else:
        src = ["-f", "x11grab", "-framerate", str(args.fps), "-video_size", f"{w}x{h}",
               "-i", f"{args.display}+{offx},{offy}"]
    cmd = ["ffmpeg", "-loglevel", "quiet", *src,
           "-c:v", "mjpeg", "-q:v", str(args.quality), "-f", "mjpeg", "-"]

    q = queue.Queue(maxsize=1)
    frames = Frames(cmd, q)
    frames.start()

    srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    srv.bind((args.bind, args.port))
    srv.listen(1)

    ip = which_ip()
    print(f"am-droid Second Screen: serving {w}x{h} at {offx},{offy} from {args.display}"
          f"{' (test pattern)' if args.test else ''}")
    print(f"  on the laptop:  screen {ip}:{args.port}")
    print("  Ctrl+C here stops it.")

    try:
        while True:
            conn, peer = srv.accept()
            print(f"  connected: {peer[0]}")
            conn.settimeout(5)
            try:
                conn.sendall(bytes([MSG_INFO]) + w.to_bytes(2, "little") + h.to_bytes(2, "little"))
            except OSError:
                conn.close()
                continue
            inp = Input(conn, offx, offy, w, h, args.display, not args.no_input)
            inp.start()
            sent = 0
            try:
                while True:
                    jpg = q.get(timeout=10)
                    conn.sendall(bytes([MSG_FRAME]) + len(jpg).to_bytes(4, "little") + jpg)
                    sent += 1
            except queue.Empty:
                print("  the capture stopped (is ffmpeg able to grab that display?)")
            except OSError as e:
                print(f"  client gone ({e})")
            finally:
                inp.stop = True
                conn.close()
                print(f"  {sent} frames sent")
    except KeyboardInterrupt:
        print("\nstopped")
    finally:
        frames.stop = True
        srv.close()


if __name__ == "__main__":
    main()
