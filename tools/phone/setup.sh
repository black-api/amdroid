#!/bin/sh
# Install amdroid's emulator on an Android phone, in Termux.
#
#   ./setup.sh [-y] [--fresh] [amdroid-phone.tar.gz]
#
# -y       install packages without asking
# --fresh  throw the existing disk away and start from a clean one
#
# Installs QEMU and dosfstools, unpacks the ISO, creates a persistent FAT32 disk
# and writes ~/amdroid/boot.sh, which boots the OS and asks Android to open the
# screen in a VNC viewer. A Termux:Widget shortcut is added when that directory
# exists. This is the closest thing to an installable amdroid app: amdroid is a
# bare-metal x86_64 operating system and has no APK of its own.
set -eu

DEST="$HOME/amdroid"
BUNDLE=""
ASSUME_YES=0
FRESH=0

for arg in "$@"; do
  case "$arg" in
    -y|--yes)  ASSUME_YES=1 ;;
    --fresh)   FRESH=1 ;;
    -h|--help) sed -n '2,12p' "$0" | sed 's/^# \{0,1\}//'; exit 0 ;;
    -*)        echo "setup.sh: unknown option $arg" >&2; exit 2 ;;
    *)         BUNDLE=$arg ;;
  esac
done

# The bundle, as pushed by `adb push ... /sdcard/Download/` or copied by hand.
if [ -z "$BUNDLE" ]; then
  for candidate in "$HOME/amdroid-phone.tar.gz" \
                   "$HOME/storage/downloads/amdroid-phone.tar.gz" \
                   "/sdcard/Download/amdroid-phone.tar.gz"; do
    if [ -f "$candidate" ]; then BUNDLE=$candidate; break; fi
  done
fi
if [ -z "$BUNDLE" ]; then
  echo "setup.sh: cannot find amdroid-phone.tar.gz." >&2
  echo "  Build it on the host with: make GFXMODE=1280x720x32 phone-bundle" >&2
  echo "  Push it to /sdcard/Download/, or pass its path: ./setup.sh /path/to/bundle" >&2
  exit 1
fi
[ -f "$BUNDLE" ] || { echo "setup.sh: no bundle at $BUNDLE" >&2; exit 1; }

# The emulator itself. Skipped when asked (testing on a host) or without pkg.
if [ "${AMDROID_SKIP_INSTALL:-0}" != 1 ] && command -v pkg >/dev/null 2>&1; then
  if [ "$ASSUME_YES" = 1 ]; then
    pkg install -y qemu-system-x86-64-headless dosfstools
  else
    printf 'Install qemu-system-x86-64-headless and dosfstools now? [Y/n] '
    read -r answer || answer=y
    case "$answer" in
      n|N|no) : ;;
      *) pkg install -y qemu-system-x86-64-headless dosfstools ;;
    esac
  fi
fi

command -v qemu-system-x86_64 >/dev/null 2>&1 || {
  echo "setup.sh: qemu-system-x86_64 is missing. In Termux run:" >&2
  echo "  pkg install qemu-system-x86-64-headless" >&2
  exit 1
}

echo "=== unpacking the ISO into $DEST ==="
mkdir -p "$DEST"
tar -C "$HOME" -xzf "$BUNDLE"
chmod +x "$DEST/run.sh"
[ -f "$DEST/amdroid.iso" ] || { echo "setup.sh: the bundle has no amdroid.iso" >&2; exit 1; }

if [ "$FRESH" = 1 ]; then rm -f "$DEST/disk.img"; fi
if [ ! -f "$DEST/disk.img" ]; then
  if command -v mkfs.fat >/dev/null 2>&1; then
    echo "=== creating a 64 MiB disk (files and installed apps survive reboots) ==="
    mkfs.fat -C -F 32 -S 512 -s 1 "$DEST/disk.img" 65536 >/dev/null
  else
    echo "note: mkfs.fat not found (pkg install dosfstools); booting without a disk,"
    echo "      so files and installed apps will not survive a reboot"
  fi
fi

cat > "$DEST/boot.sh" <<'EOF'
#!/bin/sh
# Boot amdroid in the emulator and open its screen. Written by setup.sh.
DIR=$(cd "$(dirname "$0")" && pwd)
if [ -z "${DISK:-}" ] && [ -f "$DIR/disk.img" ]; then DISK=$DIR/disk.img; fi
export DISK
# Ask Android to hand vnc://127.0.0.1:PORT to an installed viewer, once the
# emulated machine has had time to start its VNC server.
if command -v am >/dev/null 2>&1; then
  (
    sleep 8
    am start -a android.intent.action.VIEW \
      -d "vnc://127.0.0.1:$((5900 + ${VNC_DISPLAY:-1}))" >/dev/null 2>&1
  ) &
fi
exec "$DIR/run.sh"
EOF
chmod +x "$DEST/boot.sh"

if [ -d "$HOME/.shortcuts" ]; then
  cp "$DEST/boot.sh" "$HOME/.shortcuts/amdroid.sh"
  chmod +x "$HOME/.shortcuts/amdroid.sh"
  echo "=== added the Termux:Widget shortcut 'amdroid' ==="
fi

echo
echo "Installed. To boot amdroid:"
echo "  ~/amdroid/boot.sh"
echo "Then open a VNC viewer at 127.0.0.1:5901 (boot.sh tries to do it for you)."
echo "Start over with a clean disk:  ~/amdroid/setup.sh --fresh $BUNDLE"
