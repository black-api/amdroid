# Am-Droid on a Dell Latitude E6430

This is the set-up for a Latitude E6430 with 2 GB of RAM and an 8 GB SD card. It was prepared and tested
in an emulator that mimics the machine (2 GB, four CPU threads, a PCI SD reader with an 8 GB card, an
Intel e1000e network card, a 1366x768 screen). **It has not been run on the real laptop yet**, so the
first boot there is also a test. The boot guard (below) is there so that a part that does not work
costs you that part, not the whole boot.

## Build

    make amdroid-e6430.iso        # out/amdroid-e6430.iso: the desktop build for the 1366x768 panel

The menu tries 1366x768, then 1280x800, then 1024x768, then whatever the screen offers.

## Option 1 (the usual one): a USB stick starts it, the SD card keeps the files

1. Write the ISO to a USB stick (any stick of 1 GB or more; **everything on it is erased**):

       sudo tools/dell/make-usb.sh /dev/sdX

   The script only accepts a removable drive that nothing is using and asks you to type its name.
2. Put the 8 GB SD card in the built-in slot **before** switching on.
3. Switch on, press **F12**, choose the USB stick.

On the first start:

- A **blank** card is set up by itself. The start-up screen shows "Preparing the SD card" and a bar.
- A card that **already holds something** (photos, an NTFS or exFAT disk, ...) is **not touched** until
  you say so: the start-up screen asks and waits 30 seconds; no answer means no. Press **Enter** or **Y**
  to erase it for Am-Droid, **Esc** or **N** to leave it alone (Am-Droid then runs without saving).
- A card that is already a FAT32 volume (even with other labels) is simply used, nothing is erased.
- A card that Am-Droid itself made, which is damaged or full, is set up again without asking.

## Updating the stick (no rewrite)

`make-usb.sh` now leaves an extra **AMDROID-UPD** FAT32 volume on the rest of the stick and puts a
copy of the kernel on it as `/boot/amdroid.elf`. GRUB prefers that copy and falls back to the kernel
inside the ISO when it is missing or will not load.

After a build, copy the new kernel over:

    make usb-update USB=/dev/sdX

or, directly:

    sudo tools/dell/update-usb.sh /dev/sdX out/amdroid.elf

That is an ordinary file copy (about 90 MB) and checks the result against the file on the PC. The boot
image, the menu and the rest of the stick are untouched, so the stick never has to be written again.
Because the volume is plain FAT32, a PC can also mount it and replace `boot/amdroid.elf` by hand.
`make usb-update` builds the kernel with the Dell's 1366x768 graphics settings, so it cannot leave a
default 800x600 kernel on the stick by accident.

## Option 2: a bootable SD card in a USB card reader

The BIOS of this laptop starts only from USB, not from the built-in slot, so the card needs a USB reader.

    sudo tools/dell/make-bootable-sd.sh /dev/sdX

This writes the ISO and makes the rest of the card a FAT32 volume labelled `AMDROID`, where Am-Droid
keeps its settings. If the built-in slot holds a card as well, that card is used for the files instead.

Both scripts also accept a plain file (a disk image) instead of a drive, for trying things out.

## BIOS settings

- Secure Boot: **off** (the bootloader is not signed).
- Boot from USB: allowed (F2, Boot Sequence), or just use F12.
- SATA operation: AHCI (default) is fine; the internal drive is not used and not written.
- Legacy (BIOS) and UEFI boot both started in the emulator; the stick is a hybrid image. (With UEFI the emulated
  screen offered no 1366x768, and the menu fell back to 1280x800 by itself.)

## Boot menu

| Entry | What it does |
|---|---|
| am-droid OS | Normal start. |
| safe mode | One CPU core, no Wi-Fi, no TPM, no USB 3, plain 1024x768 screen. |
| retry all hardware | Forgets what earlier boots left out, then starts normally. |
| text only | No graphics, for a screen that will not show a picture. |

## The boot guard: one bad driver never kills the system

Each risky part is started inside a guard: the extra CPU cores, ACPI, the IDE/SATA/NVMe/SD-card
drivers, the TPM, the Wi-Fi card, USB 3 and the network card.

- If a part **crashes** (a CPU exception) the guard gives it up on the spot and the boot goes on without it.
- If a part **hangs** for too long, the same.
- If a part **stops the whole machine** (it locks the bus or resets the CPU), the guard has written the
  part's name to the clock chip's memory beforehand; the next start leaves that part out by itself.
- The start-up screen shows "Starting: ..." and "Left out: ...", so a stop is never a black screen.
- Once on the desktop, a notification says what was left out. The Terminal command `hw` lists it, and
  `hw retry` forgets it. The "retry all hardware" menu entry does the same before booting.
- A crash anywhere else shows a screen with the exception, where it happened and what was running, then
  restarts after 20 seconds (any key restarts at once). A photo of that screen is the best bug report.

Words you can add to the kernel line in GRUB (press `e` on an entry): `safe`, `retry`, `nosmp`,
`nowifi`, `nosd`, `notpm`, `noxhci`, `nonet`, `noacpi`, `nodisk`.

## What to expect

| Part | State |
|---|---|
| Screen 1366x768 | Set by GRUB; the picture uses the pitch the screen reports. The video memory is made write-combining (PAT), which is what makes redraws fast on real hardware. |
| Keyboard | PS/2 and USB. |
| Touchpad / pointing stick | PS/2, read by its own interrupt (not once per frame), set to 8 counts a millimetre, with pointer acceleration. Scroll bars and window drags work with the left button held. **Middle button (the pointing stick's) + move = scroll.** The touchpad's own two-finger scroll is not available (it needs the touchpad's native protocol). |
| Memory | All of it: the first gigabyte is for the system, and the second (RAM at 1-2 GB) holds the programs' own memory. `hw perf` shows how much is free. |
| CPU speed | At start Am-Droid asks an Intel CPU for its top speed (a BIOS can leave it slow). `hw` shows what it found. |
| Network | Intel 82579LM (e1000e) on the cable. With no cable (or no DHCP answer) the OS says so (Network app, Browser, `ifconfig`) instead of pretending; it asks for an address by itself when the cable is plugged in, or type `dhcp` in the text shell. If both are present the cable wins; Wi-Fi takes over when there is no cable. |
| Wi-Fi (Intel Ultimate-N 6300) | **Works on the laptop** (2026-12-06: joined a WPA2 network, got an address by DHCP, ping and DNS answered). Scan, join open and WPA2-PSK (AES/CCMP) networks, DHCP, 2.4 and 5 GHz. The start finds the Wi-Fi chip by itself and picks its driver from a table; a first-start step lists the networks and asks for the password; the network is remembered on the SD card and joined again by itself at every start. Settings > Network has the switch, the list and the password box; the shell has `wifi`. Not supported: WEP, WPA1/TKIP, WPA3, company (802.1X) networks, 802.11n speeds (it runs at a/b/g rates, up to 54 Mbit/s). See "Wi-Fi" below. |
| SD reader (O2 Micro) | **Not detected on the first real boot** (Settings showed "No disk"); the driver was reworked (two-step power-up, card detect ignored, retries, clock chosen from the controller's base clock) and prints what it sees: type `dmesg sdhci`. Polled, no DMA. |
| Sound, USB sticks | Intel HD Audio and USB 3 drivers exist. **A stick you bring can be read**: plug it in, open Files, press **USB** — its first FAT32 volume is listed (read-only, so nothing on it can change), and **Disk** goes back. `usbmount` in the text shell mounts it writable. |

If something feels slow, open the text shell (Ctrl+Alt+2), type `hw perf`, and send a photo of the lines: they show the
mouse interrupts and dropped bytes, how long a desktop redraw takes, how fast the screen is written and the free memory.
Ctrl+Alt+1 goes back to the desktop.

## Wi-Fi (Intel Ultimate-N 6300)

### Using it
- **First start**: the OS looks for a Wi-Fi chip (the boot log says `[wifi] found Intel Centrino Ultimate-N 6300 (8086:422b): driver "Intel Wi-Fi, 6000 series"`). With a chip, a driver for it, no
  network saved and no cable network, a **Set up Wi-Fi** screen comes before the login: it names the chip and the driver, lists the networks (Up/Down, Enter; the mouse works too),
  asks for the password (WPA2) and joins. It then says where the network was kept ("remembered on the SD card") or that there is no disk to keep it on. **Not now** (Esc) leaves Wi-Fi off
  until it is switched on in Settings.
- **Every later start**: a saved network makes the radio start during boot (under the splash, inside the boot guard); a few seconds after the desktop appears the OS joins the strongest
  saved network in range (three tries), and says "Wi-Fi connected" (or "Wi-Fi did not connect" and why).
- **Settings > Network > Wi-Fi**: switch it on (the firmware loads, a few seconds), the networks around appear, tap one. A secured network asks for its password; the
  password is turned into a key and only the key is saved (`WIFI.CFG` on the SD card). A saved network joins by itself after boot (the radio starts during boot, inside the
  boot guard, the desktop joins a few seconds later) and again after the signal was lost. Switching Wi-Fi off stays off after a restart (`WIFI.OFF`).
- **Shell** (Ctrl+Alt+2): `wifi` (the chip, the driver, the firmware, the saved networks, the state), `wifi up`, `wifi scan`, `wifi connect "name" [password]`, `wifi disconnect`,
  `wifi forget "name"`, `wifi saved`, `wifi drivers` (the table of Wi-Fi drivers and the chip found), `wifi firmware` (see below), `wifi off`.
- **The firmware** is Intel's file, so it is not in the repository. `firmware/iwlwifi-6000-4.ucode` is built into every variant of the OS (desktop, touch, Dell, bypass) when it exists at
  build time; `tools/dell/get-wifi-firmware.sh` fetches it from the Linux firmware archive and checks its SHA-256 first. An OS built without it looks for `IWL6000.UCO` on the data disk
  (the SD card; `FIRMWARE/IWL6000.UCO` and the name Windows/Linux give a copy of `iwlwifi-6000-4.ucode`, `IWLWIF~1.UCO`, work too), and says what is missing in the boot step, in
  Settings and in `wifi`. With a network cable, `wifi firmware` (or **Download the firmware** in Settings > Network) fetches it over HTTPS onto the SD card, once, after checking the
  SHA-256 of what came. `tools/dell/get-wifi-firmware.sh /path/to/the/card` puts it on the card from a PC.
- The text on screen says what failed: "not in range", "needs a password", "the router refused the connection (code ...)", "the password was not accepted", "the router did not answer".

### How it works (so a failure can be traced)
`wireless.c` finds the Wi-Fi chips on the PCI bus; `wifidrv.c` holds the **table of Wi-Fi drivers** (`wifi_drv_t`: probe, up/down, scan, tune, associate, send, receive ...) and picks the one
whose chip list matches (Intel 6000 series first; a chip nobody has a driver for is still named, with "no driver for this chip yet"). To add a chip, write its driver behind that interface and add it to the table.
`iwlwifi.c` is the Intel chip: it loads the firmware, answers its notifications, and gives the rest of the OS five things: scan, tune to a channel, associate, send a frame, receive
frames. `wifi.c` is everything above: the list of networks (from beacons and probe answers), the join (authentication, association, then for WPA2 the four-way handshake with
`wpa_sm.c`), CCMP in software (`ccmp.c`; the card is told not to decrypt), the group-key updates, and the interface `nic_t` ("wifi") that `net.c` uses like the cable.
The logic above the chip runs on the PC against a made-up access point: `tools/wifitest/run.sh` (136 checks in three programs: scan list, open and WPA2 joins, handshake against independently
derived keys, CCMP both ways incl. QoS and group keys, key update, lost beacons, auto-rejoin, wrong password, deauthentication, 5 GHz; what is remembered and joined at boot;
the driver table and chip detection; the firmware from the disk and the download check). To try the screens in an emulator (QEMU has no Intel Wi-Fi), build a **separate copy of the tree**
with `make WIFI_MOCK=1` (a made-up chip with made-up networks; add `WIFI_MOCK_FW=1` to make it need the firmware file too). That build is never shipped.

### The clock (secure pages need the right date)
Every HTTPS certificate has dates, so a wrong clock in the BIOS (a dead coin cell puts it back to some old date, or the date was set by hand) makes **every** secure page fail: the Browser,
the App Store ("Can't reach the store") and Settings > Calls all said "the site's certificate is out of date (or this machine's clock is wrong)" on the laptop on 2026-12-06, although the Wi-Fi was fine.
The OS now asks a time server (`time.cloudflare.com`, then `time.google.com`, then `pool.ntp.org`; SNTP, one 48-byte UDP packet to port 123) in two cases: when the BIOS clock is plainly wrong
(a year before this OS was built, or more than ten years after), and when a certificate has just failed on its dates. It keeps only the difference to the real time, in memory, and uses the
corrected time for checking certificates. The clocks on screen and the BIOS clock itself are **not** changed, so a BIOS that keeps local time still shows local time. The error text now says what the
BIOS clock says: "...or this machine's clock is wrong (it says 2013-01-01 10:20)". The century byte of the BIOS clock is only believed when it holds 20 to 29.
Shell: `date` shows the BIOS clock (and the real time once a time server has answered); `date sync` asks now and says how far off the BIOS clock is ("5087 days behind", or "2 h ahead, looks like a time zone").
Tests: `bash tools/clocktest/run.sh` (the calendar, the SNTP packet and its checks, and the whole flow against a made-up network and BIOS clock). In QEMU, `-rtc base=2013-01-01T10:20:30` gives the wrong clock.

### The microphone (calls: "no microphone")
The Phone app and Settings > Calls said "no microphone" on the laptop (2026-12-07), although the sound card and the speaker work. The old search only accepted an input converter that listed a
microphone pin **directly**. A real codec (the E6430 has an IDT one) puts a selector or mixer between them, and has several pins: a headset jack, a line in, the built-in (maybe digital) microphone.
`src/kernel/drivers/hdapath.c` now walks from every input converter down through mixers and selectors (up to four deep, ranges and the long connection-list form handled, loops ignored) to every
pin that can be a microphone or line input, and scores them: a jack with a microphone plugged in beats the built-in microphone, which beats an empty jack, which beats a line in. Then `hda.c` powers
every widget on the way, selects the connection at each converter/selector, unmutes each amplifier (0 dB; +6 dB on the converter, +10 dB boost on the pin when it has one), and turns the pin on as an
input with a bias voltage (80%, else 50%, else 100%) for an electret microphone. A mono converter is recorded as mono and made stereo when read. The old code also wrote the wrong amplifier bits for the pin.
Shell (and the Terminal app): `hda` prints the codec id, the speaker path, the microphone path in use and every way found (pin, its configuration default, score); `hda all` lists every widget (type,
capabilities, pin configuration and capabilities, connections); `hda level` records 2 seconds and prints the peak ("exactly zero" means the converter delivers nothing: muted or not wired).
The boot log has a line "[hda] microphone: converter N, pin M (built in|plugged in|jack)" or "[hda] no microphone found".
**Result on the laptop (2026-12-07):** the chip is an IDT 92HD93 (id 111d76df); the walk finds 10 ways and takes converter 0x15 > selector 0x17 (entry 4) > pin 0x11 (the built-in microphone, configuration 95a30130).
`hda level` read a peak of 5649 of 32767 when clapping, and a call carried the Dell's audio to a PC (about 49 packets a second). Talking, the peak was only 780 of 32767, so calls have an **automatic volume**
(`src/kernel/tel/micagc.c`, tested with `bash tools/agctest/run.sh`): the two channels are added (not averaged: a microphone on one side only would lose half its volume), then each 20 ms frame is lifted up to 16x
(+24 dB) toward a peak of 8000, never past a peak of 24000 (a loud frame cuts the gain at once), and a frame under a peak of 200 (the microphone's hiss, a pause) leaves the gain where it is. A call starts at 4x. `hda level` now also prints the left and right peaks.
**Result on the laptop (2026-12-07, 11:19):** a 20-second call from a PC carried 987 packets of the Dell's audio (about 49 a second) with a peak of 19836 of 32767
and 420 loud frames, against a peak of 780 and no loud frames before the automatic volume. The safety code read out on both ends matched, and nothing clipped (the ceiling is 24000).
**Also tested on made-up codecs**: the walk is tested against made-up codecs (`bash tools/hdatest/run.sh`: a codec like an emulator's, a laptop with a selector, a plugged headset, pins that must be asked first,
ranges, loops, too-deep chains, a dead codec, converters that cannot do 48 kHz, digital microphones, the gain arithmetic) and in QEMU against its simple codec (converter 4 > pin 5, 96000 frames in 2 s).
Digital microphones on some IDT codecs also need a model-specific GPIO that this driver does not know; if `hda level` says "exactly zero", send the `hda all` output.

### The wireless switch (first thing to check on the laptop)
The first runs on the real laptop (2026-12-06, 13:46 and 14:07 photos) got further than expected: the card is found, its NVM read (MAC, radio, antennas), the firmware loads and the **INIT image says ALIVE**.
But the card reports the **radio switch OFF** (`CSR_GP_CNTRL` bit 27 clear; the raw value was 0x3d0 idle, 0x403cd while running, in every attempt, also after pressing Fn+F2) and the INIT image then claims its image is "not valid"
(firmware error log: valid 5, error 0x5, pc 0x69b8, line 454). Linux would not even load the firmware while the switch is off.
**The E6430 has a physical slide switch on the right side of the chassis** ([Dell community](https://www.dell.com/community/en/conversations/networking-internet-bluetooth/latitude-e6430-wireless-connection/647f598cf4ccf8a8de40c050),
[Dell visual guide](https://www.dell.com/support/kbdoc/en-us/000125633/dell-latitude-e6430-atg-visual-guide)): slide it to ON. If it is already ON: BIOS (F2 at power-on) > Wireless > Wireless Switch / Wireless Device Enable
must have WLAN ticked, and Power Management > Wireless Radio Control must not switch the WLAN off while the Ethernet cable is plugged in ([Dell KB 000140094](https://www.dell.com/support/kbdoc/en-gq/000140094/Link%20Error%20unable-to-switch-from-wireless-to-ethernet-when-docked)).
`wifi up` refuses to start while the switch reads off and says so; once the switch is on it starts by itself (the driver looks every second). `wifi up force` loads the firmware anyway.
If the firmware still says "not valid" with the switch on, send the "firmware error log" lines of `dmesg iwl`.

### What to send back (neither Wi-Fi nor the SD reader can be tested without the laptop)
Both log every step. The easiest place to type is the **Terminal app on the desktop** (the `>_` icon in the dock, or the Terminal icon on the desktop: double-click).
It runs the same hardware commands as the text shell (Ctrl+Alt+2) and shows their output in its window; **PgUp / PgDn** scroll it, and it wraps to the window width.
Type:

    dmesg sdhci     what the SD reader driver found (controller, capabilities, why the card was not used)
                    (first laptop run: the O2 Micro reader got as far as CMD55: the card answered once, then every command failed. Causes found: the driver
                    wrote 0 to the status-enable registers (fixed 13:51), asked the controller to CRC-check the OCR (ACMD41 answer has no CRC) and to
                    check the index of the 136-bit answers, and never reset the command line after an error (fixed 14:19). The log now says which
                    command failed first and why.)
    wifi up         starts the radio (a few seconds: the window waits while the firmware loads); then:
    dmesg iwl       what the chip driver did: card found, NVM (MAC address), firmware version, each step, "ALIVE", "radio configured"
    wifi scan       the networks it hears (the desktop keeps working while it looks)
    wifi connect "name" password      then  dmesg wifi  and  ifconfig
    hw perf         mouse, screen and memory numbers
    date            the BIOS clock, and the real time once a time server has answered
    date sync       asks a time server now and says how far off the BIOS clock is (secure pages fail when it is wrong)
    hda             how the sound card and the microphone are wired (and hda all: every widget);  hda level: record 2 s and show how loud (speak while it listens)

A photo of those windows is all that is needed. If `wifi up` stops at a step, the last `dmesg iwl` line says which. `help` lists what the Terminal knows;
`help all` lists every command of the text shell. Commands that need the whole screen (`gui`, `screen`, `login`, `memtest`, ...) say so and stay in the text shell.
The Wi-Fi firmware (`firmware/iwlwifi-6000-4.ucode`, Intel's file) is built into the kernel when it exists at build time; it is **not** part of the repository
(`tools/dell/get-wifi-firmware.sh` gets it; an OS built without it reads `IWL6000.UCO` from the SD card, or `wifi firmware` downloads it).

### The text shell (Ctrl+Alt+2) on the laptop
On the first Wi-Fi build nothing could be typed there. Cause (likely): when the desktop closes, the touchpad is told to stop sending, but a real touchpad can keep going; its bytes then
sit in the keyboard controller's single output buffer, and while one is waiting there the keyboard's next byte (and its interrupt) cannot get through. The mouse interrupt now stays on
in the text shell and the keyboard poll also empties the buffer. If typing there is still dead, tell me; the desktop Terminal does not depend on it.

## Sound out of the speaker (2026-12-07)

A call could be answered and the call screen's "them" meter moved, but nothing came out of the
laptop's speakers. A moving meter means the DMA ring is being consumed, so the controller is
feeding the codec — the samples were lost in the analog path.

The driver used to take the first pin whose device type was line out, speaker or headphones, and it
never set EAPD (pin widget control bit 7), which is what switches on the amplifier behind a laptop's
internal speaker. It also wrote its amplifier gains with one index/left-right encoding only.

Now the output pin is chosen by score (built-in speaker preferred; a jack with something plugged in
beats it; an empty jack and line out lose), every amplifier on the way is unmuted at 0 dB in all
index and left/right forms, and the pin is opened with `0xC0` (output enable + EAPD).

`hda` lists every output pin with its converter and score; `hda out` plays a one-second tone through
the chosen pin and `hda out <nid>` through another one, so the right pin can be found by ear.
