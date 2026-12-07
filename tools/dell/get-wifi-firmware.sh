#!/bin/sh
# Gets Intel's Wi-Fi firmware (iwlwifi-6000-4.ucode, for the Centrino Ultimate-N 6300 / Advanced-N 6200) from the Linux firmware archive,
# checks it against the checksum this OS was tested with, and puts it where it is needed:
#   tools/dell/get-wifi-firmware.sh                 -> firmware/iwlwifi-6000-4.ucode: the next build (make amdroid-e6430.iso, any variant) has the Wi-Fi in it
#   tools/dell/get-wifi-firmware.sh /media/AMDROID  -> also IWL6000.UCO on that disk: an OS built without it reads it from there
# The file is Intel's, so it is not part of this repository (firmware/ is not committed). Its licence is in the linux-firmware
# archive (LICENCE.iwlwifi_firmware).
set -e
cd "$(dirname "$0")/../.."
TAG=20250211          # the newest linux-firmware release that still has this file
SHA=5babe59eda1022a45b2ae0460e13302eff0b3575b776e86fa68e50dfce62f94f
URL="https://git.kernel.org/pub/scm/linux/kernel/git/firmware/linux-firmware.git/plain/iwlwifi-6000-4.ucode?id=$TAG"
DEST=firmware/iwlwifi-6000-4.ucode
die(){ echo "error: $*" >&2; exit 1; }
sum(){ sha256sum "$1" | cut -d' ' -f1; }

mkdir -p firmware
if [ -f "$DEST" ] && [ "$(sum "$DEST")" = "$SHA" ]; then
    echo "$DEST is already here and correct."
else
    command -v curl >/dev/null || die "curl is needed to download the file (or copy iwlwifi-6000-4.ucode to $DEST yourself)"
    TMP=$(mktemp "${TMPDIR:-/var/tmp}/iwlfw.XXXXXX")
    trap 'rm -f "$TMP"' EXIT
    echo "Downloading iwlwifi-6000-4.ucode (linux-firmware $TAG, about 450 KB) ..."
    curl -fsSL --max-time 120 -o "$TMP" "$URL" || die "the download failed"
    [ "$(sum "$TMP")" = "$SHA" ] || die "the file that came has the wrong checksum ($(sum "$TMP")); expected $SHA. Nothing was kept."
    mv "$TMP" "$DEST"; chmod 644 "$DEST"; trap - EXIT
    echo "Saved $DEST (checksum ok)."
fi

if [ -n "$1" ]; then
    [ -d "$1" ] || die "$1 is not a folder (give the place where the data disk is mounted, for example /media/\$USER/AMDROID)"
    cp "$DEST" "$1/IWL6000.UCO" && sync
    echo "Copied it to $1/IWL6000.UCO. An OS built without the firmware loads it from there."
fi
echo "Rebuild the OS to have the Wi-Fi in the image:  make amdroid-e6430.iso   (or amdroid-desktop.iso, amdroid-touch.iso)"
