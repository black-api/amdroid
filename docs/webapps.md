# Web apps on Am-Droid (HTML/CSS/JS)

Some people will keep writing HTML/CSS apps. Am-Droid supports them two
ways — the same router Porter uses for
deb/C++/Python inputs (`tools/porter/README.md`):

| route | for | result |
|---|---|---|
| **convert-web** (`electron2fuss-lite`) | static pages, forms, simple tools | a **native AW app** — layout/widgets became an `aw_*` tree, small, OG-styled, permission-scanned like any Fuss app |
| **package-webview** | bundled/framework JS (React/Vue/etc.), canvas | the **original assets, unchanged**, hosted by **Husser** in an `aw_webview` AW node |

Real Electron/Chromium is deliberately *not* embedded: ~150 MB of
Chromium+Node, a Linux userspace, and JS with free `fs`/`shell` access
would break the `.adp` size/permission model. Husser — the existing
ring-3 renderer (QuickJS-ng DOM, flex/grid CSS, `fetch`, `localStorage`)
— is the "bigger engine", grown where real apps need it.

## Porter usage

```sh
python3 tools/porter/porter.py analyze my-web-app/        # kind: web-app
python3 tools/porter/porter.py convert my-web-app/        # native AW (default)
python3 tools/porter/porter.py convert my-web-app/ --webview -o MYAPP.ADP
```

Analyzer detection: a tree with an `.html`/`.htm` entry point is
`web-app` (entry: `index.html`, else the first HTML file). A
`package.json` produces a `web.node_main` gap — an Electron **main
process** (`ipcMain`, `BrowserWindow`) does not convert: rewrite main
in Fuss, keep the renderer.

### electron2fuss-lite subset

Converted: `div/section/...` → `aw_col`/`aw_row` (flex-row)/`aw_card`
(class `card`), `h1/h2` → `aw_title`, `h3+` → `aw_section`,
`p/span/label/li/a` → `aw_label`, `<button>` → `aw_button`
(danger/plain/secondary classes pick the mui kind), text inputs →
`aw_textfield`, checkbox → `aw_check`, radio → `aw_chip`, range →
`aw_slider`, select → `aw_list`, textarea → `aw_textfield`, img →
`aw_image`, hr → `aw_sep`, progress → `aw_progress`. CSS support:
`display:flex`, `flex-direction`, `gap`, `padding` (inline, `<style>`,
and linked stylesheets that exist next to the page).

Simple JS also translates (phase 4): `var`/`let`/`const` declarations,
assignments and `++`/`+=`, `getElementById(...).textContent/.value`
writes (and reads in expressions), `console.log`, named function
declarations, `addEventListener("click", …)` on a widget, and
`window.onload`/`DOMContentLoaded` bodies. A counter/toggle page like
`count++; el.textContent = "started " + count` converts to working
Fuss (`aw_clicked` → `count = count + 1`, `aw_text(...)`).

Not translated (counted as `web.*` gaps in `tools/porter/gaps.json`):
JS statements outside that subset (`web.js_untranslated`, counted per
statement: control flow, DOM APIs beyond the above, function
arguments, `Math.*`, …), `onclick` handlers the subset can't map
(kept as comments), canvas/video/audio/iframe/table/svg (placeholder
nodes). Those apps want the webview route, or hand-finishing.

### package-webview staging

```sh
electron2fuss.stage_webview_app(src, entry, outdir)  # used by Porter
```

Assets are staged **flat** with 8.3 names (`.adp` files are 8.3), and
`src=`/`href=`/`url()` references in HTML/CSS are rewritten to the new
names. Files over 4 MiB are skipped with a `web.asset_too_large` gap.
The generated `MAIN.FAS` is the `aw_webview` host below.

## aw_webview (kernel side)

```fuss
root = aw_col()
wv = aw_webview("wv", "INDEX.HTM")   # sibling of MAIN.FAS (APPS/<ID>/)
aw_weight(wv, 1)
aw_add(root, wv)
[... aw_show(root) loop ...]
```

- Husser is spawned on first draw at the node's size, resized with it;
  frames are blitted clipped to the node rect every frame.
- CSS/JS/image needs and relative `fetch()`s are answered from the
  app's own files (program-dir first, then root-relative, then
  basename). With the **`network`** permission (checked against the
  package's META at runtime), `http(s)://` subresources and GET
  `fetch()`s are downloaded via `net_fetch` (1 MiB cap for fetch,
  4 MiB for subresources; non-GET fetch is refused 501). Link
  navigation stays local-only (reloads from app files).
- Input: clicks are forwarded at node-relative coordinates; the wheel
  scrolls the page; keys go to the page while an `<input>` in it has
  focus (same rule as the Browser).
- Husser is a singleton: if the Browser (or another app) owns it, the
  node draws a "busy" placeholder. Closing the app closes Husser.
- The page runs in ring-3 Husser with no file API of its own — every
  byte comes through the answers above. Privileged bridge channels
  are gated by the package's declared permissions (META `perms=`):
  `storage` for the storage channel, `system` for dialog, `network`
  for downloads. Porter suggests them from the page sources.

Demo: `examples/apps/webdemo/` — `INDEX.HTM` + `STYLE.CSS` + `APP.JS`
(counter button is real script). Verified in QEMU: styled render,
script ran, button click updated the DOM.

## JS ↔ Fuss bridge (`window.amdroid`)

Every Husser page gets:

```js
amdroid.invoke(channel, payload)   // -> Promise<string> (the reply text)
// payload: string as-is, anything else JSON.stringify'd
amdroid.storage.get(key)           // -> Promise<string|null>
amdroid.storage.set(key, value)    // -> Promise<boolean>
amdroid.storage.remove(key)        // -> Promise<boolean>
amdroid.storage.keys()             // -> Promise<string[]>
amdroid.storage.readFile(path)     // -> Promise<string|null> (app dir, bare name)
amdroid.storage.writeFile(path, text)  // -> Promise<boolean>
amdroid.dialog.confirm(title, message)  // -> Promise<boolean> (OS dialog!)
amdroid.dialog.alert(title, message)    // -> Promise<boolean>
amdroid.notify(title, message)     // -> Promise<boolean> (island notification)
```

`invoke` rides the normal fetch queue as
`POST amdroid://invoke/<channel>` (body = payload, ~12 KB cap), so it
needs no new IPC. The host (`aw.c`) answers:

- **`storage`** — key/value in `<appdir>/AMDSTORE.TXT` (`key\tvalue`
  lines; keys `[A-Za-z0-9_.-]≤48`, values ≤2 KB, store ≤64 KiB), plus
  `read`/`write` of bare-named app-dir files (≤64 KiB read; names are
  upper-cased to FAT 8.3) and a `keys` listing.
  Needs the `storage` permission.
- **`notify`** — `{title, message}` raises an OS notification (the
  island card + history; Do Not Disturb still applies). No permission.
- **`dialog`** — the OS-drawn system dialog (`confirm` = OK/Cancel,
  `alert` = single button), so a page cannot fake a system prompt.
  Needs the `system` permission. A second dialog while one is up
  answers 409.
- **`log`** — acknowledged `{ok:true}` (channel reserved/no-op).
- **any other channel** — queued for the app's Fuss code, polled each
  frame after `aw_show`:

```fuss
while aw_web_pending() > 0 {
    aw_web_next()
    if aw_web_channel() == "score" {
        aw_web_reply(200, "{\"points\": 42}")   # -> JS promise text
    } else {
        aw_web_reply_err("unknown channel")     # JS promise rejects
    }
}
```

Payloads queue up to 8 deep, 1023 bytes each; unanswered invokes
(e.g. after navigation) are dropped. Verified end-to-end in the
WebDemo app: storage round-trip (`visits=1` persisted), OS dialog
from the page (`OS dialog answered: yes`), custom channel
(`points=42`), a networked `fetch()` to a host HTTP server
through the guest network, `storage.keys()` listing, file
write→read round-trip (`file=written by the page`), and an island
notification raised by the page.

## `<canvas>` 2d (phase 5)

Husser has a real canvas backing store per element
(`src/kernel/web/canvas.c`): layout sizes `<canvas>` like an `<img>`
(attributes/CSS over the intrinsic size, default 300×150) and the
painter blits the bitmap (scaled, like images).

Supported: `fillRect`/`strokeRect`/`clearRect`, paths
(`beginPath`/`moveTo`/`lineTo`/`rect`/`arc`/`ellipse`/`closePath`/
`fill`/`stroke`), `fillStyle`/`strokeStyle`/`lineWidth`/`globalAlpha`,
linear gradients (radial is approximated as linear), `save`/`restore`,
`translate`/`scale`/`rotate`/`setTransform`, `fillText`/`strokeText`/
`measureText` (8×16 font, size from `font`), `getImageData`/
`putImageData`, `drawImage` (canvas or `<img>` sources), `width`/
`height` properties (setting reallocates and clears), and
`toDataURL()` — emitted as a 32-bit BMP data URL (our decoder handles
it; it is not PNG bytes). Long `data:` URLs (canvas snapshots) are
decoded at registration instead of being rejected by the URL cap.

Not supported: shadows, composite ops, patterns, dash patterns,
rotated text, true radial/conic gradients. Drawing marks the page
dirty, so `requestAnimationFrame` loops repaint through the normal
relayout path — the WebDemo page animates a sweeping square as proof.
