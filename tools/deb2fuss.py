#!/usr/bin/env python3
"""deb2fuss - package a Linux .deb as an Am-Droid .adp.

    python3 tools/deb2fuss.py <package.deb> [-o OUT.ADP] [--id ID] [--name NAME] [--keep]
    python3 tools/deb2fuss.py <package.deb> --recreate   (delegate to la-convertor: GUI + functions recreated in Fuss)

A .deb is an ar archive holding control.tar.* (metadata) and data.tar.*
(the files). deb2fuss reads both, then builds an ordinary Fuss .adp:

  * app.manifest from the deb's control fields (id from Package, version,
    maintainer as author, description trimmed into desc)
  * every regular file from data.tar.* stored flat under an 8.3 name
    (DATA0001.TXT, ...) with INDEX.TXT mapping each stored name back to
    its original path; files over --max-file (default 32 MiB) are skipped
    and counted; symlinks/dirs are recorded in the index, not stored
  * a generated MAIN.FAS launcher (plain fb_text, needs only amdroid1+)
    that shows the package info and the index, scrollable with j/k,
    space, PgUp/PgDn-style keys and the wheel

The .deb's native binary (if any) is stored as data and can run under
the kernel Linux ABI: static ELFs via `runlinux APPS/<ID>/DATA####.DAT`
in the shell; for dynamically linked binaries use --recreate, which
bundles the host interpreter/libraries and adds a Run Linux button.
deb2fuss otherwise gets you a proper .amdroid package carrying the
app's files and metadata. The kernel package security scan may also
refuse a .adp whose stored binary contains whole-word matches for
sensitive paths; the tool warns about big binaries so there are no surprises.
"""
import argparse
import io
import os
import re
import shutil
import subprocess
import sys
import tarfile

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
sys.path.insert(0, HERE)

import permscan  # noqa: E402  (auto-detect manifest permissions from package contents)

# ---------------------------------------------------------------- ar (deb)

def read_ar(data):
    """Yield (name, bytes) for each member of a .deb ar archive."""
    if not data.startswith(b"!<arch>\n"):
        raise SystemExit("deb2fuss: not a .deb (bad ar magic)")
    pos = 8
    members = {}
    longnames = b""
    while pos + 60 <= len(data):
        hdr = data[pos:pos + 60]
        if hdr[58:60] != b"`\n":
            break
        name = hdr[0:16].decode("utf-8", "replace").strip()
        try:
            size = int(hdr[48:58].decode().strip() or "0")
        except ValueError:
            break
        body = data[pos + 60:pos + 60 + size]
        if name == "//":
            longnames = body
        elif name == "/SYM64/":
            pass
        elif name.startswith("/") and name[1:].isdigit():
            off = int(name[1:])
            end = longnames.find(b"\n", off)
            real = longnames[off:end if end >= 0 else len(longnames)].decode("utf-8", "replace")
            members[real.rstrip("/")] = body
        else:
            members[name.rstrip("/")] = body
        pos += 60 + size + (size & 1)
    return members

# ---------------------------------------------------------------- tar

def open_tar(blob):
    """Open a tar.* blob (gz/xz/bz2/zst/plain), falling back to zstd -dc."""
    try:
        return tarfile.open(fileobj=io.BytesIO(blob), mode="r:*")
    except tarfile.TarError:
        zstd = shutil.which("zstd")
        if not zstd:
            raise
        raw = subprocess.run([zstd, "-dc"], input=blob, capture_output=True).stdout
        if not raw:
            raise SystemExit("deb2fuss: cannot decompress this tar (need zstd)")
        return tarfile.open(fileobj=io.BytesIO(raw), mode="r:")

def parse_control(text):
    fields = {}
    key = None
    for line in text.splitlines():
        if line[:1] in (" ", "\t") and key:
            fields[key] += "\n" + line.strip()
        elif ":" in line:
            key, _, val = line.partition(":")
            fields[key.strip()] = val.strip()
    return fields

# ---------------------------------------------------------------- naming

def deb_id(package):
    s = re.sub(r"[^A-Za-z0-9_.-]", "", package or "")
    s = s.split("+")[0].replace("-", "_").replace(".", "_").upper()
    return (s[:8] or "DEBAPP")

def stored_ext(orig):
    base = orig.rsplit("/", 1)[-1]
    ext = base.rsplit(".", 1)[-1] if "." in base else ""
    ext = re.sub(r"[^A-Za-z0-9]", "", ext).upper()[:3]
    return ext or "DAT"

def fuss_str(s):
    s = "".join(c if 32 <= ord(c) <= 126 else "?" for c in s)
    return '"' + s.replace("\\", "\\\\").replace('"', '\\"') + '"'

# ---------------------------------------------------------------- launcher

LAUNCHER = r'''# __NAME__ - packaged from __SRC__ by deb2fuss (tools/deb2fuss.py).
# The .deb's files are stored flat in this package (DATA#### names);
# INDEX.TXT maps them back to their original Linux paths. The native
# Linux binary inside is stored as data and runs under the kernel Linux
# ABI from the shell (runlinux APPS/<ID>/DATA####.DAT); use deb2fuss
# --recreate for a recreated app with a Run Linux button.
neg1 = 0 - 1
w = fb_width()
h = fb_height()
bg = rgb(24, 28, 36)
barc = rgb(16, 20, 28)
txt = rgb(232, 238, 246)
dim = rgb(150, 162, 182)
acc = rgb(255, 150, 40)
INFO = __INFO__
LINES = __LINES__
off = 0
maxoff = len(LINES) - 18
if maxoff < 0 { maxoff = 0 }
running = true
while running {
    fb_rect(0, 0, w, h, bg)
    fb_rect(0, 0, w, 34, barc)
    fb_text(14, 9, "DEB2FUSS PACKAGE", acc, barc)
    iy = 0
    while iy < len(INFO) {
        fb_text(14, 44 + iy * 18, INFO[iy], txt, bg)
        iy = iy + 1
    }
    topy = 44 + len(INFO) * 18 + 8
    li = 0
    while li < 18 and off + li < len(LINES) {
        fb_text(14, topy + li * 18, LINES[off + li], txt, bg)
        li = li + 1
    }
    fb_text(14, h - 22, "j/k or wheel: scroll    Esc: exit", dim, bg)
    fb_present()
    k = poll_key()
    while k != neg1 {
        if k == 27 { running = false }
        if k == 106 { off = off + 1 }
        if k == 107 { off = off - 1 }
        if k == 32 { off = off + 18 }
        if k == 150 { off = off + 3 }
        if k == 151 { off = off - 3 }
        if off < 0 { off = 0 }
        if off > maxoff { off = maxoff }
        k = poll_key()
    }
    sleep_ms(16)
}
'''

# ---------------------------------------------------------------- build

def main():
    ap = argparse.ArgumentParser(description="Package a Linux .deb as an Am-Droid .adp")
    ap.add_argument("deb")
    ap.add_argument("-o", "--out")
    ap.add_argument("--id")
    ap.add_argument("--name")
    ap.add_argument("--workdir")
    ap.add_argument("--max-file", type=int, default=32 * 1024 * 1024,
                    help="skip data files larger than this many bytes (default 33554432)")
    ap.add_argument("--keep", action="store_true", help="keep the generated project dir")
    ap.add_argument("--recreate", action="store_true",
                    help="recreate the GUI/functions in Fuss (delegate to tools/la-convertor.py)")
    ap.add_argument("--fast", "-f", action="store_true",
                    help="forwarded with --recreate: skip slow optional converter passes")
    args = ap.parse_args()

    if args.recreate:
        cmd = [sys.executable, os.path.join(HERE, "la-convertor.py"), args.deb]
        if args.out:
            cmd += ["-o", args.out]
        if args.id:
            cmd += ["--id", args.id]
        if args.name:
            cmd += ["--name", args.name]
        if args.workdir:
            cmd += ["--workdir", args.workdir]
        cmd += ["--max-file", str(args.max_file)]
        if args.keep:
            cmd += ["--keep"]
        if args.fast:
            cmd += ["--fast"]
        return subprocess.run(cmd).returncode

    src = os.path.abspath(args.deb)
    if not os.path.isfile(src):
        raise SystemExit(f"deb2fuss: no such file: {src}")
    members = read_ar(open(src, "rb").read())
    ctrl_key = next((k for k in members if k.startswith("control.tar")), None)
    data_key = next((k for k in members if k.startswith("data.tar")), None)
    if not ctrl_key or not data_key:
        raise SystemExit(f"deb2fuss: {src} has no control.tar/data.tar members")

    ctrl_text = ""
    with open_tar(members[ctrl_key]) as tf:
        for m in tf.getmembers():
            if m.isfile() and m.name.rstrip("/").endswith("control"):
                ctrl_text = tf.extractfile(m).read().decode("utf-8", "replace")
                break
    ctrl = parse_control(ctrl_text)

    package = ctrl.get("Package", "debapp")
    version = re.sub(r"[^A-Za-z0-9.+_-]", "", ctrl.get("Version", "1.0")) or "1.0"
    arch = ctrl.get("Architecture", "?")
    maintainer = ctrl.get("Maintainer", "deb2fuss")[:48]
    desc0 = ctrl.get("Description", "").split("\n")[0].strip()
    app_id = deb_id(args.id or package)
    app_name = (args.name or package)[:32]

    workdir = args.workdir or _mkworkdir(app_id)
    os.makedirs(workdir, exist_ok=True)

    index = []
    stored = 0
    skipped_big = 0
    skipped_other = 0
    elf_found = ""
    with open_tar(members[data_key]) as tf:
        for m in tf.getmembers():
            path = m.name
            if m.issym() or m.islnk():
                index.append(f"{path}  ->  (symlink, not stored)")
                skipped_other += 1
                continue
            if not m.isfile():
                continue
            if m.size > args.max_file:
                index.append(f"{path}  ->  SKIPPED ({m.size} bytes > cap)")
                skipped_big += 1
                continue
            stored += 1
            sname = f"DATA{stored:04d}.{stored_ext(path)}"
            blob = tf.extractfile(m).read()
            if blob[:4] == b"\x7fELF" and not elf_found:
                elf_found = path
            with open(os.path.join(workdir, sname), "wb") as f:
                f.write(blob)
            index.append(f"{path}  ->  {sname}  ({m.size})")

    # CONTROL.TXT: the deb's own metadata, for the record
    with open(os.path.join(workdir, "CONTROL.TXT"), "w") as f:
        f.write(ctrl_text or "(no control file found)\n")

    with open(os.path.join(workdir, "INDEX.TXT"), "w") as f:
        f.write(f"From {os.path.basename(src)}: {package} {version} ({arch})\n")
        for line in index:
            f.write(line + "\n")

    info = [
        f"{package}  version {version}  ({arch})",
        f"from {os.path.basename(src)}",
    ]
    if desc0:
        info.append(desc0[:72])
    info.append(f"files stored: {stored}   skipped big: {skipped_big}   links: {skipped_other}")
    if elf_found:
        info.append(f"native ELF stored as data: {elf_found}")
        info.append("runs via runlinux (Linux ABI); --recreate bundles dynamic libs")
    info.append("stored names are in INDEX.TXT (DATA####)")

    lines = index[:160]
    if len(index) > len(lines):
        lines.append(f"... and {len(index) - len(lines)} more (see INDEX.TXT)")
    code = (LAUNCHER
            .replace("__NAME__", app_name)
            .replace("__SRC__", os.path.basename(src))
            .replace("__INFO__", "[" + ", ".join(fuss_str(x) for x in info) + "]")
            .replace("__LINES__", "[" + ", ".join(fuss_str(x) for x in lines) + "]"))
    with open(os.path.join(workdir, "MAIN.FAS"), "w") as f:
        f.write(code)

    hello_icon = os.path.join(ROOT, "examples", "apps", "hello", "ICON")
    if os.path.isfile(hello_icon):
        shutil.copyfile(hello_icon, os.path.join(workdir, "ICON"))

    desc = f"{package} {version} ({arch}) packaged from a .deb by deb2fuss"[:110]
    # permissions auto-detected from everything going into the package
    # (mirrors the kernel installer's blocking scan) — never hardcode.
    detected_perms = permscan.detect_perms_in_dir(workdir) or ["framebuffer", "input"]
    perms_str = ",".join(detected_perms)
    print(f"perms (auto-detected from package contents): {perms_str}")
    manifest = (
        f"id={app_id}\n"
        f"name={app_name}\n"
        f"version={version}\n"
        f"author={maintainer}\n"
        "icon=10\n"
        f"desc={desc}\n"
        f"perms={perms_str}\n"
        "requires=amdroid1+\n"
        "entry=MAIN.FAS\n"
    )
    with open(os.path.join(workdir, "app.manifest"), "w") as f:
        f.write(manifest)

    section = (ctrl.get("Section", "Creative").split("/")[0].strip().capitalize() or "Creative")
    with open(os.path.join(workdir, "store.meta"), "w") as f:
        f.write(
            f"id={app_id}\nname={app_name}\ncategory={section}\ncolor=5A6B84\n"
            f"tagline=Packaged from a .deb by deb2fuss\n"
            f"about={app_name} {version} ({arch}), packaged from {os.path.basename(src)} by deb2fuss: "
            f"{stored} files stored flat as DATA#### names (INDEX.TXT maps them to the original paths). "
            "The native Linux binary is stored as data - Am-Droid cannot run glibc ELFs yet.\n"
        )

    out = args.out or os.path.join(os.getcwd(), f"{app_id}.ADP")
    r = subprocess.run([sys.executable, os.path.join(HERE, "adp-build.py"), workdir, "-o", out],
                       capture_output=True, text=True)
    sys.stdout.write(r.stdout)
    if r.returncode != 0:
        sys.stderr.write(r.stderr)
        raise SystemExit(f"deb2fuss: adp-build failed (project kept at {workdir})")
    print(f"deb2fuss: {package} {version} ({arch}) -> {out}")
    print(f"deb2fuss: {stored} files stored, {skipped_big} skipped (>{args.max_file} B), "
          f"{skipped_other} links noted; project at {workdir}")
    if elf_found:
        print(f"deb2fuss: note: native ELF {elf_found} is stored as data, not runnable on Am-Droid yet")
    if not args.keep and not args.workdir:
        shutil.rmtree(workdir, ignore_errors=True)
    return 0

def _mkworkdir(app_id):
    import tempfile
    base = os.environ.get("TMPDIR") or "/tmp/opencode"
    os.makedirs(base, exist_ok=True)
    return tempfile.mkdtemp(prefix=f"deb2fuss-{app_id}-", dir=base)

if __name__ == "__main__":
    raise SystemExit(main())
