#!/usr/bin/env python3
"""AmRemote server: run shell commands for the Am-Droid Remote Access app.

Run this on the host PC, then in the guest app press Connect:

    python3 tools/remote-server.py              # no access code
    python3 tools/remote-server.py --code s3cret

The guest talks UDP (Fuss has no TCP): one datagram per message.
    guest ->  HELLO [code]     server -> WELCOME ... | AUTHFAIL ...
    guest ->  RUN <command>    server -> L <output line> ... END <exit code>
    guest ->  BYE              server -> BYE ...

WARNING: anyone who can reach this port and knows the code (if any) can run
shell commands on this machine as the user running the server. It binds all
interfaces so a QEMU guest (10.0.2.2) or a LAN device can reach it - use a
code anywhere except a throwaway VM, and stop the server when you're done.
Output is capped (400 lines per command, 15 s timeout per command).
"""

import argparse
import platform
import socket
import subprocess
import sys
import time

MAX_LINES = 400        # output lines per command
MAX_LINE = 900         # bytes per datagram payload (guest limit ~1000)
TIMEOUT = 15           # seconds per command


def main():
    ap = argparse.ArgumentParser(description="AmRemote server for the Am-Droid Remote Access app")
    ap.add_argument("--port", type=int, default=48221, help="UDP port to listen on (default 48221)")
    ap.add_argument("--bind", default="0.0.0.0", help="address to bind (default all interfaces)")
    ap.add_argument("--code", default="", help="access code the guest must present (default: none)")
    ap.add_argument("--shell", default="", help="shell to run commands with (default: $SHELL or /bin/sh)")
    args = ap.parse_args()

    import os
    shell = args.shell or ("cmd /c" if os.name == "nt" else os.environ.get("SHELL", "/bin/sh"))
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sock.bind((args.bind, args.port))
    authed = set()
    print(f"AmRemote server on {args.bind}:{args.port} (shell: {shell})")
    print("Waiting for the guest app to connect... Ctrl+C to stop.")
    print()

    def send(addr, text):
        sock.sendto(text.encode("utf-8", "replace")[:MAX_LINE], addr)

    def log(text):
        print(text, flush=True)

    try:
        while True:
            data, addr = sock.recvfrom(65536)
            try:
                msg = data.decode("utf-8", "replace").strip()
            except Exception:
                continue
            where = f"{addr[0]}:{addr[1]}"
            if msg.startswith("HELLO"):
                code = msg[5:].strip()
                if args.code and code != args.code:
                    log(f"{where}: HELLO with wrong/no code - refused")
                    send(addr, "AUTHFAIL bad access code")
                    continue
                authed.add(addr)
                log(f"{where}: connected")
                send(addr, f"WELCOME AmRemote server on {platform.node()} ({sys.platform})")
            elif msg.startswith("RUN "):
                if addr not in authed:
                    log(f"{where}: RUN before HELLO - refused")
                    send(addr, "AUTHFAIL not authenticated (press Connect first)")
                    continue
                cmd = msg[4:]
                log(f"{where}: $ {cmd}")
                try:
                    r = subprocess.run([shell, "-c", cmd] if os.name != "nt" else cmd,
                                       shell=(os.name == "nt"),
                                       capture_output=True, text=True, timeout=TIMEOUT)
                    out, rc = (r.stdout or "") + (r.stderr or ""), r.returncode
                except subprocess.TimeoutExpired:
                    out, rc = f"(timed out after {TIMEOUT}s)", -1
                except Exception as e:  # noqa: BLE001 - report to guest, keep serving
                    out, rc = f"server error: {e}", -1
                lines = out.splitlines()
                for line in lines[:MAX_LINES]:
                    send(addr, "L " + line)
                    time.sleep(0.005)  # pace bursts so the guest queue doesn't overflow
                if len(lines) > MAX_LINES:
                    send(addr, f"L ... ({len(lines) - MAX_LINES} more lines truncated)")
                send(addr, f"END {rc}")
            elif msg == "BYE":
                authed.discard(addr)
                log(f"{where}: disconnected")
                send(addr, "BYE")
            elif msg:
                log(f"{where}: ? {msg[:120]}")
    except KeyboardInterrupt:
        print("\nStopped.")


if __name__ == "__main__":
    main()
