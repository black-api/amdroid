#!/bin/bash
# Builds and runs the HD Audio path test (src/kernel/drivers/hdapath.c against made-up codecs).
set -e
cd "$(dirname "$0")/../.."
OUT=${TMPDIR:-/tmp}/hdatest.$$
gcc -O1 -g -Wall -Wno-unused-function -Iinclude -o $OUT tools/hdatest/hdatest.c src/kernel/drivers/hdapath.c
rc=0
$OUT || rc=1
rm -f $OUT
exit $rc
