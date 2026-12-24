"""Porter analyzer: detect what an input is and plan conversion routes.

No writes. `analyze(path) -> report dict` is pure inspection so `porter.py
analyze` and `porter.py convert --dry-run` share one brain.
"""
import hashlib
import os
import re
import sys
import zipfile

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
import permscan  # noqa: E402  (shared permission auto-detection)

CPP_EXTS = {".c", ".cpp", ".cxx", ".cc", ".h", ".hpp", ".hh"}
PY_EXTS = {".py"}
SKIP_DIRS = {".git", "node_modules", "__pycache__", "out", ".larc"}

# Regex construct scan for C/C++ trees. Counts are line hits (grep-like),
# good enough to rank FUSS feature demand; the AST frontend counts exactly.
CONSTRUCT_PATTERNS = [
    ("cpp.increment",       re.compile(r"\+\+|--")),
    ("cpp.compound_assign", re.compile(r"\+=|-=|\*=|/=|%=")),
    ("cpp.ternary",         re.compile(r"\?[^:?\n]*:")),
    ("cpp.switch",          re.compile(r"\bswitch\s*\(")),
    ("cpp.class",           re.compile(r"^\s*(class|struct)\s+\w+", re.M)),
    ("cpp.pointer",         re.compile(r"\*\s*\w+\s*[,;)]|\.get\(\)|memcpy|memset")),
    ("cpp.template",        re.compile(r"\btemplate\s*<")),
    ("cpp.std_vector",      re.compile(r"std::vector")),
    ("cpp.std_map",         re.compile(r"std::map|std::unordered_map")),
    ("cpp.std_string",      re.compile(r"std::string")),
    ("cpp.method_call",     re.compile(r"\w+\.\w+\s*\(")),
    ("cpp.push_back",       re.compile(r"\.push_back\s*\(")),
    ("cpp.arrow",           re.compile(r"\w+->\w+")),
    ("cpp.exception",       re.compile(r"\btry\s*\{|\bcatch\s*\(")),
]


def _strip_noise(text):
    """Remove /* */ and // comments and string contents (roughly), so
    e.g. the word C++ in a comment does not count as operator++."""
    text = re.sub(r"/\*.*?\*/", "", text, flags=re.S)
    text = re.sub(r"//.*", "", text)
    text = re.sub(r'"(?:\\.|[^"\\])*"', '""', text)
    text = re.sub(r"'(?:\\.|[^'\\])*'", "' '", text)
    return text


def scan_cpp_constructs(files):
    """Line-hit counts per construct over the given C/C++ files."""
    counts = {}
    for path in files:
        try:
            with open(path, errors="replace") as fh:
                text = _strip_noise(fh.read())
        except OSError:
            continue
        for key, pat in CONSTRUCT_PATTERNS:
            n = len(pat.findall(text))
            if n:
                counts[key] = counts.get(key, 0) + n
    return counts


def _sha256(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


SOURCEVIEW_MARKERS = ("GtkSourceView", "gtk_source_", "gtksourceview",
                      "GtkTextView", "gtk_text_view_")


def _uses_sourceview_text(text):
    return any(m in text for m in SOURCEVIEW_MARKERS)


GUI_PART_MARKERS = {
    "MENUBAR.FAS": ("GtkMenuBar", "gtk_menu_bar_new", "GtkMenu", "gtk_menu"),
    "TOOLBAR.FAS": ("GtkToolbar", "gtk_toolbar_new", "GtkToolButton",
                    "gtk_tool_button"),
    "STATUS.FAS": ("GtkStatusbar", "gtk_statusbar"),
    "FIELD.FAS": ("GtkEntry", "gtk_entry"),
    "DIALOG.FAS": ("GtkDialog", "gtk_dialog", "GtkMessageDialog",
                   "gtk_message_dialog"),
    "FILEDLG.FAS": ("GtkFileChooser", "gtk_file_chooser"),
    "TREEVIEW.FAS": ("GtkTreeView", "gtk_tree_view"),
    "SPINBOX.FAS": ("GtkSpinButton", "gtk_spin_button"),
    "COMBOBOX.FAS": ("GtkComboBox", "gtk_combo_box"),
}


def _detect_parts(files):
    """Which lib/parts GUI widgets (MENUBAR.FAS etc.) a tree uses."""
    found = []
    for p in files:
        try:
            with open(p, "r", encoding="utf-8", errors="ignore") as f:
                text = f.read(1 << 18)
        except OSError:
            continue
        for part, markers in GUI_PART_MARKERS.items():
            if part not in found and any(m in text for m in markers):
                found.append(part)
    return found


def _detect_widgets(files):
    """Text-scan C/C++/UI sources for widget families Porter maps to
    shipped Fuss libraries (currently: GtkSourceView -> SrcView)."""
    found = []
    for p in files:
        try:
            with open(p, "r", encoding="utf-8", errors="ignore") as f:
                text = f.read(1 << 18)
        except OSError:
            continue
        if _uses_sourceview_text(text) and "sourceview" not in found:
            found.append("sourceview")
    return found


def _suggest_perms(files):
    """Advisory permissions inferred from the ORIGINAL sources (C calls
    like fopen/socket/gtk_init). The generated manifest's authoritative
    detection runs permscan over the generated Fuss package instead."""
    texts = []
    for p in files:
        try:
            with open(p, "r", encoding="utf-8", errors="ignore") as f:
                texts.append(f.read(1 << 18))
        except OSError:
            continue
    return permscan.detect_perms_c(texts)


WEB_EXTS = {".html", ".htm"}


def _inventory(root):
    """Walk a tree: extension counts + interesting file lists (capped)."""
    exts, cpp_files, py_files, ui_files, desktop = {}, [], [], [], []
    web_files, css_files, js_files = [], [], []
    total = 0
    for dirpath, dirnames, filenames in os.walk(root):
        dirnames[:] = [d for d in dirnames if d not in SKIP_DIRS]
        for fn in filenames:
            total += 1
            ext = os.path.splitext(fn)[1].lower()
            exts[ext] = exts.get(ext, 0) + 1
            p = os.path.join(dirpath, fn)
            if ext in CPP_EXTS:
                cpp_files.append(p)
            elif ext in PY_EXTS:
                py_files.append(p)
            elif ext == ".ui":
                ui_files.append(p)
            elif ext == ".desktop":
                desktop.append(p)
            elif ext in WEB_EXTS:
                web_files.append(p)
            elif ext == ".css":
                css_files.append(p)
            elif ext == ".js":
                js_files.append(p)
    return {
        "file_count": total,
        "by_extension": dict(sorted(exts.items(), key=lambda kv: -kv[1])[:20]),
        "cpp_files": cpp_files,
        "python_files": py_files,
        "ui_files": ui_files,
        "desktop_files": desktop,
        "web_files": web_files,
        "css_files": css_files,
        "js_files": js_files,
    }


def analyze(path):
    """Return a report: kind, inventory, routes (plan), cpp constructs."""
    path = os.path.abspath(path)
    report = {
        "input": path,
        "input_kind": "unknown",
        "routes": [],
        "cpp_constructs": {},
        "notes": [],
    }
    if not os.path.exists(path):
        report["notes"].append("input does not exist")
        return report

    def route(strategy, tool, reason, inputs=()):
        report["routes"].append({
            "strategy": strategy, "tool": tool,
            "reason": reason, "inputs": list(inputs),
        })

    if os.path.isdir(path):
        inv = _inventory(path)
        report["inventory"] = {k: v for k, v in inv.items()
                                if not k.endswith("_files")}
        report["inventory"]["cpp_file_count"] = len(inv["cpp_files"])
        report["inventory"]["python_file_count"] = len(inv["python_files"])
        report["inventory"]["ui_file_count"] = len(inv["ui_files"])
        report["inventory"]["web_file_count"] = len(inv["web_files"])
        report["inventory"]["js_file_count"] = len(inv["js_files"])

        # A web/Electron tree: an HTML entry point decides. Both routes
        # are planned (convert to native AW, or package the assets for
        # the Husser webview); `convert` picks via --webview.
        if inv["web_files"]:
            entry = next((p for p in inv["web_files"]
                          if os.path.basename(p).lower() in
                          ("index.html", "index.htm", "main.html")), inv["web_files"][0])
            js_bytes = sum(os.path.getsize(p) for p in inv["js_files"])
            report["input_kind"] = "web-app"
            report["web"] = {"entry": entry, "html_files": inv["web_files"],
                             "css_files": inv["css_files"],
                             "js_files": inv["js_files"],
                             "js_bytes": js_bytes}
            route("convert-web", "electron2fuss.py",
                  "HTML/CSS app: static layout + widgets become a native "
                  "AW tree (electron2fuss-lite); scripts stay gaps",
                  [entry])
            route("package-webview", "electron2fuss.py (stage_webview_app)",
                  "original HTML/JS assets run unchanged in Husser via "
                  "aw_webview (local files only)",
                  inv["web_files"][:5])
            if os.path.isfile(os.path.join(path, "package.json")):
                report["notes"].append(
                    "package.json present: an Electron main process "
                    "(ipcMain/BrowserWindow) does not convert — rewrite "
                    "it in Fuss (web.node_main gap)")
            hints = set()
            for p in inv["js_files"] + inv["web_files"]:
                try:
                    with open(p, encoding="utf-8", errors="ignore") as fh:
                        text = fh.read(1 << 18)
                except OSError:
                    continue
                if re.search(r"\bfetch\s*\(|XMLHttpRequest|https?://", text):
                    hints.add("network")
                if re.search(r"invoke\(\s*[\"']storage[\"']|amdroid\.storage", text):
                    hints.add("storage")
                if re.search(r"invoke\(\s*[\"']dialog[\"']|amdroid\.dialog", text):
                    hints.add("system")
            report["suggested_perms"] = ["framebuffer", "input"] + \
                [p for p in ("storage", "network", "system") if p in hints]
            return report

        # A C++ source tree stays a source tree even if it ships a
        # .desktop file (BZFlag does) — GUI recreation is then an
        # optional route, not the primary kind.
        if inv["cpp_files"]:
            report["input_kind"] = "source-tree-cpp"
            if inv["ui_files"] or inv["desktop_files"]:
                route("recreate-gui", "la-convertor.py",
                      "tree also has .ui/.desktop GUI definitions",
                      inv["ui_files"])
        elif inv["ui_files"] or inv["desktop_files"]:
            report["input_kind"] = "app-tree-gui"
            route("recreate-gui", "la-convertor.py",
                  "tree has .ui/.desktop GUI definitions", inv["ui_files"])
        elif inv["python_files"] and not inv["cpp_files"]:
            report["input_kind"] = "source-tree-python"
            route("transpile-python", "code-bominator.py",
                  "tree is Python sources", inv["python_files"][:50])
        else:
            report["input_kind"] = "app-tree"

        report["widgets"] = _detect_widgets(
            inv["cpp_files"] + inv["ui_files"])
        report["gui_parts"] = _detect_parts(
            inv["cpp_files"] + inv["ui_files"])
        if report["gui_parts"] and "guikit" not in report["widgets"]:
            report["widgets"].append("guikit")
        report["suggested_perms"] = _suggest_perms(
            inv["cpp_files"] + inv["ui_files"])
        if report["widgets"]:
            report["notes"].append(
                "uses GtkSourceView/GtkTextView: Porter ships the Fuss "
                "SrcView widget (lib/SRCVIEW.FAS) with the conversion")
        if inv["cpp_files"]:
            report["cpp_constructs"] = scan_cpp_constructs(inv["cpp_files"])
            route("transpile-cpp-pilot", "cpp_frontend.py",
                  "C/C++ sources: pilot subset only, rest measured as gaps; "
                  "full conversion waits on the FUSS gap registry",
                  inv["cpp_files"][:5])
            if inv["python_files"]:
                route("transpile-python", "code-bominator.py",
                      "tree also has Python sources", inv["python_files"][:50])
        return report

    # single file
    report["sha256"] = _sha256(path)
    ext = os.path.splitext(path)[1].lower()
    if ext == ".deb":
        report["input_kind"] = "deb-package"
        route("package-native", "deb2fuss.py",
              ".deb: files+manifest packaged as .adp; native ELF runs under kernel Linux ABI")
        route("recreate-gui", "la-convertor.py",
              "with --recreate: GUI + Python recreated in FUSS")
    elif ext in PY_EXTS:
        report["input_kind"] = "python-file"
        route("transpile-python", "code-bominator.py", "single Python file")
    elif ext in CPP_EXTS:
        report["input_kind"] = "cpp-file"
        route("transpile-cpp-pilot", "cpp_frontend.py",
              "single C/C++ file through the pilot frontend")
        report["cpp_constructs"] = scan_cpp_constructs([path])
        report["widgets"] = _detect_widgets([path])
        report["gui_parts"] = _detect_parts([path])
        if report["gui_parts"] and "guikit" not in report["widgets"]:
            report["widgets"].append("guikit")
        report["suggested_perms"] = _suggest_perms([path])
    elif ext in WEB_EXTS:
        report["input_kind"] = "web-app"
        report["web"] = {"entry": path, "html_files": [path],
                         "css_files": [], "js_files": [], "js_bytes": 0}
        route("convert-web", "electron2fuss.py",
              "single HTML page -> native AW tree (lite subset)", [path])
        route("package-webview", "electron2fuss.py (stage_webview_app)",
              "page hosted unchanged in Husser via aw_webview", [path])
        report["suggested_perms"] = ["framebuffer", "input"]
    elif ext == ".fas":
        report["input_kind"] = "fuss-file"
        report["notes"].append("already FUSS; nothing to convert")
    elif ext == ".zip":
        report["input_kind"] = "source-archive"
        try:
            with zipfile.ZipFile(path) as z:
                names = z.namelist()
            report["inventory"] = {"entries": len(names)}
            cpp = [n for n in names if os.path.splitext(n)[1].lower() in CPP_EXTS]
            py = [n for n in names if n.endswith(".py")]
            ui = [n for n in names if n.endswith(".ui")]
            report["inventory"].update(
                cpp_file_count=len(cpp), python_file_count=len(py),
                ui_file_count=len(ui))
            if cpp:
                route("transpile-cpp-pilot", "cpp_frontend.py",
                      f"zip of C/C++ sources ({len(cpp)} files): extract, "
                      "then convert pilots only")
        except zipfile.BadZipFile:
            report["notes"].append("not a readable zip")
    else:
        with open(path, "rb") as f:
            magic = f.read(4)
        if magic == b"\x7fELF":
            report["input_kind"] = "elf-binary"
            report["notes"].append(
                "native ELF: runs under the kernel Linux ABI when packaged "
                "with deb2fuss; strings/GUI analysis via REA is future work")
            route("package-native", "deb2fuss.py",
                  "wrap the ELF in an .adp package (run_linux)")
        else:
            report["notes"].append(f"unrecognized input (magic {magic!r})")
    return report
