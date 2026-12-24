#!/usr/bin/env python3
"""Layer 1 extractor: walk the AT-SPI2 accessibility tree of a running
app (headless under Xvfb, private D-Bus session) and emit an AppModel
IR JSON fragment. Parent phase builds the sandbox (tmp HOME, Xvfb,
dbus-launch), launches the app, then spawns a --child phase inside the
same sandbox env so pyatspi connects to the private bus, never the
host session bus.

Usage:
  extract_atspi.py --cmd "<command line>" --out model.json [--wait 4]
                   [--size 1024x768] [--app-name NAME] [--timeout 60]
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


# ---------------- child phase (inside sandbox env) ----------------

def _extents(obj):
    import pyatspi
    coords = [getattr(pyatspi, "WINDOW_COORDS", 0),
              getattr(pyatspi, "DISPLAY_COORDS", 1)]
    for ct in coords:
        for getter in (lambda ct=ct: obj.get_extents(ct),
                       lambda ct=ct: obj.queryComponent().getExtents(ct)):
            try:
                r = getter()
                if (r.width or r.height) and r.x > -1000000 and r.y > -1000000:
                    return {"x": int(r.x), "y": int(r.y),
                            "w": int(r.width), "h": int(r.height)}
            except Exception:
                continue
    return {"x": 0, "y": 0, "w": 0, "h": 0}


def _states(obj):
    import pyatspi
    st = {}
    try:
        ss = obj.get_state_set()
        st["sensitive"] = bool(ss.contains(pyatspi.STATE_SENSITIVE))
        st["enabled"] = bool(ss.contains(pyatspi.STATE_ENABLED))
        st["checked"] = bool(ss.contains(pyatspi.STATE_CHECKED))
        st["focused"] = bool(ss.contains(pyatspi.STATE_FOCUSED))
        st["active"] = bool(ss.contains(pyatspi.STATE_ACTIVE))
        st["visible"] = bool(ss.contains(pyatspi.STATE_VISIBLE))
    except Exception:
        pass
    return st


def _actions(obj):
    try:
        return [obj.get_action_name(i) for i in range(obj.get_n_actions())]
    except Exception:
        pass
    try:
        a = obj.queryAction()
        return [a.get_name(i) for i in range(a.nActions)]
    except Exception:
        return []


def _do_click(obj):
    names = _actions(obj)
    for wanted in ("click", "press", "activate", "toggle"):
        for i, name in enumerate(names):
            if name == wanted:
                try:
                    obj.do_action(i)
                    return True
                except Exception:
                    try:
                        obj.queryAction().doAction(i)
                        return True
                    except Exception:
                        return False
    return False


def _value(obj):
    try:
        v = obj.queryValue()
        return {"current": float(v.currentValue),
                "min": float(v.minimumValue), "max": float(v.maximumValue)}
    except Exception:
        return None


def walk(node, flat, counter, parent_id=None, depth=0, objs=None, path=""):
    try:
        n = node.childCount
    except Exception:
        return []
    mine = []
    for i in range(n):
        try:
            child = node.getChildAtIndex(i)
        except Exception:
            continue
        counter[0] += 1
        wid = f"w{counter[0]}"
        try:
            role = child.get_role_name() or ""
        except Exception:
            role = ""
        try:
            name = child.get_name() or ""
        except Exception:
            name = ""
        try:
            desc = child.get_description() or ""
        except Exception:
            desc = ""
        geo = _extents(child)
        conf = 0.95 if (role and (geo["w"] or geo["h"])) else 0.85
        w = appmodel.widget(
            wid, name=name, role=role, text=name, geometry=geo,
            parent_id=parent_id, state=_states(child),
            actions=_actions(child), value=_value(child),
            provenance={"extractor": "atspi",
                        "source": f"ATSPI path index={i} depth={depth}"},
            confidence=conf)
        w["description"] = desc
        w["path"] = f"{path}/{i}"
        flat.append(w)
        mine.append(w)
        if objs is not None:
            objs.append((w, child))
        kids = walk(child, flat, counter, parent_id=wid, depth=depth + 1,
                    objs=objs, path=f"{path}/{i}")
        w["children_ids"] = [k["id"] for k in kids]
    return mine


def child_main(args):
    import pyatspi
    desktop = pyatspi.Registry.getDesktop(0)
    screens = []
    for i in range(desktop.childCount):
        try:
            app = desktop.getChildAtIndex(i)
        except Exception:
            continue
        pid = None
        try:
            pid = app.get_process_id()
        except Exception:
            pass
        if args.pid and pid not in (0, None) and pid != args.pid:
            continue
        try:
            aname = app.name or "app"
        except Exception:
            aname = "app"
        flat = []
        objs = []
        n_top = walk(app, flat, [0], objs=objs)
        # dismiss a startup modal alert so the main window is exposed
        if any(w["role"] == "alert" for w in flat):
            for w, obj in objs:
                if w["role"] == "button" and w["text"] in ("Close", "OK") \
                        and "click" in w["actions"]:
                    if _do_click(obj):
                        time.sleep(2.0)
                    break
            flat2, objs2 = [], []
            n_top2 = walk(app, flat2, [0], objs=objs2)
            if len(flat2) > len(flat):
                flat, n_top = flat2, n_top2
        # resize the largest top-level window, then re-walk (resizing
        # before the modal dismissal is undone when the main window shows)
        if args.window_size and pid:
            try:
                import subprocess as _sp
                _ids = _sp.run(["xdotool", "search", "--pid", str(pid)],
                               capture_output=True, text=True, timeout=15).stdout.split()
                _best, _barea = None, -1
                for _wid in _ids:
                    _g = _sp.run(["xdotool", "getwindowgeometry", _wid],
                                 capture_output=True, text=True, timeout=10).stdout
                    _m = re.search(r"Geometry: (\d+)x(\d+)", _g)
                    if _m and int(_m.group(1)) * int(_m.group(2)) > _barea:
                        _barea = int(_m.group(1)) * int(_m.group(2))
                        _best = _wid
                if _best:
                    _ww, _wh = args.window_size.split("x")
                    _sp.run(["xdotool", "windowsize", _best, _ww, _wh],
                            capture_output=True, timeout=15)
                    time.sleep(1.5)
                    flat3, objs3 = [], []
                    n_top3 = walk(app, flat3, [0], objs=objs3)
                    if flat3:
                        flat, n_top = flat3, n_top3
            except Exception:
                pass
        print(f"atspi-child: app={aname!r} pid={pid} widgets={len(flat)} "
              f"roles={sorted({w['role'] for w in flat})[:14]}", flush=True)
        app_geo = _extents(app)
        if app_geo["w"] <= 0 or app_geo["x"] < -1000000:
            xs = [w["geometry"]["x"] + w["geometry"]["w"] for w in flat
                  if w["geometry"]["w"] > 0]
            ys = [w["geometry"]["y"] + w["geometry"]["h"] for w in flat
                  if w["geometry"]["h"] > 0]
            app_geo = {"x": 0, "y": 0,
                       "w": max(xs) if xs else 0, "h": max(ys) if ys else 0}
        screens.append({
            "id": aname or "app",
            "title": aname or "",
            "kind": "window",
            "geometry": app_geo,
            "top_widget_ids": [w["id"] for w in n_top],
            "widgets": flat,
            "provenance": {"extractor": "atspi",
                           "source": "runtime AT-SPI2 tree walk"},
            "confidence": 0.95 if flat else 0.5,
        })
    with open(args.out, "w") as f:
        json.dump({"screens": screens}, f, indent=1)
    return 0


# ---------------- parent phase (sandbox setup) ----------------

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--cmd", required=True)
    ap.add_argument("--out", required=True)
    ap.add_argument("--wait", type=float, default=4.0)
    ap.add_argument("--size", default="1024x768")
    ap.add_argument("--app-name", default="")
    ap.add_argument("--timeout", type=float, default=60.0)
    ap.add_argument("--window-size", default="")
    ap.add_argument("--child", action="store_true")
    ap.add_argument("--pid", type=int, default=0)
    args = ap.parse_args()
    if args.child:
        return child_main(args)

    tmp = tempfile.mkdtemp(prefix="atspi-extract-")
    env = dict(os.environ)
    env["HOME"] = tmp
    env["XDG_RUNTIME_DIR"] = tmp
    env["QT_LINUX_ACCESSIBILITY_ALWAYS_ON"] = "1"
    w_px, h_px = args.size.split("x")
    xvfb = subprocess.Popen(
        ["Xvfb", ":99", "-screen", "0", f"{w_px}x{h_px}x24", "-nolisten", "tcp"],
        env=env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    env["DISPLAY"] = ":99"
    dbus = subprocess.Popen(["dbus-launch", "--sh-syntax"], env=env,
                            stdout=subprocess.PIPE, text=True)
    outline = dbus.communicate(timeout=10)[0]
    for line in outline.splitlines():
        if line.startswith("DBUS_SESSION_BUS_ADDRESS="):
            env["DBUS_SESSION_BUS_ADDRESS"] = line.split("=", 1)[1].strip().strip("'").rstrip(";")
        if line.startswith("DBUS_SESSION_BUS_PID="):
            env["DBUS_SESSION_BUS_PID"] = line.split("=", 1)[1].strip().strip("'").rstrip(";")
    # explicitly activate the AT-SPI bus and pin its address, so neither
    # the app nor the child can fall back to the host session bus
    try:
        r = subprocess.run(
            ["gdbus", "call", "--session", "--dest", "org.a11y.Bus",
             "--object-path", "/org/a11y/bus",
             "--method", "org.a11y.Bus.GetAddress"],
            env=env, capture_output=True, text=True, timeout=20)
        addr = r.stdout.strip().strip("('").split("'")[0]
        if addr.startswith("unix:"):
            env["AT_SPI_BUS_ADDRESS"] = addr
    except Exception:
        pass
    partial = os.path.join(tmp, "partial.json")
    model = appmodel.new_model(app_name=args.app_name or args.cmd,
                               source=f"atspi:{args.cmd}")
    app_proc = None
    try:
        app_proc = subprocess.Popen(
            shlex.split(args.cmd), env=env,
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
            start_new_session=True)
        time.sleep(args.wait)
        child = subprocess.run(
            [sys.executable, os.path.abspath(__file__), "--child",
             "--pid", str(app_proc.pid), "--cmd", args.cmd, "--out", partial,
             "--window-size", args.window_size],
            env=env, timeout=args.timeout,
            stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        print(child.stdout.strip(), flush=True)
        screens = []
        if os.path.exists(partial):
            with open(partial) as f:
                screens = json.load(f).get("screens", [])
        if not any(s["widgets"] for s in screens):
            # Layer-1 fallback (turn 19): pyatspi yields 0 for stacks
            # without an AT-SPI bridge (Qt5's bridge registers the app
            # node but exposes no widget tree; Xt has no ATK bridge).
            # Detect the stack from the binary and run its in-process
            # runtime extractor, merging into the same IR model with
            # explicit provenance. The pyatspi result (failed/empty)
            # stays recorded below; fallback screens carry their own
            # extractor provenance (qtrace/xtrace).
            _bin = shlex.split(args.cmd)[0]
            try:
                _ldd = subprocess.run(["ldd", _bin], capture_output=True,
                                      text=True, timeout=20).stdout
            except Exception:
                _ldd = ""
            _fb = None
            if "libQt5Core" in _ldd or "libQt6Core" in _ldd:
                _fb = ("extract_qtrace.py", "qtrace")
            elif "libXt" in _ldd or "libX11" in _ldd:
                _fb = ("extract_xtrace.py", "xtrace")
            if _fb:
                # kill our app/Xvfb first: a second instance would hit
                # single-instance forwarding, and the fallback spawns
                # its own Xvfb :99
                try:
                    os.killpg(app_proc.pid, signal.SIGTERM)
                    app_proc.wait(timeout=5)
                except Exception:
                    pass
                app_proc = None
                xvfb.terminate()
                time.sleep(1)
                _fbpath = os.path.join(tmp, "fallback.json")
                _argv = [sys.executable,
                         os.path.join(os.path.dirname(os.path.abspath(__file__)),
                                      _fb[0]),
                         "--cmd", args.cmd, "--out", _fbpath,
                         "--wait", str(max(args.wait, 8.0)),
                         "--size", args.size,
                         "--app-name", args.app_name or args.cmd]
                try:
                    _r = subprocess.run(_argv, capture_output=True,
                                        text=True, timeout=args.timeout + 120)
                    print(f"atspi-fallback {_fb[1]}: {_r.stdout.strip()[-200:]}",
                          flush=True)
                    if os.path.exists(_fbpath):
                        with open(_fbpath) as f:
                            _fm = json.load(f)
                        if _fm.get("screens"):
                            screens = _fm["screens"]
                            model["connections"] = _fm.get("connections", [])
                            appmodel.add_extractor(
                                model, "atspi-fallback", "ok",
                                f"pyatspi yielded 0 widgets; {_fb[1]} "
                                f"runtime dump: "
                                f"{sum(len(s['widgets']) for s in screens)} widgets")
                except Exception as _e:
                    appmodel.add_extractor(
                        model, "atspi-fallback", "failed",
                        f"{_fb[1]} fallback failed: {_e}")
        model["screens"] = screens
        status = "ok" if any(s["widgets"] for s in screens) else "failed"
        appmodel.add_extractor(
            model, "atspi", status,
            f"{len(screens)} screen(s): " +
            ", ".join(f"{s['id']}={len(s['widgets'])}w" for s in screens))
    except Exception as e:
        appmodel.add_extractor(model, "atspi", "failed",
                               f"{type(e).__name__}: {e}")
        print(f"atspi FAILED: {e}", flush=True)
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
