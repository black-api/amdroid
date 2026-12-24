# Fuss GUI API reference

Sources of truth: `src/kernel/fuss/ui.c` (native `ui.*` kit),
`src/kernel/fuss/lib.c` (`fb_*` framebuffer builtins),
`tools/la-convertor.py` (`KIND` table + widget dicts + `button_action`).
There is no separate spec doc upstream of these files — this page is it.

## Converter widget kinds (la-convertor `KIND`)

Every recreated widget is a dict on a fixed 600×320 logical canvas
(`TW`×`TH` in la-convertor.py; layouts are scaled to fit):

| kind | code | text `t` | `ph` | `on` | notes |
|---|---|---|---|---|---|
| label | 0 | shown text (wrapped) | – | – | static text |
| button | 1 | label | – | – | clickable; `ga` action (below) |
| togglebutton | 2 | label | – | 0/1 pressed | toggles on click |
| entry | 3 | current text (typeable) | placeholder hint | – | focus + typing; Enter triggers default button |
| checkbox | 4 | label | – | 0/1 checked | toggles on click |
| radio | 5 | label | – | 0/1 selected | exclusive within group `g` |
| combo | 6 | current item | items joined with `\|` | selected index | click cycles items |
| spin | 7 | number as text | – | – | click top/bottom half = +1/−1 |
| slider | 8 | – | – | 0–100 (%) | click/drag sets value |
| progress | 9 | – | – | 0–100 (%) | display only |
| box | 10 | wrapped text inside | – | – | panel/group area |
| canvas | 11 | caption (wrapped, top) | stored PNG path for `fb_image` | – | X11 window recreation; image drawn in colour when `ph` set |

Per-widget fields (all present on every widget dict):
`k` kind code · `t` text · `ph` placeholder/items/image path ·
`x,y,w,h` rect on the 600×320 canvas · `on` initial state/value ·
`g` radio group · `name` original widget id ·
`ga` action code · `cmd` command string for `ga` 11 (else `""`, emitted as `GAC`) ·
`ensrc` enable source (−1 always enabled,
−2 statically disabled, ≥0 index of widget that enables it) ·
`eninv` invert-enable flag · `sync` text-sync target index (−1 none) ·
`isdef` 1 = default button (Enter in an entry activates it).

There is **no dedicated menu widget**: a menu bar is a row of
`button` widgets (converter-generated screens do exactly this).

## Button action codes (`ga`, from `button_action()`)

| ga | action |
|---|---|
| 0 | status only (`button: <label>`) |
| 1 | quit app |
| 2 | save entry text → `SAVE.TXT` |
| 3 | clear entry |
| 4 | load file (entry text or `SAVE.TXT`) → status |
| 5 | about (status = app name) |
| 6 | ok/apply (status shows entry text) |
| 7 | cancel (clears entry) |
| 8 | copy entry text to status |
| 9 | delete `SAVE.TXT` |
| 10 | append entry text to `SAVE.TXT` |
| 11 | X11/Motif translation command (per-widget `cmd` string, emitted as the `GAC` array; template dispatch in `la-convertor.py`) |

Mapping is by widget name/label/handler keywords (`quit→1`, `save→2`,
`cancel→7`, `clear/reset→3`, `open/load→4`, `delete→9`, `copy→8`,
`about/help→5`, `add/append→10`, word `ok/apply→6`, `close→1`).
Qt `<connections>` and GtkBuilder `<signal handler>` members are
resolved first (e.g. `close()` ⇒ quit overrides label heuristics;
`toggled→setEnabled` ⇒ `ensrc`; `textChanged→setText` ⇒ `sync`).
Separately, the Main page `>> RUN LINUX BINARY` shortcut uses
doact −2 (not a `ga` code) to launch the bundled ELF via `run_linux0`.

`ga` 11 commands (`GAC[i]`, applied to the page entry found via `GPAE`):
`d:<ch>` append digit/char · `o:<op>` append operator (`+ - * / % ^`) ·
`bw:<op>` append a bitwise operator (`<< >> & | xor`) ·
`eq` evaluate (shunting-yard `calc_eval`: precedence, parens, unary minus,
bitwise ops via the `band/bor/bxor/shl/shr` builtins) ·
`c` clear to `0` · `neg` wrap `0-(...` ·
`fn:sqrt|sq|recip|sin|cos|tan|pi|e|10^|log|ln|fact|not|trunc` evaluate then
apply (trig in degrees, like XCalc defaults; `log` is log10) ·
`mem:sto|rcl|sum|exc` calculator memory in `MEM.TXT` (store/recall/add/swap).
Written by `x11_widgets_from_resources` from Xaw/Motif translation actions
(`_X_ACTION_CMDS`); any other widget keeps `cmd == ""`. Math builtins added
in 1.9: `ln(x)`, `log10(x)`, `exp(x)`, `band/bor/bxor(a,b)`, `bnot(x)`,
`shl/shr(a,n)`.

## Native Fuss `ui.*` kit (`src/kernel/fuss/ui.c`)

Layout: `ui_begin()` · `ui_end()` · `ui_col()` · `ui_row()` ·
`ui_card()` · `ui_pad(n)` · `ui_gap(n)` · `ui_space(n)` · `ui_sep()`
Widgets: `ui_label(...)` · `ui_section(text)` · `ui_button(...)` ·
`ui_chip(...)` · `ui_slider(a,b,c,d)` · `ui_toggle(id,on)` ·
`ui_textfield(id,text)` · `ui_editing()` · `ui_list(...)` ·
`ui_tabs(a,b,c)` · `ui_progress(v,max)` · `ui_checkbox(id,on)` ·
`ui_image(path)` — **placeholder box only** (framed box + caption,
does not decode) · `ui_appbar(...)`.
(Arity −1 = variadic/optional args; see ui.c implementations.)

## Curves and animations (platform amdroid1.9+)

Framebuffer curves (`src/kernel/fuss/lib.c`, anti-aliased painters):
`fb_line(x0,y0,x1,y1,color)` · `fb_disc(cx,cy,r,color)` ·
`fb_ring(cx,cy,r,thick,color)` · `fb_rrect(x,y,w,h,r,color)` ·
`fb_arc(cx,cy,rx,ry,a0deg,a1deg,color,thick)` (ellipse arc, degrees) ·
`fb_bezier(x0,y0,cx0,cy0,cx1,cy1,x1,y1,color,thick)` (cubic, 160 samples).

The `ui.*` kit has the same curves at absolute coords (drawn into the current
target, card scratch included; they do NOT advance the layout cursor):
`ui_line(...)` · `ui_disc(...)` · `ui_ring(...)` · `ui_rrect(...)` ·
`ui_arc(...)` · `ui_bezier(...)` — same arguments as the `fb_*` forms.

Animations are **app-driven**: the app picks the target/duration/easing every
frame, the engine (per-id state in `Ui`) owns the clock and interpolation, so
an app can animate anything its own code decides:
- `ui_ease(t, kind)` — t 0..1 → eased t. kinds: 0 linear, 1 ease-out cubic,
  2 ease-in-out cubic, 3 ease-out back, 4 ease-out bounce.
- `ui_tween(id, target, dur_ms, ease)` — returns the current value tweening
  toward `target`; when the target (or dur/ease) changes it restarts from the
  current value. First call for an id snaps to the target.
- `ui_anim_done(id)` — 1 when that id's tween has finished.
- `ui_glide(id, target, rate)` — exponential approach (rate ≈ per-second);
  handy for "follow the value smoothly" motion.
Built-in animated widgets: `ui_gauge(label, 0..1, color)` (arc gauge that
tweens to its value), `ui_spinner(label, color)` (rotating arc), and
`ui_progress` (fill now glides to its value over 350 ms ease-out).
Typical app pattern:

```
while running {
    ui_begin()
    v = ui_tween("panel", open ? 1 : 0, 300, 2)   # app decides `open`
    ui_gauge("Charge", v, rgb(255, 150, 40))
    ui_end()
    fb_present()
    sleep_ms(16)
}
```

## Framebuffer builtins (`src/kernel/fuss/lib.c`)

`fb_width()` · `fb_height()` · `fb_clear(color)` ·
`fb_rect(x,y,w,h,color)` · `fb_text(x,y,text,fg,bg)` ·
`fb_image(path,x,y,w,h,bg)` — decodes PNG/JPEG/BMP/GIF/WebP/SVG via
the browser decoders (`img_decode`), scales to fit, alpha-blends over
`bg`, blits in row runs; bare names resolve next to the .fas file ·
`fb_present()` · curves `fb_line/fb_disc/fb_ring/fb_rrect/fb_arc/fb_bezier`
(see Curves section above).

## X11 → Fuss mapping (what the converter does today)

From C sources (`x11_c_to_fuss`, line-by-line):
`XOpenDisplay` → rem comment (Fuss window) ·
`XCreateSimpleWindow/XCreateWindow` → rem (window frame) +
layout geometry extraction · `XMapWindow` → rem (redraw) ·
`XSelectInput` → rem (event loop) ·
`XDrawString/XDrawImageString(x,y,"s")` → `fb_text(x,y,"s",fg,bg)` ·
`XFillRectangle(x,y,w,h)` → `fb_fill_rect(...)` ·
`XDrawRectangle` → `fb_rect(...)` · `XDrawLine` → `fb_line(...)` ·
`XCreateGC/XSetForeground/...` → rem (current fg/bg) ·
`XNextEvent/XPending` → rem (poll_key/poll_click loop) ·
`XFlush/XSync` → rem (frame present) ·
`XDestroyWindow/XCloseDisplay` → rem (exit) ·
any other `X*(...)` → rem with the original line.

From binaries (no source): window → `canvas` widget (full-window for
viewer-style apps), bundled PNG → canvas image (`ph`), menu strings →
menu-bar buttons, `.desktop` Name/Comment → title/caption.

From X resources + C widget tree (`x11_widgets_from_resources`, preferred
when either exists): `parse_xresources` merges the package's own
app-defaults/`*.ad`/Xresources files (filtered by app-name hint so a
multi-app deb's other files don't leak in) for labels, `translations`
(actions) and Form geometry (`fromHoriz`/`fromVert` + `horizDistance`/
`vertDistance`, sizes from `width`/`height` resources or class defaults
e.g. `XCalc*Command.width`); `_x_widgets_from_c` recovers
`XtCreateWidget`/`XmCreate*` name/class/parent/label from C sources.
One app-defaults file may hold several runtime-selected alternate
layouts with the same widget names (XCalc's `ti`/`hp` subtrees): roots
sharing most basenames are detected and only the first (the file's
default) is kept, otherwise the later layout's geometry overwrites the
default's. Recreated GUI pages are emitted FIRST (the app opens into
its own window) and drawn with no converter chrome (no status strip);
info/desktop/code/files pages follow on `n`/`p`. Interactive classes map to
native kinds (Command/PushButton→`button`, Toggle→`togglebutton`,
Text/AsciiText→`entry`, Label→`label`, containers dropped after their
children are placed); XmString/octal/escape labels are decoded by
`_xres_unescape`. Translation actions (`_x_translation_action`) become
`ga` 11 commands (see table above; `quit` stays `ga` 1), so e.g. XCalc's
keys really compute. Geometry is already in the converter's 600×320
canvas space for XCalc-style absolute layouts; ancestor offsets are
summed for nested Forms. Fallbacks, in order: resource/C widgets →
`x11_buttons_from_drawing` (Xlib draw-call layout) → `x11_screen`
(full-window canvas + menu strings).

## Host/kernel parity (the arch rule)

Fuss has two implementations that must agree: the host compiler
(`~/py/fuss`, builtins table in `src/codegen.c`, implementations in
`src/runtime.c`) and the in-kernel interpreter (`src/kernel/fuss/lib.c`
registration table). Every host builtin must exist in the kernel with the
same arity — the pure-math set (`acos asin atan clamp exp ln log10`) was
ported kernel→host in fussc 2.6.1 for exactly this reason (host tests can
now exercise the same math `.adp` apps use). The kernel legitimately keeps
extra device/OS builtins (`fb_*`, camera, input, `run_linux`, …; host
tests stub the `fb_*` ones).

Check it any time with:

```sh
python3 tools/fuss-parity.py          # exit 0 = in sync (78 shared, 44 kernel-only)
```

A new kernel-only builtin must be classified in that tool's
`KERNEL_ONLY_OK` set, or ported to the host if it is portable.
