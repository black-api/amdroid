#!/bin/sh
# Writes the Am-Droid ISO to a USB stick (or an SD card in a USB card reader) so the Dell can boot it,
# and leaves an AMDROID-UPD volume on the rest of the stick. From then on a new kernel is copied
# there with update-usb.sh; the stick does not have to be rewritten.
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
KERNEL=${KERNEL:-out/amdroid.elf}
[ -f "$KERNEL" ] || die "no kernel at $KERNEL (build it with: make amdroid-e6430.iso)"
check_target "$DEV"
ISOSZ=$(stat -c %s "$ISO")
KSZ=$(stat -c %s "$KERNEL")
if [ "$IS_FILE" = 1 ]; then
    CUR=$(stat -c %s "$DEV")
    NEED=$(( (ISOSZ + KSZ + 64*1024*1024 + 511) / 512 * 512 ))
    [ "$CUR" -ge "$NEED" ] || die "the image file is too small (needs at least $((NEED/1024/1024)) MB)"
fi
echo "Writing $ISO to $DEV ..."
if [ "$IS_FILE" = 1 ]; then
    dd if="$ISO" of="$DEV" bs=4M conv=notrunc,fsync status=progress
else
    dd if="$ISO" of="$DEV" bs=4M conv=fsync status=progress
fi
sync

# The ISO is a hybrid image whose GPT backup sits at its end. On a larger stick that is not the
# end of the stick, so move the backup there first; then the free space becomes the update volume.
sgdisk -e "$DEV" >/dev/null
FIRST=$(sgdisk -F "$DEV" | tail -1)
FIRST=$(( (FIRST + 2047) / 2048 * 2048 ))
sgdisk -n "0:$FIRST:0" -t 0:0700 -c 0:AMDROID-UPD "$DEV" >/dev/null
N=$(sgdisk -p "$DEV" | awk '$1 ~ /^[0-9]+$/ && $7 == "AMDROID-UPD" {print $1}' | tail -1)
[ -n "$N" ] || die "could not find the update partition"
START=$(sgdisk -i "$N" "$DEV" | awk '/First sector:/ {print $3}')
END=$(sgdisk -i "$N" "$DEV" | awk '/Last sector:/ {print $3}')
SECTORS=$((END - START + 1))
# write the file system straight at the partition offset: no partition device node is needed
mkfs.vfat -I -F 32 -n AMDROID-UPD --offset "$START" "$DEV" $((SECTORS / 2)) >/dev/null
IMG="$DEV@@$((START * 512))"
mmd -i "$IMG" ::/boot 2>/dev/null || true
mcopy -o -i "$IMG" "$KERNEL" ::/boot/amdroid.elf
sync
echo "Update volume: partition $N at sector $START, $((SECTORS / 2048)) MB, kernel copied."
echo "Done. Boot the Dell from it: F12 at power-on, then pick the USB device."
echo "Later builds: sudo tools/dell/update-usb.sh $DEV   (no rewrite)"
