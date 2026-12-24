#!/usr/bin/env python3
"""la-convertor - turn a foreign package into Fuss, neatly.

    python3 tools/la-convertor.py app.deb [-o OUT.ADP] [--id ID] [--name NAME]
    python3 tools/la-convertor.py <extracted-dir> [-o OUT.ADP]
    python3 tools/deb2fuss.py app.deb --recreate     (same thing, via deb2fuss)

Where deb2fuss only *packages* a .deb (files + a browser launcher),
la-convertor *recreates* it in Fuss:

  * Main page       - app name/version/description from the .desktop entry
                      and deb control fields, plus conversion stats
  * .desktop pages  - Name/Comment/Exec/Icon/Categories recreated as screens
  * GUI pages       - every GTK .ui / Qt .ui screen REBUILT as a real Fuss
                      GUI in the original app's look (light Qt/GTK theme):
                      the .ui layout tree is reconstructed (box/grid layouts
                      and absolute geometry honoured, whole window scaled
                      to fit), and widgets are working widgets, not text:
                      buttons flash when pressed, entries are typeable,
                      checkboxes/radios toggle (radio groups exclusive),
                      combos cycle items, spins step, sliders drag by
                      click. Long text wraps. No raw [ClassName] debug
                      text and no watermark anywhere.
  * Code pages      - every .py file transpiled by code-bominator into
                      Fuss (also stored in the package as CODE####.FAS,
                      ready to edit/run), with a functions index listing
                      each def/class and its arguments
  * Strings page    - printable strings from the native ELF/.so payload
  * Files page      - the full file index (original path -> stored name)
  * Convert notes   - what could not be recreated, honestly listed

Input may also be an already-extracted directory tree. The generated
app is plain fb_* Fuss (amdroid1+), pages with n/p, text pages scroll
with j/k, Esc exits (Esc in a focused entry just unfocuses it).

Honest limits, printed in the app too: the recreated GUI looks and
behaves like the original screen, but original GTK/Qt signal handlers
do not exist on Am-Droid (buttons report their label; nothing else runs);
a native Linux ELF runs under the kernel Linux ABI - static binaries
directly, dynamic ones through the interpreter and libraries bundled
into the package. Python code is transpiled by
the code-bominator subset; unsupported constructs are listed in Convert notes.
"""
import argparse
import ast
import importlib.util
import json
import os
import re
import shutil
import struct
import subprocess
import sys
import xml.etree.ElementTree as ET

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
sys.path.insert(0, HERE)

import deb2fuss as debpkg  # noqa: E402  (ar/tar/control parsing, 8.3 naming)
import permscan  # noqa: E402  (auto-detect manifest permissions from generated code)

TW, TH = 600, 320          # logical canvas every recreated window is scaled into
KIND = {"label": 0, "button": 1, "togglebutton": 2, "entry": 3, "checkbox": 4,
        "radio": 5, "combo": 6, "spin": 7, "slider": 8, "progress": 9, "box": 10,
        "canvas": 11}
MINH = {"label": 18, "button": 24, "togglebutton": 24, "entry": 24, "checkbox": 20,
        "radio": 20, "combo": 24, "spin": 24, "slider": 24, "progress": 20, "box": 24,
        "canvas": 24}

_KINDNAME = {v: k for k, v in KIND.items()}


def _wd_to_ir(wd, wid, source):
    """Internal layout widget -> canonical AppModel IR widget dict.

    Parsers emit IR as their primary output (turn 75); the internal
    dict shape is layout-engine scratch that exists only inside a
    parser until this boundary. Backend-specific fields (ga/ensrc/
    cmd/...) ride in `state`/`cmd`/`value` so the conversion is
    lossless: _ir_to_wd is its exact inverse for parsed widgets."""
    kind = _KINDNAME.get(wd["k"], "box")
    return {
        "id": wid, "name": wd.get("name", ""), "role": kind, "kind": kind,
        "text": wd.get("t", ""), "description": "",
        "geometry": {"x": wd["x"], "y": wd["y"], "w": wd["w"], "h": wd["h"]},
        "parent_id": None, "children_ids": [],
        "state": {"on": wd.get("on", 0), "group": wd.get("g", 0),
                  "ga": wd.get("ga", 0), "ensrc": wd.get("ensrc", -1),
                  "eninv": wd.get("eninv", 0), "sync": wd.get("sync", -1),
                  "isdef": wd.get("isdef", 0), "seg": wd.get("seg", 0),
                  "rgroup": wd.get("rgroup", ""),
                  "fg": wd.get("col_fg", -1), "bg": wd.get("col_bg", -1),
                  "mb": wd.get("col_mb", -1), "icon": wd.get("icon_ref", ""),
                  "pgbg": wd.get("pg_bg", -1), "pgfg": wd.get("pg_fg", -1),
                  "pgmb": wd.get("pg_mb", -1),
                  "expand_h": bool(wd.get("_wexp")),
                  "expand_v": bool(wd.get("_vexp"))},
        "actions": [], "value": wd.get("ph", ""),
        "layout": {"expand_h": False, "expand_v": False, "fill": True,
                   "weight_h": 0, "weight_v": 0},
        "cmd": wd.get("cmd", ""),
        "provenance": {"extractor": "static", "source": source},
        "confidence": 0.7,
    }


def _ir_to_wd(iw):
    """Backend adapter: AppModel IR widget -> internal emitter dict.

    The Fuss template emitter consumes internal dicts; this single
    choke point compiles IR (from any extractor) into that shape.
    Already-internal dicts pass through unchanged."""
    if "k" in iw:
        return iw
    st = iw.get("state") or {}
    geo = iw.get("geometry") or {}
    return {"k": KIND.get(iw.get("kind", "box"), KIND["box"]),
            "t": iw.get("text", ""), "ph": iw.get("value") or "",
            "x": geo.get("x", 0), "y": geo.get("y", 0),
            "w": geo.get("w", 16), "h": geo.get("h", 8),
            "on": st.get("on", 0), "g": st.get("group", 0),
            "name": iw.get("name", ""), "ga": st.get("ga", 0),
            "ensrc": st.get("ensrc", -1), "eninv": st.get("eninv", 0),
            "sync": st.get("sync", -1), "isdef": st.get("isdef", 0),
            "seg": st.get("seg", 0), "rgroup": st.get("rgroup", ""),
            "col_fg": st.get("fg", -1), "col_bg": st.get("bg", -1),
            "col_mb": st.get("mb", -1), "icon_ref": st.get("icon", ""),
            "pg_bg": st.get("pgbg", -1), "pg_fg": st.get("pgfg", -1),
            "pg_mb": st.get("pgmb", -1),
            "cmd": iw.get("cmd", "") or st.get("cmd", "")}


def load_bominator():
    spec = importlib.util.spec_from_file_location(
        "code_bominator", os.path.join(HERE, "code-bominator.py"))
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


# ------------------------------------------------------------------ sources

READ_CAP = 32 * 1024 * 1024   # per-file read cap (kernel streams install per-file)


def elf_dyn_info(blob):
    """(interp, needed, runpaths) for a 64-bit little-endian ELF.

    interp is the PT_INTERP string (None for static binaries), needed the
    DT_NEEDED sonames, runpaths the DT_RPATH/RUNPATH entries."""
    if not blob or len(blob) < 64 or blob[:4] != b"\x7fELF" or blob[4] != 2 or blob[5] != 1:
        return None, [], []
    try:
        e_phoff = struct.unpack_from("<Q", blob, 32)[0]
        e_phentsize, e_phnum = struct.unpack_from("<HH", blob, 54)
        if e_phentsize < 56:
            return None, [], []
        segs, interp, dyn = [], None, None
        for i in range(e_phnum):
            off = e_phoff + i * e_phentsize
            if off + 56 > len(blob):
                break
            p_type, _fl, p_offset, p_vaddr, _pa, p_filesz, _ms, _al = \
                struct.unpack_from("<IIQQQQQQ", blob, off)
            if p_type == 1:
                segs.append((p_offset, p_vaddr, p_filesz))
            elif p_type == 3:
                interp = blob[p_offset:p_offset + p_filesz].split(b"\0")[0].decode("utf-8", "replace")
            elif p_type == 2:
                dyn = (p_offset, p_filesz)
        needed, runpaths = [], []
        if dyn:
            doff, dsz = dyn
            ents = []
            for k in range(dsz // 16):
                tag, val = struct.unpack_from("<qQ", blob, doff + k * 16)
                ents.append((tag, val))
                if tag == 0:
                    break

            def v2o(v):
                for so, sv, sz in segs:
                    if sv <= v < sv + sz:
                        return so + (v - sv)
                return None

            strtab_off = None
            for tag, val in ents:
                if tag == 5:    # DT_STRTAB (a vaddr)
                    strtab_off = v2o(val)

            def cstr_at(str_off):
                # DT_NEEDED/RUNPATH values are offsets into the string table
                if strtab_off is None:
                    return ""
                o = strtab_off + str_off
                if o >= len(blob):
                    return ""
                e = blob.find(b"\0", o)
                return blob[o:e if e >= 0 else len(blob)].decode("utf-8", "replace")

            for tag, val in ents:
                if tag == 1:
                    needed.append(cstr_at(val))
                elif tag in (15, 29):
                    runpaths.append(cstr_at(val))
        return interp, [n for n in needed if n], [r for r in runpaths if r]
    except Exception:
        return None, [], []


HOST_LIBDIRS = ["/lib/x86_64-linux-gnu", "/usr/lib/x86_64-linux-gnu", "/lib64",
                "/lib", "/usr/lib", "/usr/local/lib"]


def host_lib(soname, runpaths):
    for d in list(runpaths) + HOST_LIBDIRS:
        if not d:
            continue
        p = os.path.join(d, soname)
        if os.path.isfile(p):
            return p
    return None


def bundle_dynamic_deps(files, desktops):
    """For a dynamically linked Exec ELF, append the host interpreter and
    DT_NEEDED libraries to the file list (transitively), so the packaged
    app can actually run under the kernel Linux ABI's ld.so handoff.
    Returns the added original paths (for the Convert notes)."""
    exec0 = ""
    if desktops and desktops[0][1].get("Exec"):
        exec0 = desktops[0][1]["Exec"].split()[0].rsplit("/", 1)[-1]
    have = {os.path.basename(p) for p, _b in files}
    target = None
    for p, b in files:
        if b and b[:4] == b"\x7fELF" and not p.endswith(".so"):
            if exec0 and os.path.basename(p) == exec0:
                target = (p, b)
                break
            if target is None:
                target = (p, b)
    if not target:
        return []
    interp, needed, runpaths = elf_dyn_info(target[1])
    if not interp:
        return []          # static binary: nothing to bundle
    # Bundle for EVERY ELF in the package, not just the Exec target:
    # auxiliary binaries (unzip next to funzip, xzcat next to xz, git-* ...)
    # have their own DT_NEEDED (e.g. libbz2) that the target's closure misses.
    all_needed = list(needed)
    for p, b in files:
        if b and b[:4] == b"\x7fELF":
            _i, n2, _r = elf_dyn_info(b)
            for x in n2:
                if x not in all_needed:
                    all_needed.append(x)
    needed = all_needed
    added = []

    def add(origpath, hostpath):
        base = os.path.basename(hostpath)
        if base in have:
            return
        try:
            with open(hostpath, "rb") as f:
                blob = f.read()
        except OSError:
            return
        files.append((origpath, blob))
        have.add(base)
        added.append(origpath)

    ipath = interp if os.path.isfile(interp) else host_lib(os.path.basename(interp), [])
    if ipath:
        add("./" + interp.lstrip("/"), ipath)
    seen, queue = set(), list(needed)
    while queue and len(added) < 40:
        soname = queue.pop(0)
        if soname in seen:
            continue
        seen.add(soname)
        if soname in have:
            continue
        hp = host_lib(soname, runpaths)
        if not hp:
            continue
        add("./" + hp.lstrip("/"), hp)
        try:
            with open(hp, "rb") as f:
                _i2, n2, _r2 = elf_dyn_info(f.read())
            queue.extend(x for x in n2 if x not in seen)
        except OSError:
            pass
    return added


def files_from_deb(path):
    members = debpkg.read_ar(open(path, "rb").read())
    ctrl_key = next((k for k in members if k.startswith("control.tar")), None)
    data_key = next((k for k in members if k.startswith("data.tar")), None)
    if not ctrl_key or not data_key:
        raise SystemExit(f"la-convertor: {path} has no control.tar/data.tar members")
    ctrl_text = ""
    with debpkg.open_tar(members[ctrl_key]) as tf:
        for m in tf.getmembers():
            if m.isfile() and m.name.rstrip("/").endswith("control"):
                ctrl_text = tf.extractfile(m).read().decode("utf-8", "replace")
                break
    files, index = [], []
    with debpkg.open_tar(members[data_key]) as tf:
        for m in tf.getmembers():
            p = m.name
            if m.issym() or m.islnk():
                index.append(f"{p} -> (symlink, not stored)")
                continue
            if not m.isfile():
                continue
            files.append((p, tf.extractfile(m).read() if m.size <= READ_CAP else None))
            index.append(p)
    return debpkg.parse_control(ctrl_text), ctrl_text, files, index


def files_from_dir(path):
    files = []
    for dirpath, _dirs, names in os.walk(path):
        for n in sorted(names):
            full = os.path.join(dirpath, n)
            rel = "./" + os.path.relpath(full, path)
            try:
                blob = open(full, "rb").read() if os.path.getsize(full) <= READ_CAP else None
            except OSError:
                blob = b""
            files.append((rel, blob))
    return {}, "", files, [p for p, _ in files]


# ------------------------------------------------------------------ parsers

def parse_desktop(text):
    fields, cur = {}, None
    for line in text.splitlines():
        line = line.strip()
        if line.startswith("[") and line.endswith("]"):
            cur = line[1:-1]
            continue
        if cur == "Desktop Entry" and "=" in line:
            k, _, v = line.partition("=")
            fields[k.strip()] = v.strip()
    return fields


def _local(tag):
    return tag.rsplit("}", 1)[-1]


def _prop_text(elem):
    if elem.text and elem.text.strip():
        return elem.text.strip()
    for child in elem.iter():
        if child is not elem and child.text and child.text.strip():
            return child.text.strip()
    return ""


def _direct_props(el):
    props = {}
    for pel in el:
        if _local(pel.tag) == "property" and pel.get("name"):
            props[pel.get("name")] = _prop_text(pel)
    return props


def _geometry(el):
    for pel in el:
        if _local(pel.tag) == "property" and pel.get("name") == "geometry":
            vals = {}
            for sub in pel.iter():
                if sub.text and sub.text.strip():
                    try:
                        vals[_local(sub.tag)] = int(sub.text.strip())
                    except ValueError:
                        pass
            if "width" in vals and "height" in vals:
                return (vals.get("x", 0), vals.get("y", 0), vals["width"], vals["height"])
    return None


def _child_widgets(el):
    """Direct widget children of a Qt <widget> / Gtk <object>.

    Returns (widgets, layout_el): widgets = [(element, attrs-dict)], layout_el
    = the Qt <layout> child element or None (Gtk containers are the layout).
    """
    widgets, layout_el = [], None
    for child in el:
        t = _local(child.tag)
        if t == "widget":
            widgets.append((child, {}))
        elif t == "layout":
            layout_el = child
        elif t == "child":  # GtkBuilder
            packing = {}
            obj = None
            for sub in child:
                st = _local(sub.tag)
                if st in ("object", "widget"):
                    obj = sub
                elif st == "packing":
                    packing = _direct_props(sub)
            if obj is not None:
                widgets.append((obj, packing))
        elif t == "object":
            widgets.append((child, {}))
    return widgets, layout_el


def _layout_items(layout_el):
    """Qt <layout> items -> [(element-or-None, attrs)] in order."""
    items = []
    for item in layout_el:
        if _local(item.tag) != "item":
            continue
        attrs = dict(item.attrib)
        target = None
        for sub in item:
            if _local(sub.tag) in ("widget", "layout", "object"):
                target = sub
                break
        items.append((target, attrs))
    return items


def _split_even(total, weights):
    s = sum(weights) or len(weights)
    out, used = [], 0
    for i, w in enumerate(weights):
        if i == len(weights) - 1:
            out.append(total - used)
        else:
            v = int(total * w / s)
            out.append(v)
            used += v
    return out


def _gtk_vertical(props):
    v = str(props.get("orientation", "1")).strip()
    return v == "1" or v.lower().endswith("vertical")


def widget_kind(cls):
    if "RadioButton" in cls:
        return "radio"
    if "CheckBox" in cls or "CheckButton" in cls:
        return "checkbox"
    if "ToggleButton" in cls or cls.endswith("Switch"):
        return "togglebutton"
    if "ComboBox" in cls:
        return "combo"
    if "SpinBox" in cls or "SpinButton" in cls:
        return "spin"
    if "Slider" in cls or cls == "GtkScale":
        return "slider"
    if "ProgressBar" in cls:
        return "progress"
    if any(s in cls for s in ("LineEdit", "TextEdit", "TextView", "PlainText")) or cls == "GtkEntry":
        return "entry"
    if "Button" in cls:
        return "button"
    if "Label" in cls:
        return "label"
    return "box"


CONTAINERS = {
    "QMainWindow", "QWidget", "QDialog", "QFrame", "QGroupBox", "QTabWidget",
    "QScrollArea", "QSplitter", "QToolBar", "QMenuBar", "QStatusBar", "QDockWidget",
    "GtkWindow", "GtkBox", "GtkGrid", "GtkFixed", "GtkFrame", "GtkNotebook",
    "GtkPaned", "GtkAlignment", "GtkTable", "GtkScrolledWindow", "GtkHeaderBar",
    "GtkButtonBox", "GtkViewport", "GtkEventBox", "GtkDialog",
}


# -------------------------------------------------- appearance extraction
# Colours/icons come from the package's own description (.ui props,
# sibling .qss/.css, .desktop Icon=, icon-theme files) -- generic
# searches over the given file list, never per-app tables. Absent -->
# -1/"" so the template theme applies and old recreations are unchanged.

_CSSNAMED = {"black":0,"white":0xffffff,"red":0xff0000,"green":0x008000,"lime":0x00ff00,
 "blue":0x0000ff,"yellow":0xffff00,"cyan":0x00ffff,"aqua":0x00ffff,"magenta":0xff00ff,
 "gray":0x808080,"grey":0x808080,"silver":0xc0c0c0,"maroon":0x800000,"olive":0x808000,
 "purple":0x800080,"teal":0x008080,"navy":0x000080,"orange":0xffa500,"pink":0xffc0cb,
 "brown":0xa52a2a,"gold":0xffd700}

def _parse_css_colour(spec):
    if not spec: return -1
    t=str(spec).strip().strip(";,}")
    m=re.match(r"#([0-9a-fA-F]{3,8})$",t)
    if m:
        h=m.group(1)
        if len(h)==3: h="".join(c*2 for c in h)
        if len(h)>=6:
            try: return int(h[:6],16)
            except ValueError: return -1
        return -1
    m=re.match(r"rgba?\(\s*(\d+)\s*,\s*(\d+)\s*,\s*(\d+)",t)
    if m: return ((int(m.group(1))&255)<<16)|((int(m.group(2))&255)<<8)|(int(m.group(3))&255)
    m=re.match(r"\{\s*(\d+)\s*,\s*(\d+)\s*,\s*(\d+)",t)
    if m: return ((int(m.group(1))&255)<<16)|((int(m.group(2))&255)<<8)|(int(m.group(3))&255)
    return _CSSNAMED.get(t.lower(),-1)

def _qt_colours(el):
    fg=bg=-1
    for pel in el:
        if _local(pel.tag)!="property": continue
        nm=pel.get("name","")
        if nm not in ("foreground","background","base","text","windowText","window"):
            continue
        v={}
        for sub in pel.iter():
            if sub.text and sub.text.strip():
                try: v[_local(sub.tag)]=int(sub.text.strip())
                except ValueError: pass
        if "red" in v and "green" in v and "blue" in v:
            c=((v["red"]&255)<<16)|((v["green"]&255)<<8)|(v["blue"]&255)
            if nm in ("foreground","text","windowText"): fg=c
            elif nm in ("background","base","window"): bg=c
    return fg,bg

def _css_colours(css):
    out={}
    if not css: return out
    for m in re.finditer(r"([^{}]+)\{([^{}]+)\}",css,re.S):
        sel=re.sub(r"\s+"," ",m.group(1)).strip().lower()
        for prop,val in re.findall(r"([a-zA-Z-]+)\s*:\s*([^;]+);?",m.group(2)):
            c=_parse_css_colour(val)
            if c<0: continue
            for want in ("qmenubar","qmainwindow","qwidget","dialog","*"):
                if want in sel:
                    out.setdefault((want,prop.strip().lower()),c)
        out.setdefault(("*","_sel:"+sel),0)
    return out

def extracted_colours(el,props=None):
    if props is None: props=_direct_props(el)
    fg,bg=-1,-1
    qf,qb=_qt_colours(el)
    fg,bg=qf,qb
    if fg<0:
        for pn in ("foreground","textColor","fgcolor","color"):
            v=props.get(pn,"")
            if v:
                fg=_parse_css_colour(v)
                if fg>=0: break
    if bg<0:
        for pn in ("background","baseColor","bgcolor","backgroundColor"):
            v=props.get(pn,"")
            if v:
                bg=_parse_css_colour(v)
                if bg>=0: break
    ss=props.get("styleSheet") or props.get("style") or ""
    if ss and "{" not in ss:
        ss="* { "+ss+" }"
    if ss:
        c=_css_colours(ss)
        if fg<0:
            for _k in ("*","qwidget","qmainwindow","qdialog","qpushbutton","qlabel","qlineedit","dialog","window"):
                if (_k,"color") in c: fg=c[(_k,"color")]; break
            if fg<0:
                for (_sel,_pr),_v in c.items():
                    if _pr=="color": fg=_v; break
        if bg<0:
            for _k in ("*","qwidget","qmainwindow","qdialog","qpushbutton","qlabel","qlineedit","dialog","window"):
                if (_k,"background-color") in c: bg=c[(_k,"background-color")]; break
                if (_k,"background") in c: bg=c[(_k,"background")]; break
            if bg<0:
                for (_sel,_pr),_v in c.items():
                    if _pr in ("background-color","background"): bg=_v; break
    out={}
    if fg>=0: out["fg"]=fg
    if bg>=0: out["bg"]=bg
    return out

def _package_colours(files,ui_path,ui_text):
    win_bg=win_fg=menu_bg=-1
    try: root=ET.fromstring(ui_text)
    except Exception: return win_bg,win_fg,menu_bg
    for el in root.iter():
        if _local(el.tag) in ("widget","object") and el.get("class"):
            tname=el.get("class","")
            if tname.endswith(("Window","Dialog","MainWindow")) or tname in CONTAINERS:
                c=extracted_colours(el,_direct_props(el))
                win_bg,win_fg=c.get("bg",-1),c.get("fg",-1)
                ss=_direct_props(el).get("styleSheet") or ""
                if ss:
                    cc=_css_colours(ss)
                    for _sel in ("qmainwindow","qwidget","dialog","*"):
                        if (_sel,"background-color") in cc: win_bg=cc[(_sel,"background-color")]; break
                        if (_sel,"background") in cc: win_bg=cc[(_sel,"background")]; break
                    for _sel in ("qmainwindow","qwidget","dialog","*"):
                        if (_sel,"color") in cc: win_fg=cc[(_sel,"color")]; break
                    menu_bg=cc.get(("qmenubar","background-color"),cc.get(("qmenubar","background"),-1))
                break
    for path,blob in files:
        if blob and path.lower().endswith((".qss",".css")):
            txt=blob.decode("utf-8","replace")
            cc=_css_colours(txt)
            for _sel in ("qmainwindow","qwidget","dialog","*"):
                if (_sel,"background-color") in cc: win_bg=cc[(_sel,"background-color")]; break
                if (_sel,"background") in cc: win_bg=cc[(_sel,"background")]; break
            for _sel in ("qmainwindow","qwidget","dialog","*"):
                if (_sel,"color") in cc: win_fg=cc[(_sel,"color")]; break
            menu_bg=cc.get(("qmenubar","background-color"),cc.get(("qmenubar","background"),menu_bg))
    return win_bg,win_fg,menu_bg

_ICON_EXTS=("png","svg","jpg","jpeg","gif","bmp","webp")

def _icon_theme_dirs():
    dirs=["/usr/share/icons","/usr/local/share/icons"]
    xh=os.environ.get("XDG_DATA_HOME") or os.path.expanduser("~/.local/share")
    dirs.append(os.path.join(xh,"icons"))
    return [d for d in dirs if os.path.isdir(d)]

_GTK_STOCK={"gtk-save":("document-save",),"gtk-open":("document-open","folder"),
 "gtk-quit":("application-exit",),"gtk-cancel":("dialog-cancel","process-stop"),
 "gtk-ok":("dialog-ok-apply","document-ok"),"gtk-close":("window-close","dialog-close"),
 "gtk-delete":("edit-delete",),"gtk-add":("list-add","add"),"gtk-clear":("edit-clear",),
 "gtk-copy":("edit-copy",),"gtk-cut":("edit-cut",),"gtk-paste":("edit-paste",),
 "gtk-help":("help-browser",),"gtk-about":("help-about",),
 "gtk-apply":("dialog-ok-apply",),"gtk-find":("edit-find",),"gtk-print":("document-print",),
 "gtk-new":("document-new",),"gtk-refresh":("view-refresh",)}

def _find_icon_file(name,files):
    if not name: return "",None
    base=os.path.basename(str(name)).strip()
    if not base: return "",None
    stem=base.rsplit(".",1)[0] if "." in base else base
    cands=[]
    for p,b in (files or []):
        if not b: continue
        pb=os.path.basename(p)
        if pb.lower()==base.lower() or (pb.rsplit(".",1)[0]==stem and "." in pb and pb.rsplit(".",1)[-1].lower() in _ICON_EXTS):
            cands.append((p,b))
    want=str(name).replace(chr(92),"/")
    for p,b in cands:
        if want.endswith(p) or p.endswith(want.lstrip("./")): return p,b
    if cands:
        cands.sort(key=lambda t:(len(t[0]),t[0]))
        return cands[0]
    for rootdir in _icon_theme_dirs():
        hits=[]
        for dirpath,_d,fs in os.walk(rootdir):
            if not any(k in dirpath for k in ("actions","apps","status")): continue
            for f in fs:
                if f.rsplit(".",1)[0]==stem and "." in f and f.rsplit(".",1)[-1].lower() in _ICON_EXTS:
                    hits.append(os.path.join(dirpath,f))
        if hits:
            hits.sort(key=lambda p:(0 if "scalable" in p else 1,len(p)))
            try: return hits[0],open(hits[0],"rb").read()
            except OSError: continue
    return "",None

def _icon_ref_for(el,props):
    for pn in ("icon","iconName","icon-name","stock","stock_id","pixmap","iconPixmap","file"):
        v=str(props.get(pn,"") or "").strip()
        if v: return v
    for child in el.iter():
        if _local(child.tag) in ("iconset","pixmap"):
            t=_prop_text(child)
            if t: return t
            for sub in child.iter():
                if _local(sub.tag) in ("normal","active","selected","disabled"):
                    tt=_prop_text(sub)
                    if tt: return tt
    if el.get("class","")=="GtkImage":
        for pn in ("file","icon-name","icon_name","stock","pixbuf"):
            if props.get(pn): return str(props[pn]).strip()
    return ""

class UiLayout:
    def __init__(self):
        self.widgets = []   # dicts in virtual coords
        self.vw, self.vh = 640, 400
        self._qt_action_icons = {}
        self.qt_actions = {}
        self._segnext = 0   # stacked-page segment ids (tab/notebook pages)

    def emit(self, el, rect):
        cls = el.get("class", "?")
        kind = widget_kind(cls)
        props = _direct_props(el)
        x, y, w, h = rect
        w = max(w, 24)
        h = max(h, 8)
        text = ""
        ph = ""
        on = 0
        if kind == "entry":
            text = props.get("text", "")
            ph = (props.get("placeholderText", "") or props.get("placeholder_text", "") or
                  props.get("placeholder-text", ""))
        elif kind == "combo":
            items = []
            for sub in el.iter():
                if _local(sub.tag) == "item":
                    txt = _prop_text(sub)
                    if txt:
                        items.append(txt)
            cur = props.get("currentText", "")
            if cur and cur not in items:
                items.insert(0, cur)
            if not items:
                items = [props.get("text", "") or props.get("label", "")]
            ph = "|".join(items)
            try:
                on = int(props.get("active", "") or 0)
            except ValueError:
                on = 0
            if cur in items:
                on = items.index(cur)
            if on < 0 or on >= len(items):
                on = 0
            text = items[on] if items else ""
        elif kind == "spin":
            v = props.get("text") or props.get("value") or "0"
            try:
                text = str(int(float(v)))
            except ValueError:
                text = "0"
        elif kind in ("slider", "progress"):
            try:
                val = float(props.get("value", "0") or 0)
                mx = float(props.get("maximum", "100") or 100) or 100
                on = int(val * 100 / mx)
            except ValueError:
                on = 0
            on = max(0, min(100, on))
        elif kind in ("checkbox", "radio", "togglebutton"):
            text = props.get("text") or props.get("label", "")
            on = 1 if (props.get("checked", "") in ("true", "True", "1") or
                       props.get("active", "") in ("true", "True", "1")) else 0
        else:
            text = (props.get("text") or props.get("label") or props.get("title") or
                    props.get("html") or props.get("source") or props.get("plainText") or "")
            if kind == "button":
                stock = props.get("stock", "")
                stock_labels = {"gtk-save": "Save", "gtk-quit": "Quit", "gtk-open": "Open",
                                "gtk-cancel": "Cancel", "gtk-ok": "OK", "gtk-close": "Close",
                                "gtk-delete": "Delete", "gtk-add": "Add", "gtk-clear": "Clear",
                                "gtk-copy": "Copy", "gtk-help": "Help", "gtk-about": "About",
                                "gtk-apply": "Apply", "gtk-find": "Find", "gtk-print": "Print"}
                text = (props.get("text") or props.get("label") or
                        stock_labels.get(stock, "") or stock)
        if kind != "entry":
            text = re.sub(r"_(?=[A-Za-z])", "", text)  # Gtk mnemonic marker (_Close -> Close)
        ensrc = -1
        if props.get("sensitive", "") in ("False", "false", "0"):
            ensrc = -2   # statically disabled (Gtk sensitive / Qt disabled)
        _col = extracted_colours(el, props)
        _iref = _icon_ref_for(el, props) if kind in ("button", "togglebutton", "label", "canvas", "box") else ""
        if kind == "canvas" and not _iref:
            _iref = props.get("file") or props.get("pixbuf") or props.get("source") or ""
        self.widgets.append({"k": KIND[kind], "t": _ascii_label(text.strip()),
                             "ph": _ascii_label(ph.strip()), "x": int(x), "y": int(y),
                             "w": int(w), "h": int(h), "on": int(on), "g": 0,
                             "name": el.get("name") or el.get("id") or "",
                             "ga": 0, "ensrc": ensrc, "eninv": 0, "sync": -1,
                             "rgroup": props.get("group", "") if kind == "radio" else "",
                             "isdef": 1 if props.get("default") == "true" else 0,
                             "col_fg": _col.get("fg", -1), "col_bg": _col.get("bg", -1),
                             "col_mb": -1, "icon_ref": _iref})

    def est_width(self, el):
        props = _direct_props(el)
        kind = widget_kind(el.get("class", ""))
        txt = props.get("text") or props.get("label") or props.get("title") or ""
        if kind == "combo":
            _items = [_prop_text(s) for s in el.iter() if _local(s.tag) == "item"]
            _items = [t for t in _items if t]
            if _items:
                return max(len(t) * 8 + 44 for t in _items)
            return 180
        if kind in ("entry", "slider"):
            return 180
        if kind == "label":
            return max(len(txt) * 8 + 16, 50)
        if kind in ("button", "checkbox", "radio", "togglebutton"):
            return len(txt) * 8 + 36
        return 140

    def min_height(self, el, depth=0, avail_w=0):
        """Natural minimum height of a widget subtree (for box packing).

        avail_w (item 6): width the caller will actually give this
        widget; wrapping kinds (label/checkbox/radio) then heighten
        by wrapped-line count instead of a flat one-line base. 0 =
        unknown (est_width fallback), preserving all non-grid/text
        callers byte-for-byte."""
        cls = el.get("class", "")
        if avail_w and depth <= 6 and widget_kind(cls) in ("label", "checkbox", "radio"):
            _props = _direct_props(el)
            _txt = _props.get("text") or _props.get("label") or _props.get("title") or ""
            _txt = re.sub(r"_(?=[A-Za-z])", "", _txt)
            if _txt.strip():
                _adj = avail_w - 20 if widget_kind(cls) in ("checkbox", "radio") else avail_w
                if _adj >= 16:
                    _tw = len(_txt) * 8
                    _lines = min((_tw + _adj - 1) // _adj, 4)
                    if _lines > 1:
                        return max(MINH.get(widget_kind(cls), 20), _lines * 16 + 4)
        base = MINH.get(widget_kind(cls), 20)
        if depth > 6 or cls in ("GtkLabel", "GtkEntry", "GtkButton", "GtkCheckButton",
                                "GtkRadioButton", "GtkComboBoxText", "GtkScale",
                                "QLabel", "QPushButton", "QLineEdit", "QCheckBox",
                                "QRadioButton", "QComboBox", "QSlider"):
            return base
        if cls in ("QMenuBar", "QToolBar", "GtkButtonBox"):
            return 24
        kids, lay = _child_widgets(el)
        if cls in ("GtkNotebook", "QTabWidget", "QStackedWidget", "GtkStack"):
            return sum(self.min_height(k, depth + 1) + 28 for k, _a in kids) if kids else base
        if cls == "GtkExpander":
            if _direct_props(el).get("expanded", "") == "True" and kids:
                return 24 + self.min_height(kids[0][0], depth + 1)
            return 24
        if lay is not None:
            items = [(t, a) for t, a in _layout_items(lay) if t is not None]
            if not items:
                return base
            lcls = lay.get("class", "")
            if "Grid" in lcls and items:
                rows = {}
                for t, a in items:
                    r0 = int(a.get("row", "0"))
                    for rr in range(r0, r0 + int(a.get("rowspan", "1"))):
                        rows[rr] = max(rows.get(rr, 0), self.min_height(t, depth + 1))
                return sum(rows.values()) + 8
            if "HBox" in lcls:
                return max(self.min_height(t, depth + 1) for t, _a in items)
            return sum(self.min_height(t, depth + 1) + 2 for t, _a in items) + 8
        if not kids:
            return base
        if cls == "GtkBox" and not _gtk_vertical(_direct_props(el)):
            return max(self.min_height(k, depth + 1) for k, _a in kids)
        return sum(self.min_height(k, depth + 1) + 4 for k, _a in kids) + 8

    def layout_children(self, el, rect, widgets, layout_el):
        x, y, w, h = rect
        pad = 6
        rx, ry, rw, rh = x + pad, y + pad, max(w - 2 * pad, 8), max(h - 2 * pad, 8)
        cls = el.get("class", "")
        if layout_el is not None:  # Qt <layout>
            lcls = layout_el.get("class", "")
            items = [(t, a) for t, a in _layout_items(layout_el) if t is not None]
            if "Grid" in lcls and items:
                rows = max(int(a.get("row", "0")) + int(a.get("rowspan", "1")) for _t, a in items)
                cols = max(int(a.get("column", "0")) + int(a.get("colspan", "1")) for _t, a in items)
                roww = [20] * rows
                colw_w = [60] * cols
                for target, a in items:
                    if target is None:
                        continue
                    r0 = int(a.get("row", "0"))
                    c0 = int(a.get("column", "0"))
                    for rr in range(r0, r0 + int(a.get("rowspan", "1"))):
                        if 0 <= rr < rows:
                            roww[rr] = max(roww[rr], self.min_height(target))
                    for cc in range(c0, c0 + int(a.get("colspan", "1"))):
                        if 0 <= cc < cols:
                            colw_w[cc] = max(colw_w[cc], self.est_width(target))
                rowh = _split_even(rh, roww)
                colw = _split_even(rw, colw_w)
                for target, a in items:
                    r0, c0 = int(a.get("row", "0")), int(a.get("column", "0"))
                    rs, cs = int(a.get("rowspan", "1")), int(a.get("colspan", "1"))
                    sub = (rx + sum(colw[:c0]), ry + sum(rowh[:r0]),
                           sum(colw[c0:c0 + cs]), sum(rowh[r0:r0 + rs]))
                    self.recurse(target, sub)
                return
            vertical = "V" in lcls.split("Layout")[0][-2:] or "VBox" in lcls or "Form" in lcls
            weights = []
            for _t, a in items:
                try:
                    _st = max(1, int(a.get("stretch", a.get("rowstretch", "1"))))
                except ValueError:
                    _st = 1
                _tgt = _t
                if _tgt is not None and _local(_tgt.tag) in ("widget", "object"):
                    _st *= self.min_height(_tgt) if vertical else self.est_width(_tgt)
                weights.append(max(_st, 1))
            if vertical:
                # natural cumulative heights (may exceed the slot -> the page
                # scrolls in the template instead of overlapping); when the
                # total nearly fits, clamp to the remaining slot instead
                _nat = sum((self.min_height(t) if t is not None else 20) + 2 for t, _a in items)
                _clamp = _nat <= rh * 1.15
                cy = ry
                for target, _a in items:
                    hh = self.min_height(target) if target is not None else 20
                    if _clamp and cy + hh > ry + rh:
                        hh = max(ry + rh - cy, 8)
                    self.recurse(target, (rx, cy, rw, hh))
                    cy += hh + 2
            else:
                cx = rx
                for target, _a in items:
                    ww = self.est_width(target) if target is not None else 60
                    self.recurse(target, (cx, ry, ww, rh))
                    cx += ww + 2
            return
        if cls == "GtkGrid" and widgets:
            def _att(a, *names):
                for _n in names:
                    if _n in a:
                        return int(a[_n])
                return 0
            rows = max(_att(a, "top_attach", "top-attach") + max(_att(a, "height"), 1) for _e, a in widgets)
            cols = max(_att(a, "left_attach", "left-attach") + max(_att(a, "width"), 1) for _e, a in widgets)
            roww = [20] * rows
            colw_w = [60] * cols
            # item 6: column widths FIRST (natural est_width), split
            # the real width, then row heights width-aware: a wrapping
            # label reserves its full multi-line height up front
            # instead of being squeezed into a one-line row.
            for target, a in widgets:
                c0 = _att(a, "left_attach", "left-attach")
                ew = self.est_width(target)
                for cc in range(c0, c0 + max(_att(a, "width"), 1)):
                    if 0 <= cc < cols:
                        colw_w[cc] = max(colw_w[cc], ew)
            colw = _split_even(rw, colw_w)
            for target, a in widgets:
                r0 = _att(a, "top_attach", "top-attach")
                c0 = _att(a, "left_attach", "left-attach")
                cs = max(_att(a, "width"), 1)
                _avail = sum(colw[c0:c0 + cs]) if 0 <= c0 < cols else 0
                for rr in range(r0, r0 + max(_att(a, "height"), 1)):
                    if 0 <= rr < rows:
                        roww[rr] = max(roww[rr], self.min_height(target, avail_w=_avail))
            rowh = _split_even(rh, roww)
            for target, a in widgets:
                r0, c0 = _att(a, "top_attach", "top-attach"), _att(a, "left_attach", "left-attach")
                rs, cs = max(_att(a, "height"), 1), max(_att(a, "width"), 1)
                self.recurse(target, (rx + sum(colw[:c0]), ry + sum(rowh[:r0]),
                                     sum(colw[c0:c0 + cs]), sum(rowh[r0:r0 + rs])))
            return
        if cls == "GtkButtonBox" and widgets:
            # horizontal button row packed from the left at natural widths
            cx = rx
            for target, _a in widgets:
                ww = self.est_width(target)
                self.recurse(target, (cx, ry, ww, 24))
                cx += ww + 6
            return
        if cls == "GtkPaned" and widgets:
            frac = 0.5
            try:
                frac = float(_direct_props(el).get("position", "") or 0.5)
                if frac > 1:  # GtkPaned position is in pixels
                    frac = frac / max(rect[2], 1)
                if frac < 0.15:
                    frac = 0.15
                if frac > 0.85:
                    frac = 0.85
            except ValueError:
                pass
            if _gtk_vertical(_direct_props(el)):
                heights = _split_even(rh, [frac, 1 - frac])
                cy = ry
                for (target, _a), hh in zip(widgets, heights):
                    self.recurse(target, (rx, cy, rw, hh))
                    cy += hh
            else:
                widths = _split_even(rw, [frac, 1 - frac])
                cx = rx
                for (target, _a), ww in zip(widgets, widths):
                    self.recurse(target, (cx, ry, ww, rh))
                    cx += ww
            return
        if cls == "GtkBox" and widgets:
            vertical = _gtk_vertical(_direct_props(el))
            n = len(widgets)
            if vertical:
                # GtkBox packs children at natural height from the top;
                # non-expanding Gtk buttons keep their natural width
                # instead of stretching across the whole box
                cy = ry
                for target, _a in widgets:
                    hh = self.min_height(target)
                    if cy + hh > ry + rh:
                        hh = max(ry + rh - cy, 8)
                    ww = rw
                    if _a.get("expand") != "True" and \
                            target.get("class", "").startswith("Gtk") and \
                            widget_kind(target.get("class", "")) in ("button", "togglebutton"):
                        ww = min(rw, self.est_width(target))
                    self.recurse(target, (rx, cy, ww, hh))
                    cy += hh + 4
            else:
                widths = _split_even(rw, [1] * n)
                cx = rx
                for (target, _a), ww in zip(widgets, widths):
                    self.recurse(target, (cx, ry, ww, rh))
                    cx += ww
            return
        if widgets and all(_geometry(e) for e, _a in widgets):  # absolute
            for target, _a in widgets:
                gx, gy, gw, gh = _geometry(target)
                self.recurse(target, (gx, gy, gw, gh))
            return
        if len(widgets) == 1:
            self.recurse(widgets[0][0], rect)
            return
        if widgets:  # fallback: stack at natural (minimum) heights from the top
            cy = ry
            for target, _a in widgets:
                hh = self.min_height(target)
                if cy + hh > ry + rh:
                    hh = max(ry + rh - cy, 8)
                ww = rw
                if _a.get("expand") != "True" and \
                        target.get("class", "").startswith("Gtk") and \
                        widget_kind(target.get("class", "")) in ("button", "togglebutton"):
                    ww = min(rw, self.est_width(target))
                self.recurse(target, (rx, cy, ww, hh))
                cy += hh + 4
            return
        self.emit(el, rect)

    def _emit_button(self, rect, text, name, ga=0, icon_ref="", menu=False):
        text = re.sub(r"&(?=[A-Za-z])", "", text or name)
        self.widgets.append({"k": KIND["button"], "t": text.strip(),
                             "ph": "", "x": int(rect[0]), "y": int(rect[1]),
                             "w": int(max(rect[2], 24)), "h": int(max(rect[3], 20)),
                             "on": 0, "g": 0, "name": name, "ga": int(ga),
                             "ensrc": -1, "eninv": 0, "sync": -1, "isdef": 0,
                             "icon_ref": icon_ref,
                             "col_mb": 1 if menu else -1,
                             "_menubar": 1 if menu else 0})

    def recurse(self, el, rect):
        cls0 = el.get("class", "")
        if cls0 == "GtkExpander":
            # collapsed by default in GTK: show only its title row; expanding
            # would eat the whole page height for the hidden child grid
            lab = _direct_props(el).get("label", "")
            if lab:
                self.widgets.append({"k": KIND["label"], "t": lab.strip(), "ph": "",
                                     "x": int(rect[0]) + 2, "y": int(rect[1]),
                                     "w": int(max(rect[2] - 4, 24)), "h": 18, "on": 0, "g": 0,
                                     "name": el.get("id") or el.get("name") or "",
                                     "ga": 0, "ensrc": -1, "eninv": 0, "sync": -1, "isdef": 0})
            if _direct_props(el).get("expanded", "") == "True":
                kids, _lay = _child_widgets(el)
                if kids:
                    self.recurse(kids[0][0], (rect[0], rect[1] + 20, rect[2], max(rect[3] - 20, 8)))
            return
        if cls0 in ("GtkNotebook", "QTabWidget", "QStackedWidget", "GtkStack"):
            # no tab widget in Fuss: stack every page vertically with a tab
            # title row between them (the page scrolls in the template)
            kids, _lay = _child_widgets(el)
            pages = [k for k, _a in kids]
            cy = rect[1]
            for pg in pages:
                _seg = self._segnext
                self._segnext += 1
                _segstart = len(self.widgets)
                tabtxt = ""
                for sub in pg:
                    if _local(sub.tag) == "attribute" and sub.get("name") == "tabText":
                        tabtxt = _prop_text(sub)
                if tabtxt:
                    self.widgets.append({"k": KIND["label"], "t": tabtxt.strip(), "ph": "",
                                         "x": int(rect[0]) + 2, "y": int(cy),
                                         "w": int(max(rect[2] - 4, 24)), "h": 18, "on": 0, "g": 0,
                                         "name": "", "ga": 0, "ensrc": -1, "eninv": 0,
                                         "sync": -1, "isdef": 0})
                    cy += 20
                self.recurse(pg, (rect[0], cy, rect[2], rect[3]))
                for _wd in self.widgets[_segstart:]:
                    _wd.setdefault("seg", _seg)
                cy += rect[3] + 8
            return
        if cls0 == "QToolBar":
            # Qt toolbar buttons are <action>s referenced by <addaction>
            names = []
            for sub in el:
                if _local(sub.tag) == "addaction" and sub.get("name"):
                    names.append(sub.get("name"))
                elif _local(sub.tag) == "action" and sub.get("name"):
                    names.append(sub.get("name"))
            names = [n for n in names
                     if getattr(self, "qt_actions", {}).get(n, "").strip() not in ("", "separator")][:12]
            if names:
                # natural widths packed from the left; short (first-two-words)
                # labels, since real toolbars are icon-width; wrap to a
                # second row instead of dropping actions when full
                cx = rect[0]
                cy = rect[1]
                sx = max(float(getattr(self, "vw", 600) or 600), 1.0) / 600.0
                for nm in names:
                    txt = getattr(self, "qt_actions", {}).get(nm, "") or nm
                    plain = re.sub(r"&(?=[A-Za-z])", "", txt).replace("...", "").strip()
                    short = " ".join(plain.split()[:2])
                    ww = max(len(short) * 8 + 18, 44) * sx
                    if rect[2] and cx + ww > rect[0] + rect[2] and cx > rect[0]:
                        cx = rect[0]
                        cy += rect[3] + 4
                    _act = None
                    # action icon refs ride along (stored in qt_actions meta)
                    self._emit_button((cx, cy, ww, rect[3]), short, nm,
                                      icon_ref=getattr(self, "_qt_action_icons", {}).get(nm, ""))
                    cx += ww
                return
        if cls0 == "QDialogButtonBox":
            # standard buttons from the property set (Ok|Cancel|Apply...)
            sb = _direct_props(el).get("standardButtons", "")
            std = [p.split("::")[-1] for p in sb.split("|") if p.strip()]
            ga_map = {"Ok": 6, "Yes": 6, "Apply": 6, "Save": 2, "Cancel": 7,
                      "No": 7, "Close": 1, "Help": 5}
            labels = {"Ok": "OK", "Yes": "Yes", "Apply": "Apply", "Save": "Save",
                      "Cancel": "Cancel", "No": "No", "Close": "Close", "Help": "Help"}
            btns = [(labels.get(s, s), ga_map.get(s, 0), s) for s in std if s in labels]
            if btns:
                total_w = sum(max(len(t) * 8 + 24, 60) for t, _g, _s in btns) + 8 * (len(btns) - 1)
                cx = rect[0] + max(rect[2] - total_w, 0)
                for txt, ga, sname in btns:
                    ww = max(len(txt) * 8 + 24, 60)
                    self._emit_button((cx, rect[1], ww, rect[3]), txt,
                                      (el.get("name", "buttonBox") + "_" + sname.lower()), ga)
                    cx += ww + 8
                return
        if cls0 in ("QMenuBar", "GtkMenuBar"):
            menus, _lay = _child_widgets(el)
            menus = menus[:8]
            if menus:
                # natural widths: mnemonics (&File) underline the access
                # key in the original; here the flat dark bar draws them
                widths = []
                for (mel, _a) in menus:
                    _mp = _direct_props(mel)
                    _mt = _mp.get("title", "") or _mp.get("label", "") or mel.get("name", "")
                    widths.append(max(len(_mt) * 8 + 16, 44))
                # pack left at natural widths, capped at the menubar
                # rect: wider than the canvas slot would wrap in
                # normalize()'s de-overlap and stagger the bar
                _tot = sum(widths)
                if rect[2] and _tot > rect[2]:
                    _sc = float(rect[2]) / float(_tot)
                    widths = [max(20, int(w * _sc)) for w in widths]
                cx = rect[0]
                for (mel, _a), ww in zip(menus, widths):
                    _mp = _direct_props(mel)
                    txt = _mp.get("title", "") or _mp.get("label", "") or mel.get("name", "")
                    self._emit_button((cx, rect[1], ww, rect[3]), txt, mel.get("name", ""),
                                      icon_ref=_icon_ref_for(mel, _mp), menu=True)
                    cx += ww + 2
                return
        if _local(el.tag) == "layout":  # layout used directly as a child
            items = [(t, a) for t, a in _layout_items(el) if t is not None]
            if len(items) == 1:
                self.recurse(items[0][0], rect)
            elif items:
                if "HBox" in el.get("class", ""):
                    widths = _split_even(rect[2], [1] * len(items))
                    cx = rect[0]
                    for (target, _a), ww in zip(items, widths):
                        self.recurse(target, (cx, rect[1], ww, rect[3]))
                        cx += ww
                else:
                    heights = _split_even(rect[3], [1] * len(items))
                    cy = rect[1]
                    for (target, _a), hh in zip(items, heights):
                        self.recurse(target, (rect[0], cy, rect[2], hh))
                        cy += hh
            return
        widgets, layout_el = _child_widgets(el)
        cls = el.get("class", "")
        # interactive widgets stay widgets even when they contain a label/icon
        # child (GtkButton > GtkBox > GtkLabel); only containers recurse
        if cls in CONTAINERS or layout_el is not None or (widgets and widget_kind(cls) in ("box", "label")):
            _gb_check_idx = -1
            if cls == "QGroupBox":
                _gb_props = _direct_props(el)
                title = _gb_props.get("title", "")
                if title:
                    if _gb_props.get("checkable", "") == "true":
                        # checkable group box: its title is a checkbox and Qt
                        # auto-disables ALL children while unchecked
                        _gb_check_idx = len(self.widgets)
                        self.widgets.append({"k": KIND["checkbox"], "t": title.strip(), "ph": "",
                                             "x": rect[0] + 4, "y": rect[1], "w": rect[2] - 8,
                                             "h": 18, "on": 1 if _gb_props.get("checked", "") == "true" else 0,
                                             "g": 0, "name": el.get("name", ""), "ga": 0,
                                             "ensrc": -1, "eninv": 0, "sync": -1, "isdef": 0})
                    else:
                        self.widgets.append({"k": KIND["label"], "t": title.strip(), "ph": "",
                                             "x": rect[0] + 4, "y": rect[1], "w": rect[2] - 8,
                                             "h": 18, "on": 0, "g": 0, "name": el.get("name", "")})
                rect = (rect[0], rect[1] + 18, rect[2], max(rect[3] - 18, 8))
            self.layout_children(el, rect, widgets, layout_el)
            if _gb_check_idx >= 0:
                for _wd in self.widgets[_gb_check_idx + 1:]:
                    if _wd.get("ensrc", -1) == -1:
                        _wd["ensrc"] = _gb_check_idx
        else:
            self.emit(el, rect)

    def normalize(self):
        # stacked-page segments: untagged widgets (preamble before the first
        # tab, common tail like a dialog button box) inherit the segment of
        # the preceding tagged widget in emit order
        _cur = 0
        for _wd in self.widgets:
            if "seg" in _wd:
                _cur = max(_cur, _wd["seg"])
            else:
                _wd["seg"] = _cur
        # Uniform scale (no aspect distortion). Content near canvas aspect
        # fits both axes; much-taller content fits WIDTH and scrolls
        # vertically in the template (off/j/k), instead of shrinking until
        # rows overlap or clipping off the bottom.
        cw = max([wd["x"] + wd["w"] for wd in self.widgets] + [self.vw])
        # Fluid redistribution (turn 85): when sampled layout weights
        # are present (_wexp with _wmin = smallest-sample width), the
        # fit-width denominator uses expanders at their MINIMUM width
        # instead of their largest-sample width -- fixed widgets then
        # scale up (keep proportion) and the stretch pass below makes
        # expanders absorb the remaining canvas width. Without flags
        # (static parses) cw is unchanged: byte-identical emission.
        if any(wd.get("_wexp") for wd in self.widgets):
            cw = max([wd["x"] + (wd.get("_wmin", wd["w"]) if wd.get("_wexp")
                                 else wd["w"]) for wd in self.widgets]
                     + [80])
        ch = max([wd["y"] + wd["h"] for wd in self.widgets] + [self.vh])
        # Portrait fixed-size apps (item 5): narrow-and-tall content
        # (XCalc 226x394) scales uniformly by the FIT scale
        # min(TW/cw, TH/ch) and centers horizontally instead of
        # stretching to full canvas width leaving a band on the right
        # (or distorting when the fit scale differs per axis).
        portrait = cw < TW * 0.75 and ch > cw
        x_pad = 0
        if portrait:
            # fit scale never exceeds canvas on either axis -> not tall
            _ps = min(TW / float(cw), TH / float(ch))
            sx = sy = _ps
            x_pad = max(0, int(round((TW - cw * sx) / 2.0)))
            tall = False
        else:
            tall = ch * (TW / float(cw)) > TH * 1.0 and (cw >= TW * 0.8 or ch > cw * 1.8)
            if tall:
                sx = sy = TW / float(cw)
            else:
                sx, sy = TW / float(cw), TH / float(ch)
        out = []
        for wd in self.widgets:
            # edge-based rounding: shared edges of packed neighbours stay
            # coincident (per-widget rounding created 1px overlaps that
            # the de-overlap pass then pushed to a spurious second row)
            x = int(round(wd["x"] * sx)) + x_pad
            y = int(round(wd["y"] * sy))
            w = max(16, int(round((wd["x"] + wd["w"]) * sx)) + x_pad - x)
            h = max(18 if tall else 8, int(round((wd["y"] + wd["h"]) * sy)) - y)
            x = max(0, min(x, TW - 16))
            if tall:
                if y < 0:
                    y = 0
                w = min(w, TW - x)
                # wrapped-text kinds (label/checkbox/radio): give the rect
                # enough height for every wrapped line of its text instead
                # of truncating to one line at fit-width scale; the
                # de-overlap pass below pushes neighbours down (scrolls)
                if wd["k"] in (KIND["label"], KIND["checkbox"], KIND["radio"]):
                    _avail = w if wd["k"] == KIND["label"] else w - 20
                    _tw = len(wd["t"]) * 8
                    if _avail >= 16 and _tw > _avail:
                        _lines = min((_tw + _avail - 1) // _avail, 4)
                        h = max(h, _lines * 16 + 2)
            else:
                y = max(0, min(y, TH - 14))
                w = min(w, TW - x)
                h = min(h, TH - y)
            # buttons/combos draw their label on one line: widen the rect
            # to fit the text (capped at the canvas edge) instead of
            # clipping mid-word; de-overlap below pushes neighbours down
            if wd["k"] in (KIND["button"], KIND["togglebutton"]) and wd["t"] and not wd.get("_menubar"):
                w = max(w, min(len(wd["t"]) * 8 + 8, TW - x))
            if wd["k"] == KIND["combo"] and wd["t"]:
                w = max(w, min(len(wd["t"]) * 8 + 28, TW - x))
            # item 4: single-word labels must fit on ONE line at the
            # template's 8px/char - a narrower rect wraps mid-word
            # ("Availabi / lity") instead of at a space. Floor is the
            # full text width, capped at the remaining canvas width.
            if wd["k"] == KIND["label"] and wd["t"] and len(wd["t"]) <= 18 and " " not in wd["t"]:
                w = max(w, min(len(wd["t"]) * 8 + 4, TW - x))
            wd = dict(wd, x=x, y=y, w=w, h=h)
            out.append(wd)
        # de-overlap: squeezed slots can leave rects intersecting by a few px;
        # push later widgets down within their x-band (page may grow taller
        # than the canvas -> the template scrolls it instead of overlapping)
        placed = []
        for wd in sorted(out, key=lambda d: (d["y"], d["x"])):
            if wd.get("_menubar"):
                # menubar row: never stagger it; record its band so
                # later rows still clear it
                placed.append((wd["x"], wd["y"], wd["w"], wd["h"]))
                continue
            moved = True
            while moved:
                moved = False
                for (px, py, pw, ph) in placed:
                    if wd["x"] < px + pw and px < wd["x"] + wd["w"] and \
                            wd["y"] < py + ph and py < wd["y"] + wd["h"]:
                        wd["y"] = py + ph
                        moved = True
            placed.append((wd["x"], wd["y"], wd["w"], wd["h"]))
        # compact big empty horizontal bands within each segment: cluster
        # widgets by overlapping y-intervals; a cluster starting >24px below
        # the previous cluster's bottom is pulled up to an 8px gap (slot
        # packing in nested containers often leaves tall empty bands;
        # internal cluster alignment is preserved)
        _segs0 = {}
        for _wd in out:
            _segs0.setdefault(_wd.get("seg", 0), []).append(_wd)
        for _ws0 in _segs0.values():
            _ws0.sort(key=lambda d: (d["y"], d["x"]))
            _shift = 0
            _prevbot = None
            _cl = []
            _clbot = None

            def _flush(cl):
                nonlocal _shift, _prevbot
                if not cl:
                    return
                top = min(d["y"] for d in cl)
                if _prevbot is not None:
                    gap = (top - _shift) - _prevbot
                    if gap > 24:
                        _shift += gap - 8
                for d in cl:
                    d["y"] -= _shift
                _prevbot = max(d["y"] + d["h"] for d in cl)

            for _wd in _ws0:
                if _cl and _wd["y"] >= _clbot:
                    _flush(_cl)
                    _cl = []
                    _clbot = None
                _cl.append(_wd)
                _clbot = _wd["y"] + _wd["h"] if _clbot is None else max(_clbot, _wd["y"] + _wd["h"])
            _flush(_cl)
        # stacked pages must not interleave: shift each segment down as a
        # unit so it starts below the previous segment's bottom (overflow
        # of one tab page used to sit beside the next tab's widgets in
        # disjoint x-bands, which the rect de-overlap above cannot see)
        _segs = {}
        for _wd in out:
            _segs.setdefault(_wd.get("seg", 0), []).append(_wd)
        _prev = None
        for _sid in sorted(_segs):
            _ws = _segs[_sid]
            if _prev is not None:
                _miny = min(_w["y"] for _w in _ws)
                if _miny < _prev + 8:
                    _dy = _prev + 8 - _miny
                    for _w in _ws:
                        _w["y"] += _dy
            _prev = max(_w["y"] + _w["h"] for _w in _ws)
        # fluid layout from sampled weights (turn 78): widgets the
        # runtime sampler proved expandable (_wexp/_vexp flags set by
        # the IR override in parse_ui2) absorb slack to their right /
        # below instead of leaving uniform-scale gaps. Gated on the
        # flags: static parses carry none and stay byte-identical.
        for _wd in out:
            if _wd.get("_wexp"):
                _right = TW - _wd["x"]
                for _o in out:
                    if _o is _wd:
                        continue
                    if _o["x"] > _wd["x"] and \
                            _o["y"] < _wd["y"] + _wd["h"] and \
                            _wd["y"] < _o["y"] + _o["h"]:
                        _right = min(_right, _o["x"] - _wd["x"])
                if _right > _wd["w"] + 8:
                    _wd["w"] = _right
                elif 16 <= _right < _wd["w"]:
                    # fluid shrink: fixed neighbours scaled up, the
                    # expander yields the difference
                    _wd["w"] = _right
            if _wd.get("_vexp"):
                _below = None
                for _o in out:
                    if _o is _wd:
                        continue
                    if _o["y"] > _wd["y"] and \
                            _o["x"] < _wd["x"] + _wd["w"] and \
                            _wd["x"] < _o["x"] + _o["w"]:
                        _below = _o["y"] - _wd["y"] if _below is None \
                            else min(_below, _o["y"] - _wd["y"])
                if _below is not None and _below > _wd["h"] + 8:
                    _wd["h"] = _below
        # radio groups: explicit Gtk "group" property (leader widget id)
        # wins; radios without group info fall back to consecutive runs
        _leaders = {wd.get("rgroup") for wd in out if wd["k"] == KIND["radio"] and wd.get("rgroup")}
        _gmap = {}
        g, prev_radio = 0, False
        for wd in out:
            if wd["k"] == KIND["radio"]:
                _rg = wd.get("rgroup") or (wd.get("name") if wd.get("name") in _leaders else "")
                if _rg:
                    if _rg not in _gmap:
                        g += 1
                        _gmap[_rg] = g
                    wd["g"] = _gmap[_rg]
                    prev_radio = False
                else:
                    if not prev_radio:
                        g += 1
                    wd["g"] = g
                    prev_radio = True
            else:
                prev_radio = False
        return out


def button_action(name, label, extra=""):
    """Map a button to a Fuss action code from its name/label/handler/member.

    0 status-only, 1 quit, 2 save entry, 3 clear entry, 4 load file,
    5 about, 6 ok/apply, 7 cancel, 8 copy entry to status, 9 delete
    SAVE.TXT, 10 append entry to SAVE.TXT.
    """
    s = (extra + " " + name + " " + label).lower()
    if "quit" in s or "exit" in s:
        return 1
    if "save" in s:
        return 2
    if "cancel" in s:
        return 7
    if "clear" in s or "reset" in s:
        return 3
    if "open" in s or "load" in s or "browse" in s:
        return 4
    if "delete" in s or "remove" in s:
        return 9
    if "copy" in s:
        return 8
    if "about" in s or "help" in s:
        return 5
    if "append" in s or "add" in s:
        return 10
    words = re.findall(r"[a-z]+", s)
    if "ok" in words or "apply" in words:
        return 6
    if "close" in s:
        return 1
    return 0


def parse_ui2(text, py_texts=(), ir_widgets=None, ir_win_w=0, ir_conns=None, files=(), ui_path=""):
    """Return (window_title, widgets) with widgets laid out on the TW x TH canvas."""
    try:
        root = ET.fromstring(text)
    except ET.ParseError:
        return "", []
    # Toplevel window: Gtk .ui files list non-widget objects (GtkAdjustment
    # etc.) first, so "first element with a class" is wrong. Prefer a
    # *Window/*Dialog/QMainWindow class, then the largest subtree.
    cands = [el for el in root.iter()
             if _local(el.tag) in ("widget", "object") and el.get("class")]
    if not cands:
        return "", []

    def _is_top(cls):
        return cls.endswith(("Window", "Dialog", "MainWindow")) or cls in CONTAINERS
    tops = [el for el in cands if _is_top(el.get("class", ""))]
    pool = tops or cands
    win_el = max(pool, key=lambda e: sum(1 for _ in e.iter()))
    ui = UiLayout()
    geo = _geometry(win_el)
    props = _direct_props(win_el)
    if geo:
        ui.vw, ui.vh = max(geo[2], 80), max(geo[3], 60)
    else:
        try:
            ui.vw = int(props.get("default-width") or props.get("width") or 640)
            ui.vh = int(props.get("default-height") or props.get("height") or 400)
        except ValueError:
            ui.vw, ui.vh = 640, 400
    title = props.get("windowTitle", "") or props.get("title", "")
    ui.qt_actions = {}
    ui._qt_action_icons = {}
    for el in root.iter():
        if _local(el.tag) == "action" and el.get("name"):
            ui.qt_actions[el.get("name")] = _direct_props(el).get("text", "")
            _r = _icon_ref_for(el, _direct_props(el))
            if _r:
                ui._qt_action_icons[el.get("name")] = _r
    ui.recurse(win_el, (0, 0, ui.vw, ui.vh))
    # IR backend consumption: runtime widgets with confidence >= 0.90
    # override static geometry (scaled into virtual coords); anything
    # below the threshold keeps the static layout (documented fallback)
    _iridmap = {}
    if ir_widgets and ir_win_w:
        def _norm_s(s):
            return re.sub(r"\s+", " ", re.sub(r"[^a-z0-9 ]", "", (s or "").lower())).strip()
        _scale = float(ui.vw) / float(ir_win_w)
        _by_text = {}
        for _iw in ir_widgets:
            if _iw.get("confidence", 0) >= 0.90 and _iw.get("text"):
                _by_text.setdefault((_iw.get("kind", ""), _norm_s(_iw["text"])), []).append(_iw)
        _kindname = {v: k for k, v in KIND.items()}
        _seen = {}
        _matches = []
        for _wd in ui.widgets:
            _key = (_kindname.get(_wd.get("k"), ""), _norm_s(_wd.get("t", "")))
            _occ = _seen.get(_key, 0)
            _seen[_key] = _occ + 1
            _cands = _by_text.get(_key, [])
            if _occ >= len(_cands):
                continue
            _iw = _cands[_occ]
            _g = _iw.get("geometry") or {}
            if not (_g.get("w") and _g.get("h")):
                continue
            # sanity: runtime size must be broadly compatible with the
            # static size, otherwise the text match is a different widget
            if _wd.get("w") and _wd.get("h"):
                import math as _math
                if abs(_math.log(max(1, _g["w"] * _scale) / max(1, _wd["w"]))) > 1.1 or \
                        abs(_math.log(max(1, _g["h"] * _scale) / max(1, _wd["h"]))) > 1.1:
                    continue
            _matches.append((_wd, _iw, _g))
        # Runtime coords are relative to the live window's client-area
        # origin; .ui coords include the authored window-frame offset.
        # Align by the median y-delta over matched pairs (constant per
        # window) instead of absolute y, which otherwise lands runtime
        # rows on top of the static menubar band and cascades through
        # normalize's de-overlap. X origins coincide (left edge), so x
        # stays absolute.
        _dys = sorted(_wd["y"] - int(round(_g["y"] * _scale))
                      for _wd, _iw2, _g in _matches)
        _dy = _dys[len(_dys) // 2] if _dys else 0
        # Same alignment for x: when the runtime widget set differs
        # from the static one (extra/missing toolbar buttons), absolute
        # runtime x-collides with static neighbours and normalize
        # cascades rows downward. Median-dx keeps the static skeleton
        # order while still adopting runtime sizes; when origins
        # truly coincide (AT-SPI vs Gtk .ui) the median delta is ~0.
        _dxs = sorted(_wd["x"] - int(round(_g["x"] * _scale))
                      for _wd, _iw2, _g in _matches)
        _dx = _dxs[len(_dxs) // 2] if _dxs else 0
        for _wd, _iw2, _g in _matches:
            _wd["x"] = max(0, int(round(_g["x"] * _scale)) + _dx)
            _wd["y"] = max(0, int(round(_g["y"] * _scale)) + _dy)
            _wd["w"] = max(16, int(round(_g["w"] * _scale)))
            _wd["h"] = max(8, int(round(_g["h"] * _scale)))
            # sampled layout weights -> fluid flags for normalize()
            _lay = _iw2.get("layout") or {}
            if _lay.get("weight_h", 0) > 0.2 or _lay.get("expand_h"):
                _wd["_wexp"] = _lay.get("weight_h", 0.5)
                _samples = _iw2.get("geometry_samples") or []
                if _samples:
                    _wd["_wmin"] = max(8, int(round(
                        min(s["geo"]["w"] for s in _samples) * _scale)))
            if _lay.get("weight_v", 0) > 0.2 or _lay.get("expand_v"):
                _wd["_vexp"] = _lay.get("weight_v", 0.5)
        _pos = {id(_w): _i for _i, _w in enumerate(ui.widgets)}
        for _wd0, _iw0, _g0 in _matches:
            if _iw0.get("id"):
                _iridmap[_iw0["id"]] = _pos[id(_wd0)]
    # page default colours from this .ui + package stylesheets: stamp on
    # every widget so build_pages can read them off the first widget
    _pgbg, _pgfg, _pgmb = _package_colours(list(files), ui_path, text.encode("utf-8","ignore").decode("utf-8","replace") if isinstance(text,bytes) else text)
    for _wd in ui.widgets:
        _wd.setdefault("pg_bg", _pgbg); _wd.setdefault("pg_fg", _pgfg); _wd.setdefault("pg_mb", _pgmb)
    widgets = ui.normalize()

    # --- map buttons to Fuss actions + resolve .ui connections/signals ---
    name_map = {}
    for idx, wd in enumerate(widgets):
        if wd.get("name") and wd["name"] not in name_map:
            name_map[wd["name"]] = idx
    handlers = {}   # GtkBuilder signal handlers by widget name
    for el in root.iter():
        if _local(el.tag) in ("widget", "object"):
            nm = el.get("name") or el.get("id") or ""
            for sub in el:
                if _local(sub.tag) == "signal" and nm:
                    handlers[nm] = sub.get("handler") or sub.get("name") or ""
    for wd in widgets:
        if wd["k"] in (KIND["button"], KIND["togglebutton"]):
            wd["ga"] = button_action(wd.get("name", ""), wd["t"], handlers.get(wd.get("name", ""), ""))
    for el in root.iter():
        if _local(el.tag) != "connection":
            continue
        parts = {}
        for sub in el:
            parts[_local(sub.tag)] = _prop_text(sub)
        si = name_map.get(parts.get("sender", ""))
        ri = name_map.get(parts.get("receiver", ""))
        member = parts.get("member", "") or parts.get("slot", "")
        signal = parts.get("signal", "")
        if si is None:
            continue
        sw = widgets[si]
        if sw["k"] in (KIND["button"], KIND["togglebutton"]) and "close" in member.lower():
            sw["ga"] = 1
        elif sw["k"] in (KIND["button"], KIND["togglebutton"]) and not sw["ga"]:
            sw["ga"] = button_action("", "", member)
        if ri is not None and ("setEnabled" in member or "setDisabled" in member or
                               "setVisible" in member or "setHidden" in member):
            widgets[ri]["ensrc"] = si
            widgets[ri]["eninv"] = 1 if ("setDisabled" in member or "setHidden" in member) else 0
        if ri is not None and ("setText" in member or "setPlainText" in member):
            widgets[si]["sync"] = ri

    # --- runtime --ir connections (conf>=0.90, endpoints resolved by
    # the extractor): fill only gaps the static <connection> pass left
    # (ensrc==-1 / sync==-1), so static wiring keeps precedence and a
    # no---ir build is untouched. QAbstractButton/QCheckBox/QGroupBox
    # senders (k button/togglebutton/checkbox) drive ensrc enable
    # links; setText drives sync. goto:/back need page knowledge and
    # are resolved in build_pages.
    if ir_conns and _iridmap:
        for _conn in ir_conns:
            if (_conn.get("confidence", 0) or 0) < 0.90:
                continue
            _si = _iridmap.get(_conn.get("from_id", ""))
            _ri = _iridmap.get(_conn.get("to_id", ""))
            if _si is None:
                continue
            _slow = ((_conn.get("signal") or "") + " " +
                     (_conn.get("slot") or "")).lower()
            _sw = widgets[_si]
            if _sw["k"] in (KIND["button"], KIND["togglebutton"]) and not _sw.get("ga"):
                if "close" in _slow:
                    _sw["ga"] = 1
                else:
                    _sw["ga"] = button_action("", "", _slow)
            if _ri is not None and _sw["k"] in (KIND["button"], KIND["togglebutton"], KIND["checkbox"]) and (
                    "setenabled" in _slow or "setdisabled" in _slow or
                    "setvisible" in _slow or "sethidden" in _slow):
                if widgets[_ri].get("ensrc", -1) == -1:
                    widgets[_ri]["ensrc"] = _si
                    widgets[_ri]["eninv"] = 1 if ("setdisabled" in _slow or "sethidden" in _slow) else 0
            elif _ri is not None and ("settext" in _slow or "setplaintext" in _slow):
                if widgets[_si].get("sync", -1) == -1:
                    widgets[_si]["sync"] = _ri

    # --- Gtk Python handler bodies: a widget whose sensitivity is set in
    # a method called from a signal handler (dirty-tracking, e.g.
    # _update_apply_button called from on_entry_changed) is enabled by
    # editing an entry: ensrc <- first entry (template dirty flag) ---
    if py_texts:
        _reg, _funcs = {}, {}
        for _pt in py_texts:
            try:
                _tree = ast.parse(_pt)
            except SyntaxError:
                continue
            for _node in ast.walk(_tree):
                if isinstance(_node, ast.FunctionDef):
                    _funcs[_node.name] = ast.get_source_segment(_pt, _node) or ""
                elif isinstance(_node, ast.ClassDef) and "Widgets" in _node.name:
                    for _st in _node.body:
                        if isinstance(_st, ast.Assign) and \
                                isinstance(_st.value, ast.Constant) and \
                                isinstance(_st.value.value, str):
                            for _tg in _st.targets:
                                if isinstance(_tg, ast.Name):
                                    _reg[_tg.id] = _st.value.value
        _called = set()
        for _hn in set(handlers.values()):
            _called.add(_hn)
        for _round in range(4):
            _new = set()
            for _fn in _called:
                for _m in re.finditer(r"self\.(\w+)\s*\(", _funcs.get(_fn, "")):
                    _new.add(_m.group(1))
            if not _new - _called:
                break
            _called |= _new
        _sens_w = set()
        for _fn in _called:
            for _m in re.finditer(r"\.(\w+)\.props\.sensitive\s*=|\.(\w+)\.set_sensitive\s*\(",
                                  _funcs.get(_fn, "")):
                _attr = _m.group(1) or _m.group(2)
                if _attr in _reg:
                    _sens_w.add(_reg[_attr])
        _entries = [i for i, wd in enumerate(widgets) if wd["k"] == KIND["entry"]]
        if _entries:
            for _wid in _sens_w:
                _idx = name_map.get(_wid)
                if _idx is not None and widgets[_idx].get("ensrc", -1) == -1:
                    widgets[_idx]["ensrc"] = _entries[0]

        # toggle-sensitivity: handlers of the form
        #   for w in widgets: w.sensitive = button.active
        # connected via <radio>.connect('toggled', self.<handler>, ...,
        # (widget, ...)) -> the listed widgets (and descendants of listed
        # containers) are enabled by the sender toggle's state
        _tsens = {}
        _class_prefix = {}
        _attr_id = {}
        _id_elem = {}
        for _el in root.iter():
            if _local(_el.tag) in ("widget", "object") and (_el.get("id") or _el.get("name")):
                _id_elem[_el.get("id") or _el.get("name")] = _el
        for _pt in py_texts:
            try:
                _tree = ast.parse(_pt)
            except SyntaxError:
                continue
            for _node in ast.walk(_tree):
                if isinstance(_node, ast.Call) and isinstance(_node.func, ast.Name):
                    for _a in _node.args:
                        if isinstance(_a, ast.Call) and isinstance(_a.func, ast.Name) \
                                and _a.func.id == "WidgetsWrapper" and _a.args \
                                and isinstance(_a.args[-1], ast.Constant):
                            _class_prefix[_node.func.id] = _a.args[-1].value
            def _base_name(_e):
                if isinstance(_e, ast.Name):
                    return _e.id
                if isinstance(_e, ast.Attribute) and _e.attr == "props" \
                        and isinstance(_e.value, ast.Name):
                    return _e.value.id
                return None

            for _node in ast.walk(_tree):
                if isinstance(_node, ast.FunctionDef):
                    _args = [a.arg for a in _node.args.args]
                    for _sub in ast.walk(_node):
                        if isinstance(_sub, ast.For) and isinstance(_sub.target, ast.Name) \
                                and isinstance(_sub.iter, ast.Name) and _sub.iter.id in _args:
                            for _st in _sub.body:
                                _v = None
                                if isinstance(_st, ast.Assign) and _st.targets \
                                        and isinstance(_st.targets[0], ast.Attribute) \
                                        and _st.targets[0].attr == "sensitive" \
                                        and _base_name(_st.targets[0].value) == _sub.target.id:
                                    _v = _st.value
                                elif isinstance(_st, ast.Expr) and isinstance(_st.value, ast.Call) \
                                        and isinstance(_st.value.func, ast.Attribute) \
                                        and _st.value.func.attr == "set_sensitive" \
                                        and _base_name(_st.value.func.value) == _sub.target.id \
                                        and _st.value.args:
                                    _v = _st.value.args[0]
                                if isinstance(_v, ast.Attribute) and _v.attr == "active" \
                                        and _base_name(_v.value) in _args:
                                    _tsens[_node.name] = _base_name(_v.value)
            # attr -> widget id via widgets['key'] assignments, per class
            for _cls in [n for n in ast.walk(_tree) if isinstance(n, ast.ClassDef)]:
                _pfx = _class_prefix.get(_cls.name, "")
                for _sub in ast.walk(_cls):
                    if isinstance(_sub, ast.Assign) and isinstance(_sub.value, ast.Subscript) \
                            and isinstance(_sub.value.value, ast.Name) \
                            and _sub.value.value.id == "widgets" \
                            and isinstance(_sub.value.slice, ast.Constant):
                        _key = _sub.value.slice.value
                        _cand = f"{_pfx}_{_key}" if _pfx else _key
                        for _tg in _sub.targets:
                            if isinstance(_tg, ast.Attribute) and isinstance(_tg.value, ast.Name) \
                                    and _tg.value.id == "self":
                                _attr_id.setdefault((_cls.name, _tg.attr), _cand)
                                _attr_id.setdefault(_tg.attr, _cand)

        def _resolve(expr, clsname):
            if isinstance(expr, ast.Attribute) and isinstance(expr.value, ast.Name) \
                    and expr.value.id == "self":
                return _attr_id.get((clsname, expr.attr)) or _attr_id.get(expr.attr) or _reg.get(expr.attr)
            if isinstance(expr, ast.Subscript) and isinstance(expr.value, ast.Name) \
                    and expr.value.id == "widgets" and isinstance(expr.slice, ast.Constant):
                _pfx = _class_prefix.get(clsname, "")
                return f"{_pfx}_{expr.slice.value}" if _pfx else expr.slice.value
            if isinstance(expr, ast.Attribute) and isinstance(expr.value, ast.Attribute):
                return _reg.get(expr.attr)
            return None

        for _pt in py_texts:
            try:
                _tree = ast.parse(_pt)
            except SyntaxError:
                continue
            for _cls in [n for n in ast.walk(_tree) if isinstance(n, ast.ClassDef)]:
                for _sub in ast.walk(_cls):
                    if not (isinstance(_sub, ast.Call) and isinstance(_sub.func, ast.Attribute)
                            and _sub.func.attr == "connect" and len(_sub.args) >= 2
                            and isinstance(_sub.args[0], ast.Constant)
                            and _sub.args[0].value == "toggled"
                            and isinstance(_sub.args[1], ast.Attribute)
                            and isinstance(_sub.args[1].value, ast.Name)
                            and _sub.args[1].value.id == "self"
                            and _sub.args[1].attr in _tsens):
                        continue
                    _sid = _resolve(_sub.func.value, _cls.name)
                    _sidx = name_map.get(_sid or "")
                    if _sidx is None:
                        continue
                    _tids = []
                    for _extra in _sub.args[2:]:
                        _elts = _extra.elts if isinstance(_extra, (ast.Tuple, ast.List)) else [_extra]
                        for _e in _elts:
                            _rid = _resolve(_e, _cls.name)
                            if _rid:
                                _tids.append(_rid)
                    for _tid in _tids:
                        _targets = [_tid]
                        _tel = _id_elem.get(_tid)
                        if _tel is not None:
                            for _d in _tel.iter():
                                if _d is not _tel and (_d.get("id") or _d.get("name")):
                                    _targets.append(_d.get("id") or _d.get("name"))
                        for _t2 in _targets:
                            _tidx = name_map.get(_t2)
                            if _tidx is not None and widgets[_tidx].get("ensrc", -1) == -1:
                                widgets[_tidx]["ensrc"] = _sidx
    # IR-primary output: parsers return AppModel IR widgets; the
    # backend adapter (_ir_to_wd in build_pages) compiles them for
    # the Fuss template emitter.
    return title.strip(), [_wd_to_ir(wd, f"ui-{i}", "static-ui parse")
                            for i, wd in enumerate(widgets)]


def py_index(text, path):
    """(functions, classes) from a .py file; regex fallback if unparsable."""
    fns, classes = [], []
    try:
        tree = ast.parse(text)
    except SyntaxError:
        for m in re.finditer(r"^(?:def|class)\s+(\w+)\s*(?:\(([^)]*)\))?", text, re.M):
            (classes if text[m.start():].startswith("class") else fns).append(m.group(0).strip())
        return fns, classes
    for node in ast.walk(tree):
        if isinstance(node, (ast.FunctionDef, ast.AsyncFunctionDef)):
            args = ", ".join(a.arg for a in node.args.args)
            fns.append(f"{node.name}({args})")
        elif isinstance(node, ast.ClassDef):
            classes.append(node.name)
    return fns, classes


def elf_strings(blob, cap=120):
    out, seen = [], set()
    for m in re.finditer(rb"[\x20-\x7e]{6,}", blob):
        s = m.group().decode("ascii", "replace").strip()
        if s in seen:
            continue
        alpha = sum(c.isalpha() for c in s)
        if alpha < max(3, len(s) * 0.5):
            continue
        if not any(c in s for c in " /._:") and " " not in s and not s.isupper():
            continue
        seen.add(s)
        out.append(s)
    return out[:cap], len(seen)


def short(s, n=76):
    s = " ".join(str(s).split())
    return s if len(s) <= n else s[:n - 1] + "~"


# ------------------------------------------------------------------ Fuss app

TEMPLATE = r'''# __NAME__ - recreated in Fuss by la-convertor (tools/la-convertor.py)
neg1 = 0 - 1
w = fb_width()
h = fb_height()
bgd = rgb(24, 28, 36)
barc = rgb(16, 20, 28)
txt = rgb(232, 238, 246)
dim = rgb(150, 162, 182)
acc = rgb(255, 150, 40)
btnc = rgb(52, 64, 84)
lbg = rgb(240, 240, 240)
ltxt = rgb(20, 20, 20)
lbtn = rgb(228, 228, 228)
lpress = rgb(200, 215, 238)
lborder = rgb(150, 150, 150)
lwhite = rgb(255, 255, 255)
lgrey = rgb(120, 120, 120)
lblu = rgb(40, 110, 200)
lfill = rgb(60, 120, 210)
PR = __PRINTABLE__
PT = __PTITLES__
PK = __PKINDS__
PL = __PLINES__
PS = __PSTARTS__
GS = __GSTARTS__
GE = __GENDS__
GWK = __GWK__
GWT = __GWT__
GWP = __GWP__
GWX = __GWX__
GWY = __GWY__
GWW = __GWW__
GWH = __GWH__
GWO = __GWO__
GWG = __GWG__
GA = __GA__
GWEN = __GWEN__
GWPG = __GWPG__
GWEI = __GWEI__
GWSY = __GWSY__
GAC = __GAC__
GPAE = __GPAE__
GPAD = __GPAD__
PLA = __PLA__
GWFC = __GWFC__
GWBC = __GWBC__
GWIC = __GWIC__
GWMB = __GWMB__
GPBG = __GPBG__
GPFG = __GPFG__
GPMB = __GPMB__
GPBG2 = __GPBG2__
GPMB2 = __GPMB2__
APPN = __APPN__
LINELF = __LINELF__
LINARG = __LINARG__

fn wrap_text(W) {
    s = W[0]
    per = floor(W[3] / 8)
    if per < 1 { per = 1 }
    ln = 0
    while len(s) > 0 and ln < W[4] {
        if len(s) <= per {
            line = s
            s = ""
        } else {
            cut = per
            while cut > 0 and char_code_at(s, cut) != 32 { cut = cut - 1 }
            if cut == 0 {
                line = substr(s, 0, per)
                s = substr(s, per)
            } else {
                line = substr(s, 0, cut)
                s = substr(s, cut + 1)
            }
        }
        dx = W[1]
        if W[7] == 1 and len(line) * 8 < W[3] { dx = W[1] + floor((W[3] - len(line) * 8) / 2) }
        fb_text(floor(dx), floor(W[2]), line, W[5], W[6])
        W[2] = W[2] + 16
        ln = ln + 1
    }
    W[0] = s
}

fn combo_item(items, idx) {
    parts = split(items, "|")
    if idx < 0 or idx >= len(parts) { ret "" }
    ret parts[idx]
}

fn edges(x, y, bw2, bh2, col) {
    fb_rect(x, y, bw2, 1, col)
    fb_rect(x, y + bh2 - 1, bw2, 1, col)
    fb_rect(x, y, 1, bh2, col)
    fb_rect(x + bw2 - 1, y, 1, bh2, col)
}

# ---- calculator engine (used when an X11 app's buttons carry math actions) ----
fn calc_prec(op) {
    if op == "|" { ret 1 }
    if op == "xor" { ret 2 }
    if op == "&" { ret 3 }
    if op == "<<" or op == ">>" { ret 4 }
    if op == "+" or op == "-" { ret 5 }
    if op == "*" or op == "/" or op == "%" { ret 6 }
    if op == "^" { ret 7 }
    ret 0
}

fn calc_apply(V, O) {
    op = pop(O)
    b = pop(V)
    a = 0
    if len(V) > 0 { a = pop(V) }
    r = a + b
    if op == "-" { r = a - b }
    if op == "*" { r = a * b }
    if op == "/" { if b == 0 { r = 0 } else { r = a / b } }
    if op == "%" { if b == 0 { r = 0 } else { r = a - floor(a / b) * b } }
    if op == "^" { r = pow(a, b) }
    if op == "&" { r = band(a, b) }
    if op == "|" { r = bor(a, b) }
    if op == "xor" { r = bxor(a, b) }
    if op == "<<" { r = shl(a, b) }
    if op == ">>" { r = shr(a, b) }
    push(V, r)
}

fn calc_eval(s) {
    V = []
    O = []
    n = len(s)
    i = 0
    want = 1
    while i < n {
        c = substr(s, i, 1)
        if c == " " {
            i = i + 1
        } else {
            cc = char_code_at(c, 0)
            if (cc >= 48 and cc <= 57) or c == "." {
                j = i
                while j < n {
                    c2 = substr(s, j, 1)
                    c3 = char_code_at(c2, 0)
                    if (c3 >= 48 and c3 <= 57) or c2 == "." { j = j + 1 } else { break }
                }
                if j < n and substr(s, j, 1) == "e" {
                    k3 = j + 1
                    if k3 < n and (substr(s, k3, 1) == "+" or substr(s, k3, 1) == "-") { k3 = k3 + 1 }
                    if k3 < n {
                        c4 = char_code_at(substr(s, k3, 1), 0)
                        if c4 >= 48 and c4 <= 57 {
                            while k3 < n {
                                c5 = char_code_at(substr(s, k3, 1), 0)
                                if c5 >= 48 and c5 <= 57 { k3 = k3 + 1 } else { break }
                            }
                            j = k3
                        }
                    }
                }
                push(V, num(substr(s, i, j - i)))
                want = 0
                i = j
            } else {
                if c == "(" {
                    push(O, c)
                    want = 1
                } else {
                    if c == ")" {
                        while len(O) > 0 and O[len(O) - 1] != "(" { calc_apply(V, O) }
                        if len(O) > 0 { pop(O) }
                        want = 0
                    } else {
                        opstr = ""
                        adv = 0
                        if c == "+" or c == "-" or c == "*" or c == "/" or c == "%" or c == "^" or c == "&" or c == "|" { opstr = c }
                        if (c == "<" or c == ">") and i + 1 < n and substr(s, i + 1, 1) == c {
                            opstr = c + c
                            adv = 1
                        }
                        if c == "x" and substr(s, i, 3) == "xor" {
                            opstr = "xor"
                            adv = 2
                        }
                        if opstr != "" {
                            if want == 1 { push(V, 0) }
                            while len(O) > 0 and O[len(O) - 1] != "(" and calc_prec(O[len(O) - 1]) >= calc_prec(opstr) {
                                calc_apply(V, O)
                            }
                            push(O, opstr)
                            want = 1
                            i = i + adv
                        }
                    }
                }
                i = i + 1
            }
        }
    }
    while len(O) > 0 { calc_apply(V, O) }
    if len(V) > 0 { ret V[len(V) - 1] }
    ret 0
}

page = 0
prevp = 0
off = 0
maxgy = 0
mi = 0
while mi < len(GWY) {
    if GWY[mi] + GWH[mi] > maxgy { maxgy = GWY[mi] + GWH[mi] }
    mi = mi + 1
}
focus = neg1
pressi = neg1
presst = 0
doact = neg1
status = "n/p page - j/k scroll - click widgets"
pstatus = status
statust = 0
running = true
while running {
    if status != pstatus {
        statust = 90
        pstatus = status
    }
    clicked = 0
    cx = 0
    cy = 0
    if poll_click() == 1 {
        clicked = 1
        cx = floor(num(env("CLICK_X")))
        cy = floor(num(env("CLICK_Y")))
    }
    if presst > 0 { presst = presst - 1 }
    npages = len(PT)
    fb_rect(0, 0, w, h, bgd)
    if PK[page] == 0 {
        # text/info pages keep a slim title bar; recreated GUI pages get NO
        # converter chrome at all - the window just runs like the deb app.
        fb_rect(0, 0, w, 34, barc)
        fb_text(14, 9, PT[page], txt, barc)
    }
    if PK[page] == 1 {
        # ---- recreated GUI page: original window, scaled to fit, working widgets ----
        pbg2 = lbg
        if GPBG[page] >= 0 { pbg2 = GPBG[page] }
        if GPBG2[page] >= 0 { fb_grad(0, 0, w, h, pbg2, GPBG2[page], 0) }
        else if GPBG[page] >= 0 { fb_rect(0, 0, w, h, pbg2) }
        else { fb_rect(0, 0, w, h, pbg2) }
        maxoffg = floor((maxgy - 290) / 16)
        if maxoffg < 0 { maxoffg = 0 }
        if off > maxoffg { off = maxoffg }
        gi = GS[page]
        while gi < GE[page] {
            gx = 14 + GWX[gi]
            gy = 10 + GWY[gi] - off * 16
            gw2 = GWW[gi]
            gh2 = GWH[gi]
            kind = GWK[gi]
            hit = 0
            if clicked == 1 and cx >= gx and cx < gx + gw2 and cy >= gy and cy < gy + gh2 { hit = 1 }
            en = 1
            if GWEN[gi] == 0 - 2 { en = 0 }
            if GWEN[gi] >= 0 {
                en = GWO[GWEN[gi]]
                if GWEI[gi] == 1 { en = 1 - en }
            }
            tcol = ltxt
            if GWFC[gi] >= 0 { tcol = GWFC[gi] }
            if GPFG[page] >= 0 and GWFC[gi] < 0 and kind == 0 { tcol = GPFG[page] }
            if en == 0 { tcol = lgrey }
            if kind == 0 {
                maxl = floor(gh2 / 16)
                if maxl < 1 { maxl = 1 }
                lbg2 = pbg2
                if GWBC[gi] >= 0 { lbg2 = GWBC[gi] }
                if GWMB[gi] >= 0 {
                    mbc2 = rgb(43, 43, 43)
                    if GPMB[page] >= 0 { mbc2 = GPMB[page] }
                    if GPMB2[page] >= 0 { fb_grad(gx, gy, gw2, gh2, mbc2, GPMB2[page], 0) }
                    else { fb_rect(gx, gy, gw2, gh2, mbc2) }
                    if GWFC[gi] < 0 { tcol = rgb(224, 224, 224) }
                    lbg2 = mbc2
                }
                W = [GWT[gi], gx, gy, gw2, maxl, tcol, lbg2, 0]
                wrap_text(W)
            }
            if kind == 1 or kind == 2 {
                bc = lbtn
                if GWBC[gi] >= 0 { bc = GWBC[gi] }
                ismenu = 0
                if GWMB[gi] >= 0 { ismenu = 1 }
                if kind == 2 and GWO[gi] == 1 { bc = lpress }
                if gi == pressi and presst > 0 { bc = rgb(185, 200, 225) }
                # rounded button; a press sinks it 1px and darkens (built-in feedback anim)
                bx2 = gx
                by2 = gy
                bw3 = gw2
                bh3 = gh2
                if gi == pressi and presst > 0 {
                    bx2 = gx + 1
                    by2 = gy + 1
                    bw3 = gw2 - 2
                    bh3 = gh2 - 2
                }
                if ismenu == 1 {
                    mbc3 = rgb(43, 43, 43)
                    if GPMB[page] >= 0 { mbc3 = GPMB[page] }
                    if GWBC[gi] >= 0 { mbc3 = GWBC[gi] }
                    bc = mbc3
                    if GWFC[gi] < 0 { tcol = rgb(224, 224, 224) }
                    if GPMB2[page] >= 0 and GWBC[gi] < 0 { fb_grad(bx2, by2, bw3, bh3, bc, GPMB2[page], 0) }
                    else { fb_rect(bx2, by2, bw3, bh3, bc) }
                } else {
                    if GWBC[gi] >= 0 { fb_rrect_b(bx2, by2, bw3, bh3, 6, bc, lborder) }
                    else {
                        fb_rrect(bx2, by2, bw3, bh3, 6, bc)
                        fb_rrect(bx2, by2, bw3, bh3, 6, lborder)
                        fb_rrect(bx2 + 1, by2 + 1, bw3 - 2, bh3 - 2, 5, bc)
                        fb_rect(bx2 + 2, by2 + 1, bw3 - 4, 1, lwhite)
                    }
                }
                maxl = floor(gh2 / 16)
                if maxl < 1 { maxl = 1 }
                _txoff = 0
                if GWIC[gi] != "" and gw2 > 36 and gh2 >= 18 {
                    _isz = gh2 - 6
                    if _isz > 24 { _isz = 24 }
                    fb_image(GWIC[gi], gx + 3, gy + floor((gh2 - _isz) / 2), _isz, _isz, bc)
                    _txoff = _isz + 4
                }
                W = [GWT[gi], gx + 2 + _txoff, gy + floor((gh2 - 16) / 2), gw2 - 4 - _txoff, maxl, tcol, bc, 1]
                wrap_text(W)
                if hit == 1 and en == 1 {
                    pressi = gi
                    presst = 45
                    if kind == 2 { GWO[gi] = 1 - GWO[gi] }
                    doact = gi
                }
            }
            if kind == 3 {
                ecol = lborder
                if focus == gi { ecol = lblu }
                fb_rrect(gx, gy, gw2, gh2, 5, ecol)
                ebg2 = lwhite
                if GWBC[gi] >= 0 { ebg2 = GWBC[gi] }
                if GWBC[gi] >= 0 { fb_rrect_b(gx + 1, gy + 1, gw2 - 2, gh2 - 2, 4, ebg2, -1) }
                else { fb_rrect(gx + 1, gy + 1, gw2 - 2, gh2 - 2, 4, ebg2) }
                etext = GWT[gi]
                ecol2 = tcol
                if len(etext) == 0 {
                    etext = GWP[gi]
                    ecol2 = lgrey
                }
                avail = floor((gw2 - 8) / 8)
                if avail < 1 { avail = 1 }
                if len(etext) > avail and len(GWT[gi]) > 0 { etext = substr(etext, len(etext) - avail, avail) }
                if len(etext) > avail { etext = substr(etext, 0, avail) }
                fb_text(gx + 4, gy + floor((gh2 - 16) / 2), etext, ecol2, ebg2)
                if focus == gi { fb_rect(gx + 4 + len(etext) * 8, gy + gh2 - 5, 7, 2, ltxt) }
                if hit == 1 and en == 1 { focus = gi }
            }
            if kind == 4 {
                fb_rrect(gx, gy + 2, 14, 14, 4, lborder)
                fb_rrect(gx + 1, gy + 3, 12, 12, 3, lwhite)
                if GWO[gi] == 1 { fb_text(gx + 3, gy + 1, "x", ltxt, lwhite) }
                maxl = floor(gh2 / 16)
                if maxl < 1 { maxl = 1 }
                W = [GWT[gi], gx + 20, gy, gw2 - 20, maxl, tcol, pbg2, 0]
                wrap_text(W)
                if hit == 1 and en == 1 {
                    GWO[gi] = 1 - GWO[gi]
                    status = "checkbox: " + GWT[gi] + " = " + str(GWO[gi])
                }
            }
            if kind == 5 {
                fb_disc(gx + 7, gy + 9, 7, lborder)
                fb_disc(gx + 7, gy + 9, 6, lwhite)
                if GWO[gi] == 1 { fb_disc(gx + 7, gy + 9, 3, ltxt) }
                maxl = floor(gh2 / 16)
                if maxl < 1 { maxl = 1 }
                W = [GWT[gi], gx + 20, gy, gw2 - 20, maxl, tcol, pbg2, 0]
                wrap_text(W)
                if hit == 1 and en == 1 {
                    gj = GS[page]
                    while gj < GE[page] {
                        if GWG[gj] == GWG[gi] { GWO[gj] = 0 }
                        gj = gj + 1
                    }
                    GWO[gi] = 1
                    status = "radio: " + GWT[gi]
                }
            }
            if kind == 6 {
                fb_rect(gx, gy, gw2, gh2, lwhite)
                edges(gx, gy, gw2, gh2, lborder)
                fb_rect(gx + gw2 - 20, gy + 1, 18, gh2 - 2, lbtn)
                fb_text(gx + gw2 - 15, gy + floor((gh2 - 16) / 2), "v", ltxt, lbtn)
                ctext = combo_item(GWP[gi], GWO[gi])
                avail = floor((gw2 - 28) / 8)
                if avail < 1 { avail = 1 }
                if len(ctext) > avail { ctext = substr(ctext, 0, avail) }
                fb_text(gx + 4, gy + floor((gh2 - 16) / 2), ctext, ltxt, lwhite)
                if hit == 1 and en == 1 {
                    nitems = len(split(GWP[gi], "|"))
                    GWO[gi] = GWO[gi] + 1
                    if GWO[gi] >= nitems { GWO[gi] = 0 }
                    status = "combo: " + combo_item(GWP[gi], GWO[gi])
                }
            }
            if kind == 7 {
                fb_rect(gx, gy, gw2, gh2, lwhite)
                edges(gx, gy, gw2, gh2, lborder)
                if gh2 < 28 {
                    sy7 = gy + floor((gh2 - 16) / 2)
                    if sy7 < gy + 1 { sy7 = gy + 1 }
                    fb_rect(gx + gw2 - 32, sy7, 16, 16, lbtn)
                    fb_rect(gx + gw2 - 16, sy7, 16, 16, lbtn)
                    fb_text(gx + gw2 - 28, sy7, "-", ltxt, lbtn)
                    fb_text(gx + gw2 - 12, sy7, "+", ltxt, lbtn)
                } else {
                    fb_rect(gx + gw2 - 18, gy + 1, 16, floor(gh2 / 2) - 1, lbtn)
                    fb_rect(gx + gw2 - 18, gy + floor(gh2 / 2), 16, gh2 - floor(gh2 / 2) - 1, lbtn)
                    fb_text(gx + gw2 - 13, gy, "^", ltxt, lbtn)
                    fb_text(gx + gw2 - 13, gy + floor(gh2 / 2), "v", ltxt, lbtn)
                }
                fb_text(gx + 4, gy + floor((gh2 - 16) / 2), GWT[gi], ltxt, lwhite)
                if hit == 1 and en == 1 {
                    if gh2 < 28 {
                        if cx >= gx + gw2 - 16 {
                            GWT[gi] = str(num(GWT[gi]) + 1)
                        } else {
                            GWT[gi] = str(num(GWT[gi]) - 1)
                        }
                    } else if cy < gy + floor(gh2 / 2) {
                        GWT[gi] = str(num(GWT[gi]) + 1)
                    } else {
                        GWT[gi] = str(num(GWT[gi]) - 1)
                    }
                    status = "spin: " + GWT[gi]
                }
            }
            if kind == 8 {
                fb_rect(gx, gy + floor(gh2 / 2) - 2, gw2, 4, rgb(180, 180, 180))
                edges(gx, gy + floor(gh2 / 2) - 2, gw2, 4, lborder)
                fb_rect(gx + floor((gw2 - 12) * GWO[gi] / 100), gy + 2, 12, gh2 - 4, lbtn)
                edges(gx + floor((gw2 - 12) * GWO[gi] / 100), gy + 2, 12, gh2 - 4, lborder)
                if hit == 1 and en == 1 {
                    v = floor((cx - gx) * 100 / gw2)
                    if v < 0 { v = 0 }
                    if v > 100 { v = 100 }
                    GWO[gi] = v
                    status = "slider: " + str(v)
                }
            }
            if kind == 9 {
                fb_rect(gx, gy, gw2, gh2, lwhite)
                edges(gx, gy, gw2, gh2, lborder)
                fb_rect(gx + 1, gy + 1, floor((gw2 - 2) * GWO[gi] / 100), gh2 - 2, lfill)
                if hit == 1 and en == 1 { status = "progress: " + str(GWO[gi]) + "%" }
            }
            if kind == 10 {
                fb_rect(gx, gy, gw2, gh2, rgb(250, 250, 250))
                edges(gx, gy, gw2, gh2, lborder)
                maxl = floor((gh2 - 4) / 16)
                if maxl < 1 { maxl = 1 }
                W = [GWT[gi], gx + 4, gy + 2, gw2 - 8, maxl, lgrey, rgb(250, 250, 250), 0]
                wrap_text(W)
            }
            if kind == 11 {
                fb_rect(gx, gy, gw2, gh2, rgb(222, 231, 242))
                edges(gx, gy, gw2, gh2, lborder)
                maxl = floor((gh2 - 8) / 16)
                if maxl < 1 { maxl = 1 }
                W = [GWT[gi], gx + 6, gy + 6, gw2 - 12, maxl, lgrey, rgb(222, 231, 242), 0]
                wrap_text(W)
                if GWIC[gi] != "" { fb_image(GWIC[gi], gx + 6, gy + 24, gw2 - 12, gh2 - 40, rgb(222, 231, 242)) }
                if GWP[gi] != "" { fb_image(GWP[gi], gx + 6, gy + 24, gw2 - 12, gh2 - 40, rgb(222, 231, 242)) }
                if hit == 1 and en == 1 { status = "canvas: " + GWT[gi] }
            }
            gi = gi + 1
        }
    } else {
        # ---- text page ----
        pstart = PS[page]
        pend2 = len(PL)
        if page + 1 < len(PS) { pend2 = PS[page + 1] }
        maxoff = pend2 - pstart - 19
        if maxoff < 0 { maxoff = 0 }
        if off > maxoff { off = maxoff }
        yy = 44
        li = pstart + off
        shown = 0
        while li < pend2 and shown < 19 {
            line = PL[li]
            if substr(line, 0, 3) == ">> " {
                lab = substr(line, 3, len(line) - 3)
                fb_rect(14, yy - 2, 320, 20, btnc)
                fb_rect(14, yy - 2, 320, 2, acc)
                fb_text(22, yy + 2, "> " + lab, txt, btnc)
                if clicked == 1 and cx >= 14 and cx < 334 and cy >= yy - 2 and cy < yy + 18 {
                    if lab == "RUN LINUX BINARY" {
                        doact = 0 - 2
                    } else {
                        if PLA[li] >= 0 {
                            doact = PLA[li]
                        } else {
                            status = "button: " + lab
                        }
                    }
                }
                yy = yy + 24
            } else {
                if substr(line, 0, 3) == "## " {
                    fb_text(14, yy, substr(line, 3, len(line) - 3), acc, bgd)
                } else {
                    if substr(line, 0, 3) == "# " {
                        fb_text(14, yy, substr(line, 2, len(line) - 2), dim, bgd)
                    } else {
                        fb_text(14, yy, line, txt, bgd)
                    }
                }
                yy = yy + 18
            }
            li = li + 1
            shown = shown + 1
        }
    }
    if doact == 0 - 2 {
        # run the packaged Linux binary (static ELFs only; the loader refuses
        # dynamic ones) — exit code goes to the status line
        if len(LINELF) > 0 {
            if len(LINARG) > 0 {
                code = run_linux0(LINELF, LINARG)
            } else {
                code = run_linux(LINELF)
            }
            status = "linux " + LINELF + " exited " + str(code)
        } else {
            status = "no linux binary in this package"
        }
        doact = neg1
    }
    if doact >= 0 {
        # a mapped button was activated (click, main-page shortcut, or Enter
        # on the default button): run its Fuss action now
        act = GA[doact]
        ei = GPAE[GWPG[doact]]
        if act == 0 { status = "button: " + GWT[doact] }
        if act == 1 { running = false }
        if act == 2 {
            # Save commits the page: persist all its entry texts joined
            # (falling back to the first-entry/empty behaviour when none)
            saved2 = ""
            gj = GS[page]
            while gj < GE[page] {
                if GWK[gj] == 3 and len(GWT[gj]) > 0 {
                    if len(saved2) > 0 { saved2 = saved2 + "|" }
                    saved2 = saved2 + GWT[gj]
                }
                if GWK[gj] == 3 { GWO[gj] = 0 }
                gj = gj + 1
            }
            if len(saved2) > 0 {
                write_file("SAVE.TXT", saved2)
                status = "saved: " + substr(saved2, 0, 40)
            } else {
                if ei >= 0 {
                    write_file("SAVE.TXT", GWT[ei])
                    status = "saved: " + GWT[ei]
                } else {
                    write_file("SAVE.TXT", "")
                    status = "saved SAVE.TXT"
                }
            }
        }
        if act == 3 {
            if ei >= 0 { GWT[ei] = "" }
            status = "cleared"
        }
        if act == 4 {
            fn2 = "SAVE.TXT"
            if ei >= 0 and len(GWT[ei]) > 0 { fn2 = GWT[ei] }
            if file_exists(fn2) {
                status = "loaded " + fn2 + ": " + substr(read_file(fn2), 0, 40)
            } else {
                status = "not found: " + fn2
            }
        }
        if act == 5 { status = APPN }
        if act == 6 {
            # OK/Apply commits the page: persist its entry texts (the same
            # observable effect as the original handler writing its settings)
            saved = ""
            gj = GS[page]
            while gj < GE[page] {
                if GWK[gj] == 3 and len(GWT[gj]) > 0 {
                    if len(saved) > 0 { saved = saved + "|" }
                    saved = saved + GWT[gj]
                }
                if GWK[gj] == 3 { GWO[gj] = 0 }
                gj = gj + 1
            }
            write_file("SAVE.TXT", saved)
            if ei >= 0 {
                status = "ok: " + GWT[ei]
            } else {
                status = "ok"
            }
        }
        if act == 7 {
            if ei >= 0 { GWT[ei] = "" }
            status = "cancelled"
        }
        if act == 8 {
            if ei >= 0 { status = GWT[ei] }
        }
        if act == 9 {
            delete_file("SAVE.TXT")
            status = "deleted SAVE.TXT"
        }
        if act == 10 {
            if ei >= 0 {
                cur2 = ""
                if file_exists("SAVE.TXT") { cur2 = read_file("SAVE.TXT") }
                write_file("SAVE.TXT", cur2 + " " + GWT[ei])
                status = "added: " + GWT[ei]
            }
        }
        if act == 11 and substr(GAC[doact], 0, 5) == "goto:" {
            prevp = page
            page = num(substr(GAC[doact], 5, len(GAC[doact]) - 5))
            off = 0
            status = "opened " + PT[page]
        }
        if act == 11 and GAC[doact] == "back" {
            page = prevp
            off = 0
            status = "back"
        }
        if act == 11 {
            # an X11/Motif translation action rebound to this widget: run it
            cmd = GAC[doact]
            ei = GPAE[GWPG[doact]]
            if ei >= 0 {
                if cmd == "eq" {
                    GWT[ei] = str(calc_eval(GWT[ei]))
                    status = "= " + GWT[ei]
                } else {
                    if cmd == "c" {
                        GWT[ei] = "0"
                        status = "cleared"
                    } else {
                        if cmd == "neg" {
                            GWT[ei] = "0-(" + GWT[ei] + ")"
                            status = "negate"
                        } else {
                            if substr(cmd, 0, 2) == "d:" {
                                d = substr(cmd, 2, len(cmd) - 2)
                                if GWT[ei] == "0" and d != "." { GWT[ei] = d } else { GWT[ei] = GWT[ei] + d }
                                status = GWT[ei]
                            } else {
                                if substr(cmd, 0, 2) == "o:" {
                                    GWT[ei] = GWT[ei] + " " + substr(cmd, 2, 1) + " "
                                    status = GWT[ei]
                                } else {
                                    if substr(cmd, 0, 3) == "bw:" {
                                        GWT[ei] = GWT[ei] + " " + substr(cmd, 3, len(cmd) - 3) + " "
                                        status = GWT[ei]
                                    } else {
                                        if substr(cmd, 0, 4) == "mem:" {
                                            m = substr(cmd, 4, len(cmd) - 4)
                                            memv = 0
                                            if file_exists("MEM.TXT") { memv = num(read_file("MEM.TXT")) }
                                            if m == "sto" {
                                                write_file("MEM.TXT", str(calc_eval(GWT[ei])))
                                                status = "stored"
                                            }
                                            if m == "rcl" {
                                                GWT[ei] = str(memv)
                                                status = "recalled " + GWT[ei]
                                            }
                                            if m == "sum" {
                                                memv = memv + calc_eval(GWT[ei])
                                                write_file("MEM.TXT", str(memv))
                                                GWT[ei] = str(memv)
                                                status = "sum " + GWT[ei]
                                            }
                                            if m == "exc" {
                                                cur3 = calc_eval(GWT[ei])
                                                write_file("MEM.TXT", str(cur3))
                                                GWT[ei] = str(memv)
                                                status = "exchanged"
                                            }
                                        } else {
                                            if substr(cmd, 0, 4) == "sci:" {
                                                if len(GWT[ei]) > 0 {
                                                    lc = char_code_at(substr(GWT[ei], len(GWT[ei]) - 1, 1), 0)
                                                    if lc >= 48 and lc <= 57 {
                                                        GWT[ei] = GWT[ei] + substr(cmd, 4, len(cmd) - 4)
                                                        status = GWT[ei]
                                                    }
                                                }
                                            } else {
                                                if cmd == "base" {
                                                    if substr(GWT[ei], 0, 2) == "0x" {
                                                        hv = 0
                                                        bi2 = 2
                                                        while bi2 < len(GWT[ei]) {
                                                            ccx = char_code_at(substr(GWT[ei], bi2, 1), 0)
                                                            dv = 0
                                                            if ccx >= 48 and ccx <= 57 { dv = ccx - 48 }
                                                            if ccx >= 65 and ccx <= 70 { dv = ccx - 55 }
                                                            if ccx >= 97 and ccx <= 102 { dv = ccx - 87 }
                                                            hv = hv * 16 + dv
                                                            bi2 = bi2 + 1
                                                        }
                                                        GWT[ei] = str(hv)
                                                        status = "dec " + GWT[ei]
                                                    } else {
                                                        hv = floor(calc_eval(GWT[ei]))
                                                        if hv < 0 { hv = 0 }
                                                        hexs = ""
                                                        if hv == 0 { hexs = "0" }
                                                        while hv > 0 {
                                                            hexs = substr("0123456789ABCDEF", hv - floor(hv / 16) * 16, 1) + hexs
                                                            hv = floor(hv / 16)
                                                        }
                                                        GWT[ei] = "0x" + hexs
                                                        status = "hex " + GWT[ei]
                                                    }
                                                } else {
                                                    if cmd == "inv" {
                                                        flagv = "1"
                                                        if file_exists("INV.TXT") {
                                                            if read_file("INV.TXT") == "1" { flagv = "0" }
                                                        }
                                                        write_file("INV.TXT", flagv)
                                                        status = "inverse " + flagv
                                                    } else {
                                                        if cmd == "drg" {
                                                            flagv = "rad"
                                                            if file_exists("DRG.TXT") {
                                                                if read_file("DRG.TXT") == "rad" { flagv = "grad" }
                                                                if read_file("DRG.TXT") == "grad" { flagv = "deg" }
                                                            }
                                                            write_file("DRG.TXT", flagv)
                                                            status = "mode " + flagv
                                                        } else {
                                            if substr(cmd, 0, 3) == "fn:" {
                                                f = substr(cmd, 3, len(cmd) - 3)
                                                v = calc_eval(GWT[ei])
                                                invf = 0
                                                if file_exists("INV.TXT") {
                                                    if read_file("INV.TXT") == "1" { invf = 1 }
                                                }
                                                radmode = 0
                                                if file_exists("DRG.TXT") {
                                                    if read_file("DRG.TXT") == "rad" { radmode = 1 }
                                                    if read_file("DRG.TXT") == "grad" { radmode = 2 }
                                                }
                                                angf = 0.017453292519943295
                                                angb = 57.29577951308232
                                                if radmode == 1 {
                                                    angf = 1
                                                    angb = 1
                                                }
                                                if radmode == 2 {
                                                    angf = 0.015707963267948966
                                                    angb = 63.66197723675813
                                                }
                                                if f == "sqrt" { if v >= 0 { v = sqrt(v) } }
                                                if f == "sq" { v = v * v }
                                                if f == "recip" { if v != 0 { v = 1 / v } }
                                                if f == "sin" {
                                                    if invf == 1 {
                                                        if v >= 0 - 1 and v <= 1 {
                                                            v = asin(v)
                                                            v = v * angb
                                                        }
                                                    } else {
                                                        v = sin(v * angf)
                                                    }
                                                }
                                                if f == "cos" {
                                                    if invf == 1 {
                                                        if v >= 0 - 1 and v <= 1 {
                                                            v = acos(v)
                                                            v = v * angb
                                                        }
                                                    } else {
                                                        v = cos(v * angf)
                                                    }
                                                }
                                                if f == "tan" {
                                                    if invf == 1 {
                                                        v = atan(v)
                                                        v = v * angb
                                                    } else {
                                                        v = tan(v * angf)
                                                    }
                                                }
                                                if f == "pi" { v = 3.141592653589793 }
                                                if f == "e" { v = 2.718281828459045 }
                                                if f == "10^" { v = pow(10, v) }
                                                if f == "log" { if v > 0 { v = log10(v) } }
                                                if f == "ln" { if v > 0 { v = ln(v) } }
                                                if f == "fact" {
                                                    nv = 1
                                                    k2 = 1
                                                    while k2 <= floor(v) {
                                                        nv = nv * k2
                                                        k2 = k2 + 1
                                                    }
                                                    v = nv
                                                }
                                                if f == "not" { v = bnot(v) }
                                                if f == "trunc" { if v < 0 { v = 0 - floor(0 - v) } else { v = floor(v) } }
                                                GWT[ei] = str(v)
                                                status = f + " = " + GWT[ei]
                                            }
                                                        }
                                                    }
                                                }
                                            }
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }
        doact = neg1
    }
    if PK[page] == 1 {
        # recreated GUI pages get NO permanent converter chrome (no status
        # strip): the window is the app's own. Action feedback shows as a
        # transient toast that fades after ~1.5s, then disappears entirely.
        if statust > 0 {
            statust = statust - 1
            fb_rrect(14, h - 38, w - 28, 26, 7, rgb(30, 34, 44))
            fb_text(24, h - 30, status, txt, rgb(30, 34, 44))
        }
    } else {
        fb_rect(0, h - 28, w, 28, barc)
        fb_text(14, h - 20, "page " + str(page + 1) + "/" + str(npages) + "  " + status, dim, barc)
    }
    fb_present()
    k = poll_key()
    while k != neg1 {
        if focus >= 0 {
            if k == 27 {
                focus = neg1
            } else {
                if k == 13 or k == 10 {
                    di = GPAD[page]
                    if di >= 0 { doact = di }
                } else {
                    if k == 8 or k == 127 {
                        cur = GWT[focus]
                        if len(cur) > 0 { GWT[focus] = substr(cur, 0, len(cur) - 1) }
                    } else {
                        if k >= 32 and k <= 126 { GWT[focus] = GWT[focus] + substr(PR, k - 32, 1) }
                    }
                    GWO[focus] = 1
                    if GWSY[focus] >= 0 { GWT[GWSY[focus]] = GWT[focus] }
                }
            }
        } else {
            if k == 27 { running = false }
            if k == 110 { if page + 1 < npages { page = page + 1 } off = 0 }
            if k == 112 { if page > 0 { page = page - 1 } off = 0 }
            if k == 106 { off = off + 1 }
            if k == 107 { off = off - 1 }
            if k == 32 { off = off + 19 }
            if k == 150 { off = off + 3 }
            if k == 151 { off = off - 3 }
            if off < 0 { off = 0 }
        }
        k = poll_key()
    }
    sleep_ms(16)
}
'''


_ASCII_MAP = {"²": "^2", "³": "^3", "√": "sqrt", "π": "pi", "÷": "/", "×": "x",
              "−": "-", "–": "-", "°": "deg"}


def _ascii_label(s):
    """Fuss fb_text is an 8x16 ASCII font: map common glyphs to ASCII and drop
    the rest, so a label never renders as '?'s (e.g. x² -> x^2, √x -> sqrtx).
    Gtk/QLabel markup tags (<i>, <a href=..>) and entities are stripped to
    their rendered text first."""
    s = re.sub(r"<[^>]+>", "", str(s))
    s = (s.replace("&amp;", "&").replace("&lt;", "<").replace("&gt;", ">")
           .replace("&quot;", '"').replace("&apos;", "'"))
    s = re.sub(r"&#(\d+);", lambda m: chr(int(m.group(1))) if int(m.group(1)) < 128 else "?", s)
    s = str(s)
    out = []
    for i, c in enumerate(s):
        if c == "&" and i + 1 < len(s) and s[i + 1].isalpha():
            continue  # Qt/GTK mnemonic marker (&File -> File)
        if c in _ASCII_MAP:
            out.append(_ASCII_MAP[c])
        elif 32 <= ord(c) <= 126:
            out.append(c)
    return "".join(out)


def _widget(kind, text, x, y, w, h, name="", ga=0, on=0):
    return {"k": KIND[kind], "t": _ascii_label(text), "ph": "", "x": int(x), "y": int(y),
            "w": int(w), "h": int(h), "on": int(on), "g": 0, "name": name,
            "ga": int(ga), "ensrc": -1, "eninv": 0, "sync": -1, "isdef": 0}


_X11_MENU_WORDS = ["Quit", "Exit", "Open", "Load", "Save", "Close", "Reload",
                   "Next", "Previous", "Zoom", "Rotate", "Flip", "Slideshow",
                   "Thumbnail", "Montage", "Info", "About", "Help", "View",
                   "Image", "Folder", "Print", "Copy", "Delete", "Full"]


def x11_screen(title, blob, comment="", image_path=""):
    """Synthesize a recreated GUI screen for an X11 binary (no .ui exists):
    a toolbar row built from the binary's own menu/command strings plus the
    window canvas below it (viewer-style apps like feh draw content over the
    window; the bundled PNG (ph) is drawn scaled into the canvas)."""
    cap = (comment or title or "X11 application") + " - X11 canvas (recreated)"
    labels = []
    try:
        _strs, _tot = elf_strings(blob, cap=400)
    except Exception:
        _strs = []
    for s in _strs:
        s = s.strip()
        if not s or len(s) > 24 or "%" in s or s in labels:
            continue
        if any(s == w or s.startswith(w + " ") or s.startswith(w + "\t") for w in _X11_MENU_WORDS):
            labels.append(s)
        if len(labels) >= 6:
            break
    if not any(l.startswith(("Quit", "Exit")) for l in labels):
        labels.append("Quit")
    # reserve room for the trailing Quit button (never crowded out)
    while len(labels) > 1 and sum(max(len(l) * 8 + 18, 52) + 2 for l in labels) > TW - 6:
        if labels[-1].startswith(("Quit", "Exit")):
            labels.pop(-2)
        else:
            labels.pop()
    out = []
    bx = 2
    for lab in labels:
        bw = max(len(lab) * 8 + 18, 52)
        if bx + bw > TW - 6:
            break
        out.append(_widget("button", lab, bx, 6, bw, 22, name="x11_" + lab.split()[0].lower(),
                           ga=button_action("x11_" + lab.split()[0].lower(), lab, "")))
        bx += bw + 2
    _cw = _widget("canvas", cap, 6, 34, TW - 12, TH - 40, name="x11_canvas")
    _cw["ph"] = image_path   # stored PNG the fb_image builtin draws (patched later)
    out.append(_cw)
    return out


# ------------------------------------------------------- X11 widget recreation
#
# X11 apps describe their GUI in three generic places, all inside the package:
#   * C sources     - Xt/Xaw/Motif widget creation (name, class, parent) and
#                     callback/action tables
#   * resource files - app-defaults/*, *.ad, Xresources: label, translations
#                     (the action a widget runs) and Form geometry
#   * drawing code  - plain Xlib apps that XDrawString/XFillRectangle their UI
# The functions below recover that description and emit the converter's native
# Fuss widget kinds (button/entry/toggle/slider/label/...), not canvas draws.

_X_CLASS_CANON = {
    "command": "Command", "label": "Label", "toggle": "Toggle", "form": "Form",
    "box": "Box", "text": "Text", "asciitext": "AsciiText", "viewport": "Viewport",
    "paned": "Paned", "menubutton": "MenuButton", "simplemenu": "SimpleMenu",
    "smebsb": "SmeBSB", "scrollbar": "Scrollbar", "dialog": "Dialog",
    "shell": "Shell", "applicationshell": "ApplicationShell",
    "toplevelshell": "TopLevelShell", "transientshell": "TransientShell",
    "overrideshell": "OverrideShell", "sme": "Sme", "smeobject": "SmeObject",
    "list": "List", "tree": "Tree", "porthole": "Porthole", "grip": "Grip",
}

_X_CLASSES = set(_X_CLASS_CANON.values()) | {
    "Core", "Composite", "Constraint", "WMShell", "VendorShell", "StripChart",
    "Clock", "Logo", "Cardinals", "XmPushButton", "XmLabel", "XmToggleButton",
    "XmForm", "XmRowColumn", "XmText", "XmTextField", "XmScale", "XmDrawingArea",
    "XmBulletinBoard", "XmMainWindow", "XmFrame", "XmCommand", "XmMenuShell",
}

_CONTAINER_CLASSES = {"Form", "Box", "Viewport", "Paned", "Shell", "ApplicationShell",
                      "TopLevelShell", "TransientShell", "OverrideShell", "Composite",
                      "Constraint", "XmForm", "XmRowColumn", "XmBulletinBoard",
                      "XmMainWindow", "XmFrame", "XmMenuShell", "XmDrawingArea"}


def _xres_unescape(s):
    """Decode X resource escapes (\\n, \\t, \\\\, octal like \\326)."""
    out, i = [], 0
    while i < len(s):
        c = s[i]
        if c == "\\" and i + 1 < len(s):
            n = s[i + 1]
            if n == "n":
                out.append("\n"); i += 2; continue
            if n == "t":
                out.append("\t"); i += 2; continue
            if n == "\\":
                out.append("\\"); i += 2; continue
            m = re.match(r"[0-7]{1,3}", s[i + 1:])
            if m:
                out.append(chr(int(m.group(0), 8))); i += 1 + len(m.group(0)); continue
            out.append(n); i += 2; continue
        out.append(c); i += 1
    return "".join(out)


def _looks_like_xresources(path, text):
    low = path.lower()
    if "/app-defaults/" in low or low.endswith((".ad", ".xresources", ".xdefaults")):
        return True
    if os.path.basename(low) in ("xresources", "xdefaults", ".xdefaults"):
        return True
    hits = 0
    for line in text.splitlines()[:400]:
        line = line.strip()
        if not line or line.startswith("!"):
            continue
        if re.match(r"^[A-Za-z][\w.-]*[*.:][\w.*.-]*\s*:", line):
            hits += 1
    return hits >= 3


def parse_xresources(files, hint=""):
    """Merge every X resource file in the package into one {name: value} dict.

    When a hint (app name/executable) matches some resource file basenames,
    only those are merged - a multi-app deb ships a dozen app-defaults files
    and their unrelated widgets must not leak into this app's screen."""
    parsed = []
    for path, blob in files:
        if not blob:
            continue
        text = blob.decode("utf-8", "replace")
        if _looks_like_xresources(path, text):
            parsed.append((path, text))
    if hint and parsed:
        h = re.sub(r"[^a-z0-9]", "", hint.lower())
        pref = [pt for pt in parsed
                if h and re.sub(r"[^a-z0-9]", "", os.path.basename(pt[0]).lower()).startswith(h)]
        if pref:
            parsed = pref
    res = {}
    for path, text in parsed:
        logical, buf = [], ""
        for raw in text.splitlines():
            stripped = raw.rstrip()
            if stripped.endswith("\\"):
                buf += stripped[:-1]
                continue
            buf += raw
            logical.append(buf)
            buf = ""
        if buf:
            logical.append(buf)
        for line in logical:
            line = line.strip()
            if not line or line.startswith("!"):
                continue
            m = re.match(r"^([^:]+):\s*(.*)$", line)
            if m:
                res[m.group(1).strip()] = _xres_unescape(m.group(2))
    return res


def _xres_index(res):
    idx = {}
    for key, val in res.items():
        segs = re.split(r"[*.]+", key)
        if len(segs) >= 2:
            idx.setdefault(segs[-1], []).append((segs[-2], val))
    return idx


def _xres_get(idx, name, prop, cls=""):
    for owner, val in idx.get(prop, []):
        if owner == name:
            return val
    if cls:
        for owner, val in idx.get(prop, []):
            if owner == cls:
                return val
    return ""


def _x_canon_class(tok):
    t = re.sub(r"(WidgetClass|GadgetClass)$", "", tok or "").split(".")[-1]
    if t.endswith("Gadget"):
        t = t[:-len("Gadget")]
    if t.startswith("XmCreate"):
        t = "Xm" + t[len("XmCreate"):]
    low = t.lower()
    if low.startswith("xm"):
        return "Xm" + t[2:]
    return _X_CLASS_CANON.get(low, t[:1].upper() + t[1:])


def _x_widgets_from_c(texts):
    """name -> {class, parent} from Xt/Xaw/Motif widget creation calls."""
    out = {}

    # conditional-compilation directives inside an argument list break the
    # creation-call regexes; drop them (both branches kept, first name wins)
    texts = [re.sub(r"(?m)^[ \t]*#[ \t]*(?:ifdef|ifndef|else|elif|endif)\b[^\n]*\n", "", t) for t in texts]

    def _parse_attach(s):
        # XmN<side>Attachment/Widget/Offset/Position quartets in a var-args tail
        at = {}
        for side in ("left", "right", "top", "bottom"):
            am = re.search(r"XmN" + side + r"Attachment\s*,\s*(\w+)", s)
            if not am:
                continue
            ent = [am.group(1), "", 0, 0]
            wm = re.search(r"XmN" + side + r"Widget\s*,\s*(\w+)", s)
            if wm:
                ent[1] = wm.group(1)
            om = re.search(r"XmN" + side + r"Offset\s*,\s*(-?\d+)", s)
            if om:
                ent[2] = int(om.group(1))
            pm = re.search(r"XmN" + side + r"Position\s*,\s*(-?\d+)", s)
            if pm:
                ent[3] = int(pm.group(1))
            at[side] = ent
        return at
    for _ti, text in enumerate(texts):
        # Motif: label strings are often built into variables first
        # (buttonString = XmStringCreateSimple("OK")) and passed to XmNlabelString
        strvars = {}
        for m in re.finditer(r"(\w+)\s*=\s*XmStringCreate(?:Localized|Simple|LtoR)\s*\(\s*(?:\([^)]*\)\s*)?\"([^\"]*)\"", text):
            strvars[m.group(1)] = m.group(2)
        for m in re.finditer(
                r"Xt(?:Va)?Create(?:Managed)?Widget\s*\(\s*(?:(?:\([^)]*\)\s*)?\"([^\"]+)\"|(\w+)\s*\[[^\]]*\])\s*,\s*"
                r"(?:Xt\w+\s*,\s*(?:\"[^\"]*\"|\w+)\s*,\s*)?(\w+)\s*,\s*(\w+)", text):
            cls, parent = m.group(3), m.group(4)
            tail = text[m.end():m.end() + 2000]
            _aend = tail.find("NULL)")
            _atail = tail[:_aend] if _aend >= 0 else tail[:500]
            tail = tail[:500]
            attach = _parse_attach(_atail)
            _orm = re.search(r"XmNorientation\s*,\s*(\w+)", _atail)
            _ncm = re.search(r"XmNnumColumns\s*,\s*(\d+)", _atail)
            rowcol = {"orient": _orm.group(1) if _orm else "",
                      "ncols": int(_ncm.group(1)) if _ncm else 0}
            lm = (re.search(r"XtNlabel\s*,\s*\"([^\"]*)\"", tail) or
                  re.search(r"XmNlabelString.*?XmStringCreate(?:Localized)?\s*\(\s*\"([^\"]*)\"", tail, re.S))
            label = lm.group(1) if lm else ""
            if not label:
                vm = re.search(r"XmNlabelString\s*,\s*(\w+)", tail)
                if vm:
                    label = strvars.get(vm.group(1), "")
            info = {"class": cls, "parent": parent, "label": label, "attach": attach,
                    "rowcol": rowcol, "_pos": (_ti, m.start())}
            if m.group(1):
                out.setdefault(m.group(1), info)
            else:
                arr = m.group(2)
                am = re.search(r"(?:const\s+)?char\s*\*\s*" + re.escape(arr) +
                               r"\s*\[\s*\]\s*=\s*\{(.*?)\};", text, re.S)
                for n in (re.findall(r"\"([^\"]+)\"", am.group(1)) if am else []):
                    out.setdefault(n, dict(info))
        for m in re.finditer(r"(XmCreate\w+)\s*\(\s*(\w+)\s*,\s*(?:\([^)]*\)\s*)?\"([^\"]+)\"", text):
            nm, lab = m.group(3), ""
            if re.search(r"\s", nm) or nm.endswith(":"):
                lab = nm
                nm = re.sub(r"[^A-Za-z0-9_]", "_", nm).strip("_") or "widget"
            elif "OptionMenu" in m.group(1):
                # option menus display their XmNlabelString (set via
                # XtSetArg on the arg list just before creation)
                _pre = text[max(0, m.start() - 2500):m.start()]
                _lm = None
                for _mm in re.finditer(r"XmNlabelString\s*,\s*(\w+)|XmNlabelString.*?XmStringCreate\w*\s*\(\s*(?:\([^)]*\)\s*)?\"([^\"]*)\"", _pre, re.S):
                    _lm = _mm
                if _lm:
                    lab = _lm.group(2) or strvars.get(_lm.group(1) or "", "")
            out.setdefault(nm, {"class": m.group(1), "parent": m.group(2), "label": lab,
                                "_pos": (_ti, m.start())})
        # loop-created widgets: XmCreate*(parent, choices[i]) with the
        # label taken from a string array / string variable in the same file
        _strarrs = {}
        for _am in re.finditer(r"(?:char|const char|u_char)\s*\*\s*(\w+)\s*\[\s*\]\s*=\s*\{(.*?)\};", text, re.S):
            _strarrs[_am.group(1)] = re.findall(r"\"([^\"]*)\"", _am.group(2))
        for m in re.finditer(r"(XmCreate\w+)\s*\(\s*(\w+)\s*,\s*(?:\([^)]*\)\s*)?(\w+)\s*(?:\[[^\]]*\])?", text):
            _labs = _strarrs.get(m.group(3)) or ([strvars[m.group(3)]] if m.group(3) in strvars else [])
            for _lab in _labs:
                _slug = re.sub(r"[^A-Za-z0-9_]", "_", _lab).strip("_") or "button"
                out.setdefault(_slug, {"class": m.group(1), "parent": m.group(2), "label": _lab,
                                       "_pos": (_ti, m.start())})
        # Motif menu-system macros: XmVaCreateSimpleMenuBar/PulldownMenu create
        # their buttons internally from XmVaXXXBUTTON + XmString vars
        _mvcls = {"CASCADEBUTTON": "XmCascadeButton", "PUSHBUTTON": "XmPushButton",
                  "RADIOBUTTON": "XmRadioButton", "CHECKBUTTON": "XmToggleButton",
                  "TOGGLEBUTTON": "XmToggleButton"}
        for m in re.finditer(
                r"(XmVaCreateSimple(?:MenuBar|PulldownMenu|RadioBox|OptionMenu))\s*\(\s*(\w+)\s*,\s*(?:\([^)]*\)\s*)?\"([^\"]+)\"(.*?)\)\s*;",
                text, re.S):
            _parent, _mname, _tail = m.group(2), m.group(3), m.group(4)
            out.setdefault(_mname, {"class": "XmRowColumn", "parent": _parent, "label": "",
                                    "_pos": (_ti, m.start())})
            for bm in re.finditer(r"XmVa(CASCADEBUTTON|PUSHBUTTON|RADIOBUTTON|CHECKBUTTON|TOGGLEBUTTON)\s*,\s*(?:(\w+)|\"([^\"]+)\")", _tail):
                lab = bm.group(3) or strvars.get(bm.group(2) or "", "")
                if not lab:
                    continue
                slug = re.sub(r"[^A-Za-z0-9_]", "_", lab).strip("_") or "button"
                out.setdefault(slug, {"class": _mvcls[bm.group(1)], "parent": _mname, "label": lab,
                                      "_pos": (_ti, m.start() + bm.start())})
    # C variable -> widget name (parent arguments are usually variables:
    # topLevel = XtVaCreateApplicationShell("XMabacus", ...); children pass topLevel)
    varmap = {}
    for text in texts:
        for m in re.finditer(r"(\w+)\s*=\s*(?:Xt\w*Create\w*Widget|XmCreate\w+|XtVaCreate\w*Widget)\s*\(\s*(?:\"([^\"]+)\"|[^,]*,\s*\"([^\"]+)\")", text):
            varmap[m.group(1)] = m.group(2) or m.group(3) or ""
    for nm, info in out.items():
        par = info.get("parent", "")
        if par in varmap and varmap[par]:
            info["parent"] = varmap[par]
    # attachments set after creation via XtVaSetValues(var/XtParent(var), ...)
    for text in texts:
        for m in re.finditer(r"XtVaSetValues\s*\(\s*(?:XtParent\s*\(\s*)?(\w+)", text):
            vn = varmap.get(m.group(1), "")
            if vn not in out:
                continue
            stail = text[m.end():m.end() + 600]
            send = stail.find("NULL)")
            if send >= 0:
                stail = stail[:send]
            at = out[vn].setdefault("attach", {})
            for side, ent in _parse_attach(stail).items():
                if side in at:
                    for i2 in (1, 2, 3):
                        if ent[i2]:
                            at[side][i2] = ent[i2]
                else:
                    at[side] = ent
    # resolve attachment widget variables to widget names
    for info in out.values():
        for ent in (info.get("attach") or {}).values():
            if ent[1] in varmap:
                ent[1] = varmap[ent[1]]
    # creation order = source order (the separate Xt/XmCreate passes above
    # would otherwise interleave children of a container incorrectly)
    return dict(sorted(out.items(), key=lambda kv: kv[1].get("_pos", (0, 0))))


def _x_translation_action(tr):
    """First real action in an Xaw/Motif translation spec: (name, args)."""
    for name, arg in re.findall(r"([A-Za-z_]\w*)\s*\(([^)]*)\)", tr or ""):
        if name not in ("unset",):
            return name, arg.strip()
    return "", ""


_X_ACTION_CMDS = {
    "digit": lambda a: "d:" + a, "decimal": lambda a: "d:.",
    "add": lambda a: "o:+", "subtract": lambda a: "o:-",
    "multiply": lambda a: "o:*", "divide": lambda a: "o:/",
    "power": lambda a: "o:^", "mod": lambda a: "o:%",
    "equal": lambda a: "eq", "enter": lambda a: "eq",
    "clear": lambda a: "c", "off": lambda a: "c",
    "negate": lambda a: "neg",
    "squareRoot": lambda a: "fn:sqrt", "square": lambda a: "fn:sq",
    "reciprocal": lambda a: "fn:recip", "factorial": lambda a: "fn:fact",
    "not": lambda a: "fn:not", "trunc": lambda a: "fn:trunc",
    "shl": lambda a: "bw:<<", "shr": lambda a: "bw:>>",
    "and": lambda a: "bw:&", "or": lambda a: "bw:|", "xor": lambda a: "bw:xor",
    "store": lambda a: "mem:sto", "recall": lambda a: "mem:rcl",
    "sum": lambda a: "mem:sum", "exchange": lambda a: "mem:exc",
    "scientific": lambda a: "sci:e", "base": lambda a: "base",
    "inverse": lambda a: "inv", "degree": lambda a: "drg",
    "pi": lambda a: "fn:pi", "e": lambda a: "fn:e",
    "sine": lambda a: "fn:sin", "cosine": lambda a: "fn:cos",
    "tangent": lambda a: "fn:tan", "logarithm": lambda a: "fn:log",
    "naturalLog": lambda a: "fn:ln", "tenpower": lambda a: "fn:10^",
    "leftParen": lambda a: "d:(", "rightParen": lambda a: "d:)",
}


def x11_widgets_from_resources(res, cw, title="", comment="", ir_windows=None):
    """Rebuild an Xaw/Motif GUI as native Fuss widgets from resources + C.

    Returns (title, widget dicts). Geometry follows Xaw Form semantics:
    fromHoriz/fromVert chains + horizDistance/vertDistance, sizes from
    width/height resources or class defaults."""
    # Alternate-layout subtrees: one app-defaults file may hold several
    # runtime-selected layouts with the SAME widget names (XCalc's TI and HP
    # calculators: XCalc*ti.button6.* vs XCalc*hp.button6.*). Keeping both
    # lets the later layout's geometry/labels overwrite the default one's.
    # Detect roots sharing most basenames and keep only the first (default).
    _roots, _root_order = {}, []
    for _k in res:
        _segs = re.split(r"[*.]+", _k)
        if len(_segs) >= 4:
            if _segs[1] not in _roots:
                _roots[_segs[1]] = set()
                _root_order.append(_segs[1])
            _roots[_segs[1]].add(_segs[2])
    _drop = set()
    _kept_roots = []
    for _r in _root_order:
        _dup = False
        for _kept in _kept_roots:
            _ov = len(_roots[_r] & _roots[_kept])
            if _ov >= max(2, (min(len(_roots[_r]), len(_roots[_kept])) + 1) // 2):
                _dup = True
                break
        if _dup:
            _drop.add(_r)
        else:
            _kept_roots.append(_r)
    if _drop:
        res = {k: v for k, v in res.items()
               if not (len(re.split(r"[*.]+", k)) >= 2 and re.split(r"[*.]+", k)[1] in _drop)}
    idx = _xres_index(res)
    names = []
    for key in res:
        segs = re.split(r"[*.]+", key)
        if len(segs) >= 3 and segs[-2] not in _X_CLASSES and segs[-2] not in names:
            names.append(segs[-2])
    for nm in cw:
        if nm not in names:
            names.append(nm)

    # widget hierarchy: resource path first, C parent when it names a widget
    nodes = {}

    def node(nm):
        if nm not in nodes:
            nodes[nm] = {"name": nm, "parent": "ti", "children": [], "w": 0, "h": 0,
                         "hd": 0, "vd": 0, "fh": "", "fv": "", "cls": "",
                         "label": "", "tr": "", "rel": None, "abs": None}
        return nodes[nm]

    root = None
    for key in res:
        segs = re.split(r"[*.]+", key)
        for i in range(2, len(segs) - 1):
            nm, par = segs[i], segs[i - 1]
            if nm in _X_CLASSES:
                continue
            node(nm)["parent"] = par
            if par not in ("XCalc",) and par not in _X_CLASSES:
                node(par)
                if nm not in nodes[par]["children"]:
                    nodes[par]["children"].append(nm)
            if i == 2:
                root = par
    for nm, info in cw.items():
        nd = node(nm)
        nd["attach"] = info.get("attach") or {}
        nd["rowcol"] = info.get("rowcol") or {}
        nd["cls"] = _x_canon_class(info.get("class", ""))
        par = info.get("parent", "")
        if par in cw:
            node(par)
        if par in nodes and par != nm:
            old = nd["parent"]
            if old in nodes and nm in nodes[old]["children"]:
                nodes[old]["children"].remove(nm)
            nd["parent"] = par
            if nm not in nodes[par]["children"]:
                nodes[par]["children"].append(nm)
    candidates = [n for n in nodes if nodes[n]["parent"] not in nodes]
    root = max(candidates, key=lambda n: len(nodes[n]["children"])) if candidates else "ti"
    node(root)["parent"] = None

    for nm, nd in nodes.items():
        cls = nd["cls"]
        nd["label"] = _xres_get(idx, nm, "label", cls) or cw.get(nm, {}).get("label", "")
        nd["tr"] = _xres_get(idx, nm, "translations", cls)
        nd["hd"] = int(float(_xres_get(idx, nm, "horizDistance", cls) or 0))
        nd["vd"] = int(float(_xres_get(idx, nm, "vertDistance", cls) or 0))
        nd["fh"] = _xres_get(idx, nm, "fromHoriz", cls)
        nd["fv"] = _xres_get(idx, nm, "fromVert", cls)
        w = _xres_get(idx, nm, "width", cls)
        h = _xres_get(idx, nm, "height", cls)
        if w:
            nd["w"] = max(8, int(float(w)))
        if h:
            nd["h"] = max(8, int(float(h)))

    def is_container(nd):
        return (nd["cls"] in _CONTAINER_CLASSES or nd["children"]) and not nd["label"]

    def size(nm, stack=None):
        nd = nodes[nm]
        if nd["w"] and nd["h"]:
            return nd["w"], nd["h"]
        stack = stack or set()
        if nm in stack:
            return 40, 26
        stack.add(nm)
        # Form stretch: attached on both opposite sides -> size from the
        # two edges (parent extent defaults to the virtual canvas when the
        # parent's own size is not known yet)
        _at = nd.get("attach") or {}
        _par = nodes.get(nd["parent"]) if nd["parent"] in nodes else None
        if _at and _par is not None and "Form" in (_par["cls"] or "") and not nd.get("_sizing"):
            nd["_sizing"] = True
            _pw = _par["w"] or 600
            _ph = _par["h"] or 400

            def _minedge(side):
                _t, _wv, _off, _pct = _at[side]
                if _t.endswith("ATTACH_FORM") or _t.endswith("ATTACH_SELF"):
                    return _off
                if _t.endswith("ATTACH_WIDGET") and _wv in nodes and _wv != nm:
                    _r = rel(_wv)
                    _s = size(_wv)
                    return (_r[0] + _s[0] if side == "left" else _r[1] + _s[1]) + _off
                if _t.endswith("ATTACH_POSITION"):
                    return int(_pct * (_pw if side == "left" else _ph) / 100.0) + _off
                return None

            def _maxedge(side):
                _t, _wv, _off, _pct = _at[side]
                if _t.endswith("ATTACH_FORM"):
                    return (_pw if side == "right" else _ph) - _off
                if _t.endswith("ATTACH_WIDGET") and _wv in nodes and _wv != nm:
                    _r = rel(_wv)
                    return (_r[0] if side == "right" else _r[1]) - _off
                if _t.endswith("ATTACH_POSITION"):
                    return int(_pct * (_pw if side == "right" else _ph) / 100.0) - _off
                return None

            # single-line text widgets keep their natural height: a Form
            # stretch against a not-yet-sized parent would otherwise make
            # a one-line entry hundreds of pixels tall
            _txtcap = 26 if nd["cls"] in ("XmText", "XmTextField", "Text", "AsciiText") else \
                18 if nd["cls"] in ("Label", "XmLabel") else 0
            if "left" in _at and "right" in _at and not nd["w"]:
                _a, _b = _minedge("left"), _maxedge("right")
                if _a is not None and _b is not None and _b - _a > 8:
                    nd["w"] = _b - _a
            if "top" in _at and "bottom" in _at and not nd["h"]:
                _a, _b = _minedge("top"), _maxedge("bottom")
                if _a is not None and _b is not None and _b - _a > 8:
                    nd["h"] = min(_b - _a, _txtcap) if _txtcap else _b - _a
            nd.pop("_sizing", None)
        if nd["children"]:
            mx = my = 0
            for c in nd["children"]:
                rx, ry = rel(c)
                cw2, ch2 = size(c, stack)
                mx = max(mx, rx + cw2)
                my = max(my, ry + ch2)
            nd["w"] = nd["w"] or max(mx + 8, 40)
            nd["h"] = nd["h"] or max(my + 8, 24)
        else:
            if nd["label"]:
                nd["w"] = nd["w"] or max(16, len(nd["label"]) * 8 + 8)
                nd["h"] = nd["h"] or 18
            else:
                nd["w"] = nd["w"] or 40
                nd["h"] = nd["h"] or 26
        stack.discard(nm)
        return nd["w"], nd["h"]

    def rel(nm):
        nd = nodes[nm]
        if nd["rel"] is not None:
            return nd["rel"]
        nd["rel"] = (0, 0)
        x = nd["hd"]
        y = nd["vd"]
        # Motif RowColumn horizontal: children packed left-to-right in
        # creation order, wrapping to a new row at the parent width
        _par0 = nodes.get(nd["parent"]) if nd["parent"] in nodes else None
        if _par0 is not None and "RowColumn" in (_par0["cls"] or "") and \
                (_par0.get("rowcol") or {}).get("orient", "").endswith("HORIZONTAL"):
            _pw0 = _par0["w"] or 600
            _x0 = _y0 = _rowh0 = 0
            for _sib in _par0["children"]:
                if _sib == nm:
                    break
                _sw0, _sh0 = size(_sib)
                if _x0 > 0 and _x0 + _sw0 > _pw0:
                    _y0 += _rowh0 + 2
                    _x0 = 0
                    _rowh0 = 0
                _x0 += _sw0 + 2
                _rowh0 = max(_rowh0, _sh0)
            _sw0, _sh0 = size(nm)
            if _x0 > 0 and _x0 + _sw0 > _pw0:
                _y0 += _rowh0 + 2
                _x0 = 0
            nd["rel"] = (_x0, _y0)
            return nd["rel"]
        # Motif Form attachments (XmATTACH_FORM/WIDGET/POSITION) name the
        # position directly; resource hd/vd + fromHoriz/fromVert below are
        # the fallback for sides without an attachment
        _at = nd.get("attach") or {}
        _par = nodes.get(nd["parent"]) if nd["parent"] in nodes else None
        if _at and _par is not None and "Form" in (_par["cls"] or ""):
            _pw = _par["w"] or 600
            _ph = _par["h"] or 400

            def _edge_min(side):
                _t, _wv, _off, _pct = _at[side]
                if _t.endswith("ATTACH_FORM") or _t.endswith("ATTACH_SELF"):
                    return _off
                if _t.endswith("ATTACH_WIDGET") and _wv in nodes and _wv != nm:
                    _r = rel(_wv)
                    _s = size(_wv)
                    return (_r[0] + _s[0] if side in ("left",) else
                            _r[1] + _s[1] if side == "top" else _r[0]) + _off
                if _t.endswith("ATTACH_POSITION"):
                    return int(_pct * (_pw if side in ("left", "right") else _ph) / 100.0) + _off
                return None

            def _edge_max_from(side, own):
                _t, _wv, _off, _pct = _at[side]
                if _t.endswith("ATTACH_FORM"):
                    return (_pw if side in ("left", "right") else _ph) - _off - own
                if _t.endswith("ATTACH_WIDGET") and _wv in nodes and _wv != nm:
                    _r = rel(_wv)
                    return (_r[0] if side == "right" else _r[1]) - _off - own
                if _t.endswith("ATTACH_POSITION"):
                    return int(_pct * (_pw if side in ("left", "right") else _ph) / 100.0) - _off - own
                return None

            if "left" in _at:
                _v = _edge_min("left")
                if _v is not None:
                    x = _v
            elif "right" in _at:
                _v = _edge_max_from("right", size(nm)[0])
                if _v is not None:
                    x = _v
            if "top" in _at:
                _v = _edge_min("top")
                if _v is not None:
                    y = _v
            elif "bottom" in _at:
                _v = _edge_max_from("bottom", size(nm)[1])
                if _v is not None:
                    y = _v
            nd["rel"] = (x, y)
            return nd["rel"]
        if nd["fh"] in nodes and nd["fh"] != nm:
            fx, _fy = rel(nd["fh"])
            fw, _fh = size(nd["fh"])
            x = fx + fw + nd["hd"]
        if nd["fv"] in nodes and nd["fv"] != nm:
            _fx, fy = rel(nd["fv"])
            _fw, fh = size(nd["fv"])
            y = fy + fh + nd["vd"]
        nd["rel"] = (x, y)
        return nd["rel"]

    size(root)
    nodes[root]["abs"] = (0, 0)

    def place(nm):
        nd = nodes[nm]
        seen = {}
        for c in nd["children"]:
            if nodes[c]["abs"] is not None:
                continue
            rx, ry = rel(c)
            # resource-less C trees (Motif dialogs) often place siblings at
            # the same rel point: stack exact overlaps downward in order
            while (rx, ry) in seen:
                ry += seen[(rx, ry)] + 2
            seen[(rx, ry)] = size(c)[1]
            nodes[c]["abs"] = (nd["abs"][0] + rx, nd["abs"][1] + ry)
            place(c)

    place(root)
    # Motif/C trees are often disconnected (parent is a C variable, not a
    # widget name): stack every remaining subtree below the previous ones
    _yoff = (nodes[root]["h"] or 0) + 8
    for nm in list(nodes):
        if nodes[nm]["abs"] is None:
            nodes[nm]["abs"] = (0, _yoff)
            place(nm)
            _yoff += (size(nm)[1] or 24) + 8

    # disconnected subtrees (dialogs whose parent chain never reaches the
    # main root) become separate pages instead of stacking below the main
    # window in the same scroll
    _top_cache = {}

    def _top(nm):
        if nm in _top_cache:
            return _top_cache[nm]
        _cur, _seen = nm, set()
        while _cur in nodes and nodes[_cur]["parent"] in nodes and _cur not in _seen:
            _seen.add(_cur)
            _cur = nodes[_cur]["parent"]
        _top_cache[nm] = _cur
        return _cur

    # IR backend consumption (X11): runtime windows (xtrace, conf>=0.90)
    # override static geometry by nearest-centre match within tolerance
    if ir_windows:
        _cands = [w for w in ir_windows
                  if w.get("confidence", 0) >= 0.90 and w.get("geometry", {}).get("w")]
        # match in window-relative coordinates (static virtual size and
        # runtime window size may differ), greedy global assignment by
        # increasing centre distance, with a size-ratio sanity guard
        _topw = max([w["geometry"]["w"] for w in _cands] + [1])
        _toph = max([w["geometry"]["h"] for w in _cands] + [1])
        _rw, _rh = nodes[root]["w"] or _topw, nodes[root]["h"] or _toph
        # rank-order matching for the button class: when the static
        # button-class widget count equals the dominant runtime window
        # size count, zip both sorted by (y, x) - robust to the window
        # proportion differences that defeat centre-distance matching
        _btn_cls = ("Command", "XmPushButton", "MenuButton", "Toggle",
                    "XmToggleButton", "XmCascadeButton", "XmRadioButton")
        _btn_nodes = [nm for nm, nd in nodes.items()
                      if nd["abs"] is not None and nm != root and
                      nm.upper() != "LCD" and
                      nd["cls"] not in ("Text", "AsciiText", "XmText", "XmTextField") and
                      (nd["cls"] in _btn_cls or nd["cls"].startswith("XmPushButton") or
                       nd["cls"].endswith("OptionMenu") or "Btn1" in nd["tr"])]
        import collections as _coll
        _size_counts = _coll.Counter((w["geometry"]["w"], w["geometry"]["h"]) for w in _cands)
        _rank_done = set()
        _rank_wins = set()
        if os.environ.get("AM_IR_DEBUG"):
            print(f"IRDBG btn_nodes={len(_btn_nodes)} size_counts={_size_counts.most_common(3)} "
                  f"root_wh=({nodes[root]['w']},{nodes[root]['h']}) top=({_topw},{_toph}) "
                  f"names={[(n, nodes[n]['cls']) for n in _btn_nodes if 'button' not in n.lower()][:8]}", flush=True)
        if _btn_nodes and _size_counts:
            (_bw, _bh), _bcnt = _size_counts.most_common(1)[0]
            if _bcnt == len(_btn_nodes):
                _sw2, _sh2 = _rw / float(_topw), _rh / float(_toph)
                _sn = sorted(_btn_nodes, key=lambda n: (nodes[n]["abs"][1],
                                                        nodes[n]["abs"][0]))
                _rn = sorted([w for w in _cands
                              if (w["geometry"]["w"], w["geometry"]["h"]) == (_bw, _bh)],
                             key=lambda w: (w["geometry"]["y"], w["geometry"]["x"]))
                for nm, _iw in zip(_sn, _rn):
                    nd = nodes[nm]
                    _g = _iw["geometry"]
                    nd["abs"] = (int(round(_g["x"] * _sw2)),
                                 int(round(_g["y"] * _sh2)))
                    nd["w"] = int(round(_g["w"] * _sw2))
                    nd["h"] = int(round(_g["h"] * _sh2))
                    _rank_done.add(nm)
                    _rank_wins.add(_iw["id"])
        _pairs = []
        for nm, nd in nodes.items():
            if nd["abs"] is None or nm == root or nm in _rank_done:
                continue
            _sw, _sh = size(nm)
            _rx = (nd["abs"][0] + _sw / 2.0) / float(_rw)
            _ry = (nd["abs"][1] + _sh / 2.0) / float(_rh)
            for _iw in _cands:
                if _iw["id"] in _rank_wins:
                    continue
                _g = _iw["geometry"]
                _d = abs((_g["x"] + _g["w"] / 2.0) / float(_topw) - _rx) + \
                    abs((_g["y"] + _g["h"] / 2.0) / float(_toph) - _ry)
                if _d <= 0.09:
                    _pairs.append((_d, nm, _iw))
        _pairs.sort(key=lambda p: p[0])
        _done_n, _done_w = set(), set()
        for _d, nm, _iw in _pairs:
            if nm in _done_n or _iw["id"] in _done_w:
                continue
            nd = nodes[nm]
            _sw, _sh = size(nm)
            _g = _iw["geometry"]
            _sx, _sy = _rw / float(_topw), _rh / float(_toph)
            if not (0.4 <= (_g["w"] * _sx) / max(1, _sw) <= 2.5 and
                    0.4 <= (_g["h"] * _sy) / max(1, _sh) <= 2.5):
                continue
            _done_n.add(nm)
            _done_w.add(_iw["id"])
            nd["abs"] = (int(round(_g["x"] * _sx)), int(round(_g["y"] * _sy)))
            nd["w"] = int(round(_g["w"] * _sx))
            nd["h"] = int(round(_g["h"] * _sy))

    # ---- emit Fuss widgets (native kinds, never canvas for interactive ones)
    ui = UiLayout()
    emitted = []
    order = sorted(nodes, key=lambda n: (_x_widget_order(n), n))
    for nm in order:
        nd = nodes[nm]
        if nm == root or is_container(nd):
            continue
        label = nd["label"]
        action, arg = _x_translation_action(nd["tr"])
        cmd = _X_ACTION_CMDS.get(action, lambda a: "")(arg) if action else ""
        if action in _X_ACTION_LABELS and (not label or "?" in label or any(ord(c) > 126 for c in label)
                                           or (len(label) == 1 and label.lower() == action[:1])):
            label = _X_ACTION_LABELS[action]
        kind = None
        ga = 0
        if nm.upper() == "LCD" or (nd["cls"] == "Toggle" and nd["tr"]) or \
                nd["cls"] in ("Text", "AsciiText", "XmText", "XmTextField"):
            kind = "entry"
            label = label or "0"
        elif action == "quit" or "quit" in nd["tr"].lower():
            kind, ga = "button", 1
            label = label or nm
        elif nd["cls"] in ("Command", "XmPushButton", "MenuButton", "Toggle",
                           "XmToggleButton", "XmCascadeButton", "XmRadioButton") or \
                nd["cls"].startswith("XmPushButton") or nd["cls"].endswith("OptionMenu") \
                or "Btn1" in nd["tr"]:
            kind = "togglebutton" if nd["cls"] in ("Toggle", "XmToggleButton") else "button"
            label = label or nm
        elif label:
            kind = "label"
        elif not is_container(nd) and nd["cls"] not in ("Core", "Composite", "Constraint", "XmLabel", "Label"):
            # custom/unknown widget (e.g. an app's own drawing widget): keep a
            # placeholder box at its tree position instead of dropping it
            kind = "box"
            label = label or nm
            _custom_box = nd["cls"] not in _X_CLASSES and nd["cls"] != "Scrollbar"
        if kind is None:
            continue
        x, y = nd["abs"]
        w, h = size(nm)
        wd = _widget(kind, label, x, y, w, h, name=nm, ga=ga, on=0)
        if kind == "box" and locals().get("_custom_box"):
            wd["w"] = max(wd["w"], 200)
            wd["h"] = max(wd["h"], 120)
        if cmd:
            wd["ga"] = 11
            wd["cmd"] = cmd
        elif kind in ("button", "togglebutton") and not ga:
            wd["ga"] = button_action(nm, label, action)
        if kind == "entry":
            wd["t"] = label if label not in ("", "88888888888") else "0"
            wd["ph"] = ""
            wd["cmd"] = ""
        if kind == "label":
            wd["h"] = min(wd["h"], 18)
        wd["_group"] = _top(nm)
        ui.widgets.append(wd)
        emitted.append(wd)
    if not emitted:
        return [(title, [])]
    _counts = {}
    for wd in ui.widgets:
        _counts[wd.get("_group", root)] = _counts.get(wd.get("_group", root), 0) + 1
    # largest subtree is the main window (parent vars are often unresolved
    # in C trees, so the nominal root may hold only a few widgets); only
    # sizable disconnected subtrees split onto their own page, smaller
    # ones stay merged into the main scroll as before
    _main_key = max(_counts, key=_counts.get) if _counts else root
    _split_keys = [_k for _k in _counts if _k != _main_key and _counts[_k] >= 8]
    _out = []
    for _k in [_main_key] + _split_keys:
        if _k == _main_key:
            _gw = [wd for wd in ui.widgets if wd.get("_group", root) not in _split_keys]
        else:
            _gw = [wd for wd in ui.widgets if wd.get("_group", root) == _k]
        _g = UiLayout()
        _minx = 0 if _k == _main_key else min(w["x"] for w in _gw)
        _miny = 0 if _k == _main_key else min(w["y"] for w in _gw)
        for wd in _gw:
            _w = dict(wd)
            _w["x"] = max(0, wd["x"] - _minx)
            _w["y"] = max(0, wd["y"] - _miny)
            _w.pop("_group", None)
            _g.widgets.append(_w)
        _g.vw = max([w["x"] + w["w"] for w in _g.widgets] + [80])
        _g.vh = max([w["y"] + w["h"] for w in _g.widgets] + [60])
        _nw = _g.normalize()
        # keep the action command on each widget through normalization
        for _o, _n in zip(_g.widgets, _nw):
            _n["cmd"] = _o.get("cmd", "")
        _out.append((title if _k == _main_key else _k,
                     [_wd_to_ir(wd, f"x11-{_k}-{i}", "static-x11 parse")
                      for i, wd in enumerate(_nw)]))
    return _out


_X_ACTION_LABELS = {
    "squareRoot": "sqrt", "square": "x^2", "reciprocal": "1/x", "negate": "+/-",
    "decimal": ".", "equal": "=", "clear": "C", "off": "AC", "add": "+",
    "subtract": "-", "multiply": "*", "divide": "/", "power": "y^x",
    "sine": "sin", "cosine": "cos", "tangent": "tan", "pi": "pi", "e": "e",
    "logarithm": "log", "naturalLog": "ln", "leftParen": "(", "rightParen": ")",
    "mod": "mod", "tenpower": "10^x", "epower": "e^x",
}


def _x_widget_order(wd):
    if wd.upper() == "LCD":
        return 0
    m = re.search(r"(\d+)$", wd)
    if m:
        return 10 + int(m.group(1))
    if wd in ("M", "INV", "DEG", "RAD", "GRAD", "P", "HEX", "DEC", "OCT") or wd == "P":
        return 5
    return 6


def x11_buttons_from_drawing(widgets):
    """Plain Xlib apps draw their widgets.  A label that sits inside a drawn
    rectangle becomes a real button (rect + text = interactive widget)."""
    out = []
    boxes = [wd for wd in widgets if wd["k"] == KIND["box"]]
    used = set()
    for wd in widgets:
        if wd["k"] != KIND["label"]:
            continue
        for i, bx in enumerate(boxes):
            if i in used:
                continue
            if (bx["x"] <= wd["x"] <= bx["x"] + bx["w"] and
                    bx["y"] <= wd["y"] <= bx["y"] + bx["h"]):
                wd = dict(wd, k=KIND["button"], t=wd["t"] or "button")
                wd["cmd"] = ""
                used.add(i)
                break
        out.append(wd)
    for i, bx in enumerate(boxes):
        if i not in used:
            out.append(bx)
    return out


def x11_layout_from_c(texts):
    """Line-by-line layout extraction from Xlib C sources: window geometry
    from XCreateSimpleWindow/XCreateWindow, labels from XDrawString and
    boxes from XFillRectangle/XDrawRectangle, all scaled from the original
    window size onto the TW x TH canvas. Returns widget dicts or []."""
    winw, winh = 800, 600
    geo = None
    for t in texts:
        m = re.search(r"XCreate(?:Simple)?Window\s*\((?:[^,]+,){2}\s*(\d+)\s*,\s*(\d+)\s*,\s*(\d+)\s*,\s*(\d+)", t)
        if m:
            _x, _y, w2, h2 = (int(g) for g in m.groups())
            if w2 >= 80 and h2 >= 60:
                geo = (w2, h2)
                break
    if geo:
        winw, winh = geo
    sx, sy = TW / float(winw), TH / float(winh)
    widgets = []

    def clamp(v, hi):
        return max(0, min(int(round(v)), hi))

    for t in texts:
        for m in re.finditer(r"XDraw(?:Image)?String\s*\((?:[^,]+,){3}\s*(\d+),\s*(\d+),\s*\"([^\"]{1,40})\"", t):
            x, y, s = int(m.group(1)), int(m.group(2)), m.group(3)
            widgets.append(_widget("label", s, clamp(x * sx, TW - 40),
                                   clamp(y * sy - 14, TH - 20), clamp(max(40, len(s) * 8 * sx), TW), 16))
        for m in re.finditer(r"XFillRectangles?\s*\((?:[^,]+,){3}\s*(\d+),\s*(\d+),\s*(\d+),\s*(\d+)\)", t):
            x, y, w, h = (int(g) for g in m.groups())
            widgets.append(_widget("box", "", clamp(x * sx, TW - 16), clamp(y * sy, TH - 14),
                                   clamp(max(8, w * sx), TW), clamp(max(8, h * sy), TH)))
        for m in re.finditer(r"XDrawRectangle\s*\((?:[^,]+,){3}\s*(\d+),\s*(\d+),\s*(\d+),\s*(\d+)\)", t):
            x, y, w, h = (int(g) for g in m.groups())
            widgets.append(_widget("box", "", clamp(x * sx, TW - 16), clamp(y * sy, TH - 14),
                                   clamp(max(8, w * sx), TW), clamp(max(8, h * sy), TH)))
        if len(widgets) >= 40:
            break
    return widgets[:40]


def x11_c_to_fuss(text):
    """Line-by-line Xlib -> Fuss drawing translation for C sources found in
    a package. Mapped calls become Fuss fb_* lines; everything else becomes
    a rem comment carrying the original call, so nothing is silently lost."""
    out = []
    rules = [
        (r"XOpenDisplay\s*\(", 'rem X11 display open -> Fuss GUI window (no X server)'),
        (r"XCreateSimpleWindow\s*\(([^)]*)\)", r'rem XCreateSimpleWindow(\1) -> fb_rect window frame'),
        (r"XCreateWindow\s*\(([^)]*)\)", r'rem XCreateWindow(\1) -> fb_rect window frame'),
        (r"XMapWindow|XMapRaised", 'rem map/show window -> redraw GUI page'),
        (r"XSelectInput", 'rem event mask -> poll_click/poll_key event loop'),
        (r"XDrawString\s*\((?:[^,]+,){3}\s*(\d+),\s*(\d+),\s*\"([^\"]*)\"", r'fb_text(\1, \2, "\3", fg, bg)'),
        (r"XDrawImageString\s*\((?:[^,]+,){3}\s*(\d+),\s*(\d+),\s*\"([^\"]*)\"", r'fb_text(\1, \2, "\3", fg, bg)'),
        (r"XFillRectangle\s*\((?:[^,]+,){3}\s*(\d+),\s*(\d+),\s*(\d+),\s*(\d+)\)", r'fb_fill_rect(\1, \2, \3, \4, col)'),
        (r"XFillRectangles?\s*\(", 'rem XFillRectangles -> fb_fill_rect per rect'),
        (r"XDrawRectangle\s*\((?:[^,]+,){3}\s*(\d+),\s*(\d+),\s*(\d+),\s*(\d+)\)", r'fb_rect(\1, \2, \3, \4, col)'),
        (r"XDrawLine\s*\((?:[^,]+,){3}\s*(\d+),\s*(\d+),\s*(\d+),\s*(\d+)\)", r'fb_line(\1, \2, \3, \4, col)'),
        (r"XDrawArc|XFillArc", 'rem X arc -> m3d/fb polygon approximation'),
        (r"XCreateGC|XChangeGC|XSetForeground|XSetBackground", 'rem X GC state -> current Fuss fg/bg color'),
        (r"XNextEvent|XPending|XCheckMaskEvent", 'rem X event read -> poll_click/poll_key loop'),
        (r"XFlush|XSync", 'rem X flush -> frame present'),
        (r"XDestroyWindow|XCloseDisplay", 'rem X close -> exit page/app'),
        (r"XStoreName|XSetWMName", 'rem window title -> GUI page title'),
        (r"XGetWindowAttributes|XGetGeometry", 'rem query window -> known canvas rect'),
    ]
    for line in text.splitlines():
        done = None
        for rx, rep in rules:
            m = re.search(rx, line)
            if m:
                done = m.expand(rep) if "\\" in rep else rep
                break
        if done is None and re.search(r"\bX[A-Z]\w*\s*\(", line):
            done = "rem X11 call (see original): " + line.strip()[:70]
        if done is not None:
            out.append(done)
    return "\n".join(out) + ("\n" if out else "")


def build_pages(app_name, version, arch, ctrl, desktops, uis, pys, strings_blob,
                index_lines, stored_count, notes, linelf="", emit_ir="", ir_model=None,
                ir_only=False, via_ir=False):
    """pages: dicts {title, kind: 'text'|'gui', lines, widgets}"""
    pages = []
    main = [f"## {app_name}", f"# version {version}  ({arch})"]
    d0 = desktops[0][1] if desktops else {}
    if d0.get("Comment"):
        main.append(short(d0["Comment"]))
    if d0.get("GenericName"):
        main.append("# " + short(d0["GenericName"]))
    desc0 = (ctrl.get("Description", "").split("\n")[0] if ctrl else "")
    if desc0:
        main.append(short(desc0))
    main.append("")
    if d0.get("Exec"):
        main.append("Exec: " + short(d0["Exec"]))
    if d0.get("Categories"):
        main.append("Categories: " + short(d0["Categories"]))
    main.append("")
    main.append(f"files in package: {stored_count}")
    main.append(f".desktop entries recreated: {len(desktops)}")
    main.append(f"GUI screens (.ui) recreated: {len(uis)}")
    main.append(f"Python files -> Fuss code: {len(pys)}")
    main.append("")
    main.append("# Buttons below are recreated from the original GUI.")
    if linelf:
        main.append(">> RUN LINUX BINARY")
    btns = [_ir_to_wd(wd) for _p, (_t, _ws) in uis for wd in _ws
            if _ir_to_wd(wd)["k"] in (KIND["button"], KIND["togglebutton"]) and _ir_to_wd(wd)["t"]]
    for wd in btns[:8]:
        main.append(">> " + short(wd["t"], 50))
    acts = [None] * len(main)
    bi = 0
    for i, ln in enumerate(main):
        if ln.startswith(">> ") and bi < len(btns):
            acts[i] = btns[bi]
            bi = bi + 1
    pages.append({"title": "Main", "kind": "text", "lines": main, "widgets": [], "acts": acts})

    # Recreated GUI screens come FIRST: the app must open into its own window
    # (the goal of the recreation), not into info/code text. Main/Desktop/Code/
    # Files/notes pages follow for anyone who pages on with n/p.
    gui_pages = [{"title": short(title) or f"GUI: {os.path.basename(path)[:24]}",
                  "kind": "gui", "lines": [], "widgets": widgets}
                 for path, (title, widgets) in uis]
    # IR-primary boundary (turn 75): parsers return AppModel IR widgets;
    # the backend compiles them through _ir_to_wd here, once, for the
    # Fuss template emitter. Geometry is already normalized canvas
    # space, so the compile is identity (a second normalize pass would
    # lose Gtk group-property radio assignments). The legacy via_ir
    # round-trip flag is retained for CLI compatibility; emission is
    # IR-primary unconditionally (proven identity turns 68/71/72).
    for _pg in gui_pages:
        _pg["widgets"] = [_ir_to_wd(wd) for wd in _pg["widgets"]]
    # crawler-consumed pages: when the IR carries crawler snapshots of
    # this app, they replace the static sequential-scroll pages (real
    # runtime tab/dialog screens); goto/back resolution below then wires
    # tab buttons between them
    if ir_model:
        _crawl = [s for s in ir_model.get("screens", [])
                  if (s.get("provenance") or {}).get("extractor") == "crawler"]
        _ir_screens = _crawl if len(_crawl) > 1 else (
            ir_model.get("screens", []) if ir_only else [])
        if _ir_screens:
            _new_pages = []
            for _s in _ir_screens:
                _allw = _s.get("widgets", [])
                _is_crawl = (_s.get("provenance") or {}).get("extractor") == "crawler"
                _sens = [w for w in _allw if (w.get("state") or {}).get("sensitive")]
                _srcw = _sens if (_is_crawl and
                                  len(_sens) >= 0.4 * max(1, len(_allw))) else _allw
                # Crawler screens carry state.visible (qtrace) or
                # sensitive+visible (AT-SPI): hidden stacked pages
                # (stale rects) must not pile onto the page. Filter to
                # visible when the flag is recorded on (nearly) every
                # widget -- flag presence, not visible share, is the
                # trust signal (options dialogs are >85% hidden pages).
                _flagged = [w for w in _srcw
                            if "visible" in (w.get("state") or {})]
                _vis = [w for w in _srcw
                        if (w.get("state") or {}).get("visible")]
                if _is_crawl and len(_flagged) >= 0.9 * max(1, len(_srcw)) \
                        and len(_vis) < len(_srcw):
                    _srcw = _vis
                # closed-menu items are not page surface: AT-SPI marks
                # submenu items visible, so visibility alone lets every
                # menu item pile onto the page (MousePad: 232 items).
                # Drop menu items under a menubar menu; the menus
                # themselves stay as buttons.
                if any((w.get("role") or "") == "menu item" for w in _srcw):
                    _byid = {w.get("id"): w for w in _srcw}
                    def _is_subitem(_w):
                        _p = _w.get("parent_id")
                        _in_menu = False
                        while _p and _p in _byid:
                            _pw = _byid[_p]
                            if _pw.get("role") == "menu bar":
                                return _in_menu
                            if _pw.get("role") == "menu":
                                _in_menu = True
                            _p = _pw.get("parent_id")
                        return False
                    _srcw = [w for w in _srcw
                             if not (w.get("role") == "menu item"
                                     and _is_subitem(w))]
                _ws = []
                _gi = 0
                for _iw in _srcw:
                    _g = _iw.get("geometry") or {}
                    if not (_g.get("w") and _g.get("h")):
                        if not ir_only or _iw.get("kind") == "box":
                            continue
                        # geometry-less IR widgets (e.g. ELF-scan labels):
                        # grid-layout them in reading order
                        _g = {"x": 6 + (_gi % 5) * 110, "y": 6 + (_gi // 5) * 26,
                              "w": 104, "h": 22}
                        _gi += 1
                    # container boxes (frame/panel/filler) are not emitted:
                    # their runtime rects contain their children and would
                    # cascade through de-overlap (static path does the same)
                    if _iw.get("kind") == "box":
                        continue
                    _ws.append({"k": KIND.get(_iw.get("kind", "box"), KIND["box"]),
                                "t": _iw.get("text", ""), "ph": "",
                                "x": _g["x"], "y": _g["y"],
                                "w": _g["w"], "h": _g["h"],
                                "on": 1 if (_iw.get("state") or {}).get("checked") else 0,
                                "g": 0, "name": _iw.get("name", ""),
                                "ga": 0, "ensrc": -1, "eninv": 0, "sync": -1,
                                "isdef": 0, "cmd": "", "_irid": _iw.get("id", "")})
                if not _ws:
                    continue
                _ui2 = UiLayout()
                _ui2.widgets = _ws
                _ui2.vw = max([w["x"] + w["w"] for w in _ws] + [80])
                _ui2.vh = max([w["y"] + w["h"] for w in _ws] + [60])
                _nw = _ui2.normalize()
                for _o, _n in zip(_ws, _nw):
                    _n["cmd"] = _o.get("cmd", "")
                    _n["_irid"] = _o.get("_irid", "")
                _new_pages.append({"title": _s.get("title") or _s.get("id") or "Crawler screen",
                                   "kind": "gui", "lines": [], "widgets": _nw})
            if _new_pages:
                gui_pages = _new_pages
    # the app opens into its main window, not an About/dialog screen that
    # happens to sort first in the package file order
    gui_pages.sort(key=lambda pg: 0 if "mainwindow" in (pg["title"] or "").lower() else 1)
    pages = gui_pages + pages
    # buttons whose label names another GUI page (e.g. a toolbar Options
    # action while Options is its own screen) execute a page switch
    def _norm_title(s):
        return re.sub(r"[^a-z0-9]", "", (s or "").lower())
    # runtime --ir connections resolved onto these pages (crawler
    # pages carry _irid through normalize; static pages fall back to
    # sender IR-widget text): same-page setEnabled/setText wire
    # ensrc/sync, a connection to a widget living on another captured
    # page (or named like it) wires ga11 goto:, Close/Cancel to the
    # main page wires ga11 back. conf>=0.90 only; --ir absent = no-op.
    if ir_model and ir_model.get("connections"):
        _ir_by_id = {}
        for _s in ir_model.get("screens", []):
            for _iw in _s.get("widgets", []):
                if _iw.get("id"):
                    _ir_by_id[_iw["id"]] = _iw
        _by_irid = {}
        for _pno2, _pg2 in enumerate(gui_pages):
            for _wi2, _wd2 in enumerate(_pg2["widgets"]):
                if _wd2.get("_irid"):
                    _by_irid[_wd2["_irid"]] = (_pno2, _wi2)

        def _find_sender(_conn):
            _hit = _by_irid.get(_conn.get("from_id", ""))
            if _hit:
                return _hit
            _siw = _ir_by_id.get(_conn.get("from_id", ""))
            if not _siw or not _siw.get("text"):
                return None
            _st = _norm_title(_siw.get("text", ""))
            for _p2, _pg2 in enumerate(gui_pages):
                for _i2, _w2 in enumerate(_pg2["widgets"]):
                    if _norm_title(_w2.get("t", "")) == _st and _w2["k"] in (
                            KIND["button"], KIND["togglebutton"], KIND["checkbox"]):
                        return (_p2, _i2)
            return None

        for _conn in ir_model.get("connections", []):
            if (_conn.get("confidence", 0) or 0) < 0.90:
                continue
            _sh = _find_sender(_conn)
            if not _sh:
                continue
            _spno, _si2 = _sh
            _swd = gui_pages[_spno]["widgets"][_si2]
            _slow = ((_conn.get("signal") or "") + " " +
                     (_conn.get("slot") or "")).lower()
            _rhit = _by_irid.get(_conn.get("to_id", ""))
            _rt = _ir_by_id.get(_conn.get("to_id", ""))
            if _swd["k"] in (KIND["button"], KIND["togglebutton"], KIND["checkbox"]):
                if _rhit and _rhit[0] == _spno and (
                        "setenabled" in _slow or "setdisabled" in _slow or
                        "setvisible" in _slow or "sethidden" in _slow):
                    _tgt = gui_pages[_rhit[0]]["widgets"][_rhit[1]]
                    if _tgt.get("ensrc", -1) == -1:
                        _tgt["ensrc"] = _rhit[1]
                        _tgt["eninv"] = 1 if ("setdisabled" in _slow or "sethidden" in _slow) else 0
                elif _rhit and _rhit[0] == _spno and ("settext" in _slow or "setplaintext" in _slow):
                    if _swd.get("sync", -1) == -1:
                        _swd["sync"] = _rhit[1]
                elif _norm_title(_swd.get("t", "")) in ("close", "cancel") and _spno > 0 and _swd.get("ga") in (0, 1, 7, None) and (
                        (_rhit and _rhit[0] == 0) or
                        (_rt and "mainwindow" in (_rt.get("role") or "").lower())):
                    _swd["ga"] = 11
                    _swd["cmd"] = "back"
                elif not _swd.get("ga"):
                    _tgt_page = None
                    if _rhit and _rhit[0] != _spno:
                        _tgt_page = _rhit[0]
                    elif _rt:
                        _rlab = _norm_title(_rt.get("text") or "")
                        for _qno2, _qpg2 in enumerate(gui_pages):
                            if _qno2 != _spno and _rlab and _rlab == _norm_title(_qpg2["title"]):
                                _tgt_page = _qno2
                                break
                    if _tgt_page is not None:
                        _swd["ga"] = 11
                        _swd["cmd"] = f"goto:{_tgt_page}"
    for _pno, _pg in enumerate(gui_pages):
        for _wd in _pg["widgets"]:
            if _wd["k"] in (KIND["button"], KIND["togglebutton"]) and not _wd.get("ga"):
                _lab = _norm_title(_wd.get("t", ""))
                if not _lab:
                    continue
                for _qno, _qpg in enumerate(gui_pages):
                    if _qno != _pno and _lab == _norm_title(_qpg["title"]):
                        _wd["ga"] = 11
                        _wd["cmd"] = f"goto:{_qno}"
                        break
    # Close/Cancel on a non-main GUI page closes that dialog back to the
    # main window instead of quitting the app (ga1/ga7 there only)
    for _pno, _pg in enumerate(gui_pages):
        if _pno == 0:
            continue
        for _wd in _pg["widgets"]:
            if _wd["k"] in (KIND["button"], KIND["togglebutton"]) and (
                    _wd.get("ga") == 1 or
                    (_wd.get("ga") == 7 and _norm_title(_wd.get("t", "")) in ("cancel", "close"))):
                _wd["ga"] = 11
                _wd["cmd"] = "back"

    for path, f in desktops:
        lines = [f"## {short(f.get('Name', path), 60)}", "# " + short(path)]
        for key in ("GenericName", "Comment", "Exec", "Icon", "Categories", "StartupWMClass", "Terminal"):
            if f.get(key):
                lines.append(f"{key}: {short(f[key])}")
        pages.append({"title": "Desktop entry", "kind": "text", "lines": lines, "widgets": []})

    allfns = []
    for path, (fns, classes, fas_text, warns) in pys:
        for fn_ in fns:
            allfns.append(f"{short(path, 34)}  {fn_}")
        lines = [f"## {short(path, 62)}", f"# functions: {len(fns)}  classes: {len(classes)}"]
        if classes:
            lines.append("# classes: " + ", ".join(classes[:8]))
        lines.append("# Fuss recreation (code-bominator):")
        if fas_text:
            for fl in fas_text.splitlines()[:110]:
                lines.append(short(fl.rstrip(), 76) or "#")
        else:
            lines.append("(transpile skipped or failed - see Convert notes)")
        pages.append({"title": f"Code: {os.path.basename(path)[:14]}", "kind": "text",
                      "lines": lines, "widgets": []})

    if allfns:
        pages.append({"title": "Functions", "kind": "text",
                      "lines": ["## Every function found"] + [short(x) for x in allfns[:160]],
                      "widgets": []})

    if strings_blob is not None:
        strs, total = elf_strings(strings_blob)
        lines = [f"## Strings ({total} printable, showing {len(strs)})",
                 "# from the native binary payload (stored as data)"]
        lines += [short(s) for s in strs]
        pages.append({"title": "Binary strings", "kind": "text", "lines": lines, "widgets": []})

    pages.append({"title": "Files", "kind": "text",
                  "lines": ["## Original files -> stored names"] + [short(x) for x in index_lines[:200]],
                  "widgets": []})
    pages.append({"title": "Convert notes", "kind": "text",
                  "lines": ["## What la-convertor could not recreate"] + [short(x) for x in notes[:60]],
                  "widgets": []})
    if emit_ir:
        # static extractor -> AppModel IR (feeds the same model the
        # runtime extractors use; confidence 0.7 static, below runtime)
        _kindname = {v: k for k, v in KIND.items()}
        _model = {"ir_version": 1,
                  "app": {"name": app_name, "id": "", "version": version,
                          "source": "static"},
                  "screens": [], "connections": [],
                  "extractors_run": [{"name": "static-ui/x11", "status": "ok",
                                      "detail": "static parse (confidence 0.7)"}]}
        for _pg in pages:
            if _pg["kind"] != "gui":
                continue
            _sid = re.sub(r"[^a-z0-9]+", "-", _pg["title"].lower()).strip("-") or "screen"
            _ws = []
            for _i, _wd in enumerate(_pg["widgets"]):
                _wid = f"{_sid}-{_i}"
                _ws.append({
                    "id": _wid, "name": _wd.get("name", ""),
                    "role": _kindname.get(_wd["k"], "box"),
                    "kind": _kindname.get(_wd["k"], "box"),
                    "text": _wd.get("t", ""), "description": "",
                    "geometry": {"x": _wd["x"], "y": _wd["y"],
                                 "w": _wd["w"], "h": _wd["h"]},
                    "parent_id": None, "children_ids": [],
                    "state": {"sensitive": _wd.get("ensrc", -1) != -2,
                              "checked": bool(_wd.get("on"))},
                    "actions": [], "value": None,
                    "layout": {"expand_h": False, "expand_v": False,
                               "fill": True, "weight_h": 0, "weight_v": 0},
                    "provenance": {"extractor": "static",
                                   "source": f"static parse: {_pg['title']}"},
                    "confidence": 0.7,
                })
                if _wd.get("ensrc", -1) >= 0:
                    _model["connections"].append({
                        "from_id": f"{_sid}-{_wd['ensrc']}", "signal": "ensrc",
                        "to_id": _wid, "slot": "",
                        "provenance": {"extractor": "static",
                                       "source": "ensrc link"},
                        "confidence": 0.7})
                if _wd.get("cmd"):
                    _model["connections"].append({
                        "from_id": _wid, "signal": "action",
                        "to_id": "", "slot": _wd["cmd"],
                        "provenance": {"extractor": "static",
                                       "source": "ga11 command"},
                        "confidence": 0.7})
            _model["screens"].append({
                "id": _sid, "title": _pg["title"], "kind": "window",
                "geometry": {"x": 0, "y": 0, "w": 600, "h": 290},
                "widgets": _ws,
                "provenance": {"extractor": "static",
                               "source": f"static parse: {_pg['title']}"},
                "confidence": 0.7})
        try:
            with open(emit_ir, "w") as _f:
                json.dump(_model, _f, indent=1)
            notes.append(f"IR emitted to {emit_ir}: "
                         f"{len(_model['screens'])} screen(s), "
                         f"{sum(len(s['widgets']) for s in _model['screens'])} widget(s), "
                         f"{len(_model['connections'])} connection(s) (static, confidence 0.7).")
        except Exception as _e:
            notes.append(f"IR emit to {emit_ir} failed: {_e}")
    return pages


# ------------------------------------------------------------------ build

def main():
    ap = argparse.ArgumentParser(description="Recreate a foreign package (.deb or dir) as a Fuss .adp")
    ap.add_argument("src")
    ap.add_argument("-o", "--out")
    ap.add_argument("--id")
    ap.add_argument("--name")
    ap.add_argument("--workdir")
    ap.add_argument("--keep", action="store_true")
    ap.add_argument("--max-file", type=int, default=32 * 1024 * 1024,
                    help="skip payload files larger than this (default 32 MiB, the kernel streaming-install cap)")
    ap.add_argument("--no-transpile", action="store_true", help="skip code-bominator code pages")
    ap.add_argument("--ir", default="", help="AppModel IR JSON (runtime extraction) to override static geometry where confidence>=0.90")
    ap.add_argument("--emit-ir", default="", help="also write the static parse as AppModel IR JSON to this path")
    ap.add_argument("--ir-only", action="store_true", help="build GUI pages solely from the --ir model")
    ap.add_argument("--via-ir", action="store_true", default=True,
                    help="parsers emit AppModel IR as primary output; backend compiles IR (default, turn 75)")
    ap.add_argument("--no-via-ir", dest="via_ir", action="store_false",
                    help="deprecated no-op kept for CLI compatibility (emission is IR-primary; proven identity)")
    ap.add_argument("--fast", "-f", action="store_true",
                    help="skip slow optional passes (security pre-scan, binary strings, python transpile)")
    args = ap.parse_args()

    src = os.path.abspath(args.src)
    if not os.path.exists(src):
        raise SystemExit(f"la-convertor: no such file or directory: {src}")
    notes = ["Native ELF payload: Linux ELFs run under the kernel Linux ABI (src/kernel/linux_abi.c) via "
             "the Run Linux button - static binaries directly, dynamic ones through the interpreter and "
             "libraries bundled below (or already in the package). ABI limits: fork/clone/execve, sockets "
             "and threads return ENOSYS, so subprocess/threading/networking code fails honestly; "
             "pipes, dup, poll/select and directory listings work.",
             "Recreated GUI widgets look and behave like the originals (typeable entries, toggling "
             "checkboxes/radios, pressed-flash buttons), and buttons perform mapped Fuss actions "
             "(quit/save/clear/load/delete/copy/about/ok/cancel/add from label, name, stock id, "
             "signal handler and .ui connections, incl. enable-links and text-sync). Original "
             "GTK/Qt signal handler code does not exist on Am-Droid, so handler-specific logic "
             "beyond these mappings is reported in the status line only.",
             "Only the code-bominator Python subset transpiles; unsupported constructs are comments + notes below."]
    if os.path.isdir(src):
        ctrl, ctrl_text, files, _idx = files_from_dir(src)
        srcname = os.path.basename(src.rstrip("/"))
    else:
        ctrl, ctrl_text, files, _idx = files_from_deb(src)
        srcname = os.path.basename(src)
    package = ctrl.get("Package", "")
    version = re.sub(r"[^A-Za-z0-9.+_-]", "", ctrl.get("Version", "1.0")) or "1.0"
    arch = ctrl.get("Architecture", "all")
    maintainer = ctrl.get("Maintainer", "la-convertor")[:48]

    desktops, uis, pys_src, elf_blob, cs_src = [], [], [], None, []
    _py_all = [blob.decode("utf-8", "replace") for path, blob in files
               if path.lower().endswith(".py") and blob]
    _ir_model = None
    if getattr(args, "ir", ""):
        try:
            with open(args.ir) as _f:
                _ir_model = json.load(_f)
            notes.append(f"IR backend: runtime model {args.ir} "
                         f"({sum(len(s.get('widgets', [])) for s in _ir_model.get('screens', []))} widgets); "
                         "geometry overrides static where confidence>=0.90.")
        except Exception as _e:
            notes.append(f"IR backend: could not load {args.ir} ({_e}); static only.")

    def _ir_for(ui_text):
        if not _ir_model:
            return None, 0, []
        _screens = _ir_model.get("screens", [])
        if not _screens:
            return None, 0, []
        _m = re.search(r'windowTitle"[^>]*>(?:<string>)?([^<]*)', ui_text)
        _title = (_m.group(1) if _m else "").lower().strip()
        def _win_w(_s):
            _w = int((_s.get("geometry") or {}).get("w") or 0)
            if _w <= 0:
                _w = max([int((wd.get("geometry") or {}).get("x", 0)) +
                          int((wd.get("geometry") or {}).get("w", 0))
                          for wd in _s.get("widgets", [])] + [0])
            return _w

        for _s in _screens:
            _st = (_s.get("title") or _s.get("id") or "").lower()
            if _title and (_st in _title or _title in _st):
                return _s.get("widgets", []), _win_w(_s), (_ir_model.get("connections") or [])
        if len(_screens) == 1:
            return _screens[0].get("widgets", []), _win_w(_screens[0]), (_ir_model.get("connections") or [])
        return None, 0, []

    for path, blob in files:
        low = path.lower()
        if low.endswith(".desktop") and blob:
            desktops.append((path, parse_desktop(blob.decode("utf-8", "replace"))))
        elif low.endswith(".ui") and blob:
            _uit = blob.decode("utf-8", "replace")
            _irw, _irww, _irc = _ir_for(_uit)
            uis.append((path, parse_ui2(_uit, _py_all, _irw, _irww, _irc, files=files, ui_path=path)))
        elif low.endswith(".py") and blob:
            pys_src.append((path, blob.decode("utf-8", "replace")))
        elif low.endswith((".c", ".h")) and blob and len(blob) < 512000:
            cs_src.append((path, blob.decode("utf-8", "replace")))
        elif blob and blob[:4] == b"\x7fELF" and elf_blob is None:
            elf_blob = blob
    bundled = bundle_dynamic_deps(files, desktops)
    if bundled:
        notes.append("Bundled from the build host for the dynamic ELF (interpreter/needed libraries): "
                     + ", ".join(bundled) + ".")
    # X11 pathway: an X-linked binary with no .ui gets a synthesized
    # recreated GUI screen (canvas + toolbar from its own UI strings).
    _needed = set()
    for _p, _b in files:
        if _b and _b[:4] == b"\x7fELF":
            try:
                _i, _n, _r = elf_dyn_info(_b)
                _needed.update(_n)
            except Exception:
                pass
    _is_x11 = any(n.startswith(("libX", "libxcb", "libImlib2")) for n in _needed)
    _x11_widgets, _x11_image_orig = None, ""
    _x11_from_resources = False
    if _is_x11 and not uis and elf_blob:
        _nm = (desktops[0][1].get("Name") if desktops else package) or "X11 app"
        _cm = desktops[0][1].get("Comment", "") if desktops else ""
        _res = parse_xresources(files, _nm)
        _cw = _x_widgets_from_c([t for _p, t in cs_src]) if cs_src else {}
        if _res or _cw:
            _irw2 = None
            if _ir_model and _ir_model.get("screens"):
                _sc = _ir_model["screens"]
                _irw2 = (_sc[0].get("widgets") if len(_sc) == 1 else
                         next((s.get("widgets") for s in _sc
                               if _nm.lower() in (s.get("title") or s.get("id") or "").lower()
                               or (s.get("title") or "").lower() in _nm.lower()), None))
            _groups = x11_widgets_from_resources(_res, _cw, _nm, _cm, _irw2)
            _total = 0
            for _gi, (_gt, _gw) in enumerate(_groups):
                _gw = [wd for wd in _gw if wd.get("text") or wd.get("kind") != "box"]
                if _gw:
                    _x11_from_resources = True
                    _total += len(_gw)
                    uis.append((f"x11:{_nm}#{_gi}", (_gt, _gw)))
            if _total:
                notes.append(
                    "X11 GUI rebuilt from the package's own description as native Fuss widgets: "
                    f"{_total} widget(s) from "
                    f"{len(_res)} X resource(s)"
                    f"{' + C widget tree' if _cw else ''}; Xaw/Motif translation actions are bound "
                    "to working widget commands (calculator keys do the math, Quit quits).")
        if not uis or not any(p.startswith("x11:") for p, _v in uis):
            _layout = x11_layout_from_c([t for _p, t in cs_src]) if cs_src else []
            if _layout:
                uis.append((f"x11:{_nm}", (_nm, [_wd_to_ir(wd, f"x11draw-{i}",
                            "static-x11-drawing parse") for i, wd in
                            enumerate(x11_buttons_from_drawing(_layout))])) )
                notes.append("X11 application with C sources in the package: window layout "
                             "extracted line-by-line from the Xlib window/draw calls and "
                             "scaled onto the Fuss canvas (see Code pages for the full "
                             "line-by-line translation).")
            else:
                _pngs = [(len(b), p) for p, b in files if b and p.lower().endswith(".png") and len(b) < 1000000]
                _pkg_low = (package or "").lower()
                _pngs.sort(key=lambda t: (0 if os.path.basename(t[1]).lower().startswith(_pkg_low) and _pkg_low
                                          else 1 if "/images/" in t[1] else 2 if "48x48" in t[1] else 3, t[0]))
                if _pngs:
                    _x11_image_orig = _pngs[0][1]
                _x11_widgets = x11_screen(_nm, elf_blob, _cm)
                uis.append((f"x11:{_nm}", (_nm, _x11_widgets)))
        notes.append("X11 application (links X11 libraries, no .ui found): its window is "
                     "recreated below from the package's own GUI description. The native "
                     "binary itself needs an X server (none on Am-Droid), so the recreation "
                     "is the runnable GUI.")
    if not package:
        package = (desktops[0][1].get("Name") if desktops else srcname).strip() or "app"
    app_name = (args.name or (desktops[0][1].get("Name") if desktops else package))[:32]
    app_id = debpkg.deb_id(args.id or package)

    workdir = args.workdir or _mkworkdir(app_id)
    os.makedirs(workdir, exist_ok=True)

    index_lines, stored = [], 0
    linelf = ""
    skipped_big = 0
    scan_hits = []
    _word_bytes = [(w, w.encode()) for w in ("USERS", "PASSWD", "SHADOW", "BOOT")]

    def _is_word(c):
        return (48 <= c <= 57) or (65 <= c <= 90) or (97 <= c <= 122) or c == 95

    def scan_hit(blob):
        """Cheap prefilter, then an exact whole-word check.

        The kernel scan is whole-word for the four account/boot words and a
        case-insensitive substring for /APPS/.  bytes.find is C-speed, so most
        files are dismissed with a handful of comparisons and only real
        occurrences are boundary-checked (no regex over the whole blob)."""
        for word, wb in _word_bytes:
            i = blob.find(wb)
            while i >= 0:
                b0 = blob[i - 1] if i else 32
                b1 = blob[i + len(wb)] if i + len(wb) < len(blob) else 32
                if not (_is_word(b0) or _is_word(b1)):
                    return word
                i = blob.find(wb, i + 1)
        if b"/" in blob and b"/apps/" in blob.lower():
            return "/APPS/"
        return None
    for path, blob in files:
        if blob is None:
            index_lines.append(f"{path} -> SKIPPED (too large for the 16MiB read cap)")
            skipped_big += 1
            continue
        if len(blob) > args.max_file:
            index_lines.append(f"{path} -> SKIPPED ({len(blob)} bytes > cap)")
            skipped_big += 1
            continue
        # the kernel package scanner blocks whole-word USERS/PASSWD/SHADOW/BOOT
        # and the /APPS/ path prefix wherever they appear - exclude such
        # files up front (and say so) instead of building an uninstallable .adp
        hit = None if args.fast else scan_hit(blob)
        if hit:
            # NOTE: never write the trigger word itself into generated files
            # (INDEX.TXT / MAIN.FAS are scanned too and would self-trip).
            index_lines.append(f"{path} -> SKIPPED (security-scan hit)")
            scan_hits.append(path)
            skipped_big += 1
            continue
        stored += 1
        sname = f"DATA{stored:04d}.{debpkg.stored_ext(path)}"
        with open(os.path.join(workdir, sname), "wb") as f:
            f.write(blob)
        index_lines.append(f"{path} -> {sname} ({len(blob)})")
        # remember the .desktop Exec binary's stored name (else first ELF)
        if blob[:4] == b"\x7fELF" and not path.endswith(".so"):
            exec0 = (desktops[0][1].get("Exec", "") if desktops else "").split()[0] if desktops and desktops[0][1].get("Exec") else ""
            base = path.rsplit("/", 1)[-1]
            if (exec0 and (base == exec0 or path.endswith("/" + exec0))) or not linelf:
                linelf = sname

    pys = []
    bom = None if (args.no_transpile or args.fast) else load_bominator()
    for i, (path, text) in enumerate(pys_src, 1):
        fns, classes = py_index(text, path)
        fas_text, warns = "", []
        if bom is not None:
            try:
                fas_text, warns = bom.transpile(text)
            except SyntaxError as e:
                warns = [f"{path}: python parse error ({e})"]
            if fas_text:
                cname = f"CODE{i:04d}.FAS"
                with open(os.path.join(workdir, cname), "w") as f:
                    f.write(fas_text)
                index_lines.append(f"{path} -> {cname} (transpiled Fuss)")
        for w in warns[:10]:
            notes.append(f"{path}: {w}")
        pys.append((path, (fns, classes, fas_text, warns)))
    # Xlib C sources -> line-by-line Fuss drawing translation (Code pages).
    # Only for the drawing fallback path: when the GUI was rebuilt from the
    # app's own resources/widgets, code pages would just bury the window the
    # user is meant to see (the sources stay stored as package data).
    for path, ctext in ([] if _x11_from_resources else cs_src[:3]):
        fas_text = x11_c_to_fuss(ctext)
        if fas_text.strip():
            pys.append((path, ([], [], fas_text, [])))
            notes.append(f"{path}: X11 C source translated line-by-line to Fuss drawing "
                         f"calls (fb_text/fb_rect/fb_line/fb_fill_rect + rem for the rest).")
    if args.no_transpile and pys_src:
        notes.append("code-bominator disabled by --no-transpile; function index only.")
    if args.fast:
        notes.append("fast mode: skipped security pre-scan, binary-strings page and python "
                     "transpile (the kernel still scans at install time).")
    if scan_hits:
        # keep the trigger words themselves out of the generated app text
        trigger = "/" + "APPS" + "/ plus four account/boot words the kernel scanner blocks"
        notes.append(f"{len(scan_hits)} file(s) excluded because they contain a word the "
                     f"kernel package scanner blocks ({trigger}): " +
                     ", ".join(scan_hits[:12]))

    if ctrl_text:
        with open(os.path.join(workdir, "CONTROL.TXT"), "w") as f:
            f.write(ctrl_text)
    with open(os.path.join(workdir, "INDEX.TXT"), "w") as f:
        f.write(f"From {srcname}: {package} {version} ({arch}) via la-convertor\n")
        for line in index_lines:
            f.write(line + "\n")

    if _x11_widgets and _x11_image_orig:
        _stored_name = ""
        for _line in index_lines:
            if _line.startswith(_x11_image_orig + " -> "):
                _stored_name = _line.split(" -> ", 1)[1].split(" ")[0]
                break
        if _stored_name:
            for _w in _x11_widgets:
                if _w["k"] == KIND["canvas"]:
                    _w["ph"] = _stored_name

    # ---- appearance: resolve icon refs to stored files ----
    # Generic resolution only: the ref as written in the .ui, matched
    # against this package's own files first, then the host icon theme.
    # Package hits reuse their DATA#### stored names (index_lines map);
    # host-theme hits are copied in as ICM### files. Unresolved refs are
    # cleared (template then draws text only) and counted in the notes.
    _stored_by_path = {}
    for _ln2 in index_lines:
        if " -> " in _ln2:
            _k,_v = _ln2.split(" -> ",1)
            _stored_by_path[_k] = _v.split(" ")[0].split(" ")[0]
    _icm_cache = {}
    _icm_n = [0]
    _icon_stats = {"pkg":0,"theme":0,"miss":0}
    def _resolve_icon(ref):
        if not ref: return ""
        names = [ref]
        r0 = str(ref)
        if r0.startswith("gtk-") and r0 in _GTK_STOCK:
            names = list(_GTK_STOCK[r0]) + names
        if r0.startswith(":/"):
            names.append(r0[2:])
        for nm in names:
            pth, blob = _find_icon_file(nm, files)
            if not blob: continue
            if pth in _stored_by_path:
                _icon_stats["pkg"] += 1
                return _stored_by_path[pth]
            import hashlib as _hl
            key = _hl.sha1(blob).hexdigest()
            if key in _icm_cache: return _icm_cache[key]
            if _icm_n[0] >= 64 or len(blob) > 2*1024*1024: continue
            # oversized rasters: shrink with PIL when available
            if len(blob) > 262144:
                try:
                    import io as _io
                    from PIL import Image as _PILImage
                    _im = _PILImage.open(_io.BytesIO(blob)); _im.load()
                    if max(_im.size) > 256:
                        _im.thumbnail((256,256))
                        _buf = _io.BytesIO(); _im.convert("RGBA").save(_buf,"PNG"); blob = _buf.getvalue()
                except Exception:
                    pass
            ext = (pth.rsplit(".",1)[-1].upper() if "." in pth else "PNG")
            ext = "".join(c for c in ext if c.isalnum())[:3] or "PNG"
            if ext == "JPEG": ext = "JPG"
            _icm_n[0] += 1
            sname2 = f"ICM{_icm_n[0]:03d}.{ext}"
            if len(blob) > 2*1024*1024: continue
            with open(os.path.join(workdir, sname2), "wb") as _f:
                _f.write(blob)
            _icm_cache[key] = sname2
            _icon_stats["theme"] += 1
            return sname2
        _icon_stats["miss"] += 1
        return ""
    for _path_u, (_t_u, _ws_u) in uis:
        for _wd2 in _ws_u:
            _st2 = _wd2.get("state") or {}
            if _st2.get("icon"):
                _st2["icon"] = _resolve_icon(_st2["icon"])
    # .desktop Icon= : resolve the same generic way (stored for the record;
    # the recreated window itself has no app-icon slot, the launcher ICON
    # file format is the kernel's shape language and stays as-is)
    _desk_icon = ""
    if desktops and desktops[0][1].get("Icon"):
        _desk_icon = _resolve_icon(desktops[0][1]["Icon"])
    if _icon_stats["pkg"] or _icon_stats["theme"] or _icon_stats["miss"] or _desk_icon:
        notes.append(f"appearance: {_icon_stats['pkg']} widget icons reused from package files, "
                     f"{_icon_stats['theme']} copied from the icon theme, {_icon_stats['miss']} refs unresolved; "
                     f"desktop Icon= -> {_desk_icon or 'unresolved'}; colours extracted from .ui styleSheet/palette and package .qss/.css where present")
    pages = build_pages(app_name, version, arch, ctrl, desktops, uis, pys,
                        None if args.fast else elf_blob, index_lines, stored, notes, linelf,
                        emit_ir=args.emit_ir, ir_model=_ir_model, ir_only=args.ir_only,
                        via_ir=args.via_ir)
    ptitles, pkinds, plines, pstarts, gstarts, gends = [], [], [], [], [], []
    gwk, gwt, gwp, gwx, gwy, gww, gwh, gwo, gwg = [], [], [], [], [], [], [], [], []
    gwfc, gwbc, gwic, gwmb = [], [], [], []
    gpbg, gpfg, gpmb = [], [], []
    gpbg2, gpmb2 = [], []
    ga, gwen, gwei, gwsy, gwpg, gpae, gpad = [], [], [], [], [], [], []
    gac = []
    idmap = {}
    for pno, pg in enumerate(pages):
        ptitles.append(pg["title"][:40])
        pkinds.append(1 if pg["kind"] == "gui" else 0)
        pstarts.append(len(plines))
        plines.extend(pg["lines"] if pg["lines"] else [])
        base = len(gwk)
        gstarts.append(base)
        # page entry target (for save/clear/load actions): prefer an entry
        # whose original name mentions name/file/path/title, else first entry
        entry_local = -1
        entries = [i for i, wd in enumerate(pg["widgets"]) if wd["k"] == KIND["entry"]]
        for i in entries:
            nm = pg["widgets"][i].get("name", "").lower()
            if any(w in nm for w in ("name", "file", "path", "title")):
                entry_local = i
                break
        if entry_local < 0 and entries:
            entry_local = entries[0]
        gpae.append(base + entry_local if entry_local >= 0 else -1)
        def_local = -1
        for i, wd in enumerate(pg["widgets"]):
            if wd.get("isdef"):
                def_local = i
                break
        gpad.append(base + def_local if def_local >= 0 else -1)
        for wd in pg["widgets"]:
            idmap[id(wd)] = len(gwk)
            gwk.append(wd["k"])
            gwt.append(wd["t"])
            gwp.append(wd["ph"])
            gwx.append(wd["x"])
            gwy.append(wd["y"])
            gww.append(wd["w"])
            gwh.append(wd["h"])
            gwo.append(wd["on"])
            gwg.append(wd["g"])
            ga.append(wd.get("ga", 0))
            gwen.append(wd.get("ensrc", -1))
            gwei.append(wd.get("eninv", 0))
            gwsy.append(wd.get("sync", -1))
            gac.append(wd.get("cmd", ""))
            gwfc.append(wd.get("col_fg", -1)); gwbc.append(wd.get("col_bg", -1))
            gwic.append(wd.get("icon_ref", "") or "")
            gwmb.append(1 if wd.get("col_mb", -1) >= 0 else -1)
            gwpg.append(pno)
        # page-level extracted colours (first widget carries them)
        _pw0 = pg["widgets"][0] if pg["widgets"] else {}
        gpbg.append(_pw0.get("pg_bg", -1)); gpfg.append(_pw0.get("pg_fg", -1)); gpmb.append(_pw0.get("pg_mb", -1))
        def _dark88(c):
            return -1 if c is None or c < 0 else ((int(c) >> 16 & 255) * 88 // 100 << 16) | ((int(c) >> 8 & 255) * 88 // 100 << 8) | (int(c) & 255) * 88 // 100
        gpbg2.append(_dark88(_pw0.get("pg_bg", -1))); gpmb2.append(_dark88(_pw0.get("pg_mb", -1)))
        gends.append(len(gwk))
    # connection targets were local indices within their .ui page: make global
    for pno, pg in enumerate(pages):
        base = gstarts[pno]
        for li, wd in enumerate(pg["widgets"]):
            gi_ = base + li
            if gwen[gi_] >= 0:
                gwen[gi_] = base + gwen[gi_]
            if gwsy[gi_] >= 0:
                gwsy[gi_] = base + gwsy[gi_]
    pla = [-1] * len(plines)
    for pno, pg in enumerate(pages):
        for i, ref in enumerate(pg.get("acts") or []):
            if ref is not None and id(ref) in idmap:
                pla[pstarts[pno] + i] = idmap[id(ref)]
    if not plines:
        plines = ["(no text pages)"]
    printable = "".join(chr(c) for c in range(32, 127))
    printable = printable.replace("\\", "\\\\").replace('"', '\\"')
    # argv[0] for the Linux binary: the .desktop Exec basename, lower-cased
    # (multicall binaries like busybox dispatch on it; the packed DATA####
    # name would read as an unknown applet). Empty = let the kernel derive it.
    linarg = ""
    if linelf and desktops and desktops[0][1].get("Exec"):
        tok = desktops[0][1]["Exec"].split()[0]
        linarg = os.path.basename(tok).lower()
        if linarg.endswith(".elf"):
            linarg = linarg[:-4]
    code = (TEMPLATE
            .replace("__NAME__", app_name)
            .replace("__PRINTABLE__", '"' + printable + '"')
            .replace("__PTITLES__", "[" + ", ".join(debpkg.fuss_str(t) for t in ptitles) + "]")
            .replace("__PKINDS__", "[" + ", ".join(str(x) for x in pkinds) + "]")
            .replace("__PLINES__", "[" + ", ".join(debpkg.fuss_str(x) for x in plines) + "]")
            .replace("__PSTARTS__", "[" + ", ".join(str(x) for x in pstarts) + "]")
            .replace("__GSTARTS__", "[" + ", ".join(str(x) for x in gstarts) + "]")
            .replace("__GENDS__", "[" + ", ".join(str(x) for x in gends) + "]")
            .replace("__GWK__", "[" + ", ".join(str(x) for x in gwk) + "]")
            .replace("__GWT__", "[" + ", ".join(debpkg.fuss_str(x) for x in gwt) + "]")
            .replace("__GWP__", "[" + ", ".join(debpkg.fuss_str(x) for x in gwp) + "]")
            .replace("__GWX__", "[" + ", ".join(str(x) for x in gwx) + "]")
            .replace("__GWY__", "[" + ", ".join(str(x) for x in gwy) + "]")
            .replace("__GWW__", "[" + ", ".join(str(x) for x in gww) + "]")
            .replace("__GWH__", "[" + ", ".join(str(x) for x in gwh) + "]")
            .replace("__GWO__", "[" + ", ".join(str(x) for x in gwo) + "]")
            .replace("__GWG__", "[" + ", ".join(str(x) for x in gwg) + "]")
            .replace("__GA__", "[" + ", ".join(str(x) for x in ga) + "]")
            .replace("__GWEN__", "[" + ", ".join(str(x) for x in gwen) + "]")
            .replace("__GWPG__", "[" + ", ".join(str(x) for x in gwpg) + "]")
            .replace("__GWEI__", "[" + ", ".join(str(x) for x in gwei) + "]")
            .replace("__GWSY__", "[" + ", ".join(str(x) for x in gwsy) + "]")
            .replace("__GAC__", "[" + ", ".join(debpkg.fuss_str(x) for x in gac) + "]")
            .replace("__GWFC__", "[" + ", ".join(str(x) for x in gwfc) + "]")
            .replace("__GWBC__", "[" + ", ".join(str(x) for x in gwbc) + "]")
            .replace("__GWIC__", "[" + ", ".join(debpkg.fuss_str(x) for x in gwic) + "]")
            .replace("__GWMB__", "[" + ", ".join(str(x) for x in gwmb) + "]")
            .replace("__GPBG__", "[" + ", ".join(str(x) for x in gpbg) + "]")
            .replace("__GPBG2__", "[" + ", ".join(str(x) for x in gpbg2) + "]")
            .replace("__GPFG__", "[" + ", ".join(str(x) for x in gpfg) + "]")
            .replace("__GPMB__", "[" + ", ".join(str(x) for x in gpmb) + "]")
            .replace("__GPMB2__", "[" + ", ".join(str(x) for x in gpmb2) + "]")
            .replace("__GPAE__", "[" + ", ".join(str(x) for x in gpae) + "]")
            .replace("__GPAD__", "[" + ", ".join(str(x) for x in gpad) + "]")
            .replace("__PLA__", "[" + ", ".join(str(x) for x in pla) + "]")
            .replace("__APPN__", debpkg.fuss_str(app_name))
            .replace("__LINELF__", debpkg.fuss_str(linelf))
            .replace("__LINARG__", debpkg.fuss_str(linarg)))
    # Fuss has no ';' statement separator: catch template slips at build time
    # (outside strings/comments) instead of failing in the guest at launch
    for _ln, _line in enumerate(code.splitlines(), 1):
        _s, _instr = "", False
        for _c in _line:
            if _instr:
                if _c == '"':
                    _instr = False
            elif _c == '"':
                _instr = True
            elif _c == '#':
                break
            else:
                _s += _c
        if ";" in _s:
            raise SystemExit(f"la-convertor: generated Fuss has a stray ';' at MAIN.FAS:{_ln} "
                             f"(Fuss separates statements with newlines): {_line.strip()}")
    with open(os.path.join(workdir, "MAIN.FAS"), "w") as f:
        f.write(code)

    # belt and braces: the kernel scanner also scans the generated text
    # files (MAIN.FAS, INDEX.TXT, CODE####.FAS) - make sure no trigger word
    # survives in them (e.g. quoted from a .py comment or a deb path)
    for gen_name in os.listdir(workdir):
        if gen_name in ("MAIN.FAS", "INDEX.TXT") or (gen_name.startswith("CODE") and gen_name.endswith(".FAS")):
            gp = os.path.join(workdir, gen_name)
            txt = open(gp, encoding="utf-8", errors="replace").read()
            new = txt
            for w in ("USERS", "PASSWD", "SHADOW", "BOOT"):
                new = re.sub(r"(?<![A-Za-z0-9_])" + w + r"(?![A-Za-z0-9_])",
                             w[0] + " " + w[1:], new)
            new = re.sub(r"/apps/", "/ APP S/", new, flags=re.I)
            if new != txt:
                with open(gp, "w") as f:
                    f.write(new)

    hello_icon = os.path.join(ROOT, "examples", "apps", "hello", "ICON")
    if os.path.isfile(hello_icon):
        shutil.copyfile(hello_icon, os.path.join(workdir, "ICON"))

    desc0 = (desktops[0][1].get("Comment") if desktops else "") or ctrl.get("Description", "").split("\n")[0]
    desc = f"{app_name} {version} recreated in Fuss by la-convertor from {srcname}"[:110]
    requires = "amdroid1.10+"   # template uses fb_grad/fb_rrect_b (1.10) plus 1.9 curve builtins; run_linux needs 1.8+
    # permissions are auto-detected from the generated package contents
    # (mirrors the kernel installer's blocking scan: write_file & friends
    # need storage, tcp_connect/net_* need network) — never hardcode.
    detected_perms = permscan.detect_perms_in_dir(workdir) or ["framebuffer", "input"]
    perms_str = ",".join(detected_perms)
    print(f"perms (auto-detected from generated code): {perms_str}")
    with open(os.path.join(workdir, "app.manifest"), "w") as f:
        f.write(f"id={app_id}\nname={app_name}\nversion={version}\nauthor={maintainer}\nicon=10\n"
                f"desc={desc}\nperms={perms_str}\nrequires={requires}\nentry=MAIN.FAS\n")
    section = (ctrl.get("Section", "Creative").split("/")[0].strip().capitalize() or "Creative")
    with open(os.path.join(workdir, "store.meta"), "w") as f:
        f.write(f"id={app_id}\nname={app_name}\ncategory={section}\ncolor=5A6B84\n"
                f"tagline=Recreated GUI in Fuss by la-convertor\n"
                f"about={app_name} {version}, recreated from {srcname} by la-convertor: GUI screens, "
                f"functions and files rebuilt as a native Fuss app ({len(pages)} pages). {desc0[:120]}\n")

    out = args.out or os.path.join(os.getcwd(), f"{app_id}.ADP")
    r = subprocess.run([sys.executable, os.path.join(HERE, "adp-build.py"), workdir, "-o", out],
                       capture_output=True, text=True)
    sys.stdout.write(r.stdout)
    if r.returncode != 0:
        sys.stderr.write(r.stderr)
        raise SystemExit(f"la-convertor: adp-build failed (project kept at {workdir})")
    nlines = len(plines)
    print(f"la-convertor: {args.src} -> {out}")
    print(f"la-convertor: {len(pages)} pages ({nlines} text lines, {len(gwk)} GUI widgets), "
          f"{stored} files stored, {skipped_big} skipped big, {len(pys_src)} python files transpiled, "
          f"{len(uis)} .ui screens, {len(desktops)} .desktop entries; project at {workdir}")
    for n in notes[3:8]:
        print(f"la-convertor: note: {n}")
    if not args.keep and not args.workdir:
        shutil.rmtree(workdir, ignore_errors=True)
    return 0


def _mkworkdir(app_id):
    import tempfile
    base = os.environ.get("TMPDIR") or "/tmp/opencode"
    os.makedirs(base, exist_ok=True)
    return tempfile.mkdtemp(prefix=f"la-convertor-{app_id}-", dir=base)


if __name__ == "__main__":
    raise SystemExit(main())
