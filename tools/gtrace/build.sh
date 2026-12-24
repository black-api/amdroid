#!/bin/sh
# Build the GTK3 interposer. Requires gcc + gtk+-3.0 headers (libgtk-3-dev).
set -e
cd "$(dirname "$0")"
gcc -shared -fPIC -O2 -Wall -o libgtrace.so gtrace.c -ldl $(pkg-config --cflags --libs gtk+-3.0)
echo "built libgtrace.so"
