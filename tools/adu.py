#!/usr/bin/env python3
"""Am-Droid Update (.ADU): a small signed patch that turns one system file into the next.

    python3 tools/adu.py keygen                      once; makes your signing key
    python3 tools/adu.py make OLD.elf NEW.elf --from 0.1.0 --to 0.2.0 --variant touch -o T0102.ADU
    python3 tools/adu.py info  T0102.ADU
    python3 tools/adu.py apply T0102.ADU OLD.elf -o NEW.elf

The private key stays on this computer (never in the repository) behind a passphrase; the
public key is what a device would carry to check updates. Needs the `zstd` program and `cryptography`.

File layout, all numbers little-endian. This is what an in-OS updater has to read:

    offset  size
         0     4  magic "ADU1"
         4     2  header size (192)
         6     2  format (1)
         8    16  variant, e.g. "touch"        (text, NUL padded)
        24    16  from version                 (text, NUL padded)
        40    16  to version                   (text, NUL padded)
        56     8  size of the old file
        64     8  size of the new file
        72     8  size of the patch
        80    32  SHA-256 of the old file
       112    32  SHA-256 of the new file
       144    32  SHA-256 of the patch
       176     4  zstd window log the patch needs
       180    12  zero
       192    64  Ed25519 signature of bytes 0..191
       256     -  the patch: a zstd frame made with the old file as its reference

The signature covers the header and the header holds the patch's hash, so it covers the
whole file.

Rules a reader must enforce, in this order (tools/adu_attack_test.py tries to break them):
  1. magic, header size and format; then the signature, before believing any other field
  2. text fields: NUL terminated, zero filled; variant [a-z0-9-], versions like 1.2.3
  3. "to" version strictly newer than "from" (no downgrades, even with a good signature)
  4. sizes from 1 to 512 MB, and exactly the window log those sizes need
  5. file length is exactly 256 + patch size, and the patch hash matches
  6. the old file's size and hash; never write over it
  7. stop at "new size" bytes; keep the result only if its hash matches
"""
import argparse
import getpass
import hashlib
import os
import re
import stat
import struct
import subprocess
import sys
import tempfile

from cryptography.exceptions import InvalidSignature
from cryptography.hazmat.primitives import serialization
from cryptography.hazmat.primitives.asymmetric.ed25519 import Ed25519PrivateKey, Ed25519PublicKey

MAGIC = b"ADU1"
FORMAT = 1
HEADER = struct.Struct("<4sHH16s16s16sQQQ32s32s32sI12s")
SIG_SIZE = 64
BODY_AT = HEADER.size + SIG_SIZE
DEFAULT_KEY = os.path.expanduser("~/.config/amdroid/adu_signing.key")
assert HEADER.size == 192
MAX_SYSTEM = 512 << 20                  # largest old or new file (the system is ~88 MB today)
MAX_PATCH = MAX_SYSTEM
VARIANT_RE = re.compile(r"[a-z0-9][a-z0-9-]{0,14}")
VERSION_RE = re.compile(r"[0-9]{1,4}(\.[0-9]{1,4}){0,3}")
REPO = os.path.dirname(os.path.dirname(os.path.realpath(__file__)))


class AduError(Exception):
    pass


def open_regular(path):
    """An ordinary file, opened for reading. A pipe or device could hang or never end."""
    fd = os.open(path, os.O_RDONLY | os.O_NONBLOCK)
    st = os.fstat(fd)
    if not stat.S_ISREG(st.st_mode):
        os.close(fd)
        raise AduError("%s is not an ordinary file" % path)
    return os.fdopen(fd, "rb"), st


def sha256_file(path):
    f, st = open_regular(path)
    h, size = hashlib.sha256(), 0
    with f:
        if st.st_size > MAX_SYSTEM:
            raise AduError("%s is too large" % path)
        while chunk := f.read(1 << 20):
            h.update(chunk)
            size += len(chunk)
            if size > MAX_SYSTEM:
                raise AduError("%s is too large" % path)
    return h.digest(), size


def window_log_for(old_size, new_size):
    return max(10, (max(old_size, new_size) - 1).bit_length())      # the window reaches all of both


def check_text(s, pattern, what):
    if len(s) > 15 or not pattern.fullmatch(s):
        raise AduError("bad %s: %r" % (what, s))
    return s


def read_text(field, pattern, what):
    """A 16-byte header field as a C reader must see it: terminated, nothing hidden after."""
    text, nul, rest = field.partition(b"\0")
    if not nul or rest.strip(b"\0"):
        raise AduError("bad %s field" % what)
    return check_text(text.decode("latin-1"), pattern, what)


def check_newer(from_v, to_v):
    number = lambda v: [int(n) for n in v.split(".")] + [0] * (3 - v.count("."))
    if number(to_v) <= number(from_v):
        raise AduError("%s is not newer than %s: updates never go backwards" % (to_v, from_v))


def keygen(key_path, passphrase=None):
    parent = os.path.realpath(os.path.dirname(os.path.abspath(key_path)))
    if os.path.commonpath([parent, REPO]) == REPO:
        raise AduError("keep the signing key out of the repository, where it could be committed")
    for p in (key_path, key_path + ".pub"):
        # never overwrite a key: devices that trust the old one would refuse updates
        if os.path.lexists(p):
            raise FileExistsError(17, "exists", p)
    key = Ed25519PrivateKey.generate()
    lock = serialization.BestAvailableEncryption(passphrase) if passphrase else serialization.NoEncryption()
    pem = key.private_bytes(serialization.Encoding.PEM, serialization.PrivateFormat.PKCS8, lock)
    pub = key.public_key().public_bytes(serialization.Encoding.Raw, serialization.PublicFormat.Raw)
    os.makedirs(parent, mode=0o700, exist_ok=True)
    fd = os.open(key_path, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
    with os.fdopen(fd, "wb") as f:
        f.write(pem)
    with open(key_path + ".pub", "x") as f:
        f.write(pub.hex() + "\n")


def load_private(path, ask=lambda: getpass.getpass("Passphrase for the signing key: ").encode()):
    f, st = open_regular(path)
    with f:
        if st.st_mode & 0o077:
            raise AduError("%s can be read by others; run: chmod 600 %s" % (path, path))
        pem = f.read(16384)
    password = ask() if b"ENCRYPTED" in pem else None
    try:
        key = serialization.load_pem_private_key(pem, password=password)
    except (TypeError, ValueError):
        raise AduError("could not open the signing key (wrong passphrase?)")
    if not isinstance(key, Ed25519PrivateKey):
        raise AduError("%s is not an Ed25519 key" % path)
    return key


def load_public(path):
    with open(path) as f:
        return Ed25519PublicKey.from_public_bytes(bytes.fromhex(f.read().strip()))


def read_adu(path, public=None):
    """The header as a dict, and the patch bytes. The signature is checked when a key is
    given; only `info` may leave it out."""
    f, st = open_regular(path)
    with f:
        if st.st_size > BODY_AT + MAX_PATCH:
            raise AduError("far too large to be an .ADU file")
        data = f.read(BODY_AT + MAX_PATCH + 1)
    if len(data) < BODY_AT:
        raise AduError("too short to be an .ADU file")
    head, sig, body = data[:HEADER.size], data[HEADER.size:BODY_AT], data[BODY_AT:]
    (magic, hsize, fmt, variant, from_v, to_v, old_size, new_size, patch_size,
     old_sha, new_sha, patch_sha, wlog, zero) = HEADER.unpack(head)
    if magic != MAGIC or hsize != HEADER.size or fmt != FORMAT:
        raise AduError("not an .ADU file this tool understands")
    if public is not None:
        try:
            public.verify(sig, head)
        except InvalidSignature:
            raise AduError("bad signature: not signed with this key, or the header was changed")
    variant = read_text(variant, VARIANT_RE, "variant")
    from_v = read_text(from_v, VERSION_RE, "from version")
    to_v = read_text(to_v, VERSION_RE, "to version")
    check_newer(from_v, to_v)
    if not (0 < old_size <= MAX_SYSTEM and 0 < new_size <= MAX_SYSTEM):
        raise AduError("impossible file sizes")
    if zero != bytes(12) or wlog != window_log_for(old_size, new_size):
        raise AduError("bad header")
    if len(body) != patch_size or patch_size > MAX_PATCH or hashlib.sha256(body).digest() != patch_sha:
        raise AduError("the patch is damaged or cut short")
    return ({"variant": variant, "from": from_v, "to": to_v,
             "old_size": old_size, "new_size": new_size, "patch_size": patch_size,
             "old_sha": old_sha, "new_sha": new_sha, "window_log": wlog}, body)


def apply(adu_path, old_path, out_path, public, variant=None):
    """Builds the new file in a private directory and gives it its name only once it checks out."""
    if public is None:
        raise AduError("no public key: refusing to apply an unverified patch")
    h, body = read_adu(adu_path, public)
    if variant and h["variant"] != variant:
        raise AduError("this patch is for %r, not %r" % (h["variant"], variant))
    if os.path.exists(out_path) and os.path.samefile(out_path, old_path):
        raise AduError("refusing to write over the old file")
    if os.path.lexists(out_path):
        raise AduError("%s already exists; not overwriting it" % out_path)
    old_sha, old_size = sha256_file(old_path)
    if (old_sha, old_size) != (h["old_sha"], h["old_size"]):
        raise AduError("the old file is not version %s (%s): download the full system instead"
                       % (h["from"], h["variant"]))
    out_dir = os.path.dirname(os.path.abspath(out_path))
    with tempfile.TemporaryDirectory(dir=out_dir, prefix=".adu-") as tmp:
        patch, built, log = (os.path.join(tmp, n) for n in ("patch.zst", "new", "zstd.log"))
        with open(patch, "wb") as f:
            f.write(body)
        cmd = ["zstd", "-d", "-q", "-c", "--long=%d" % h["window_log"],
               "--patch-from=" + os.path.abspath(old_path), patch]
        digest, size = hashlib.sha256(), 0
        with open(log, "w+b") as errors, open(built, "wb") as f:
            with subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=errors) as p:
                while chunk := p.stdout.read(1 << 20):
                    size += len(chunk)
                    if size > h["new_size"]:
                        p.kill()
                        raise AduError("the patch makes more than the header says")
                    digest.update(chunk)
                    f.write(chunk)
            if p.returncode:
                errors.seek(0)
                raise AduError("zstd failed: " + errors.read(500).decode("ascii", "replace").strip())
            if (digest.digest(), size) != (h["new_sha"], h["new_size"]):
                raise AduError("the result does not match the new version")
            f.flush()
            os.fsync(f.fileno())                     # on the disk before it has its real name
        os.link(built, out_path)                     # fails, rather than replaces, if it appeared meanwhile
        dir_fd = os.open(out_dir, os.O_RDONLY)
        try:
            os.fsync(dir_fd)
        finally:
            os.close(dir_fd)
    return h


def make(old_path, new_path, out_path, from_v, to_v, variant, key):
    check_text(variant, VARIANT_RE, "variant")
    check_text(from_v, VERSION_RE, "from version")
    check_text(to_v, VERSION_RE, "to version")
    check_newer(from_v, to_v)
    if os.path.lexists(out_path):
        raise AduError("%s already exists; not overwriting it" % out_path)
    old_sha, old_size = sha256_file(old_path)
    new_sha, new_size = sha256_file(new_path)
    if old_sha == new_sha:
        raise AduError("the two files are identical")
    if not old_size or not new_size:
        raise AduError("empty file")
    wlog = window_log_for(old_size, new_size)
    with tempfile.TemporaryDirectory() as tmp:
        patch = os.path.join(tmp, "patch.zst")
        subprocess.run(["zstd", "-19", "-q", "--long=%d" % wlog, "--patch-from=" + os.path.abspath(old_path),
                        os.path.abspath(new_path), "-o", patch], check=True)
        with open(patch, "rb") as f:
            body = f.read()
        names = [s.encode("ascii") for s in (variant, from_v, to_v)]
        head = HEADER.pack(MAGIC, HEADER.size, FORMAT, *names, old_size, new_size, len(body),
                           old_sha, new_sha, hashlib.sha256(body).digest(), wlog, bytes(12))
        draft = os.path.join(tmp, "draft.adu")
        with open(draft, "wb") as f:
            f.write(head + key.sign(head) + body)
        # never hand out a patch that has not been seen to rebuild the new file
        apply(draft, old_path, os.path.join(tmp, "check"), key.public_key(), variant)
        with open(draft, "rb") as f:
            blob = f.read()
    with open(out_path, "xb") as f:
        f.write(blob)
    return len(blob), new_size


def main(argv=None):
    ap = argparse.ArgumentParser(description="Make and apply Am-Droid Update (.ADU) patches.")
    sub = ap.add_subparsers(dest="cmd", required=True)
    p = sub.add_parser("keygen", help="make a signing key")
    p.add_argument("--key", default=DEFAULT_KEY)
    p.add_argument("--no-passphrase", action="store_true", help="store the key unprotected (not advised)")
    p = sub.add_parser("make", help="make a patch from OLD to NEW")
    p.add_argument("old"); p.add_argument("new")
    p.add_argument("--from", dest="from_v", required=True)
    p.add_argument("--to", dest="to_v", required=True)
    p.add_argument("--variant", required=True, help="desktop or touch")
    p.add_argument("--key", default=DEFAULT_KEY)
    p.add_argument("-o", "--out", required=True)
    p = sub.add_parser("info", help="show what a patch says it is")
    p.add_argument("adu"); p.add_argument("--pub", help="also check the signature")
    p = sub.add_parser("apply", help="rebuild NEW from OLD and a patch")
    p.add_argument("adu"); p.add_argument("old")
    p.add_argument("--pub", default=DEFAULT_KEY + ".pub")
    p.add_argument("--variant")
    p.add_argument("-o", "--out", required=True)
    a = ap.parse_args(argv)
    try:
        if a.cmd == "keygen":
            word = None
            if not a.no_passphrase:
                word = getpass.getpass("New passphrase (12 characters or more): ")
                if len(word) < 12:
                    raise AduError("too short")
                if getpass.getpass("Again: ") != word:
                    raise AduError("they differ")
            keygen(a.key, word.encode() if word else None)
            print("signing key (keep private, back it up): %s\npublic key: %s.pub" % (a.key, a.key))
        elif a.cmd == "make":
            n, full = make(a.old, a.new, a.out, a.from_v, a.to_v, a.variant, load_private(a.key))
            print("%s: %s %s -> %s, %.1f KB (the new file is %.1f MB); checked by applying it"
                  % (a.out, a.variant, a.from_v, a.to_v, n / 1024, full / 1e6))
        elif a.cmd == "info":
            h, _ = read_adu(a.adu, load_public(a.pub) if a.pub else None)
            print("variant  %s\nversions %s -> %s\nold      %d bytes  %s\nnew      %d bytes  %s\npatch    %d bytes\nsignature %s"
                  % (h["variant"], h["from"], h["to"], h["old_size"], h["old_sha"].hex()[:16],
                     h["new_size"], h["new_sha"].hex()[:16], h["patch_size"],
                     "good" if a.pub else "NOT CHECKED (give --pub)"))
        else:
            h = apply(a.adu, a.old, a.out, load_public(a.pub), a.variant)
            print("%s: now %s %s, checksum matches" % (a.out, h["variant"], h["to"]))
    except FileExistsError as e:
        sys.exit("adu: %s already exists; not overwriting it" % e.filename)
    except (AduError, OSError, ValueError, subprocess.CalledProcessError) as e:
        sys.exit("adu: %s" % e)


if __name__ == "__main__":
    main()
