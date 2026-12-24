#!/usr/bin/env python3
"""AmRemote client: connect to a listening Am-Droid (Remote Access app, Listen mode).

    python3 tools/remote-client.py 192.168.2.176          # interactive
    python3 tools/remote-client.py 192.168.2.176 --cmd FILES

Commands understood by the device: INFO, FILES, READ <name>, WRITE <name> <text>,
DELETE <name>. Replies are datagrams: "L <line>" ... "END <code>".
"""

import argparse
import socket
import sys


def main():
    ap = argparse.ArgumentParser(description="AmRemote client for a listening Am-Droid device")
    ap.add_argument("host", help="the Am-Droid device's IP address")
    ap.add_argument("--port", type=int, default=48221, help="UDP port on the device (default 48221)")
    ap.add_argument("--cmd", default="", help="run one command and exit (e.g. --cmd FILES)")
    args = ap.parse_args()

    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sock.settimeout(6)
    peer = (args.host, args.port)

    def ask(msg):
        sock.sendto(msg.encode(), peer)
        try:
            while True:
                data, _ = sock.recvfrom(65536)
                text = data.decode("utf-8", "replace")
                if text.startswith("L "):
                    print(text[2:])
                elif text.startswith("END"):
                    return
                elif text in ("BYE",) or text.startswith(("WELCOME", "AUTHFAIL")):
                    print(text)
                    return
                else:
                    print(text)
        except socket.timeout:
            print(f"(no reply to {msg!r} within 6s - is Remote Access listening on the device?)")
            return

    ask("HELLO AmRemote client")
    if args.cmd:
        ask(args.cmd)
        ask("BYE")
        return
    print("Commands: INFO | FILES | READ <name> | WRITE <name> <text> | DELETE <name> | quit")
    while True:
        try:
            line = input("> ").strip()
        except (EOFError, KeyboardInterrupt):
            print()
            break
        if not line:
            continue
        if line.lower() in ("quit", "exit"):
            sock.sendto(b"BYE", peer)
            break
        ask(line.upper().split(" ", 1)[0] + line[line.index(" "):] if " " in line else line.upper())
    sock.close()


if __name__ == "__main__":
    main()
