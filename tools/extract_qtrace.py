#!/usr/bin/env python3
"""Layer 2 extractor (Qt): run a Qt app under Xvfb with the qtrace
LD_PRELOAD interposer and turn its log into an AppModel IR fragment
(widgets with final geometries/texts + QObject::connect edges with
resolved signal/slot signatures), with provenance/confidence.

Usage:
  extract_qtrace.py --cmd "<command line>" --out model.json [--wait 6]
                    [--size 1024x768] [--app-name NAME]
"""
import argparse
import json
import os
import re
import shlex
import signal
import subprocess
import sys
import tempfile
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import appmodel

HERE = os.path.dirname(os.path.abspath(__file__))
LIB6 = os.path.join(HERE, "qttrace", "libqtrace.so")
LIB5 = os.path.join(HERE, "qttrace", "libqtrace5.so")


def pick_lib(cmd):
    """Choose the interposer variant matching the app's Qt major."""
    try:
        out = subprocess.run(["ldd", shlex.split(cmd)[0]],
                             capture_output=True, text=True, timeout=20).stdout
    except Exception:
        out = ""
    if "libQt5Core" in out:
        return LIB5
    return LIB6


LIB = LIB6

KIND_RULES = [
    ("RadioButton", "radio"), ("CheckBox", "checkbox"),
    ("ToggleButton", "togglebutton"), ("ComboBox", "combo"),
    ("SpinBox", "spin"), ("Slider", "slider"), ("LineEdit", "entry"),
    ("ProgressBar", "progress"), ("Button", "button"),
    ("Label", "label"),
]


def kind_of(classname):
    for sub, kind in KIND_RULES:
        if sub in classname:
            return kind
    return "box"


# QAccessible::Role (Qt5/Qt6 common values) -> (role name, kind)
ROLE_INT = {
    2: ("menu bar", "box"), 3: ("scroll bar", "slider"),
    9: ("window", "box"), 11: ("menu", "box"), 12: ("menu item", "button"),
    14: ("application", "box"), 18: ("dialog", "box"),
    21: ("separator", "box"), 22: ("tool bar", "box"),
    23: ("status bar", "box"), 24: ("table", "box"),
    25: ("column header", "label"), 27: ("column", "box"),
    28: ("row", "box"), 29: ("cell", "box"), 30: ("link", "button"),
    33: ("list", "box"), 35: ("tree", "box"), 37: ("page tab", "button"),
    41: ("label", "label"), 42: ("text", "entry"), 43: ("button", "button"),
    44: ("check box", "checkbox"), 45: ("radio button", "radio"),
    46: ("combo box", "combo"), 48: ("progress bar", "progress"),
    51: ("slider", "slider"), 52: ("spin button", "spin"),
    60: ("page tab list", "box"), 62: ("splitter", "box"),
}


def parse_log(path):
    widgets = {}
    order = []
    conns = []
    for line in open(path, errors="replace"):
        line = line.strip()
        m = re.match(r"CONNECTIMPL sender=(0x[0-9a-fA-F]+) stype=(\S+) receiver=(0x[0-9a-fA-F]+) rtype=(\S+) sigpmf=(\S+) slotobj=(\S+)", line)
        if m:
            # PMF connect funnel (QObject::connectImpl): receiver IS
            # resolved; signal identity is the PMF member pointer
            # (name recovered only if it later emits via ACTIVATE).
            conns.append({"from_id": f"qptr{m.group(1)}",
                          "signal": f"pmf@{m.group(5)}",
                          "to_id": f"qptr{m.group(3)}",
                          "slot": f"slotobj@{m.group(6)}",
                          "widget_type": m.group(2),
                          "receiver_type": m.group(4),
                          "provenance": {"extractor": "qtrace",
                                         "source": "QObject::connectImpl PMF funnel"},
                          "confidence": 0.85})
            continue
        m = re.match(r"ACTIVATE sender=(0x[0-9a-fA-F]+) stype=(\S+) signal=(\S*)", line)
        if m:
            # signal emission observed at runtime; receiver unknown
            # (QMetaObject::activate does not expose it) -> partial
            # connection at confidence 0.5, below backend thresholds
            conns.append({"from_id": f"qptr{m.group(1)}",
                          "signal": m.group(3),
                          "to_id": "",
                          "slot": "",
                          "widget_type": m.group(2),
                          "receiver_type": "",
                          "provenance": {"extractor": "qtrace",
                                         "source": "QMetaObject::activate emission"},
                          "confidence": 0.5})
            continue
        m = re.match(r"CONNECT sender=(0x[0-9a-fA-F]+) stype=(\S+) signal=(\S*) receiver=(0x[0-9a-fA-F]+) rtype=(\S+) slot=(\S*)", line)
        if m:
            conns.append({"from_id": f"qptr{m.group(1)}",
                          "signal": m.group(3),
                          "to_id": f"qptr{m.group(4)}",
                          "slot": m.group(6),
                          "widget_type": m.group(2),
                          "receiver_type": m.group(5),
                          "provenance": {"extractor": "qtrace",
                                         "source": "QMetaObject::connect"},
                          "confidence": 0.85})
            continue
        m = re.match(r"AGEOMETRY path=(\S*) (?:ptr=(\S+) )?(?:role=(\d+) )?type=(\S+)(?: vis=(\d+))?(?: ox=(-?\d+) oy=(-?\d+))? name=\"(.*)\" x=(-?\d+) y=(-?\d+) w=(-?\d+) h=(-?\d+)", line)
        if m:
            pth, ptr_s, role_i, ctype, vis_s, ox_s, oy_s, nm, gx, gy, gw, gh = m.groups()
            key = "qa" + (pth.replace("/", "_") or "_root")
            if key not in widgets:
                widgets[key] = {"id": key, "type": ctype if ctype and not ctype.startswith("role") else f"role{role_i or 0}",
                                "text": nm, "x": int(gx), "y": int(gy),
                                "w": int(gw), "h": int(gh), "vis": 1,
                                "parent": ""}
                order.append(key)
            w = widgets[key]
            w["x"], w["y"] = int(gx), int(gy)
            w["w"], w["h"] = int(gw), int(gh)
            w["text"] = nm
            w["vis"] = int(vis_s) if vis_s is not None else 1
            if ptr_s:
                w["ptr"] = ptr_s
            if ox_s is not None:
                w["ox"], w["oy"] = int(ox_s), int(oy_s)
            parent_path = pth.rsplit("/", 1)[0]
            w["parent"] = ("qa" + parent_path.replace("/", "_")) if parent_path else ""
            continue
        m = re.match(r"(GEOMETRY_XCB|CREATE_XCB) id=(\d+)(.*)", line)
        if m:
            ev, wid, rest = m.groups()
            key = f"xwin{wid}"
            if key not in widgets:
                widgets[key] = {"id": key, "type": "X11Window", "text": "",
                                "x": 0, "y": 0, "w": 0, "h": 0,
                                "parent": ""}
                order.append(key)
            w = widgets[key]
            for k in ("x", "y", "w", "h"):
                km = re.search(rf"\b{k}=(-?\d+)", rest)
                if km:
                    w[k] = int(km.group(1))
            pm = re.search(r"\bparent=(\d+)", rest)
            if pm and ev == "CREATE_XCB" and pm.group(1) != "0":
                w["parent"] = f"xwin{pm.group(1)}"
            continue
        m = re.match(r"(GEOMETRY|TITLE|TEXT) ptr=(0x[0-9a-fA-F]+) type=(\S+)(.*)", line)
        if not m:
            continue
        ev, ptr, ctype, rest = m.groups()
        key = f"qptr{ptr}"
        if key not in widgets:
            widgets[key] = {"id": key, "type": ctype, "text": "",
                            "x": 0, "y": 0, "w": 0, "h": 0}
            order.append(key)
        w = widgets[key]
        w["type"] = ctype
        if ev == "GEOMETRY":
            for k in ("x", "y", "w", "h"):
                km = re.search(rf"\b{k}=(-?\d+)", rest)
                if km:
                    w[k] = int(km.group(1))
        elif ev in ("TITLE", "TEXT"):
            tm = re.search(r'(?:title|text)="(.*)"\s*$', rest)
            if tm:
                w["text"] = tm.group(1)
    _resolve_conn_ids(widgets, conns)
    return [widgets[i] for i in order], conns


def _resolve_conn_ids(widgets, conns):
    """Correlate CONNECT/CONNECTIMPL qptr0x... endpoints with the
    AGEOMETRY QWidget-tree dump (which now logs ptr= per widget), so a
    runtime connection carries resolved qa... widget IDs instead of
    bare pointers. Pointer identity alone is exact for the dump that
    logged it; the dump repeats every 2s within one process run, so a
    pointer present in any dump is the same QObject. Resolution raises
    confidence 0.85 -> 0.90 (the backend's IR-consumption threshold)
    only when BOTH endpoints resolve; unresolved edges stay 0.85.
    ACTIVATE partials (to_id='', conf 0.5) resolve their sender only
    and keep 0.5 -- no receiver is invented."""
    by_ptr = {}
    for w in widgets.values():
        if w.get("ptr"):
            by_ptr.setdefault(w["ptr"], w["id"])
        # GEOMETRY/TEXT/TITLE hooks already key widgets as qptr<ptr>:
        # those IDs are their own resolution (no rename needed).
    if not by_ptr:
        return
    for c in conns:
        resolved = 0
        for field in ("from_id", "to_id"):
            cur = c.get(field) or ""
            if not cur.startswith("qptr0x"):
                continue
            ptr = cur[4:]          # strip 'qptr' -> '0x...'
            wid = by_ptr.get(ptr)
            if wid:
                c[field] = wid
                resolved += 1
        if c.get("to_id") and c["from_id"] != c["to_id"] and resolved == 2:
            c["confidence"] = 0.90
            c["provenance"]["source"] = c["provenance"].get("source", "") + " [endpoints resolved via ptr= AGEOMETRY correlation]"


def build_ir_widgets(raw):
    widgets = []
    for rw in raw:
        conf = 0.9 if (rw["w"] and rw["h"]) else 0.8
        if rw["id"].startswith("qa"):
            # AGEOMETRY: post-layout QWidget-tree walk (mapToGlobal
            # geometry) -- highest-value runtime source, conf 0.95.
            # Hidden widgets (hidden tops/pages carry stale/default
            # geometry) are capped at 0.85, below the backend's
            # 0.90 override threshold.
            conf = 0.95 if (rw["w"] and rw["h"] and rw.get("vis", 1)) else 0.85
            w = appmodel.widget(
                rw["id"], name=rw["type"], role=rw["type"], text=rw["text"],
                geometry={"x": rw["x"], "y": rw["y"],
                          "w": rw["w"], "h": rw["h"]},
                parent_id=rw.get("parent") or None,
                provenance={"extractor": "qtrace",
                            "source": f"QWidget-tree walk type={rw['type']}"},
                confidence=conf)
            w["kind"] = kind_of(rw["type"])
            w["state"]["visible"] = bool(rw.get("vis", 1))
            if "ox" in rw:
                w["state"]["origin"] = [rw["ox"], rw["oy"]]
        elif rw["type"].startswith("role"):
            rname, rkind = ROLE_INT.get(int(rw["type"][4:]),
                                        ("unknown", "box"))
            if rw["w"] and rw["h"]:
                conf = 0.95
            w = appmodel.widget(
                rw["id"], name=rw["text"], role=rname, text=rw["text"],
                geometry={"x": rw["x"], "y": rw["y"],
                          "w": rw["w"], "h": rw["h"]},
                parent_id=rw.get("parent") or None,
                provenance={"extractor": "qtrace",
                            "source": f"QAccessible role={rw['type'][4:]}"},
                confidence=conf)
            w["kind"] = rkind
        else:
            w = appmodel.widget(
                rw["id"], name=rw["type"], role=rw["type"], text=rw["text"],
                geometry={"x": rw["x"], "y": rw["y"],
                          "w": rw["w"], "h": rw["h"]},
                parent_id=rw.get("parent") or None,
                provenance={"extractor": "qtrace",
                            "source": f"from {rw['type']}@{rw['id']}"},
                confidence=conf)
            w["kind"] = kind_of(rw["type"])
        widgets.append(w)
    return widgets


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--cmd", required=True)
    ap.add_argument("--out", required=True)
    ap.add_argument("--wait", type=float, default=6.0)
    ap.add_argument("--size", default="1024x768")
    ap.add_argument("--app-name", default="")
    ap.add_argument("--timeout", type=float, default=60.0)
    ap.add_argument("--shot", default="")
    ap.add_argument("--agree-xy", default="",
                    help="screen coords to click after --wait (e.g. first-run dialog)")
    ap.add_argument("--window-size", default="",
                    help="resize the largest app window to WxH after the agree click (sampling)")
    args = ap.parse_args()

    LIB = pick_lib(args.cmd)
    if not os.path.exists(LIB):
        subprocess.run(["sh", os.path.join(HERE, "qttrace", "build.sh")],
                       check=True, capture_output=True, text=True, timeout=180)
    tmp = tempfile.mkdtemp(prefix="qtrace-extract-")
    env = dict(os.environ)
    env["HOME"] = tmp
    env["XDG_RUNTIME_DIR"] = tmp
    env["LD_PRELOAD"] = LIB
    env["QT_QPA_PLATFORM"] = "xcb"
    env["QT_LINUX_ACCESSIBILITY_ALWAYS_ON"] = "1"
    env["QT_ACCESSIBILITY"] = "1"
    logpath = os.path.join(tmp, "qtrace.log")
    env["AM_QTRACE"] = logpath
    w_px, h_px = args.size.split("x")
    xvfb = subprocess.Popen(
        ["Xvfb", ":99", "-screen", "0", f"{w_px}x{h_px}x24", "-nolisten", "tcp"],
        env=env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    env["DISPLAY"] = ":99"
    try:
        out = subprocess.run(["dbus-launch", "--sh-syntax"], env=env,
                             capture_output=True, text=True, timeout=10).stdout
        for line in out.splitlines():
            if line.startswith("DBUS_SESSION_BUS_ADDRESS="):
                env["DBUS_SESSION_BUS_ADDRESS"] = \
                    line.split("=", 1)[1].strip().strip("'").rstrip(";")
            if line.startswith("DBUS_SESSION_BUS_PID="):
                env["DBUS_SESSION_BUS_PID"] = line.split("=", 1)[1].strip().strip("'").rstrip(";")
    except Exception:
        pass
    model = appmodel.new_model(app_name=args.app_name or args.cmd,
                               source=f"qtrace:{args.cmd}")
    app_proc = None
    try:
        # wait for the Xvfb socket before launching (race -> blank app)
        for _ in range(50):
            if os.path.exists("/tmp/.X11-unix/X99"):
                break
            time.sleep(0.1)
        app_proc = subprocess.Popen(
            shlex.split(args.cmd), env=env,
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
            start_new_session=True)
        time.sleep(args.wait)
        if args.agree_xy:
            _x, _y = args.agree_xy.split(",")
            subprocess.run(["xdotool", "mousemove", _x.strip(), _y.strip(),
                            "click", "1"], env=env, capture_output=True,
                           timeout=15)
            time.sleep(1)
        if args.window_size:
            # resize the largest app window (dumps at exec+10s/12s then
            # capture the resized layout; sampling Layer 3)
            try:
                _ids = subprocess.run(["xdotool", "search", "--pid",
                                       str(app_proc.pid)], env=env,
                                      capture_output=True, text=True,
                                      timeout=15).stdout.split()
                _best, _barea = None, -1
                for _wid in _ids:
                    _g = subprocess.run(["xdotool", "getwindowgeometry", _wid],
                                        env=env, capture_output=True, text=True,
                                        timeout=10).stdout
                    _m = re.search(r"Geometry: (\d+)x(\d+)", _g)
                    if _m and int(_m.group(1)) * int(_m.group(2)) > _barea:
                        _barea = int(_m.group(1)) * int(_m.group(2))
                        _best = _wid
                if _best:
                    _ww, _wh = args.window_size.split("x")
                    subprocess.run(["xdotool", "windowsize", _best, _ww, _wh],
                                   env=env, capture_output=True, timeout=15)
                    time.sleep(1.5)
            except Exception:
                pass
        if args.agree_xy or args.window_size:
            time.sleep(4)
        if args.shot:
            subprocess.run(["import", "-window", "root", args.shot],
                           env=env, capture_output=True, timeout=20)
        raw, conns = parse_log(logpath) if os.path.exists(logpath) else ([], [])
        widgets = build_ir_widgets(raw)
        # Screen geometry = main top-level window's runtime size, NOT
        # the Xvfb size: AGEOMETRY coords are relative to that window's
        # origin, and the backend scales by ui.vw/screen_w -- using the
        # Xvfb width shrinks every override (914 window on a 1024
        # screen scaled to 0.59x, colliding with the menubar band).
        _tops = [w for w in widgets if w["id"].startswith("qa")
                 and not w.get("parent_id")
                 and w["geometry"]["w"] and w["geometry"]["h"]]
        _main = max(_tops, key=lambda w: w["geometry"]["w"] * w["geometry"]["h"],
                    default=None)
        _sw = _main["geometry"]["w"] if _main else int(w_px)
        _sh = _main["geometry"]["h"] if _main else int(h_px)
        screen = {
            "id": args.app_name or "qtapp",
            "title": next((w["text"] for w in widgets
                           if w["role"] in ("QMainWindow", "QDialog")), ""),
            "kind": "window",
            "geometry": {"x": 0, "y": 0, "w": int(_sw), "h": int(_sh)},
            "widgets": widgets,
            "provenance": {"extractor": "qtrace",
                           "source": "LD_PRELOAD qtrace log"},
            "confidence": 0.9 if widgets else 0.5,
        }
        model["screens"] = [screen] if widgets else []
        model["connections"] = conns
        appmodel.add_extractor(
            model, "qtrace", "ok" if widgets else "failed",
            f"{len(widgets)} widgets, {len(conns)} connections")
        print(f"qtrace: {len(widgets)} widgets, {len(conns)} connections",
              flush=True)
    except Exception as e:
        appmodel.add_extractor(model, "qtrace", "failed",
                               f"{type(e).__name__}: {e}")
        print(f"qtrace FAILED: {e}", flush=True)
    finally:
        if app_proc:
            try:
                os.killpg(app_proc.pid, signal.SIGTERM)
                app_proc.wait(timeout=5)
            except Exception:
                try:
                    os.killpg(app_proc.pid, signal.SIGKILL)
                except Exception:
                    pass
        xvfb.terminate()
        with open(args.out, "w") as f:
            json.dump(model, f, indent=1)
        print(f"wrote {args.out}", flush=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
