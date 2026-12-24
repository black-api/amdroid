# Porter — the smart converter for putting apps into Am-Droid

Porter takes an app in almost any form (`.deb`, extracted tree, source
tree in Python/C/C++, a native ELF, a zip of sources) and produces an
Am-Droid package (`.adp`) whose UI/logic is recreated in **FUSS**, or —
where that is not possible — packages the native binary to run under the
kernel Linux ABI.

Porter is a *router*, not one more transpiler. It analyzes the input,
picks a strategy per part of the app, delegates to the existing tools,
and honestly lists everything it could not convert.

## Layout

| File | Role |
|---|---|
| `porter.py` | CLI: `analyze` / `convert` / `gaps` / `cpp` |
| `analyzer.py` | Input detection + inventory + regex construct scan |
| `gaps.py` | Gap registry (`gaps.json`) + CONVERT_NOTES rendering |
| `wrappers.py` | Subprocess wrappers for `deb2fuss.py`, `la-convertor.py`, `code-bominator.py`, `fussc` verification |
| `cpp_frontend.py` | New C/C++ → FUSS frontend (clang AST), pilot-stage |
| `rules.json` | **Hardcoded conversion instructions** for the C++ frontend (call/type/name mappings). Edit this to teach the converter new mappings. |
| `lib/parts/` | Vendored byte-identical copies of the Fuss GUI parts (`lib/parts/*.FAS` in `~/py/fuss`); the vendoring is test-enforced |
| `stubs/` | C++ stub headers used when clang-dumping pilot files |
| `tests/test_porter.py` | 20 tests: analyzer, gaps, wrappers, permscan, SrcView wiring, GUI-parts classes |

Permissions are auto-detected by the shared `../permscan.py` (mirrors the
kernel `scan_body` in `src/kernel/pkg/pkg.c`): `write_file`/`delete_file`/
`mkdir_p`/`write_ppm` ⇒ `storage`, `tcp_connect`/`net_*` ⇒ `network`,
`fb_*` ⇒ `framebuffer`, polling ⇒ `input`, `read_file`/`file_exists` ⇒
`storage` (honest inference). la-convertor, deb2fuss and Porter all use it
for their manifests; Porter also reads the perm set back out of a built
`.adp` header for its wrapper readout.

## Usage

```sh
# What is this input, and what would we do with it? (JSON plan, no writes)
python3 porter.py analyze <input>

# Convert (writes CONVERT_NOTES.md next to the output, updates gaps.json)
python3 porter.py convert <input> [-o OUT] [--id ID] [--name NAME]
python3 porter.py convert app.deb --recreate -o app.adp
python3 porter.py convert app.py -o app.fas
python3 porter.py convert ~/porter/fps/src/common/mathRoutine.cxx -o mathRoutine.fas

# --dry-run: print the plan only
python3 porter.py convert <input> --dry-run

# Gap registry totals (what FUSS features are wanted most?)
python3 porter.py gaps

# C++ pilot frontend only
python3 porter.py cpp <file.cxx> -o <file.fas>
```

## Routes (strategies)

| Strategy | Tool | When |
|---|---|---|
| `package-native` | `deb2fuss.py` | `.deb` input. Files + manifest packaged; native binary runs under kernel Linux ABI. |
| `recreate-gui` | `la-convertor.py` | `.deb --recreate`, or a tree with `.ui` files / `.desktop` entries. GUI rebuilt in FUSS; signal handlers have no host, reported in notes. |
| `transpile-python` | `code-bominator.py` | `.py` files. Everyday Python subset; unsupported constructs warned, never silently wrong. |
| `transpile-cpp-pilot` | `cpp_frontend.py` | C/C++ source. **Pilot stage:** only allowlisted, dependency-light files are emitted as runnable FUSS; everything else is measured into the gap registry. |
| `source-archive` | (analyzer) | `.zip`/tar containing sources: list contents, then point Porter at the extracted tree. |
| `convert-web` | `electron2fuss.py` | HTML entry point: static layout + widgets → native AW tree (lite subset); scripts/handlers stay gaps. Default web route. |
| `package-webview` | `electron2fuss.py` (`stage_webview_app`) | `--webview`: original HTML/CSS/JS assets staged flat (8.3 names, refs rewritten) and hosted unchanged in Husser via `aw_webview` (local files only). See `docs/webapps.md`. |

## CONVERT_NOTES + gap registry

Every conversion writes a `CONVERT_NOTES.md`:

```markdown
# Convert notes — <app>
- Input: ... (kind, sha/files)
## Routes taken
- package-native via deb2fuss.py -> app.adp (ok)
## Converted
- mathRoutine.cxx -> mathRoutine.fas (verified with fussc)
## Unsupported / gaps
- cpp.increment (x++): 3126× -> FUSS feature needed: ++ operator [planned]
## Verification
- fussc compile: ok
```

Every unsupported construct also lands in **`gaps.json`** (in this
directory), counted per app and in total. `porter.py gaps` ranks them —
that ranking is the FUSS development roadmap: the most frequent gaps
become the next FUSS features, which then unlock more conversions.

Gap entry format:

```json
{"count": 3126, "apps": ["bzflag-2.4.32"],
 "fuss_feature": "++ / -- operators", "status": "planned",
 "source": "regex scan of src/**/*.cpp|xx|h (line hits)"}
```

Statuses: `planned` → `converter-desugars` (handled by rewriting in the
converter) → `fuss-feature` (needs language work) → `done`.

## C++ frontend (pilot, hardcoded rules)

`cpp_frontend.py` walks the clang AST (`clang++ -ast-dump=json`) and
emits FUSS for a deliberately small, honest subset:

- free functions → `fn name(args) { ... }`
- numbers/strings/bools, `+ - * / %`, comparisons, `and/or/not`
- `if/else`, `while`, `for`, `return`, `break`, `continue`
- assignment, array subscript, struct field access
- math call mapping (`sqrtf` → `sqrt`, …) from `rules.json`
- compound assignment / `++` / `--`: native FUSS since 2.4 (see below)

Anything outside the subset (templates, raw pointers, most of the STL,
overloads…) becomes a gap entry, never a silent mistranslation.
Files whose unsupported-call count is non-zero are **not** emitted as
runnable FUSS — they are reported as "needs FUSS feature X first".
That is the point of the pilots: `Pack.cxx` (network byte packing)
could not convert *because FUSS had no byte buffers yet* — adding them
(Fuss 2.4) unlocked the same file, verified end-to-end. The class
frontend below extends the subset the same way, one pilot at a time.

Pilot allowlist (in `rules.json`): BZFlag's `mathRoutine.cxx`, the full
`Pack.cxx`, `Team.cxx` and `Flag.cxx` convert and verify today (details
below). Full-game conversion is explicitly *not* attempted until the
gap registry says FUSS can carry it.

**Pack pilot (Fuss 2.4 byte buffers):** all 20 `nboPack*`/`nboUnpack*`
functions plus the 5 error-state functions are synthesized from the
hardcoded rules in `rules.json` (`nbo_pack_map` / `nbo_unpack_map` /
`PACK_EXTRA` templates in `cpp_frontend.py`) onto the new
`bytes`/`pack_*`/`unpack_*` builtins — C++'s `void*` cursor API becomes
FUSS's `(buffer, offset)` API, unpack returns `[value, new_offset]`
(vector: `[[x, y, z], new_offset]`; StdString = u32 length + raw bytes).
`Pack.cxx` is now **fully converted** (25 functions, round-trip tested).
Known divergence: `nboUnpackStdStringRaw` truncates at embedded NULs
(FUSS strings are C strings) — noted in the generated code. This is the
closed loop of *converter failure → FUSS feature → conversion unlocked*:
before Fuss 2.4 this file could not convert at all.

**Fuss 2.4 syntax sugar:** `x++`/`x += 2` in statement position emit
native FUSS instead of desugars, `a->move(3)` emits `a.move(3)`
(method sugar dispatching to `<Type>_move`), the `dict` type
(`{"k": v}`, `keys/values/has_key`) covers `std::map`, and `?:` /
`switch` emit natively. Postfix `++` *inside expressions* still
desugars with a gap, because FUSS postfix returns the new value while
C returns the old one.

**Class frontend:** classes become FUSS structs +
`<Class>_<method>(self, ...)` functions. In-class and out-of-line
(`Player::move`) definitions both hoist; `this` → `self`, bare member
refs → `self.field`, bare method calls → `self.method(...)`. Enums
become int globals (`RED = 0`, `GREEN = 5`, …). Constructors become
`<Class>_new(...)` factories (member-init lists applied, dispatched by
arg count); static data members become `<Class>_<name>` globals
(zero-filled when uninitialized); static methods emit without `self`.
Inheritance, virtuals, and operator methods are still gaps. Host
objects/globals/functions (`BZDB.get`, `BZDBCache::shotBrightness`,
`rgbToAnsi`) are declared as stubs in `rules.json` and emitted when used.
Static/namespace globals persist via the FUSS `global` declaration
(Porter emits it at the top of every function that may touch them);
`Flag.cxx` converts end-to-end this way (all 47 flag singletons via
`Flags_init()`, pack/unpack round-trips at exactly `FlagPLen` bytes).

**Clang AST, RAM-safe:** filtered dumps per discovered name (16 KB for
`mathRoutine` vs 139 MB full; `Team.cxx` parses via ~200 filtered decls
instead of a 328 MB dump that OOMed Python). Full dumps stream through
a hard byte cap and back off as a `cpp.ast_too_large` gap instead of
eating the machine. `Team.cxx` (first real BZFlag class) converts
end-to-end: pack/unpack round-trip, getters, colors — see
`~/porter/out/Team.fas` + harness output in the session log.

## GUI: SrcView + widget parts (Mousepad)

GTK GUI code converts onto **native Fuss widgets**, not a ported HTML/JS
engine (deliberately not attempted: 100k–300k lines). Two layers ship in
Fuss itself (`~/py/fuss/lib/`):

- **`SRCVIEW.FAS`** — a full recreation of GtkSourceView as a Fuss widget
  (buffer, caret/selection, undo/redo, search/replace, marks, wrap, tabs,
  line numbers, scrollbar, C/Python/Fuss highlighting, file load/save,
  `gtk_source_*` shims). The real GtkSourceView cannot run inside an
  `.adp` (no GTK/GObject in the kernel, no native `.so` loading). Host
  self-test: `examples/sourceview.fas`, 65 checks.
- **`lib/parts/*.FAS`** — the GUI toolkit, **one widget per file**:
  THEME, FIELD, MENUBAR, TOOLBAR, STATUS, DIALOG, FIND, FILEDLG,
  TREEVIEW, SPINBOX, COMBOBOX, each with `gtk_*` constructor shims.
  Porter detects used widgets (`analyzer.py` `gui_parts`), copies only
  those (+ deps via `PART_DEPS` in `porter.py`) flat next to the app and
  emits `import` lines, so converted `gtk_*` calls resolve. Host
  self-test: `examples/guikit-test.fas`, 32 checks. `rules.json`
  `widget_map`/`type_map` carry the Gtk→part/class mappings.

Worked example: **Mousepad** (`examples/apps/mousepad/` in Am-Droid) is a
real native editor on SrcView + parts — 13 files, packages to a
79,396-byte `MOUSEPAD.ADP`, installed and run in the VM. (The earlier
la-convertor page-flip recreation is preserved at
`~/porter/out/mousepad-work/`.)

Windowed `.adp` apps draw into a canvas that **follows the window size**:
`apps/appwin.c` reallocates it on maximize/restore/snap/grip-resize and
retargets the task (`fuss_task_resize`), so apps that query
`fb_width()`/`fb_height()` per frame (Mousepad does) fill their window
instead of letterboxing. The window manager's dynamic curve gives a
maximized window the island's 28px radius on the island side
(`ui_rrect_4`/`ui_glass_panel_4`, per-corner radii in `windows.c`), so
window and Dynamic Island curve as one shape.

## Tests

```sh
python3 -m pytest tests/test_porter.py -q     # 20 tests
python3 -m unittest discover -s tests -v      # equivalent
```
