#!/bin/bash
# Vendors BearSSL (the TLS library behind HTTPS in the kernel) into out/bearssl/.
#   BearSSL 0.6   SSL/TLS by Thomas Pornin                                   MIT
# The release tarball is checked against the SHA-256 below before it is used. The Makefile
# runs this when out/bearssl/.done is missing. Needs: curl, tar, sha256sum. Run from the
# repository root.
set -euo pipefail
OUT=$(pwd)/out/bearssl
SRC=$OUT/src
mkdir -p "$SRC"

VER=0.6
TARBALL=bearssl-$VER.tar.gz
URL=https://bearssl.org/$TARBALL
SHA=6705bba1714961b41a728dfc5debbe348d2966c117649392f8c8139efc83ff14

f=$SRC/$TARBALL
if [ ! -f "$f" ] || ! echo "$SHA  $f" | sha256sum -c --quiet - 2>/dev/null; then
    echo "bearssl: downloading $TARBALL"
    curl -sSfL -o "$f.part" "$URL"
    mv "$f.part" "$f"
fi
echo "$SHA  $f" | sha256sum -c --quiet - || { echo "bearssl: $TARBALL does not match its checksum"; exit 1; }

DIR=$SRC/bearssl-$VER
if [ ! -f "$DIR/inc/bearssl.h" ]; then
    rm -rf "$DIR"
    tar -C "$SRC" -xf "$f"
fi
[ -f "$DIR/src/ssl/ssl_client_full.c" ] || { echo "bearssl: sources missing from the tarball"; exit 1; }

touch "$OUT/.done"
echo "bearssl: ready at $DIR"
