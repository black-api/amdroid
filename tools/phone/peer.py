#!/usr/bin/env python3
"""A second phone for Am-Droid Touch, running on this computer.

Am-Droid Touch places calls over the network (see include/amdroid/tel.h): one line of
text per signalling message on UDP 5060, and 20 ms of 8 kHz mono 16-bit PCM per packet
on UDP 5004. This script speaks that protocol, so a phone with nobody else on its
network still has somebody to call, and a call into the phone can be made on demand.

It never pretends: it reports the packets it really received and really sent, and the
audio it sends back is a tone it generates, which you will hear on the phone's speaker.

Usage
  python3 tools/phone/peer.py answer                  wait for a call and answer it
  python3 tools/phone/peer.py call <host> [number]    call the phone
  python3 tools/phone/peer.py answer --reject         wait for a call and decline it

With QEMU user-mode networking the phone reaches this computer at 10.0.2.2, which is the
number 010000002002, and answering works with no extra setup. To call the phone from
here, QEMU has to forward the two ports in; give it different host ports, because this
script is already listening on 5060 and 5004:

  -netdev user,id=n0,hostfwd=udp::15060-:5060,hostfwd=udp::15004-:5004

  python3 tools/phone/peer.py call 127.0.0.1 --sig-port 15060 --aud-port 15004

Replies always go back to the address a packet actually came from, which is what makes
this work through QEMU's address translation as well as on a real network.
"""
import socket, struct, sys, time, math, argparse

SIG_PORT = 5060
AUD_PORT = 5004
RATE = 8000
FRAME = 160                      # 20 ms


def line(verb, call_id, **kw):
    s = "AMTEL/1 %s id=%d" % (verb, call_id)
    for k, v in kw.items():
        s += " %s=%s" % (k, v)
    return s.encode()


def field(msg, key):
    for part in msg.split(" "):
        if part.startswith(key + "="):
            return part[len(key) + 1:]
    if key == "name":            # name runs to the end of the line
        at = msg.find("name=")
        if at >= 0:
            return msg[at + 5:]
    return ""


class Peer:
    def __init__(self, my_name="Desk phone"):
        self.sig = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.sig.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self.sig.bind(("0.0.0.0", SIG_PORT))
        self.sig.settimeout(0.02)
        self.aud = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.aud.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self.aud.bind(("0.0.0.0", AUD_PORT))
        self.aud.settimeout(0.001)
        self.my_name = my_name
        self.rx = self.tx = 0
        self.phase = 0.0

    def tone_packet(self, seq, hz=528.0):
        pcm = bytearray()
        for _ in range(FRAME):
            v = int(9000 * math.sin(self.phase))
            self.phase += 2 * math.pi * hz / RATE
            if self.phase > 2 * math.pi:
                self.phase -= 2 * math.pi
            pcm += struct.pack("<h", v)
        return b"ATA1" + struct.pack(">IHH", seq, FRAME, 0) + bytes(pcm)

    def pump_audio(self, sig_addr, aud_addr, seconds):
        """Run the audio leg for `seconds`, reporting what really crossed the wire.

        aud_addr may be None: the first audio packet that arrives says where to send to,
        which is the only address that works through QEMU's address translation."""
        t0 = time.time()
        seq = 0
        next_send = t0
        while time.time() - t0 < seconds:
            try:
                data, addr = self.aud.recvfrom(2048)
                if data[:4] == b"ATA1":
                    self.rx += 1
                    if aud_addr is None:
                        aud_addr = addr
                        print("   audio from %s:%d" % addr)
            except socket.timeout:
                pass
            now = time.time()
            if aud_addr and now >= next_send:
                self.aud.sendto(self.tone_packet(seq), aud_addr)
                seq += 1
                self.tx += 1
                next_send += 0.02
                if next_send < now:
                    next_send = now
            try:
                msg, _ = self.sig.recvfrom(1024)
                text = msg.decode(errors="ignore")
                print("   <- %s" % text)
                if " BYE" in text:
                    return "the phone hung up"
            except socket.timeout:
                pass
        return "time is up"

    def answer(self, reject=False, hold_seconds=6.0):
        print("waiting for a call on UDP %d ..." % SIG_PORT)
        while True:
            try:
                msg, addr = self.sig.recvfrom(1024)
            except socket.timeout:
                continue
            text = msg.decode(errors="ignore")
            if "INVITE" not in text:
                continue
            cid = int(field(text, "id") or 0)
            who = field(text, "from")
            print("incoming call from %s:%d (%s), id=%d" % (addr[0], addr[1], who or "unknown", cid))
            self.sig.sendto(line("RINGING", cid), addr)
            if reject:
                time.sleep(1.0)
                self.sig.sendto(line("REJECT", cid), addr)
                print("declined")
                return 0
            time.sleep(1.5)                      # let it ring, as a phone does
            self.sig.sendto(line("ACCEPT", cid), addr)
            print("answered; sending a 528 Hz tone and listening")
            why = self.pump_audio(addr, None, hold_seconds)
            self.sig.sendto(line("BYE", cid), addr)
            print("ended (%s): %d audio packets in, %d out" % (why, self.rx, self.tx))
            return 0

    def call(self, host, number="010000002002", hold_seconds=8.0,
             sig_port=SIG_PORT, aud_port=AUD_PORT, ring_timeout=20.0):
        cid = int(time.time()) & 0xFFFF
        print("calling %s:%d ..." % (host, sig_port))
        ringing = False
        start = time.time()
        for attempt in range(40):
            # Repeat the invitation until the phone says it is ringing; after that just
            # wait, the way the phone itself does.
            if not ringing:
                self.sig.sendto(line("INVITE", cid, **{"from": number}) +
                                (" name=%s" % self.my_name).encode(), (host, sig_port))
            elif attempt > 30:
                break
            t0 = time.time()
            while time.time() - t0 < 1.5:
                try:
                    msg, addr = self.sig.recvfrom(1024)
                except socket.timeout:
                    continue
                text = msg.decode(errors="ignore")
                print("   <- %s" % text)
                if "RINGING" in text:
                    ringing = True
                if "ACCEPT" in text:
                    print("answered; sending a 528 Hz tone and listening")
                    why = self.pump_audio(addr, (host, aud_port), hold_seconds)
                    self.sig.sendto(line("BYE", cid), addr)
                    print("ended (%s): %d audio packets in, %d out" % (why, self.rx, self.tx))
                    return 0
                if "REJECT" in text:
                    print("the phone declined the call")
                    return 1
                if "BUSY" in text:
                    print("the phone is busy")
                    return 1
            if ringing and time.time() - start > ring_timeout:
                break
        self.sig.sendto(line("BYE", cid), (host, sig_port))   # cancel, as a caller does
        print("gave up; the phone should show a missed call")
        return 1


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("mode", choices=["answer", "call"])
    ap.add_argument("host", nargs="?", default="127.0.0.1")
    ap.add_argument("number", nargs="?", default="010000002002")
    ap.add_argument("--reject", action="store_true", help="decline the call instead")
    ap.add_argument("--seconds", type=float, default=6.0, help="how long to stay on the call")
    ap.add_argument("--sig-port", type=int, default=SIG_PORT, help="signalling port to call")
    ap.add_argument("--aud-port", type=int, default=AUD_PORT, help="audio port to call")
    ap.add_argument("--ring-timeout", type=float, default=20.0,
                    help="give up this many seconds after the phone starts ringing")
    a = ap.parse_args()
    p = Peer()
    if a.mode == "answer":
        return p.answer(reject=a.reject, hold_seconds=a.seconds)
    return p.call(a.host, a.number, hold_seconds=a.seconds,
                  sig_port=a.sig_port, aud_port=a.aud_port, ring_timeout=a.ring_timeout)


if __name__ == "__main__":
    sys.exit(main())
