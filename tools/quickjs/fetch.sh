#!/bin/bash
# Vendors quickjs-ng (the browser's JavaScript engine) into out/quickjs/.
#   quickjs-ng 0.18.0   QuickJS fork: ES2023, BigInt, full stdlib          MIT
# The release tarball is checked against the SHA-256 below before it is used. We do NOT
# run quickjs-ng's own CMake build: Husser compiles the four core sources directly, as
# freestanding ring-3 objects, against the shim in src/user/husser/shim/qjs. This script
# only downloads, verifies and extracts; the Makefile runs it when out/quickjs/.done is
# missing. Needs: curl, tar, sha256sum. Run from the repository root.
set -euo pipefail
ROOT=$(pwd)
OUT=$ROOT/out/quickjs
SRC=$OUT/src
mkdir -p "$SRC"

VER=0.18.0
TARBALL=quickjs-ng-$VER.tar.gz
URL=https://github.com/quickjs-ng/quickjs/archive/refs/tags/v$VER.tar.gz
SHA=28bcd89aa3683fd2a946537e5ce3f11cc46b5cbf3383c7561aaef3df5ff9f1dd

f=$SRC/$TARBALL
if [ ! -f "$f" ] || ! echo "$SHA  $f" | sha256sum -c --quiet - 2>/dev/null; then
    echo "quickjs: downloading $TARBALL"
    curl -sSfL -o "$f.part" "$URL"
    mv "$f.part" "$f"
fi
echo "$SHA  $f" | sha256sum -c --quiet - || { echo "quickjs: $TARBALL does not match its checksum"; exit 1; }

# Extract into out/quickjs/src/quickjs-<ver> (the archive's top dir is quickjs-<ver>).
DIR=$SRC/quickjs-$VER
if [ ! -f "$DIR/quickjs.c" ]; then
    rm -rf "$DIR"
    tar -C "$SRC" -xf "$f"
fi

# The four core sources plus their headers are all we compile; the rest (CLI, libc
# module, tests, generators) is left in place but unused.
for req in quickjs.c libregexp.c libunicode.c dtoa.c quickjs.h cutils.h list.h \
           quickjs-atom.h quickjs-opcode.h libregexp.h libregexp-opcode.h \
           libunicode.h libunicode-table.h dtoa.h quickjs-c-atomics.h \
           builtin-array-fromasync.h builtin-iterator-zip.h builtin-iterator-zip-keyed.h; do
    [ -f "$DIR/$req" ] || { echo "quickjs: expected $req missing from the tarball"; exit 1; }
done

touch "$OUT/.done"
echo "quickjs: ready at $DIR"
