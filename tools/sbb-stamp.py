#!/usr/bin/env python3
"""Write the SBB kernel-code stamp into a linked Am-Droid ELF.

At boot the kernel hashes [_sbb_code_start, _sbb_code_end) and compares the
result with sbb_stamp[32] (src/kernel/sbb/sbb.c). This tool computes the same
hash from the ELF file and writes it into that array. The array lives in
.sbb_digest, outside the hashed range (linker.ld), so the digest never hashes
itself.

usage: sbb-stamp.py ELF [check]
  no mode   stamp the file (writes the 32 bytes)
  check     only compare what is stored with what the file hashes to
"""
import hashlib
import struct
import sys


def fail(msg):
    sys.exit("sbb-stamp: " + msg)


def main():
    if len(sys.argv) < 2:
        fail("usage: sbb-stamp.py ELF [check]")
    path = sys.argv[1]
    check = len(sys.argv) > 2 and sys.argv[2] == "check"
    data = bytearray(open(path, "rb").read())
    if data[:4] != b"\x7fELF" or data[4] != 2 or data[5] != 1:
        fail("not a little-endian ELF64 file: " + path)

    e_phoff, e_shoff = struct.unpack_from("<QQ", data, 0x20)
    e_phentsize, e_phnum, e_shentsize, e_shnum = struct.unpack_from("<HHHH", data, 0x36)

    # loaded segments: virtual address -> file offset
    segs = []
    for i in range(e_phnum):
        off = e_phoff + i * e_phentsize
        p_type = struct.unpack_from("<I", data, off)[0]
        p_offset, p_vaddr, _p_paddr, p_filesz = struct.unpack_from("<QQQQ", data, off + 8)
        if p_type == 1:
            segs.append((p_vaddr, p_filesz, p_offset))

    # symbols from .symtab
    syms = {}
    for i in range(e_shnum):
        off = e_shoff + i * e_shentsize
        _sh_name, sh_type = struct.unpack_from("<II", data, off)
        sh_offset, sh_size, sh_link, _info, _align, sh_entsize = struct.unpack_from(
            "<QQIIQQ", data, off + 24)
        if sh_type != 2:  # SHT_SYMTAB
            continue
        strtab = struct.unpack_from("<Q", data, e_shoff + sh_link * e_shentsize + 24)[0]
        for k in range(sh_size // sh_entsize):
            so = sh_offset + k * sh_entsize
            st_name, st_shndx = struct.unpack_from("<IH", data, so)
            st_value = struct.unpack_from("<Q", data, so + 8)[0]
            if st_shndx == 0:  # undefined
                continue
            end = data.index(b"\0", strtab + st_name)
            name = data[strtab + st_name:end].decode()
            if name:
                syms[name] = st_value

    for need in ("__sbb_code_start", "__sbb_code_end", "sbb_stamp"):
        if need not in syms:
            fail("symbol %s not found (linked with linker.ld? stripped?)" % need)
    start = syms["__sbb_code_start"]
    end = syms["__sbb_code_end"]
    stamp = syms["sbb_stamp"]
    if end <= start:
        fail("empty measurement range (__sbb_code_start >= __sbb_code_end)")
    if start <= stamp < end:
        fail("sbb_stamp is inside the hashed range: fix linker.ld")

    def seg_for(v):
        for va, fsz, poff in segs:
            if va <= v < va + fsz:
                return va, fsz, poff
        fail("address 0x%x is not in a loaded segment" % v)

    def read_range(a, b):
        out = bytearray()
        while a < b:
            found = None
            for va, fsz, poff in segs:
                if va <= a < va + fsz:
                    found = (va, fsz, poff)
                    break
            if found is None:
                # gap between segments (alignment padding): not in the file,
                # but present as zeros in memory; hash a zero byte and move on.
                out.append(0)
                a += 1
                continue
            va, fsz, poff = found
            n = min(b - a, va + fsz - a)
            out += data[poff + (a - va): poff + (a - va) + n]
            a += n
        return bytes(out)

    digest = hashlib.sha256(read_range(start, end)).digest()
    va, _fsz, poff = seg_for(stamp)
    stamp_off = poff + (stamp - va)
    if stamp_off + 32 > len(data):
        fail("sbb_stamp is not 32 bytes inside the file")

    if check:
        stored = bytes(data[stamp_off:stamp_off + 32])
        if stored == b"\0" * 32:
            print("sbb-stamp: not stamped")
            sys.exit(1)
        ok = stored == digest
        print("sbb-stamp: %s" % ("ok" if ok else "MISMATCH"))
        if not ok:
            print("  stored %s" % stored.hex())
            print("  file   %s" % digest.hex())
        sys.exit(0 if ok else 1)

    data[stamp_off:stamp_off + 32] = digest
    open(path, "wb").write(data)
    print("sbb-stamp: %s: code 0x%x-0x%x sha256 %s" % (path, start, end, digest.hex()))


if __name__ == "__main__":
    main()
