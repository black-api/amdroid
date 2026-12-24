#!/bin/sh
# Build the Xlib interposer. Requires gcc + X11 headers (libx11-dev).
set -e
cd "$(dirname "$0")"
gcc -shared -fPIC -O2 -Wall -o libxtrace.so xtrace.c -ldl
echo "built libxtrace.so"
