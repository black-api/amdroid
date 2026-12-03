#!/usr/bin/env python3
"""Tests for tools/adu.py:  python3 tools/adu_test.py"""
import os
import random
import tempfile
import unittest

import adu


class AduTest(unittest.TestCase):
    def setUp(self):
        self.dir = tempfile.TemporaryDirectory()
        self.addCleanup(self.dir.cleanup)
        rnd = random.Random(1)
        old = rnd.randbytes(2 << 20)
        # a realistic change: some bytes edited, some inserted (everything after shifts), some added
        new = old[:5000] + b"fixed" + old[5005:900000] + rnd.randbytes(3000) + old[900000:] + b"tail"
        self.old, self.new = self.write("old", old), self.write("new", new)
        adu.keygen(self.path("key"))
        self.key = adu.load_private(self.path("key"))
        self.pub = adu.load_public(self.path("key.pub"))
        adu.make(self.old, self.new, self.path("p.ADU"), "1.0", "1.1", "touch", self.key)

    def path(self, name):
        return os.path.join(self.dir.name, name)

    def write(self, name, data):
        with open(self.path(name), "wb") as f:
            f.write(data)
        return self.path(name)

    def read(self, path):
        with open(path, "rb") as f:
            return f.read()

    def refused(self, why, adu_path=None, old=None, pub=None, out="out", variant=None):
        before = self.read(self.old)
        with self.assertRaisesRegex(adu.AduError, why):
            adu.apply(adu_path or self.path("p.ADU"), old or self.old, self.path(out), pub or self.pub, variant)
        self.assertEqual(self.read(self.old), before, "the old file was touched")
        if out != "old":
            self.assertFalse(os.path.exists(self.path(out)), "a refused patch left a file behind")
        self.assertFalse([n for n in os.listdir(self.dir.name) if n.startswith(".adu-")])

    def flipped(self, at):
        data = bytearray(self.read(self.path("p.ADU")))
        data[at] ^= 1
        return self.write("bad.ADU", bytes(data))

    def test_round_trip_is_exact_and_small(self):
        h = adu.apply(self.path("p.ADU"), self.old, self.path("out"), self.pub, "touch")
        self.assertEqual(self.read(self.path("out")), self.read(self.new))
        self.assertEqual((h["from"], h["to"]), ("1.0", "1.1"))
        self.assertLess(os.path.getsize(self.path("p.ADU")), 8000)

    def test_changed_header_is_refused(self):
        for at in (8, 24, 40, 64, 112, 176):
            self.refused("signature", self.flipped(at))

    def test_changed_signature_is_refused(self):
        self.refused("signature", self.flipped(adu.HEADER.size))

    def test_changed_patch_is_refused(self):
        self.refused("damaged", self.flipped(adu.BODY_AT + 3))

    def test_cut_short_is_refused(self):
        whole = self.read(self.path("p.ADU"))
        self.refused("damaged", self.write("short.ADU", whole[:-1]))
        self.refused("too short", self.write("stub.ADU", whole[:100]))

    def test_someone_elses_key_is_refused(self):
        adu.keygen(self.path("other"))
        self.refused("signature", pub=adu.load_public(self.path("other.pub")))

    def test_wrong_old_version_is_refused(self):
        self.refused("not version 1.0", old=self.new)

    def test_wrong_variant_is_refused(self):
        self.refused("is for 'touch'", variant="desktop")

    def test_never_writes_over_the_old_file(self):
        self.refused("write over", out="old")

    def test_keygen_never_overwrites_a_key(self):
        before = self.read(self.path("key"))
        with self.assertRaises(FileExistsError):
            adu.keygen(self.path("key"))
        self.assertEqual(self.read(self.path("key")), before)
        self.assertEqual(os.stat(self.path("key")).st_mode & 0o777, 0o600)


if __name__ == "__main__":
    unittest.main()
