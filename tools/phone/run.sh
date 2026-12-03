#!/bin/sh
# Boot amdroid in QEMU on a phone (Termux) and serve the screen over VNC.
#
# amdroid is a bare-metal x86_64 operating system, not an Android app: there is no
# APK to install. QEMU emulates an x86_64 PC on the phone, the ISO is what it boots,
# and this script exposes the desktop on a VNC port for a viewer app to display.
#
# Setup (once):
#   pkg install qemu-system-x86-64-headless
#   mkdir -p ~/amdroid && cp amdroid.iso ~/amdroid/	  # or: tar xzf amdroid-phone.tar.gz
#
# Run:
#   ./run.sh
#   then open a VNC viewer at 127.0.0.1:5901 (localhost, port 5901).
#
# Environment:
#   ISO          the ISO to boot           (default ~/amdroid/amdroid.iso)
#   DISK         FAT32 disk image to attach, to keep files and installed apps
#   MEM          guest RAM                  (default 1G)
#   VNC_DISPLAY  VNC display number, port = 5900 + it (default 1, so 5901)
#   SERIAL_LOG   where the kernel's serial console is written
#   ACCEL        QEMU accelerator (default tcg,thread=multi; the phone has no KVM)
set -eu

ISO=${ISO:-$HOME/amdroid/amdroid.iso}
DISK=${DISK:-}
MEM=${MEM:-1G}
VNC_DISPLAY=${VNC_DISPLAY:-1}
PORT=$((5900 + VNC_DISPLAY))
SERIAL_LOG=${SERIAL_LOG:-$HOME/amdroid/serial.log}
ACCEL=${ACCEL:-tcg,thread=multi}

case "$ACCEL" in
  *kvm*) CPU=host ;;
  *)     CPU=max ;;
esac

[ -f "$ISO" ] || { echo "run.sh: no ISO at $ISO (set ISO=/path/to/amdroid.iso)" >&2; exit 1; }
command -v qemu-system-x86_64 >/dev/null 2>&1 || {
  echo "run.sh: qemu-system-x86_64 is not on PATH. Install it with:" >&2
  echo "  pkg install qemu-system-x86-64-headless" >&2
  exit 1
}
mkdir -p "$(dirname "$SERIAL_LOG")"

set -- -accel "$ACCEL" -cpu "$CPU" -m "$MEM" -smp 1 \
       -cdrom "$ISO" -boot d -vga std \
       -display "vnc=127.0.0.1:$VNC_DISPLAY" \
       -serial "file:$SERIAL_LOG" -monitor none \
       -netdev user,id=n0 -device e1000,netdev=n0

if [ -n "$DISK" ]; then
  [ -f "$DISK" ] || { echo "run.sh: no disk image at $DISK" >&2; exit 1; }
  set -- "$@" -drive "file=$DISK,format=raw,if=ide,index=0,media=disk"
fi

echo "amdroid: booting $ISO"
echo "  screen: vnc://127.0.0.1:$PORT   (open it in a VNC viewer app)"
echo "  serial: $SERIAL_LOG"
[ -z "$DISK" ] || echo "  disk:   $DISK"
echo "  stop:   Ctrl+C"

exec qemu-system-x86_64 "$@"
