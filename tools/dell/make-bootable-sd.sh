#!/bin/sh
# A bootable SD card (in a USB card reader) that also keeps Am-Droid's files on itself:
# the ISO is written first, then the rest of the card becomes a FAT32 volume labelled AMDROID.
#   sudo tools/dell/make-bootable-sd.sh [out/amdroid-e6430.iso] /dev/sdX
# The Dell's BIOS boots only from USB, so the card goes in a USB reader (not the built-in SD slot).
# When the built-in slot also holds a card, that card is used for files instead.
set -e
. "$(dirname "$0")/lib.sh"
ISO=out/amdroid-e6430.iso
if [ $# -ge 2 ]; then ISO=$1; shift; fi
DEV=$1
[ -n "$DEV" ] || die "usage: $0 [iso] /dev/sdX   (or a disk image file)"
[ -f "$ISO" ] || die "no ISO at $ISO (build it with: make amdroid-e6430.iso)"
check_target "$DEV"
ISOSZ=$(stat -c %s "$ISO")
if [ "$IS_FILE" = 1 ]; then
    # an image file must be big enough: the ISO plus room for the volume
    CUR=$(stat -c %s "$DEV")
    NEED=$((ISOSZ + 64*1024*1024))
    [ "$CUR" -ge "$NEED" ] || die "the image file is too small (needs at least $((NEED/1024/1024)) MB)"
    dd if="$ISO" of="$DEV" bs=4M conv=notrunc,fsync status=none
else
    echo "Writing $ISO ..."
    dd if="$ISO" of="$DEV" bs=4M conv=fsync status=progress
fi
sync
# the ISO carries a GPT whose backup copy sits right after the ISO: move it to the end of the card
sgdisk -e "$DEV" >/dev/null
# the new volume: the rest of the card
# (it starts on a 1 MB boundary: SD cards write fastest on whole erase blocks)
FIRST=$(sgdisk -F "$DEV" | tail -1)
FIRST=$(( (FIRST + 2047) / 2048 * 2048 ))
sgdisk -n "0:$FIRST:0" -t 0:0700 -c 0:AMDROID "$DEV" >/dev/null
N=$(sgdisk -p "$DEV" | awk '$1 ~ /^[0-9]+$/ && $7 == "AMDROID" {print $1}' | tail -1)
[ -n "$N" ] || die "could not find the new partition"
START=$(sgdisk -i "$N" "$DEV" | awk '/First sector:/ {print $3}')
END=$(sgdisk -i "$N" "$DEV" | awk '/Last sector:/ {print $3}')
SECTORS=$((END - START + 1))
if [ "$IS_FILE" = 1 ]; then
    mkfs.vfat -F 32 -n AMDROID --offset "$START" "$DEV" $((SECTORS / 2)) >/dev/null 2>&1
else
    partprobe "$DEV" 2>/dev/null || true
    sleep 2
    case "$DEV" in *[0-9]) P="${DEV}p$N" ;; *) P="${DEV}$N" ;; esac
    mkfs.vfat -F 32 -n AMDROID "$P" >/dev/null
fi
sync
echo "Done: bootable card with an AMDROID volume (partition $N, $((SECTORS / 2048)) MB)."
