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
| Wi-Fi (Intel Ultimate-N 6300) | **Complete in software, never run on the laptop** (an emulator cannot run it). Scan, join open and WPA2-PSK (AES/CCMP) networks, DHCP, saved networks that rejoin by themselves at boot, 2.4 and 5 GHz. Settings > Network has the switch, the list and the password box; the shell has `wifi`. Not supported: WEP, WPA1/TKIP, WPA3, company (802.1X) networks, 802.11n speeds (it runs at a/b/g rates, up to 54 Mbit/s). See "Wi-Fi" below. |
| SD reader (O2 Micro) | **Not detected on the first real boot** (Settings showed "No disk"); the driver was reworked (two-step power-up, card detect ignored, retries, clock chosen from the controller's base clock) and prints what it sees: type `dmesg sdhci`. Polled, no DMA. |
| Sound, USB sticks | Intel HD Audio and USB 3 drivers exist. |

If something feels slow, open the text shell (Ctrl+Alt+2), type `hw perf`, and send a photo of the lines: they show the
mouse interrupts and dropped bytes, how long a desktop redraw takes, how fast the screen is written and the free memory.
Ctrl+Alt+1 goes back to the desktop.

## Wi-Fi (Intel Ultimate-N 6300)

### Using it
- **Settings > Network > Wi-Fi**: switch it on (the firmware loads, a few seconds), the networks around appear, tap one. A secured network asks for its password; the
  password is turned into a key and only the key is saved (`WIFI.CFG` on the SD card). A saved network joins by itself after boot (the radio starts during boot, inside the
  boot guard, the desktop joins a few seconds later) and again after the signal was lost. Switching Wi-Fi off stays off after a restart (`WIFI.OFF`).
- **Shell** (Ctrl+Alt+2): `wifi` (state), `wifi up`, `wifi scan`, `wifi connect "name" [password]`, `wifi disconnect`, `wifi forget "name"`, `wifi saved`, `wifi off`.
- The text on screen says what failed: "not in range", "needs a password", "the router refused the connection (code ...)", "the password was not accepted", "the router did not answer".

### How it works (so a failure can be traced)
`iwlwifi.c` is the chip: it loads the firmware, answers its notifications, and gives the rest of the OS five things: scan, tune to a channel, associate, send a frame, receive
frames. `wifi.c` is everything above: the list of networks (from beacons and probe answers), the join (authentication, association, then for WPA2 the four-way handshake with
`wpa_sm.c`), CCMP in software (`ccmp.c`; the card is told not to decrypt), the group-key updates, and the interface `nic_t` ("wifi") that `net.c` uses like the cable.
The logic above the chip runs on the PC against a made-up access point: `tools/wifitest/run.sh` (57 checks: scan list, open and WPA2 joins, handshake against independently
derived keys, CCMP both ways incl. QoS and group keys, key update, lost beacons, auto-rejoin, wrong password, deauthentication, 5 GHz).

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

A photo of those windows is all that is needed. If `wifi up` stops at a step, the last `dmesg iwl` line says which. `help` lists what the Terminal knows;
`help all` lists every command of the text shell. Commands that need the whole screen (`gui`, `screen`, `login`, `memtest`, ...) say so and stay in the text shell.
The Wi-Fi firmware (`firmware/iwlwifi-6000-4.ucode`, Intel's file) is built into the kernel when it exists at build time; it is **not** part of the repository.

### The text shell (Ctrl+Alt+2) on the laptop
On the first Wi-Fi build nothing could be typed there. Cause (likely): when the desktop closes, the touchpad is told to stop sending, but a real touchpad can keep going; its bytes then
sit in the keyboard controller's single output buffer, and while one is waiting there the keyboard's next byte (and its interrupt) cannot get through. The mouse interrupt now stays on
in the text shell and the keyboard poll also empties the buffer. If typing there is still dead, tell me; the desktop Terminal does not depend on it.
