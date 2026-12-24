# How to edit the files

The short version: **fuss is the kernel, amdroid is the OS on top.**
Edit the kernel layer only for hardware/boot/language work; edit the OS
layer (`src/os/gui/`, `apps/`) for everything you see on screen. See
`docs/architecture.md` for the layer map.

## Which file for what

### Kernel (fuss) — `src/kernel/`, headers in `include/amdroid/`

| You want to change… | Edit |
|---|---|
| Boot sequence, boot log | `src/kernel/main.c` |
| Memory (pmm/heap/vm) | `src/kernel/memory/` |
| Drivers (fb, keyboard, mouse, disk, net, audio…) | `src/kernel/drivers/` |
| Framebuffer primitives (`fb_fill_rect`, `fb_glass_rect`, blending…) | `src/kernel/drivers/fb.c`, declared in `include/amdroid/fb.h` |
| Scheduler, syscalls, ELF loading, IPC | `src/kernel/sched/`, `src/kernel/syscall.c`, `src/kernel/elf.c` |
| Filesystems (FAT32, ext2, VFS) | `src/kernel/fs/` |
| Networking (TCP/IP, Wi-Fi, TLS) | `src/kernel/net/`, `src/kernel/drivers/iwlwifi.c` … |
| The Fuss language **in the kernel** (interpreter the OS runs `.FAS` with) | `src/kernel/fuss/` (`front.c` parser, `eval.c`, `lib.c` builtins, `ui.c` windowed apps) |
| The Fuss language **on the host** (compiler `fussc`, compiles Fuss → C) | `~/py/fuss/src/` — semantics must match the kernel mirror above |

Rule of thumb: if it touches hardware, memory, or processes, it's kernel.
If it's a colour, a window, or a setting, it's not.

### OS (amdroid) — `src/os/gui/` and `apps/`

| You want to change… | Edit |
|---|---|
| Window frames, dragging, snapping | `src/os/gui/windows.c` |
| Taskbar / island / dock / start menu | `src/os/gui/taskbar.c`, `island.c`, `dock.c`, `face.c` |
| Desktop icons, widgets | `src/os/gui/desktop.c`, `widgets.c` |
| Phone home screen, dock, drawer, recents | `src/os/gui/phone.c`, `phwidgets.c`, `shade.c` |
| Liquid Glass look (blur, tint, sheen, edges) | `src/os/gui/glass.c` (backdrop + tint) and the `glass_core()` in `src/os/gui/ui.c` (sheen/edge/dim) |
| Panels/menus/dialogs painters | `src/os/gui/panels.c`, `menu.c`, `sysdlg.c`, `mui.c` |
| Wallpaper | `src/os/gui/wallpaper.c` |
| **All user settings** (struct, defaults, save/load) | `ui_prefs_t` in `include/amdroid/ui.h`, `src/os/gui/prefs.c` |
| Settings app screens/controls | `apps/settings.c` (`page_body()` draws, clicks and drags from one description) |
| A built-in app | `apps/<name>.c`, register it in `apps/registry.c` |
| On-screen keyboard | `src/os/gui/osk.c` |
| Lock screen (phone) | `src/os/gui/lockscreen.c` |

## Adding a setting (the usual job)

1. Add the field to `ui_prefs_t` in `include/amdroid/ui.h` — **at the end**,
   just before the closing brace. Never insert in the middle: `AMDROID.CFG`
   stores the struct raw, so a middle insert shifts every later field.
2. Give it a default in `defaults()` and a range clamp in `sanitize()`,
   both in `src/os/gui/prefs.c`. **Bump `PREFS_MAGIC`** there and add a
   migration branch in `prefs_load()` (copy the v10→v11 branch: size check
   + old magic + seed the new fields from the old ones).
3. Add the control in `apps/settings.c` with the existing helpers:
   `toggle(c, label, on)`, `slider(c, label, val, lo, hi, unit)`,
   `segmented(c, label, opts, n, cur)`. On change, set the field and call
   `changed()` (or `ui_prefs_live()` for sliders that must not repaint
   everything). The helpers handle draw + click + drag for you.
4. Use the field where it takes effect (e.g. a glass knob is read in
   `glass.c`/`ui.c`). Keep the default equal to the old hardcoded value so
   nobody's screen changes unless they touch the knob.
5. **Form factor:** if the setting only means something on one form factor,
   guard it. Desktop-only controls go in `#ifndef PHONE`, phone-only pages
   stay out of the desktop page table (`DK_ROW`), desktop-only pages stay
   out of `PH_ROW`. If it does nothing on a form factor, it must not show
   there (e.g. no taskbar-px sliders on the phone — the phone has no taskbar).

## Adding a Settings page

1. Add the page id to the `enum` at the top of `apps/settings.c`
   (keep `P_DEVELOPER` last — it is hidden unless Developer Mode is on).
2. Write `page_<name>(ctx_t *c)` next to the other pages, using
   `heading/toggle/slider/segmented/button/note`.
3. Add the `case` in `page_body()`.
4. Add a row: desktop → `DK_ROW`, phone → `PH_ROW` (with a one-line
   subtitle). Add it to **both only if it works on both**; a page whose
   controls do nothing on one form factor belongs in one list only.
5. Keyboard users step through pages with ↑/↓ (desktop) — that follows
   `DK_ROW` order automatically.

## Build, run, check

```sh
make out/amdroid.elf GFXMODE=800x600x32          # desktop kernel
make out/amdroid.elf GFXMODE=600x800x32 PHONE=1  # phone kernel (build separately, never -j both)
make                                             # bootable ISO (host-screen size)
make amdroid-desktop.iso                         # 800x600 desktop ISO
make amdroid-touch.iso                           # 600x800 phone ISO
make run                                         # desktop in QEMU
make run-touch                                   # phone in QEMU (Bochs portrait display)
make run-phone                                   # phone + disk + network + call ports
```

Both variants share object files, so build them **one at a time** — the
flags stamp (`out/.flags`) rebuilds whatever changed flags, but two makes
in parallel would fight over the same `.o` files.

Settings survive a reboot only with a disk attached (`run-phone`,
`run-disk`); without one they last until power-off (see `prefs_tick`).

## Don'ts

- Don't put UI/settings code in `src/kernel/` — that's the fuss kernel's
  side of the line (`docs/architecture.md`).
- Don't insert a field in the middle of `ui_prefs_t`, and don't rename
  `out/amdroid.elf` / the release ISO names — the in-OS updater looks for
  them by name.
- Don't edit generated files: `include/amdroid/services_gen.h`
  (from `config/services.conf` via `tools/svc-gen.sh`), `src/kernel/web/*.inc`
  icon/font tables, `out/` anything.
- The tree links one ELF for now (`src/os/gui/` is its own layer, not yet a
  ring-3 process). Moving the OS layer out of the kernel image is future
  work — keep new OS code in `src/os/gui/` + `apps/` so it stays movable.
