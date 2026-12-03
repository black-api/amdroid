#!/usr/bin/env python3
"""Serve QEMU's VNC screen to a phone's browser over WebSocket.

A browser cannot open a raw TCP connection, so this serves one page (vnc.html)
that speaks RFB itself, plus a /ws endpoint that forwards bytes to the VNC
server. Standard library only.
"""
import argparse
import base64
import hashlib
import os
import socket
import struct
import threading
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

GUID = b"258EAFA5-E914-47DA-95CA-C5AB0DC85B11"
HERE = os.path.dirname(os.path.abspath(__file__))


def ws_frame(payload, opcode=0x2):
    """An unmasked server-to-client WebSocket frame."""
    n = len(payload)
    head = bytearray([0x80 | opcode])
    if n < 126:
        head.append(n)
    elif n < 65536:
        head.append(126)
        head += struct.pack(">H", n)
    else:
        head.append(127)
        head += struct.pack(">Q", n)
    return bytes(head) + payload


class Handler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"
    vnc_addr = ("127.0.0.1", 5901)

    def log_message(self, *args):
        pass

    def do_GET(self):
        path = self.path.split("?", 1)[0]
        if path in ("/", "/index.html"):
            try:
                with open(os.path.join(HERE, "vnc.html"), "rb") as f:
                    body = f.read()
            except OSError:
                self.send_error(500, "vnc.html missing")
                return
            self.send_response(200)
            self.send_header("Content-Type", "text/html; charset=utf-8")
            self.send_header("Content-Length", str(len(body)))
            self.send_header("Cache-Control", "no-store")
            self.end_headers()
            self.wfile.write(body)
            return
        if path == "/ws":
            self.bridge()
            return
        self.send_error(404)

    def bridge(self):
        key = self.headers.get("Sec-WebSocket-Key")
        if not key:
            self.send_error(400, "not a WebSocket request")
            return
        accept = base64.b64encode(
            hashlib.sha1(key.encode() + GUID).digest()).decode()
        self.send_response(101, "Switching Protocols")
        self.send_header("Upgrade", "websocket")
        self.send_header("Connection", "Upgrade")
        self.send_header("Sec-WebSocket-Accept", accept)
        self.end_headers()
        self.close_connection = True

        try:
            vnc = socket.create_connection(self.vnc_addr, timeout=10)
        except OSError:
            return
        vnc.settimeout(None)
        for s in (vnc, self.connection):
            try:
                s.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
            except OSError:
                pass

        stop = threading.Event()
        wlock = threading.Lock()

        def send(payload, opcode=0x2):
            with wlock:
                self.connection.sendall(ws_frame(payload, opcode))

        def client_to_vnc():
            try:
                while not stop.is_set():
                    op, data = self._read_frame()
                    if op is None or op == 0x8:
                        break
                    if op == 0x9:
                        send(data, 0xA)
                        continue
                    if op in (0x1, 0x2):
                        vnc.sendall(data)
            except OSError:
                pass
            finally:
                stop.set()
                try:
                    vnc.shutdown(socket.SHUT_RDWR)
                except OSError:
                    pass

        reader = threading.Thread(target=client_to_vnc, daemon=True)
        reader.start()
        try:
            while not stop.is_set():
                data = vnc.recv(65536)
                if not data:
                    break
                send(data)
        except OSError:
            pass
        finally:
            stop.set()
            vnc.close()

    def _read_frame(self):
        head = self.rfile.read(2)
        if len(head) < 2:
            return None, None
        opcode = head[0] & 0x0F
        masked = bool(head[1] & 0x80)
        length = head[1] & 0x7F
        if length == 126:
            length = struct.unpack(">H", self.rfile.read(2))[0]
        elif length == 127:
            length = struct.unpack(">Q", self.rfile.read(8))[0]
        mask = self.rfile.read(4) if masked else b""
        data = self.rfile.read(length) if length else b""
        if masked and mask:
            data = bytes(c ^ mask[i % 4] for i, c in enumerate(data))
        return opcode, data


class Server(ThreadingHTTPServer):
    daemon_threads = True
    allow_reuse_address = True


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--vnc-host", default="127.0.0.1")
    ap.add_argument("--vnc-port", type=int, default=5901)
    ap.add_argument("--listen", default="127.0.0.1")
    ap.add_argument("--port", type=int, default=8080)
    args = ap.parse_args()

    Handler.vnc_addr = (args.vnc_host, args.vnc_port)
    httpd = Server((args.listen, args.port), Handler)
    print(f"amdroid screen: http://{args.listen}:{args.port}/  "
          f"(VNC {args.vnc_host}:{args.vnc_port})", flush=True)
    try:
        httpd.serve_forever()
    except KeyboardInterrupt:
        pass
    finally:
        httpd.server_close()


if __name__ == "__main__":
    main()
