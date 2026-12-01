#!/bin/sh
# Boots the phone build headless at 600x800 on the Bochs display, with a monitor socket
# and a user-mode network. usage: touch.sh [extra qemu args]
cd "$(dirname "$0")/../.."
[ -f out/qa/touch.pid ] && kill $(cat out/qa/touch.pid) 2>/dev/null
sleep 1
rm -f out/qa/mon.sock out/qa/touch.log
qemu-system-x86_64 -accel kvm -cpu host -display none -vga none -boot d \
  -device bochs-display,xres=600,yres=800,xmax=600,ymax=800 \
  -cdrom out/amdroid-touch.iso -serial file:out/qa/touch.log -m 1G \
  -monitor unix:out/qa/mon.sock,server,nowait -pidfile out/qa/touch.pid \
  -netdev user,id=n0,hostfwd=udp::15060-:5060,hostfwd=udp::15004-:5004 -device e1000,netdev=n0 \
  -audiodev none,id=snd0 -device intel-hda -device hda-duplex,audiodev=snd0 \
  -drive file=${DISK:-/tmp/claude-1000/-home-shimba-Am-Droid/9246d682-e70c-457c-a37b-3de3e85e8927/scratchpad/phonedisk.img},format=raw,if=ide \
  "$@" -daemonize
timeout 60 sh -c 'until grep -aq "Launching GUI" out/qa/touch.log; do sleep 1; done'
sleep 4
echo booted
