# Am-Droid OS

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
- **Screen and voice:** Alt+S takes a screenshot and Alt+R starts or stops a screen
  recording (saved as `VIDEOS/RECnnn.AVI`). Alt+Space, or the mic button on the
  phone, takes a spoken command (open an app, call, hang up, record, ...).

- **Browser:** tabs (each keeps its page), Back/Fwd/Reload/Home, a ⋮ menu with
  Downloads, History and Bookmarks as internal `b-setting://` pages backed by files on
  the disk, and downloads that never replace the page you are on: the clicked file flies
  into the Dynamic Island as a ball, the island (inland or docked into a side bar) shows
  the live progress, then a check, then goes back to what it was showing.
- **Files:** an Explorer-style file manager — places pane, clickable breadcrumbs,
  New folder / Rename / Delete / Properties, sort by name/size/type, search, list or
  icon view, and a status bar with the free space.
- **Sound everywhere:** one MP3 decoder (minimp3, public domain) shared by the Music
  app, Files (double-click an MP3), Fuss (`mp3_play` and friends) and App Store app-page
  trailers (`trailer=` in `store.meta`).
- **`/tmp` and updates:** `/tmp` is RAM-backed and quota'd to a quarter of the detected
  RAM (not hardcoded). The system updater (`update` in the shell, Settings > About)
  checks GitHub releases, downloads this build's kernel (SHA-256 checked), stages it on
  the USB stick's update volume and applies it at the next boot — automatically, daily,
  when the toggle in Settings is on. Releases must publish the `amdroid-*.elf` assets
  (`make release-elfs` builds them).

Still missing: USB hubs deeper than one level and the rest of the USB device
classes (USB-stick FAT32 volumes are browsable read-only in Files; the Am-Droid
volume itself is writable), dynamic linking for ELF programs, signals, Opus/TURN
for AMTEL/2 calls (still G.711 with hole-punching), a second Wi-Fi chip family,
and a journal for FAT32 directory operations (file overwrites are already
crash-ordered: data first, then the entry, then the old clusters are freed).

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

For the Dell Latitude E6430 (1366x768, 2 GB, SD card) there is a ready-made build and set-up
script: see [docs/dell-e6430.md](docs/dell-e6430.md) (`make amdroid-e6430.iso`, `tools/dell/`).
A part of the hardware that fails to start is left out instead of stopping the boot.

1. Build the ISO: `make`
2. Write to USB stick (replace /dev/sdX with your USB device):
   ```sh
   sudo dd if=out/amdroid.iso of=/dev/sdX bs=4M status=progress && sync
   ```
3. Boot the machine from USB (BIOS or UEFI). VGA text console and/or serial (COM1, 115200? default 38400? Actually 38400) provide output.

## Shell commands

help, ls, cat, echo, pwd, free, tmp, uptime, clear, uname, reboot, shutdown, diskls, diskcat, fuss, gui, update, wifi, dhcp, ifconfig, date, hda, amtel, amd, hw, dmesg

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
  Also `rgb(r,g,b)`, `clamp(v,lo,hi)` and `key_down(key)` (1 while a key is held; PS/2 keyboards only, so pair it with `poll_key()`).
- A small textured 3D engine (`src/kernel/fuss/r3d.c`), used by the Bunker game: `tex_new/tex_rect/tex_set/tex_noise/
  tex_flakes/tex_shade/tex_rle` make pictures; `r3d_init(w,h)`, `r3d_map`, `r3d_wall`, `r3d_flat`, `r3d_light` set up a
  grid world with ceiling lamps; each frame `r3d_scene(x,y,angle,horizon)`, `r3d_sprite(...)` (far to near),
  `r3d_draw(...)` for the weapon, `r3d_rect(...)`, then `r3d_present(x,y,w,h)`. `r3d_cast` and `r3d_hit` answer line-of-sight
  questions; `fb_text2(x,y,text,colour,scale)` draws big text. The picture is drawn small and stretched with filtering.
- Sound (`src/kernel/fuss/snd.c`): `snd_init()` (1 if there is a sound card and nothing else is using it), `snd_make(kind)`
  makes a synthesised effect (0 gunshot, 1 far gunshot, 2 footstep, 3 magazine out, 4 magazine in, 5 bolt, 6 hurt, 7 pickup,
  8 hit tick, 9 body falls, 10 empty click, 11 beep), `snd_play(id, volume, pan, rate)` plays it. A small mixer keeps the
  speaker fed from `fb_present`, `sleep_ms` and the scheduler; no sound files are needed.
- Network (`src/kernel/fuss/fnet.c`, needs the `network` permission): `net_open(port)` listens on a UDP port, `net_send(ip, port, text)`
  sends a text datagram (up to 1000 bytes; "255.255.255.255" broadcasts), `net_recv()` gives the next datagram as text ("" when none),
  `net_from_ip()` / `net_from_port()` say who sent it, `net_myip()` is this device's address, `net_close()` stops listening.
  Bunker uses it for LAN multiplayer.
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

## Your own services (calling, store)

The source code names no server. The calling service (AMTEL/2), the App Store and the STUN server
are set in `config/services.conf`, which is **not** in git: copy `config/services.example.conf`
to it and fill in your own. Deploy your own calling service from `worker/` (Cloudflare Workers) and
put its host name in `AMTEL_SERVER`; make a store with `tools/store-export.py` and put its address in
`STORE_URL`. A build with those lines empty has no calling and no store, and the OS says so.
On a running device `AMTEL.CFG` (`server=host`) and `STORE.CFG` on the disk override the built-in values.
