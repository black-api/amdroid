#!/bin/bash
# Builds and runs the Wi-Fi logic test (src/kernel/net/wifi.c against a made-up radio and access point), the driver-table test and the firmware test.
set -e
cd "$(dirname "$0")/../.."
OUT=${TMPDIR:-/tmp}/wifitest.$$
gcc -O1 -g -Wall -Wno-unused-function -Iinclude -o $OUT tools/wifitest/wifitest.c src/kernel/net/wifi.c src/kernel/net/ieee80211.c src/kernel/net/wpa_sm.c src/kernel/net/ccmp.c src/kernel/crypto/sha1.c src/kernel/crypto/aes.c
$OUT; rc=$?
rm -f $OUT
# the driver table and the hardware detection
OUT2=${TMPDIR:-/tmp}/drvtest.$$
gcc -O1 -g -Wall -Wno-unused-function -Iinclude -o $OUT2 tools/wifitest/drvtest.c src/kernel/net/wifidrv.c src/kernel/net/wireless.c
$OUT2; rc2=$?
rm -f $OUT2
# the Intel firmware from the data disk and from the network
OUT3=${TMPDIR:-/tmp}/fwtest.$$
gcc -O1 -g -Wall -Wno-unused-function -Iinclude -o $OUT3 tools/wifitest/fwtest.c src/kernel/drivers/iwl_fw.c src/kernel/drivers/iwl_fwdisk.c src/kernel/crypto/sha256.c
$OUT3; rc3=$?
rm -f $OUT3
[ $rc -eq 0 ] && [ $rc2 -eq 0 ] && [ $rc3 -eq 0 ]; exit $?
