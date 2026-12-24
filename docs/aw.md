# AW — Any Widget (a declarative GUI for Fuss)

`ui.*` is immediate-mode: you draw widgets in cursor order every frame.
AW is the other way round: **the app code makes a layout tree once**, sets
layout knobs on it, and `aw_show(root)` lays it out, draws it with the mui
painters and handles the pointer, every frame. Afterwards
`aw_clicked(node)` / `aw_value(node)` tell you what happened.

```fuss
root = aw_col()
card = aw_card()
row  = aw_row()
play = aw_button("play", "Play", 0)
aw_add(row, play)
aw_add(card, aw_label("Now playing"))
aw_add(card, row)
aw_add(root, card)

while true {
    aw_show(root)
    if aw_clicked(play) { ... }
    fb_present()
    if poll_key() == 27 { ... }   # Esc — see aw_editing() below
    sleep_ms(16)
}
```

A complete, runnable example is `examples/apps/awdemo/` (a music player
screen, including a system-dialog delete).

## Layout knobs

On any node (each setter returns the node, so calls nest):

| call | meaning |
|---|---|
| `aw_add(parent, child)` | put a child in a container (re-parents if needed) |
| `aw_pad(node, px)` | padding inside the node (cards default to 12) |
| `aw_gap(node, px)` | gap between children (default: the theme gap) |
| `aw_w(node, px)` / `aw_h(node, px)` | fixed size |
| `aw_weight(node, f)` | flex share of the leftover space along the parent's axis |
| `aw_align(node, mode)` | across the parent: `-1` stretch (default), `0` start, `1` center, `2` end |
| `aw_kind(node, k)` / `aw_text(node, s)` / `aw_set(node, v)` | button kind, label/button words, value |

Containers: `aw_col()` (vertical), `aw_row()` (horizontal), `aw_card()`
(a column on a card surface), `aw_scrolly()` (a clipped, wheel-scrolling
column). Leaves: `aw_label(text[, scale])`, `aw_title(text)`,
`aw_section(text)`, `aw_button(id, text[, kind])` (0 filled, 1 tonal,
2 plain, 3 danger), `aw_chip(id, text, on)`, `aw_slider(id, lo, hi, val)`,
`aw_toggle(id, on)`, `aw_check(id, on[, text])`, `aw_progress(text, 0..100)`,
`aw_textfield(id, text)`, `aw_list(id, items, sel)`, `aw_tabs(id, labels, cur)`,
`aw_image(caption)`, `aw_space(px)`, `aw_sep()`.

Values: sliders/toggles/chips/checks/lists/tabs keep their value in the
node — read it with `aw_value(node)`, drive it with `aw_set(node, v)`.
A text field's text is read with `aw_get_text(node)`. `aw_clicked(node)`
is 1 only on the frame the widget was pressed.

Node handles are small integers, valid until `aw_reset()` (or the program
ends). Build the tree again after a reset.

## Text fields and keys

Click a text field to focus it; it then takes the keys (printable,
Backspace, Enter/Esc to finish). While a field is focused,
`aw_editing()` is 1 — check it before feeding `poll_key()` yourself,
exactly like `ui_editing()`. The wheel and PgUp/PgDn scroll lists and
`aw_scrolly()` containers under the pointer; other keys are put back
for the app.

## Mixing AW with ui.*

Yes — `aw_show_at(root, x, y, w, h)` lays the tree out in that rect only
(page paint included), so one frame can be a `ui.*` appbar over AW
content (the appbar is 60 px):

```fuss
ui_begin()
if ui_appbar("Now Playing") == 1 { running = false }
ui_end()
aw_show_at(root, 0, 60, fb_width(), fb_height() - 60)
```

The two systems snapshot the pointer separately, which is fine as long
as their widgets do not overlap. Full-screen `aw_show()` after
`ui_begin()` in the same frame would clobber — use `aw_show_at`.

## System dialog

`aw_sysdialog(title, body, ok, cancel)` asks the user through an
**OS-drawn modal** (frozen, dimmed screen behind it, like the AMD
“Allow debugging?” prompt), so an app cannot fake a system prompt.
It blocks the calling task (sleeping in slices while the desktop runs)
until the user answers: **1** for the OK button, **0** for Cancel/Esc
(also 0 if another dialog is already up). Enter = OK, Esc = Cancel.
An empty `cancel` label shows a single button.

It needs the **`system`** permission in `app.manifest`
(`perms=framebuffer,input,system`) — the installer blocks packages that
call it without it, the same as `shell_run`.

```fuss
if aw_clicked(del) {
    if aw_sysdialog("Delete song?", "Remove " + songs[i] + "?", "Delete", "Cancel") == 1 {
        aw_text(song, "(deleted)")
    }
}
```

## Web pages (`aw_webview`)

`aw_webview(id, path)` hosts an HTML page in the Husser renderer —
the `package-webview` route for HTML/CSS/JS apps (see
`docs/webapps.md`). The page's assets are the app's own files
(package flat next to `MAIN.FAS`); CSS/JS/image needs and relative
local `fetch()`s are answered from the app's files (remote ones need
the `network` permission). Clicks/wheel/<input> keys are forwarded.
The page can also call `window.amdroid.invoke(channel, payload)`:
builtin `storage`/`dialog` channels are answered by the host
(permission-gated), custom channels are polled from Fuss with
`aw_web_pending()` / `aw_web_next()` / `aw_web_channel()` /
`aw_web_payload()` and answered with `aw_web_reply(status, body)` /
`aw_web_reply_err(msg)` — see `docs/webapps.md`. One webview at a
time system-wide (Husser is a singleton): while the Browser owns it,
the node draws a "busy" placeholder.

## Limits (v2)

Text fields edit at the end of the text only (no arrow-key cursor),
lists scroll by wheel/click (no drag scrollbar), and AW windows are
the app's canvas — keyboard focus navigation between widgets is not
handled, Esc/keys stay the app's job via `poll_key()`.
