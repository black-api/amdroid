#!/usr/bin/env python3
"""Attacks on tools/adu.py:  python3 tools/adu_attack_test.py

Three kinds of attacker: someone without the key (changes or invents files), someone with
the key or our own mistake (a validly signed but hostile header), and the filesystem."""
import contextlib
import hashlib
import io
import os
import random
import signal
import subprocess
import tempfile
import unittest

import adu

L = 2**252 + 27742317777372353535851937790883648493        # order of the Ed25519 group
NAMES = ("magic", "hsize", "fmt", "variant", "from_v", "to_v", "old_size", "new_size",
         "patch_size", "old_sha", "new_sha", "patch_sha", "wlog", "zero")


class Base(unittest.TestCase):
    def setUp(self):
        self.dir = tempfile.TemporaryDirectory()
        self.addCleanup(self.dir.cleanup)
        rnd = random.Random(7)
        old = rnd.randbytes(200_000)
        self.old = self.write("old", old)
        self.new = self.write("new", old[:1000] + b"changed" + old[1000:])
        self.keygen("key")
        self.key, self.pub = self.private("key"), adu.load_public(self.path("key.pub"))
        adu.make(self.old, self.new, self.path("good.ADU"), "1.0", "1.1", "touch", self.key)
        self.good = self.read("good.ADU")

    # the tool grew passphrases; these two work with or without them
    def keygen(self, name):
        try:
            adu.keygen(self.path(name), passphrase=None)
        except TypeError:
            adu.keygen(self.path(name))

    def private(self, name):
        return adu.load_private(self.path(name))

    def path(self, name):
        return os.path.join(self.dir.name, name)

    def write(self, name, data):
        with open(self.path(name), "wb") as f:
            f.write(data)
        return self.path(name)

    def read(self, name):
        with open(self.path(name), "rb") as f:
            return f.read()

    def forge(self, body=None, **changes):
        """A correctly signed file with some header fields replaced."""
        fields = dict(zip(NAMES, adu.HEADER.unpack(self.good[:adu.HEADER.size])))
        body = self.good[adu.BODY_AT:] if body is None else body
        fields.update(patch_size=len(body), patch_sha=hashlib.sha256(body).digest())
        fields.update(changes)
        head = adu.HEADER.pack(*(fields[n] for n in NAMES))
        return self.write("forged.ADU", head + self.key.sign(head) + body)

    def refused(self, adu_path, old=None, out="out", pub="default"):
        """Must raise AduError (not crash, not hang) and change nothing."""
        before = sorted(os.listdir(self.dir.name))
        contents = self.read("old")
        signal.signal(signal.SIGALRM, lambda *a: (_ for _ in ()).throw(AssertionError("it hung")))
        signal.alarm(20)
        try:
            with self.assertRaises(adu.AduError):
                adu.apply(adu_path, old or self.old, self.path(out), self.pub if pub == "default" else pub)
        finally:
            signal.alarm(0)
        self.assertEqual(sorted(os.listdir(self.dir.name)), before, "files appeared or vanished")
        self.assertEqual(self.read("old"), contents, "the old file changed")


class Outsider(Base):
    def test_every_bit_of_header_and_signature(self):
        for at in range(adu.BODY_AT):
            for bit in range(8):
                data = bytearray(self.good)
                data[at] ^= 1 << bit
                with self.assertRaises(adu.AduError, msg="byte %d bit %d accepted" % (at, bit)):
                    adu.read_adu(self.write("x.ADU", bytes(data)), self.pub)

    def test_cut_extended_and_random_files(self):
        rnd = random.Random(3)
        for n in list(range(0, 300, 7)) + [len(self.good) - 1]:
            self.refused(self.write("x.ADU", self.good[:n]))
        self.refused(self.write("x.ADU", self.good + b"extra"))
        for i in range(60):
            junk = rnd.randbytes(rnd.randrange(0, 600))
            self.refused(self.write("x.ADU", (b"ADU1" + junk) if i % 2 else junk))

    def test_forged_signatures(self):
        head, sig, body = self.good[:192], self.good[192:256], self.good[256:]
        s = int.from_bytes(sig[32:], "little")
        for bad in (bytes(64), b"\xff" * 64, sig[:32] + (s + L).to_bytes(32, "little"), sig[32:] + sig[:32]):
            self.refused(self.write("x.ADU", head + bad + body))
        self.keygen("thief")
        theirs = self.private("thief").sign(head)
        self.refused(self.write("x.ADU", head + theirs + body))

    def test_code_cannot_skip_the_signature_check(self):
        data = bytearray(self.good)
        data[192] ^= 1                                     # signature now wrong, rest intact
        self.refused(self.write("x.ADU", bytes(data)), pub=None)

    def test_info_does_not_print_terminal_control_codes(self):
        path = self.forge(variant=b"\x1b]0;owned\x07\x1b[2J")
        out = io.StringIO()
        with contextlib.redirect_stdout(out), contextlib.suppress(SystemExit):
            adu.main(["info", path])
        self.assertNotIn("\x1b", out.getvalue())


class HostileButSigned(Base):
    def test_going_backwards_or_sideways(self):
        for old_v, new_v in ((b"2.0", b"1.0"), (b"1.1", b"1.1"), (b"1.10", b"1.9"), (b"1.0", b"1.0.0")):
            self.refused(self.forge(from_v=old_v, to_v=new_v))
        with self.assertRaises(adu.AduError):
            adu.make(self.new, self.old, self.path("back.ADU"), "1.1", "1.0", "touch", self.key)

    def test_text_fields_a_c_reader_could_choke_on(self):
        for field, value in (("variant", b"A" * 16), ("from_v", b"1" * 16), ("to_v", b"1.1\0hidden"),
                             ("variant", b"../../etc"), ("variant", b""), ("to_v", b"%s%n"),
                             ("variant", "tóuch".encode())):
            self.refused(self.forge(**{field: value}))

    def test_sizes_and_memory_demands(self):
        for changes in (dict(new_size=10), dict(new_size=0), dict(new_size=2**63), dict(old_size=2**63),
                        dict(wlog=31), dict(wlog=10), dict(wlog=0), dict(zero=b"x" * 12)):
            self.refused(self.forge(**changes))

    def test_oversized_patch_file_is_not_read_into_memory(self):
        real = getattr(adu, "MAX_PATCH", None)
        adu.MAX_PATCH = 50
        self.addCleanup(lambda: setattr(adu, "MAX_PATCH", real) if real else delattr(adu, "MAX_PATCH"))
        self.refused(self.path("good.ADU"))

    def test_patch_that_is_not_what_it_claims(self):
        self.refused(self.forge(body=b"not zstd at all"))
        self.refused(self.forge(body=b""))
        bomb = subprocess.run(["zstd", "-19", "-q", "-c"], input=bytes(50_000_000), capture_output=True, check=True).stdout
        self.refused(self.forge(body=bomb))

    def test_random_signed_headers_only_ever_fail_cleanly(self):
        rnd = random.Random(11)
        sizes = {"variant": 16, "from_v": 16, "to_v": 16, "old_sha": 32, "new_sha": 32, "patch_sha": 32, "zero": 12}
        ints = {"hsize": 16, "fmt": 16, "old_size": 64, "new_size": 64, "patch_size": 64, "wlog": 32}
        for _ in range(400):
            name = rnd.choice(NAMES[1:])
            value = rnd.randbytes(sizes[name]) if name in sizes else rnd.getrandbits(rnd.randrange(1, ints[name]))
            original = dict(zip(NAMES, adu.HEADER.unpack(self.good[:adu.HEADER.size])))[name]
            if value == original:              # chance gave back the real value: not an attack
                continue
            self.refused(self.forge(**{name: value}))


class Filesystem(Base):
    def test_apply_does_not_overwrite_an_existing_file(self):
        self.write("precious", b"do not lose me")
        self.refused(self.path("good.ADU"), out="precious")
        self.assertEqual(self.read("precious"), b"do not lose me")

    def test_symlinks_as_output(self):
        os.symlink(self.old, self.path("to_old"))
        self.refused(self.path("good.ADU"), out="to_old")
        os.symlink(self.path("nowhere"), self.path("dangling"))
        self.refused(self.path("good.ADU"), out="dangling")

    def test_old_file_that_never_ends(self):
        os.mkfifo(self.path("fifo"))
        self.refused(self.path("good.ADU"), old=self.path("fifo"))
        self.refused(self.path("good.ADU"), old="/dev/zero")

    def test_make_does_not_overwrite_anything(self):
        for name in ("old", "new", "key", "good.ADU"):
            before = self.read(name)
            with self.assertRaises((adu.AduError, FileExistsError), msg=name):
                adu.make(self.old, self.new, self.path(name), "1.0", "1.1", "touch", self.key)
            self.assertEqual(self.read(name), before, "make destroyed " + name)


class Keys(Base):
    def test_no_key_inside_the_repository(self):
        inside = os.path.join(os.path.dirname(os.path.abspath(adu.__file__)), "attack-test-key")
        self.addCleanup(lambda: [os.remove(p) for p in (inside, inside + ".pub") if os.path.exists(p)])
        with self.assertRaises(adu.AduError):
            adu.keygen(inside)
        self.assertFalse(os.path.exists(inside))

    def test_existing_public_key_is_not_replaced(self):
        self.write("lone.pub", b"trusted")
        with self.assertRaises((adu.AduError, FileExistsError)):
            self.keygen("lone")
        self.assertEqual(self.read("lone.pub"), b"trusted")
        self.assertFalse(os.path.exists(self.path("lone")))

    def test_key_others_can_read_is_not_used(self):
        os.chmod(self.path("key"), 0o644)
        with self.assertRaises(adu.AduError):
            self.private("key")

    def test_passphrase(self):
        adu.keygen(self.path("locked"), passphrase=b"correct horse battery")
        self.assertIn(b"ENCRYPTED", self.read("locked"))
        for wrong in (None, b"guess"):
            with self.assertRaises(adu.AduError):
                adu.load_private(self.path("locked"), ask=lambda w=wrong: w)
        adu.load_private(self.path("locked"), ask=lambda: b"correct horse battery")


if __name__ == "__main__":
    unittest.main()
