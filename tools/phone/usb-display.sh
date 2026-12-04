#!/bin/sh
# Use the phone as amdroid's screen over USB, with nothing to install on it.
#
# The emulator runs here on the PC (with KVM when available, so it is fast) and
# the phone's browser shows it: QEMU's VNC screen is bridged to a WebSocket page
# and reached through `adb reverse`, so the phone only needs USB debugging and a
# browser. Touches and keys go back to the emulated machine.
#
#   ./tools/phone/usb-display.sh            # or: make usb-display
#
# Environment: ISO, DISK, MEM, VPORT (VNC, 5901), WEBPORT (8080), ACCEL,
#              TOUCH=1 (boot out/amdroid-touch.iso in 600x800 phone mode),
#              NO_HTTPS_PROXY=1 (skip starting the HTTPS proxy).
set -eu

ROOT=$(cd "$(dirname "$0")/../.." && pwd)
if [ "${TOUCH:-0}" = 1 ]; then
  ISO=${ISO:-$ROOT/out/amdroid-touch.iso}
else
  ISO=${ISO:-$ROOT/out/amdroid.iso}
fi
DISK=${DISK:-}
MEM=${MEM:-1G}
VPORT=${VPORT:-5901}
WEBPORT=${WEBPORT:-8080}
ACCEL=${ACCEL:-}

if [ "$VPORT" -le 5900 ]; then
  echo "usb-display.sh: VPORT must be above 5900 (try 5901)" >&2
  exit 2
fi
[ -f "$ISO" ] || { echo "usb-display.sh: no ISO at $ISO (run make first)" >&2; exit 1; }
[ -n "$DISK" ] && [ ! -f "$DISK" ] && { echo "usb-display.sh: no disk at $DISK" >&2; exit 1; }

command -v adb >/dev/null 2>&1 || {
  echo "usb-display.sh: adb is not installed (apt install android-tools-adb)" >&2
  exit 1
}
command -v qemu-system-x86_64 >/dev/null 2>&1 || {
  echo "usb-display.sh: qemu-system-x86_64 is not installed" >&2
  exit 1
}

adb start-server >/dev/null 2>&1 || true
if [ "$(adb get-state 2>/dev/null || true)" != "device" ]; then
  echo "usb-display.sh: no phone ready over USB." >&2
  echo "  On the Mi Max: Settings > About phone > tap MIUI version 7 times," >&2
  echo "  then Developer options > USB debugging, and accept the prompt." >&2
  echo "  Connected devices:" >&2
  adb devices >&2
  exit 1
fi

if [ -z "$ACCEL" ]; then
  if [ -r /dev/kvm ] && [ -w /dev/kvm ]; then ACCEL=kvm; else ACCEL=tcg,thread=multi; fi
fi
case "$ACCEL" in
  *kvm*) CPU=host ;;
  *)     CPU=max ;;
esac

mkdir -p "$ROOT/out"
SERIAL_LOG=$ROOT/out/usb-serial.log

QEMU_PID=""
WEB_PID=""
HTTPS_PROXY_PID=""
HTTPS_PROXY_PORT=8888
HTTPS_PROXY_STATUS="off (NO_HTTPS_PROXY=1)"
cleanup() {
  trap - INT TERM EXIT
  [ -n "$WEB_PID" ] && kill "$WEB_PID" 2>/dev/null || true
  [ -n "$QEMU_PID" ] && kill "$QEMU_PID" 2>/dev/null || true
  [ -n "$HTTPS_PROXY_PID" ] && kill "$HTTPS_PROXY_PID" 2>/dev/null || true
  adb reverse --remove "tcp:$WEBPORT" >/dev/null 2>&1 || true
  wait 2>/dev/null || true
  echo
  echo "emulator stopped"
}
trap cleanup INT TERM EXIT

# The guest does HTTPS itself; tools/https_proxy.py is still needed to play YouTube (yt-dlp).
# QEMU user networking presents the host to the guest as 10.0.2.2.
port_in_use() {
  python3 - "$1" <<'PY'
import socket, sys
try:
    socket.create_connection(("127.0.0.1", int(sys.argv[1])), 0.3).close()
except OSError:
    sys.exit(1)
PY
}

start_https_proxy() {
  # NO_HTTPS_PROXY=1 leaves all HTTPS proxy handling to you.
  [ "${NO_HTTPS_PROXY:-}" != "1" ] || return 0
  if ! command -v python3 >/dev/null 2>&1; then
    echo "usb-display.sh: python3 not found, HTTPS proxy not started" >&2
    HTTPS_PROXY_STATUS="off (python3 missing)"
    return 0
  fi
  if [ ! -f "$ROOT/tools/https_proxy.py" ]; then
    echo "usb-display.sh: tools/https_proxy.py missing, HTTPS proxy not started" >&2
    HTTPS_PROXY_STATUS="off (proxy script missing)"
    return 0
  fi
  if port_in_use "$HTTPS_PROXY_PORT"; then
    echo "usb-display.sh: port $HTTPS_PROXY_PORT already in use, leaving it alone" >&2
    HTTPS_PROXY_STATUS="on (already running)"
    return 0
  fi
  python3 "$ROOT/tools/https_proxy.py" >"$ROOT/out/https-proxy.log" 2>&1 &
  HTTPS_PROXY_PID=$!
  tries=0
  while [ "$tries" -lt 5 ] && ! port_in_use "$HTTPS_PROXY_PORT"; do
    tries=$((tries + 1))
    sleep 1
  done
  if port_in_use "$HTTPS_PROXY_PORT"; then
    HTTPS_PROXY_STATUS="on"
  else
    echo "usb-display.sh: HTTPS proxy did not start (see out/https-proxy.log)" >&2
    if kill -0 "$HTTPS_PROXY_PID" 2>/dev/null; then
      kill "$HTTPS_PROXY_PID" 2>/dev/null || true
    fi
    HTTPS_PROXY_PID=""
    HTTPS_PROXY_STATUS="off (failed to start)"
  fi
}

start_https_proxy

echo "booting amdroid ($ACCEL)..."
# qemu-xhci + usb-tablet: the tablet is an absolute pointer, so a touch lands
# where it was made instead of being translated into mouse movement.
# QEMU's std VGA does not honour a 600x800 mode, so the phone build uses the
# Bochs display device, which does.
set -- -accel "$ACCEL" -cpu "$CPU" -m "$MEM" -smp 1 \
       -cdrom "$ISO" -boot d \
       -display "vnc=127.0.0.1:$((VPORT - 5900))" \
       -serial "file:$SERIAL_LOG" -monitor none \
       -device qemu-xhci -device usb-tablet \
       -netdev user,id=n0 -device e1000,netdev=n0
if [ "${TOUCH:-0}" = 1 ]; then
  set -- "$@" -vga none -device bochs-display,xres=600,yres=800,xmax=600,ymax=800
else
  set -- "$@" -vga std
fi
if [ -n "$DISK" ]; then
  set -- "$@" -drive "file=$DISK,format=raw,if=ide,index=0,media=disk"
fi
qemu-system-x86_64 "$@" &
QEMU_PID=$!

wait_port() {
  python3 - "$1" <<'PY'
import socket, sys, time
port = int(sys.argv[1])
deadline = time.time() + 30
while time.time() < deadline:
    try:
        socket.create_connection(("127.0.0.1", port), 0.5).close()
        sys.exit(0)
    except OSError:
        time.sleep(0.25)
sys.exit(1)
PY
}

if ! wait_port "$VPORT"; then
  echo "usb-display.sh: the emulator did not open its screen port $VPORT" >&2
  echo "  last serial output:" >&2
  tail -n 15 "$SERIAL_LOG" >&2 || true
  exit 1
fi

python3 "$ROOT/tools/phone/vncweb.py" --vnc-port "$VPORT" --port "$WEBPORT" &
WEB_PID=$!
wait_port "$WEBPORT" || {
  echo "usb-display.sh: the browser bridge did not start on port $WEBPORT" >&2
  exit 1
}

adb reverse "tcp:$WEBPORT" "tcp:$WEBPORT" >/dev/null
if ! adb shell am start -a android.intent.action.VIEW \
       -d "http://127.0.0.1:$WEBPORT/" >/dev/null 2>&1; then
  echo "open http://127.0.0.1:$WEBPORT/ in the phone's browser"
fi

echo "amdroid is on the phone. Keep this terminal open; Ctrl+C stops the emulator."
echo "  screen: http://127.0.0.1:$WEBPORT/ (USB)   serial: $SERIAL_LOG"
echo "  https: $HTTPS_PROXY_STATUS (guest reaches the host proxy at 10.0.2.2:$HTTPS_PROXY_PORT)"
wait "$QEMU_PID"
