#!/bin/bash
# Builds and runs the clock test (src/kernel/net/netclock.c against a made-up network and BIOS clock).
# Each scenario is its own process, because the module keeps its state in statics.
set -e
cd "$(dirname "$0")/../.."
OUT=${TMPDIR:-/tmp}/clocktest.$$
gcc -O1 -g -Wall -Wno-unused-function -Iinclude -o $OUT tools/clocktest/clocktest.c src/kernel/net/netclock.c
rc=0
for sc in 0 1 2 3 4 5 6 7 8 9; do $OUT $sc || rc=1; done
rm -f $OUT
exit $rc
