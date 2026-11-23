# am-droid OS

A lightweight, from-scratch operating system for x86_64 (AMD64) that boots on both
emulators (QEMU) and real hardware (BIOS and UEFI via GRUB).

## Features

- Custom multiboot2 bootloader stub (32->64 bit transition)
- Monolithic 64-bit kernel
- Physical memory manager (bitmap) + kernel heap
- IDT/PIC/PIT timer (100 Hz) + PS/2 keyboard
- Serial console (COM1) + VGA text mode
- Virtual filesystem (ramfs) + FAT32 reader (via ATA PIO)
- Cooperative task scheduler
- System call interface (int 0x80)
- Interactive shell
- Built-in Fuss interpreter (`fuss <file.fas>`), with floating point

## Operating system features (added in this round)

- **Processes:** ring-3 user programs in their own address spaces, preemptive
  round-robin scheduling of user processes, and system calls via `int 0x80`
  (write, exit, yield, getpid, ticks). Commands: `run <file> [&]`, `ps`, `kill`,
  `userdemo`.
- **Programs:** static ELF64 executables are loaded from the disk (`run`), and
  `install a.b.c.d port /path NAME` downloads a program over HTTP onto the disk.
- **Disk:** FAT32 read/write in the root and read-only subdirectories, with
  crash-safe overwrites; read-only ext2 on the secondary IDE drive (`ext2ls`,
  `ext2cat`).
- **Terminal:** a framebuffer text console with scrollback (PgUp/PgDn), a line
  editor with history, cursor keys and tab completion, Shift and Ctrl keys.
- **Accounts:** `USERS.DB` (SHA-256 with salt) and `PERMS.DB` (owner and mode per
  file). Commands: `login`, `whoami`, `adduser`, `passwd`, `chmod`.
- **Hardware:** RTC (`date`), PCI (`lspci`), Intel HD Audio output (`beep`),
  e1000 and virtio-net with ARP, IPv4, ICMP (`ping`), UDP, and a TCP client
  (`wget`), and an xHCI USB controller with HID boot keyboards.

Still missing: a file system on USB disks (the USB disk is reachable at block
level only), USB hubs deeper than one level and the rest of the USB device
classes, audio input, dynamic linking for ELF programs, signals, journaling for
FAT32 writes (a crash in the middle of a directory update can still lose data),
and TCP congestion control (sends are stop-and-wait).

## Build

Requirements: gcc, nasm/as, ld, grub-mkrescue, xorriso, qemu (optional).

```sh
make
```

Produces `out/amdroid.iso` and `out/amdroid.elf`.

Two builds are shipped:

```sh
make amdroid-desktop.iso   # out/amdroid-desktop.iso — the desktop, 800x600
make amdroid-touch.iso     # out/amdroid-touch.iso — the phone build, 600x800
make run-touch             # boot the phone build in a portrait QEMU window
```

The phone build is a real phone shell: a status bar, a grid of app icons, a
bottom dock, full-screen apps with a back arrow, swipe up from the bottom to go
home, and a swipe down from the top for notifications. It keeps the OSK and the
tap/drag gestures of the desktop build. QEMU's std VGA cannot display a
600x800 mode, so `run-touch` uses the Bochs display device with that size.

## Run in QEMU

```sh
make run          # BIOS, VGA + serial
```

Or manually:

```sh
qemu-system-x86_64 -cdrom out/amdroid.iso -m 256M -nographic
```

With a disk image:

```sh
qemu-system-x86_64 -cdrom out/amdroid.iso -hda disk.img -boot d -m 256M -serial stdio
```

## Run on your phone

amdroid is not an Android app and does not build an APK; it boots from an ISO.
The quickest route keeps the emulator on the PC: `make usb-display` shows it in
the phone's browser over USB, with an absolute tablet so touches land where they
are made, and nothing to install on the phone. Swipe up or down in a window to
scroll it — the OS treats the tablet as a finger, so there is no wheel to hunt for.

It can also run on the phone itself under Termux, with the screen in a VNC viewer
app. On ARM there is no KVM, so that is emulated and slower than on a PC.

```sh
make GFXMODE=1280x720x32 phone-bundle   # out/amdroid-phone.tar.gz
```

Push the bundle to the phone, then in Termux unpack it and run `./amdroid/setup.sh`:
that installs QEMU, unpacks the ISO, creates a persistent disk and writes
`~/amdroid/boot.sh`. Run it and connect a VNC viewer to `127.0.0.1:5901` (the
launcher also asks Android to open the viewer). Details, including how to keep a
disk with your installed apps, are in [tools/phone/README.md](tools/phone/README.md).
`make run-vnc` boots the same way on the host, which is handy for checking the
view before pushing.

## Run on real hardware

1. Build the ISO: `make`
2. Write to USB stick (replace /dev/sdX with your USB device):
   ```sh
   sudo dd if=out/amdroid.iso of=/dev/sdX bs=4M status=progress && sync
   ```
3. Boot the machine from USB (BIOS or UEFI). VGA text console and/or serial (COM1, 115200? default 38400? Actually 38400) provide output.

## Shell commands

help, ls, cat, echo, pwd, free, uptime, clear, uname, reboot, diskls, diskcat, fuss, gui

## Fuss in the OS

`fuss NAME.FAS` runs a Fuss program stored in the FAT32 root of the disk
(8.3 names, e.g. `HELLO.FAS`). The interpreter is the same language as the
host compiler in `~/py/fuss`, with these differences:

- Tree-walking interpreter in the kernel, not a compiler; it is much slower
  (a 20M-iteration loop takes about 75 s).
- Numbers print with 15 significant digits, not shortest round-trip, so the
  last digit can differ (e.g. `1/3` prints `0.333333333333333`).
- Files are read-only: `write_file`, `delete_file`, `mkdir_p` and `write_ppm`
  report an error. `import` reads from the FAT32 root only.
- Extra builtins: `input()` (keyboard/serial), `ticks()`, `sleep_ms(ms)`,
  `files()`, `file_exists(name)`, `read_file(name)`, and framebuffer
  `fb_width() fb_height() fb_clear(c) fb_rect(x,y,w,h,c) fb_text(x,y,s,fg,bg) fb_present()`.
- Runtime errors and `exit` are handled with `__builtin_setjmp`.

Build a test disk with `mkfs.fat -F 32` and `mcopy`, then boot with
`qemu-system-x86_64 -cdrom out/amdroid.iso -hda disk.img -boot d -m 256M`.

## App Store

The App Store app browses an online catalog, installs and updates apps, and launches them.
Apps are `.adp` packages (Fuss programs, see `tools/adp-build.py`) installed onto the FAT32 disk.

1. On the host: `make store-server` (serves `examples/apps/*` that have a `store.meta`)
2. Boot with a disk: `make run-disk`
3. Open App Store. In QEMU's user network the host is `10.0.2.2:8642`, the default;
   a file `STORE.CFG` in the disk root (`host` or `host:port`) points it elsewhere.

Installed apps open in windows of their own (up to four at once), from the store, the Library
or the Start menu: each runs its Fuss program on its own stack with its own heap, gets a slice
of time every tick, draws into its window (scaled when the window is resized) and gets the keys
while its window is in front. An app that ends or fails closes its window; an error is shown
as a notification.

Packages in the disk root show up under Library > On this disk. Every package is checked before
it installs (structure, platform version, a scan for undeclared dangerous calls).

To list your own app, add a `store.meta` next to its `app.manifest`:
`category` (Games, Creative, Media, Productivity, Developer), `color` (hex), `tagline`,
`about`, and `featured=1` to put it in the banner.

## Layout

```
src/boot/        boot.asm, isr_stubs.asm
src/kernel/      main, idt, memory, fs, sched, shell, drivers
src/lib/         console, string
include/         headers
```
