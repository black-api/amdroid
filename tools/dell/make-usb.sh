#!/bin/sh
# Writes the Am-Droid ISO to a USB stick (or an SD card in a USB card reader) so the Dell can boot it.
#   sudo tools/dell/make-usb.sh [out/amdroid-e6430.iso] /dev/sdX
# The whole drive is overwritten. Boot it from the F12 menu ("USB Storage Device").
# If you also want the stick to keep Am-Droid's own files (settings, accounts), use make-bootable-sd.sh.
set -e
. "$(dirname "$0")/lib.sh"
ISO=out/amdroid-e6430.iso
if [ $# -ge 2 ]; then ISO=$1; shift; fi
DEV=$1
[ -n "$DEV" ] || die "usage: $0 [iso] /dev/sdX"
[ -f "$ISO" ] || die "no ISO at $ISO (build it with: make amdroid-e6430.iso)"
check_target "$DEV"
echo "Writing $ISO to $DEV ..."
dd if="$ISO" of="$DEV" bs=4M conv=fsync status=progress
sync
echo "Done. Boot the Dell from it: F12 at power-on, then pick the USB device."
