# shared by the tools/dell scripts
die() { echo "error: $*" >&2; exit 1; }

# check_target DEV: a removable whole drive that nothing is using, confirmed by typing its name.
# A plain file is accepted too (for trying things out on a disk image) with no questions.
check_target() {
    T=$1
    if [ -f "$T" ]; then IS_FILE=1; return 0; fi
    IS_FILE=0
    [ -b "$T" ] || die "$T is not a block device or a file"
    [ "$(id -u)" = 0 ] || die "run as root (sudo), it writes to a drive"
    B=$(basename "$T")
    [ -e "/sys/block/$B" ] || die "$T is not a whole drive (give /dev/sdX, not /dev/sdX1)"
    if [ "$(cat /sys/block/$B/removable 2>/dev/null)" != 1 ] && [ -z "$FORCE" ]; then
        die "$T is not a removable drive. If you are sure, run again with FORCE=1 in front."
    fi
    if grep -q "^$T" /proc/mounts; then die "$T has mounted parts; unmount them first"; fi
    # never the drive the running system is on
    ROOTDEV=$(findmnt -n -o SOURCE / 2>/dev/null | sed 's/[0-9]*$//; s/p$//')
    [ "$ROOTDEV" != "$T" ] || die "$T holds the running system"
    SIZE=$(lsblk -dn -o SIZE "$T" 2>/dev/null)
    MODEL=$(lsblk -dn -o MODEL "$T" 2>/dev/null)
    echo "About to ERASE $T  ($SIZE, $MODEL)"
    printf "Type the drive name (%s) to go on: " "$B"
    read -r ANS
    [ "$ANS" = "$B" ] || die "not confirmed"
}
