# Architecture: the fuss kernel, the amdroid OS

Two layers, kept apart in the source tree so each is easy to find and edit:

```
boot (GRUB, multiboot2)
  └─ fuss kernel ────────────────────────────────────────────────
  │    src/kernel/ (main.c, memory/, drivers/, sched/, fs/, net/)
  │    framebuffer primitives (fb_*, incl. fb_glass_rect) in
  │      src/kernel/drivers/fb.c, declared in include/amdroid/fb.h
  │    the Fuss interpreter in src/kernel/fuss/ — the kernel's language:
  │      it runs .FAS programs and windowed Fuss apps in-kernel.
  │      Semantics follow the host compiler in ~/py/fuss (fussc);
  │      the host tool compiles Fuss to C, the kernel ships the
  │      interpreter mirror (see src/kernel/fuss/fuss_int.h).
  └─ amdroid OS ─────────────────────────────────────────────────
       src/os/gui/  the desktop/phone shell: windows, taskbar, island,
                    dock, panels, glass (glass.c, ui.c), wallpaper,
                    preferences (prefs.c -> AMDROID.CFG)
       apps/        the built-in apps, one file each (Settings included)
```

So: **the kernel is fuss** (hardware, memory, processes, the framebuffer,
the language runtime) and **the OS is amdroid** (how it looks and behaves:
windows, glass, settings, apps). UI and settings code belongs in
`src/os/gui/` and `apps/`, never in `src/kernel/` proper; the kernel only
offers the drawing/syscall primitives the OS layer calls (`include/amdroid/fb.h`,
`include/amdroid/ui.h` is the OS layer's own API to apps).

## One image, for now

Both layers still link into one ELF (`out/amdroid.elf`, loaded by GRUB):
`src/os/gui/` is a separate source layer with its own Makefile section
(`GUI_SRCS`), but it is not yet a ring-3 program like the Husser browser
and Reel media blobs (`src/user/`). Splitting it out as a process is future
work; the directory split is what keeps the edit surface clean until then.

## Form factors

One source tree, two builds (`make` = desktop 800×600, `make PHONE=1` =
phone, portrait). Code that only makes sense on one form factor is compiled
or listed only there:

- `src/os/gui/layout.c` has a desktop half (island/taskbar strips, curve
  radius from prefs) and a phone half (whole screen free, fixed sizes).
- Settings lists only pages that work on the running form factor
  (`DK_ROW` desktop table / `PH_ROW` phone list in `apps/settings.c`);
  desktop-only knobs (island strip px, window curve) are inside
  `#ifndef PHONE`, the phone-only Lock page is not in the desktop list.
- Glass (Liquid Glass materials and every knob in Settings ▸ Appearance)
  is shared: `glass.c` builds the blurred backdrop from the desktop icons
  or the phone home screen depending on the build.
