#!/bin/bash
# Builds and runs the Wi-Fi logic test (src/kernel/net/wifi.c against a made-up radio and access point).
set -e
cd "$(dirname "$0")/../.."
OUT=${TMPDIR:-/tmp}/wifitest.$$
gcc -O1 -g -Wall -Wno-unused-function -Iinclude -o $OUT tools/wifitest/wifitest.c src/kernel/net/wifi.c src/kernel/net/ieee80211.c src/kernel/net/wpa_sm.c src/kernel/net/ccmp.c src/kernel/crypto/sha1.c src/kernel/crypto/aes.c
$OUT; rc=$?
rm -f $OUT
exit $rc
