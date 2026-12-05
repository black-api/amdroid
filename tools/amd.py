#!/usr/bin/env python3
"""amd - the Am-Droid debug bridge, like adb for Am-Droid.

  amd [-s HOST[:PORT]] devices            is a device there, and has it allowed this computer?
  amd connect HOST[:PORT]                 remember it as the default device
  amd info                                version, device id, number, screen size
  amd shell COMMAND...                    run a shell command on the device, print what it says
  amd screencap [-o FILE.png]             take a screenshot (default screen.png)
  amd tap X Y | swipe X1 Y1 X2 Y2 [MS]    touch the screen
  amd key NAME | text STRING              enter, esc, backspace, tab, up, down, ... / type text
  amd push LOCAL REMOTE | pull REMOTE LOCAL     copy a file (REMOTE like PICTURES/SHOT001.PNG)
  amd keys                                this computer's key fingerprint (what the device screen shows)

The device must have the bridge switched on (`amd on` in its shell). The first time, the device screen
asks "Allow debugging?" with this computer's key fingerprint; tick "Always allow" to remember it.
This computer's key lives in ~/.amd/key.pem (delete it to become a new computer).
Default device: $AMD_TARGET, then what `amd connect` saved, then 127.0.0.1:5555.
"""
import argparse, getpass, hashlib, os, socket, struct, sys, time

try:
    from cryptography.hazmat.primitives import hashes, serialization
    from cryptography.hazmat.primitives.asymmetric import ec
    from cryptography.hazmat.primitives.asymmetric.utils import decode_dss_signature
except ImportError:
    sys.exit("amd needs the 'cryptography' package:  pip install cryptography")

HOME = os.path.expanduser("~/.amd")
CHUNK = 16384


def load_key():
    path = os.path.join(HOME, "key.pem")
    if os.path.exists(path):
        with open(path, "rb") as f:
            return serialization.load_pem_private_key(f.read(), None)
    os.makedirs(HOME, mode=0o700, exist_ok=True)
    key = ec.generate_private_key(ec.SECP256R1())
    pem = key.private_bytes(serialization.Encoding.PEM, serialization.PrivateFormat.PKCS8, serialization.NoEncryption())
    fd = os.open(path, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
    with os.fdopen(fd, "wb") as f:
        f.write(pem)
    return key


def pub_bytes(key):
    n = key.public_key().public_numbers()
    return b"\x04" + n.x.to_bytes(32, "big") + n.y.to_bytes(32, "big")


def fingerprint(pub):
    d = hashlib.sha256(pub).digest()
    return [":".join("%02X" % b for b in d[r * 4:r * 4 + 4]) for r in range(2)]


def sign(key, ctx, msg):          # the device checks ECDSA over SHA-256(ctx, 0x00, msg), raw r|s
    der = key.sign(ctx.encode() + b"\x00" + msg, ec.ECDSA(hashes.SHA256()))
    r, s = decode_dss_signature(der)
    return r.to_bytes(32, "big") + s.to_bytes(32, "big")


def target(args):
    t = args.s or os.environ.get("AMD_TARGET")
    if not t:
        try:
            t = open(os.path.join(HOME, "target")).read().strip()
        except OSError:
            t = "127.0.0.1:5555"
    host, _, port = t.partition(":")
    return host or "127.0.0.1", int(port or 5555)


class Bridge:
    def __init__(self, host, port, wait_approval=True, quiet=False):
        self.sock = socket.create_connection((host, port), timeout=10)
        self.sock.settimeout(120)
        key = load_key()
        who = ("%s@%s" % (getpass.getuser(), socket.gethostname()))[:30]
        self.send(b"H", b"AMD1" + pub_bytes(key) + who.encode())
        t, nonce = self.recv()
        if t != b"C":
            raise RuntimeError("not an Am-Droid bridge")
        self.send(b"S", sign(key, "amd-auth", nonce))
        t, p = self.recv()
        if t == b"W":
            self.waiting = True
            if not wait_approval:
                self.state = "unauthorized"
                return
            if not quiet:
                print("Waiting for you to allow this computer on the device screen...", file=sys.stderr)
            t, p = self.recv()
        if t != b"A":
            raise RuntimeError("unexpected answer")
        if p[:1] != b"\x01":
            raise PermissionError(p[1:].decode(errors="replace") or "refused")
        self.state = "device"

    def send(self, t, payload=b""):
        self.sock.sendall(t + struct.pack(">I", len(payload)) + payload)

    def recv(self):
        h = self._read(5)
        n = struct.unpack(">I", h[1:])[0]
        return h[:1], self._read(n)

    def _read(self, n):
        b = b""
        while len(b) < n:
            c = self.sock.recv(n - len(b))
            if not c:
                raise ConnectionError("the device closed the connection")
            b += c
        return b

    def request(self, t, payload=b""):
        """returns (data, ok, message)"""
        self.send(t, payload)
        data = b""
        while True:
            ft, p = self.recv()
            if ft in (b"O", b"B"):
                data += p
            elif ft == b"E":
                return data, p[:1] == b"\x00", p[1:].decode(errors="replace")

    def close(self):
        try:
            self.send(b"Q")
        except OSError:
            pass
        self.sock.close()


def open_bridge(args, **kw):
    host, port = target(args)
    try:
        return Bridge(host, port, **kw)
    except (ConnectionRefusedError, socket.timeout, OSError) as e:
        if isinstance(e, PermissionError):
            sys.exit("amd: " + str(e))
        sys.exit("amd: cannot reach %s:%d (%s). Is the bridge on? (`amd on` in the device shell)" % (host, port, e))
    except PermissionError as e:
        sys.exit("amd: " + str(e))


def main():
    ap = argparse.ArgumentParser(prog="amd", description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("-s", metavar="HOST[:PORT]", help="the device (default: see above)")
    sub = ap.add_subparsers(dest="cmd", required=True)
    sub.add_parser("devices")
    c = sub.add_parser("connect"); c.add_argument("addr")
    sub.add_parser("info"); sub.add_parser("keys")
    c = sub.add_parser("shell"); c.add_argument("command", nargs="+")
    c = sub.add_parser("screencap"); c.add_argument("-o", default="screen.png")
    c = sub.add_parser("tap"); c.add_argument("x", type=int); c.add_argument("y", type=int)
    c = sub.add_parser("swipe"); [c.add_argument(n, type=int) for n in ("x1", "y1", "x2", "y2")]; c.add_argument("ms", type=int, nargs="?", default=300)
    c = sub.add_parser("key"); c.add_argument("name")
    c = sub.add_parser("text"); c.add_argument("string", nargs="+")
    c = sub.add_parser("push"); c.add_argument("local"); c.add_argument("remote")
    c = sub.add_parser("pull"); c.add_argument("remote"); c.add_argument("local")
    a = ap.parse_args()

    if a.cmd == "keys":
        fp = fingerprint(pub_bytes(load_key()))
        print("This computer's key fingerprint (shown on the device when it asks):\n  %s\n  %s" % tuple(fp))
        return
    if a.cmd == "connect":
        os.makedirs(HOME, mode=0o700, exist_ok=True)
        open(os.path.join(HOME, "target"), "w").write(a.addr + "\n")
        print("default device: " + a.addr)
        return
    if a.cmd == "devices":
        host, port = target(a)
        try:
            b = Bridge(host, port, wait_approval=False)
            print("%s:%d\t%s" % (host, port, b.state))
            if b.state == "unauthorized":
                print("  -> allow this computer on the device screen, then run again", file=sys.stderr)
            b.close()
        except PermissionError as e:
            print("%s:%d\trefused (%s)" % (host, port, e))
        except OSError as e:
            print("%s:%d\toffline (%s)" % (host, port, e))
        return

    b = open_bridge(a)
    try:
        if a.cmd == "info":
            d, ok, m = b.request(b"I"); sys.stdout.write(d.decode(errors="replace"))
        elif a.cmd == "shell":
            d, ok, m = b.request(b"X", " ".join(a.command).encode()); sys.stdout.write(d.decode(errors="replace"))
        elif a.cmd == "screencap":
            d, ok, m = b.request(b"P")
            if ok:
                open(a.o, "wb").write(d); print("%s (%d bytes)" % (a.o, len(d)))
        elif a.cmd == "tap":
            d, ok, m = b.request(b"T", ("%d %d" % (a.x, a.y)).encode())
        elif a.cmd == "swipe":
            d, ok, m = b.request(b"D", ("%d %d %d %d %d" % (a.x1, a.y1, a.x2, a.y2, a.ms)).encode())
        elif a.cmd == "key":
            d, ok, m = b.request(b"K", a.name.encode())
        elif a.cmd == "text":
            d, ok, m = b.request(b"Y", " ".join(a.string).encode())
        elif a.cmd == "push":
            data = open(a.local, "rb").read()
            d, ok, m = b.request(b"F", ("%d %s" % (len(data), a.remote)).encode())
            if ok:
                for i in range(0, len(data), CHUNK):
                    b.send(b"f", data[i:i + CHUNK])
                d, ok, m = b.request(b"e")
            if ok:
                print("%s -> %s (%d bytes)" % (a.local, a.remote, len(data)))
        elif a.cmd == "pull":
            d, ok, m = b.request(b"G", a.remote.encode())
            if ok:
                open(a.local, "wb").write(d); print("%s -> %s (%d bytes)" % (a.remote, a.local, len(d)))
        if not ok:
            sys.exit("amd: " + (m or "failed"))
    finally:
        b.close()


if __name__ == "__main__":
    main()
