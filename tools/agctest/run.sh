#!/bin/bash
# Builds and runs the microphone automatic-volume test (src/kernel/tel/micagc.c).
set -e
cd "$(dirname "$0")/../.."
OUT=${TMPDIR:-/tmp}/agctest.$$
gcc -O1 -g -Wall -Wno-unused-function -Iinclude -o $OUT tools/agctest/agctest.c src/kernel/tel/micagc.c -lm
rc=0
$OUT || rc=1
rm -f $OUT
exit $rc
