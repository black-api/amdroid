#!/bin/sh
# Copies a new kernel to the update volume of an Am-Droid USB stick. The stick is not rewritten;
# the next boot loads /boot/amdroid.elf from the AMDROID-UPD partition (see grub.cfg).
#   sudo tools/dell/update-usb.sh /dev/sdX [out/amdroid.elf]
set -e
. "$(dirname "$0")/lib.sh"
DEV=$1
K=${2:-out/amdroid.elf}
[ -n "$DEV" ] || die "usage: $0 /dev/sdX [kernel]"
[ -e "$DEV" ] || die "$DEV does not exist"
[ -f "$K" ] || die "no kernel at $K (build it with: make amdroid-e6430.iso)"
case "$DEV" in
    /dev/*)
        [ -b "$DEV" ] || die "$DEV is not a block device"
        if grep -q "^$DEV" /proc/mounts || grep -q "^$(basename "$DEV")[0-9]" /proc/mounts; then
            die "$DEV (or one of its partitions) is mounted; unmount it first"
        fi
        ;;
esac
N=$(sgdisk -p "$DEV" 2>/dev/null | awk '$1 ~ /^[0-9]+$/ && $7 == "AMDROID-UPD" {print $1}' | tail -1)
[ -n "$N" ] || die "no AMDROID-UPD volume on $DEV (write the stick once with tools/dell/make-usb.sh)"
START=$(sgdisk -i "$N" "$DEV" | awk '/First sector:/ {print $3}')
[ -n "$START" ] || die "cannot find where the update volume begins"
IMG="$DEV@@$((START * 512))"
SIZE=$(stat -c %s "$K")
echo "Copying $K ($((SIZE / 1024 / 1024)) MB) to the update volume on $DEV ..."
mmd -i "$IMG" ::/boot 2>/dev/null || true
mcopy -o -i "$IMG" "$K" ::/boot/amdroid.elf
sync
HOST=$(md5sum "$K" | cut -d' ' -f1)
STICK=$(mtype -i "$IMG" ::/boot/amdroid.elf | md5sum | cut -d' ' -f1)
[ "$HOST" = "$STICK" ] || die "the copy does not match the kernel on the stick"
echo "Done: $STICK. Boot the Dell; the next start uses this kernel."
