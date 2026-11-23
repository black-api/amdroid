# amdroid on a phone

amdroid is not an Android app and does not produce an APK, so it cannot be
installed like one. It is a bare-metal x86_64 operating system that boots from
an ISO. The emulator for it is QEMU: it pretends to be a PC on the phone, boots
the ISO, and the screen is shown in a VNC viewer app.

An actual `amdroid.apk` would mean cross-compiling QEMU for Android and wrapping
it in an app (SDK/NDK, a bundled ISO, an embedded viewer). Until that exists,
`setup.sh` is the closest thing: one command installs everything, and the
home-screen shortcut boots the OS.

Every phone is ARM, so there is no KVM: the x86_64 CPU is emulated (TCG). The
kernel boots in seconds; windows and apps are slower than on a PC.

## Phone as the screen, over USB (no Termux)

`make usb-display` keeps the emulator on the PC, where it has KVM, and puts the
screen in the phone's browser; touches and keys go back to the emulated machine.
It needs `adb`, USB debugging on the phone, and nothing installed on the phone.

QEMU is given an absolute USB tablet, so a touch lands exactly where it was made.
That needs the kernel from the current tree: run `make` before `make usb-display`.
Without it the pointer falls back to relative movement and drifts from the finger.

The browser client asks VNC for 16-bit pixels, half the bytes of 32-bit, and
writes them straight into the canvas. A full 800x600 frame is about 0.9 MB, so
build at a phone-sized mode (`make GFXMODE=800x600x32`) if USB 2.0 feels slow.

The OS sees the tablet as a finger, not a mouse: tap to click, swipe up or down
in a window to scroll it (there is no wheel on a phone), swipe sideways for a
slider, and press and hold on the desktop for its menu. A swipe scrolls instead
of clicking whatever it started on, so dragging a web page never follows a link.

For a phone-shaped UI, boot `out/amdroid-touch.iso` (`make amdroid-touch.iso`).
It boots at 600x800 and opens a phone shell: status bar, app grid, bottom dock,
full-screen apps, and an on-screen keyboard for text fields. Tap an icon to open
an app, tap the arrow at the top left to go back, swipe up from the bottom pill
to go home, and swipe down from the status bar for notifications. QEMU needs the
Bochs display device for the portrait mode: `-vga none -device
bochs-display,xres=600,yres=800,xmax=600,ymax=800` (as in `make run-touch`).

## Install (one command, Termux)

On the host:

```sh
make GFXMODE=1280x720x32 phone-bundle      # out/amdroid-phone.tar.gz
adb push out/amdroid-phone.tar.gz /sdcard/Download/
```

On the phone, in Termux:

```sh
termux-setup-storage                            # allow reading /sdcard
cd ~ && tar xzf /sdcard/Download/amdroid-phone.tar.gz
./amdroid/setup.sh
```

`setup.sh` installs `qemu-system-x86-64-headless` and `dosfstools`, unpacks the
ISO to `~/amdroid`, creates a 64 MiB FAT32 disk so files and installed apps
survive reboots, and writes `~/amdroid/boot.sh`.

Then:

```sh
~/amdroid/boot.sh
```

`boot.sh` starts QEMU and asks Android to open `vnc://127.0.0.1:5901` in an
installed viewer (bVNC, AVNC, ...). If nothing opens, start the viewer by hand
at `127.0.0.1:5901`. Ctrl+Alt+2 in the viewer switches to the text shell (VT2),
Ctrl+Alt+1 back to the desktop.

With [Termux:Widget](https://wiki.termux.com/wiki/Termux:Widget) installed, the
`amdroid` shortcut on the home screen does the same.

## Options

```sh
MEM=768M VNC_DISPLAY=3 ./amdroid/boot.sh    # less RAM; viewer on port 5903
DISK=~/other.img ./amdroid/boot.sh          # a different disk
./amdroid/setup.sh --fresh                  # wipe the disk, reinstall the ISO
```

Without `DISK`, nothing written in the OS survives a reboot. Packages already on
the disk appear in Library > On this disk; the App Store installs more.

The App Store's default server address is `10.0.2.2:8642`, which inside QEMU is
the phone itself. With a second Termux session running `python
tools/store-server.py` from a checkout, the Store works with no other machine.

`make run-vnc` on the host boots the identical command (with KVM) and serves the
same VNC view, which is a quick way to check the screen before pushing.

## If it does not come up

- Black screen: the viewer is connected but nothing is drawn yet. Give it a few
  seconds; TCG boot is slow. `~/amdroid/serial.log` says how far the kernel got.
- The viewer cannot reach 127.0.0.1:5901: keep both apps in the same Android
  user profile and allow local network access for the viewer.
- Too slow: rebuild smaller (`make GFXMODE=1024x600x32 phone-bundle`) and boot
  with `MEM=512M`. The browser and video player want the 1G default.
- `setup.sh: qemu-system-x86_64 is missing`: run
  `pkg install qemu-system-x86-64-headless`, then `./amdroid/setup.sh` again.
