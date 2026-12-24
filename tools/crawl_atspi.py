#!/usr/bin/env python3
"""Layer 4: GUI crawler over AT-SPI.

Runs the app in the same private sandbox as extract_atspi.py, dismisses
startup alerts, then explores reversibly: clicks page tabs and safe
buttons via AT-SPI actions, snapshots the accessible tree after each
click, deduplicates snapshots, and emits a Screen Graph merged into
AppModel IR form (each unique snapshot = one IR screen; edges record
which widget action transitions between screens).

Usage:
  crawl_atspi.py --cmd "<command line>" --out graph.json [--wait 6]
                 [--max-clicks 16] [--app-name NAME]
"""
import argparse
import hashlib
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
import extract_atspi as ex

DENY = {"close", "quit", "delete", "remove", "save", "apply", "ok",
        "cancel", "exit", "reset"}
TAB_ROLES = {"page tab", "tab"}
CLICKABLE_ROLES = {"button", "push button", "page tab", "tab", "link",
                   "check box", "radio button", "check menu item",
                   "radio menu item", "menu item"}


def signature(flat):
    items = sorted((w["role"], w["text"].strip().lower(),
                    bool(w.get("state", {}).get("visible")),
                    bool(w.get("state", {}).get("showing")),
                    bool(w.get("state", {}).get("sensitive")))
                   for w in flat if w["text"].strip())
    return hashlib.sha1(json.dumps(items).encode()).hexdigest()[:12]


def click_obj(obj):
    return ex._do_click(obj)


def find_clickables(objs, tab_only=False):
    out = []
    for w, obj in objs:
        role = w["role"].lower()
        if tab_only and role not in TAB_ROLES:
            continue
        if role not in CLICKABLE_ROLES:
            continue
        if role not in TAB_ROLES and not w["actions"]:
            continue
        if w["text"].strip().lower() in DENY:
            continue
        if w["text"].startswith("Icon:"):
            continue
        out.append((w, obj))
    return out


def geom_click(obj, pid):
    """Click a widget by screen geometry (tabs expose no AT-SPI action)."""
    try:
        g = ex._extents(obj)
        if not g["w"] or not g["h"]:
            return False
        import subprocess as _sp
        ids = _sp.run(["xdotool", "search", "--pid", str(pid)],
                      capture_output=True, text=True, timeout=10).stdout.split()
        best, barea = None, -1
        for wid in ids:
            out = _sp.run(["xdotool", "getwindowgeometry", wid],
                          capture_output=True, text=True, timeout=10).stdout
            mpos = re.search(r"Position: (\d+),(\d+)", out)
            mgeo = re.search(r"Geometry: (\d+)x(\d+)", out)
            if mpos and mgeo:
                area = int(mgeo.group(1)) * int(mgeo.group(2))
                if area > barea:
                    barea = area
                    best = (int(mpos.group(1)), int(mpos.group(2)))
        if not best:
            return False
        x = best[0] + g["x"] + g["w"] // 2
        y = best[1] + g["y"] + g["h"] // 2
        _sp.run(["xdotool", "mousemove", str(x), str(y), "click", "1"],
                capture_output=True, timeout=10)
        return True
    except Exception:
        return False


def light_snapshot(app):
    """Role/text/actions only (fast signature walks)."""
    flat, objs = [], []
    counter = [0]

    def rec(node, parent_id, path):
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
            w = {"id": wid, "role": role, "text": name, "actions": ex._actions(child),
                 "state": ex._states(child)}
            flat.append(w)
            mine.append(w)
            objs.append((w, child))
            rec(child, wid, f"{path}/{i}")
        return mine

    rec(app, None, "")
    return flat, objs


def snapshot(app, counter):
    flat, objs = [], []
    counter[0] = 0
    ex.walk(app, flat, counter, objs=objs)
    return flat, objs


def dismiss_alerts(app, objs):
    for w, obj in objs:
        if w["role"] == "alert":
            for w2, o2 in objs:
                if w2["role"] == "button" and w2["text"] in ("Close", "OK") \
                        and "click" in w2["actions"]:
                    if click_obj(o2):
                        time.sleep(2.0)
                        return True
            return False
    return False


def crawl(app, pid=0):
    def click_widget(w, obj):
        if click_obj(obj):
            return True
        return geom_click(obj, pid)
    flat, objs = light_snapshot(app)
    if any(w["role"] == "alert" for w in flat):
        dismiss_alerts(app, objs)
        flat, objs = light_snapshot(app)
    screens = {}   # sig -> {"widgets": full flat, "label": str}
    edges = []
    clicks = [0]

    def register(flat_now, via_from=None, via_text=""):
        sig = signature(flat_now)
        if sig not in screens:
            full_flat, _objs = snapshot(app, [0])
            screens[sig] = {"widgets": full_flat, "label": via_text or sig}
        return sig

    cur_sig = register(flat)
    print(f"crawl: initial snapshot {cur_sig} ({len(flat)} widgets)",
          flush=True)

    def explore(tab_only, max_clicks):
        nonlocal flat, objs, cur_sig
        attempted = set()
        while clicks[0] < max_clicks:
            targets = [(w, o) for w, o in find_clickables(objs, tab_only=tab_only)
                       if (w["role"], w["text"]) not in attempted]
            if not targets:
                break
            w, obj = targets[0]
            attempted.add((w["role"], w["text"]))
            if not click_widget(w, obj):
                flat, objs = light_snapshot(app)
                cur_sig = register(flat)
                continue
            clicks[0] += 1
            time.sleep(1.2)
            new_flat, new_objs = light_snapshot(app)
            if len(new_flat) < 5:
                # transient popup/empty tree: escape and resnapshot, no edge
                subprocess.run(["xdotool", "key", "Escape"],
                               capture_output=True, timeout=10)
                time.sleep(1.0)
                flat, objs = light_snapshot(app)
                cur_sig = register(flat)
                print(f"crawl: click {w['text']!r} -> transient "
                      f"({len(new_flat)} widgets), escaped", flush=True)
                continue
            new_sig = register(new_flat, via_text=w["text"])
            edges.append({"from": cur_sig, "to": new_sig,
                          "via": {"text": w["text"], "role": w["role"]}})
            print(f"crawl: click {w['text']!r} -> {new_sig} "
                  f"({len(new_flat)} widgets, clicks={clicks[0]})",
                  flush=True)
            if new_sig != cur_sig:
                restored = False
                if tab_only:
                    # click the first tab of the new snapshot to return
                    for w2, o2 in new_objs:
                        if w2["role"].lower() in TAB_ROLES and \
                                "click" in w2["actions"] or \
                                w2["role"].lower() in TAB_ROLES:
                            if click_widget(w2, o2):
                                clicks[0] += 1
                                time.sleep(1.2)
                                restored = True
                            break
                else:
                    for w2, o2 in new_objs:
                        if w2["role"] == "button" and \
                                w2["text"].strip().lower() in ("close", "cancel"):
                            if click_widget(w2, o2):
                                clicks[0] += 1
                                time.sleep(1.2)
                                restored = True
                            break
                    if not restored:
                        # return via the first page tab in the new snapshot
                        for w2, o2 in new_objs:
                            if w2["role"].lower() in TAB_ROLES and click_widget(w2, o2):
                                clicks[0] += 1
                                time.sleep(1.2)
                                restored = True
                                break
                    if not restored:
                        subprocess.run(["xdotool", "key", "Escape"],
                                       capture_output=True, timeout=10)
                        time.sleep(1.0)
                        restored = True
                flat, objs = light_snapshot(app)
                cur_sig = register(flat)
                if not restored:
                    flat, objs = new_flat, new_objs
                    cur_sig = new_sig
            else:
                flat, objs = new_flat, new_objs

    explore(tab_only=True, max_clicks=14)
    explore(tab_only=False, max_clicks=34)
    return screens, edges


def child_main(args):
    import pyatspi
    desktop = pyatspi.Registry.getDesktop(0)
    pid = args.pid
    for i in range(desktop.childCount):
        try:
            app = desktop.getChildAtIndex(i)
        except Exception:
            continue
        try:
            apid = app.get_process_id()
        except Exception:
            apid = None
        if pid and apid not in (0, None) and apid != pid:
            continue
        screens, edges = crawl(app, apid or 0)
        out_screens = []
        for sig, data in screens.items():
            out_screens.append({
                "id": f"screen-{sig}",
                "title": data["label"],
                "kind": "window",
                "geometry": {"x": 0, "y": 0, "w": 0, "h": 0},
                "widgets": data["widgets"],
                "provenance": {"extractor": "crawler",
                               "source": f"snapshot {sig}"},
                "confidence": 0.95,
            })
        with open(args.out, "w") as f:
            json.dump({"screens": out_screens, "edges": edges}, f, indent=1)
        print(f"crawl-child: {len(out_screens)} unique screens, "
              f"{len(edges)} edges", flush=True)
        return 0
    with open(args.out, "w") as f:
        json.dump({"screens": [], "edges": []}, f, indent=1)
    return 0


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--cmd", required=True)
    ap.add_argument("--out", required=True)
    ap.add_argument("--wait", type=float, default=6.0)
    ap.add_argument("--size", default="1024x768")
    ap.add_argument("--app-name", default="")
    ap.add_argument("--timeout", type=float, default=120.0)
    ap.add_argument("--child", action="store_true")
    ap.add_argument("--pid", type=int, default=0)
    args = ap.parse_args()
    if args.child:
        return child_main(args)

    tmp = tempfile.mkdtemp(prefix="atspi-crawl-")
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
            env["DBUS_SESSION_BUS_ADDRESS"] = \
                line.split("=", 1)[1].strip().strip("'").rstrip(";")
        if line.startswith("DBUS_SESSION_BUS_PID="):
            env["DBUS_SESSION_BUS_PID"] = line.split("=", 1)[1].strip().strip("'").rstrip(";")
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
    partial = os.path.join(tmp, "graph.json")
    model = appmodel.new_model(app_name=args.app_name or args.cmd,
                               source=f"crawler:{args.cmd}")
    app_proc = None
    try:
        app_proc = subprocess.Popen(
            shlex.split(args.cmd), env=env,
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
            start_new_session=True)
        time.sleep(args.wait)
        child = subprocess.run(
            [sys.executable, os.path.abspath(__file__), "--child",
             "--pid", str(app_proc.pid), "--cmd", args.cmd, "--out", partial],
            env=env, timeout=args.timeout,
            stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        print(child.stdout.strip(), flush=True)
        graph = {"screens": [], "edges": []}
        if os.path.exists(partial):
            with open(partial) as f:
                graph = json.load(f)
        model["screens"] = graph.get("screens", [])
        model["screen_graph"] = {"edges": graph.get("edges", [])}
        status = "ok" if graph.get("screens") else "failed"
        appmodel.add_extractor(
            model, "crawler", status,
            f"{len(graph.get('screens', []))} unique screens, "
            f"{len(graph.get('edges', []))} edges")
    except Exception as e:
        appmodel.add_extractor(model, "crawler", "failed",
                               f"{type(e).__name__}: {e}")
        print(f"crawl FAILED: {e}", flush=True)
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
