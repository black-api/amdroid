#!/usr/bin/env python3
"""Layer 2 extractor (GTK): run an app under Xvfb with the gtrace
LD_PRELOAD interposer and turn its log into an AppModel IR fragment
(widgets with final allocations/text/sensitive state + signal
connections) with provenance/confidence.

Usage:
  extract_gtrace.py --cmd "<command line>" --out model.json [--wait 6]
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
LIB = os.path.join(HERE, "gtrace", "libgtrace.so")

KIND_RULES = [
    ("RadioButton", "radio"), ("CheckButton", "checkbox"),
    ("ToggleButton", "togglebutton"), ("ComboBox", "combo"),
    ("SpinButton", "spin"), ("Scale", "slider"), ("Entry", "entry"),
    ("ProgressBar", "progress"), ("Button", "button"),
    ("Label", "label"), ("Window", "box"),
]


def kind_of(gtype):
    for sub, kind in KIND_RULES:
        if sub in gtype:
            return kind
    return "box"


def parse_log(path):
    widgets = {}
    order = []
    conns = []
    for line in open(path, errors="replace"):
        line = line.strip()
        m = re.match(r"(SIGNAL|ALLOC|SENSITIVE|TITLE|TEXT) inst=(0x[0-9a-fA-F]+) type=(\S+)(.*)", line)
        if not m:
            continue
        ev, inst, gtype, rest = m.groups()
        if inst not in widgets:
            widgets[inst] = {"inst": inst, "type": gtype, "text": "",
                             "x": 0, "y": 0, "w": 0, "h": 0,
                             "sensitive": True, "title": ""}
            order.append(inst)
        w = widgets[inst]
        w["type"] = gtype
        if ev == "ALLOC":
            for k in ("x", "y", "w", "h"):
                km = re.search(rf"\b{k}=(-?\d+)", rest)
                if km:
                    w[k] = int(km.group(1))
        elif ev == "SENSITIVE":
            sm = re.search(r"sensitive=(\d)", rest)
            if sm:
                w["sensitive"] = sm.group(1) == "1"
        elif ev == "TITLE":
            tm = re.search(r'title="(.*)"\s*$', rest)
            if tm:
                w["title"] = tm.group(1)
                w["text"] = tm.group(1)
        elif ev == "TEXT":
            tm = re.search(r'text="(.*)"\s*$', rest)
            if tm:
                w["text"] = tm.group(1)
        elif ev == "SIGNAL":
            sm = re.search(r"signal=(\S+)", rest)
            hm = re.search(r"handler=(0x[0-9a-fA-F]+)", rest)
            if sm:
                conns.append({"from_id": f"gptr{inst}",
                              "signal": sm.group(1),
                              "to_id": "",
                              "slot": hm.group(1) if hm else "",
                              "widget_type": gtype,
                              "provenance": {"extractor": "gtrace",
                                             "source": "g_signal_connect_data"},
                              "confidence": 0.85})
    return [widgets[i] for i in order], conns


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--cmd", required=True)
    ap.add_argument("--out", required=True)
    ap.add_argument("--wait", type=float, default=6.0)
    ap.add_argument("--size", default="1024x768")
    ap.add_argument("--app-name", default="")
    ap.add_argument("--timeout", type=float, default=60.0)
    args = ap.parse_args()

    if not os.path.exists(LIB):
        subprocess.run(["sh", os.path.join(HERE, "gtrace", "build.sh")],
                       check=True, capture_output=True, text=True, timeout=180)
    tmp = tempfile.mkdtemp(prefix="gtrace-extract-")
    env = dict(os.environ)
    env["HOME"] = tmp
    env["XDG_RUNTIME_DIR"] = tmp
    env["LD_PRELOAD"] = LIB
    logpath = os.path.join(tmp, "gtrace.log")
    env["AM_GTRACE"] = logpath
    w_px, h_px = args.size.split("x")
    xvfb = subprocess.Popen(
        ["Xvfb", ":99", "-screen", "0", f"{w_px}x{h_px}x24", "-nolisten", "tcp"],
        env=env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    env["DISPLAY"] = ":99"
    # private AT-SPI bus so we can dismiss startup modal alerts by
    # action click (main window widgets allocate only afterwards)
    try:
        out = subprocess.run(["dbus-launch", "--sh-syntax"], env=env,
                             capture_output=True, text=True, timeout=10).stdout
        for line in out.splitlines():
            if line.startswith("DBUS_SESSION_BUS_ADDRESS="):
                env["DBUS_SESSION_BUS_ADDRESS"] = \
                    line.split("=", 1)[1].strip().strip("'").rstrip(";")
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
    model = appmodel.new_model(app_name=args.app_name or args.cmd,
                               source=f"gtrace:{args.cmd}")
    app_proc = None
    try:
        app_proc = subprocess.Popen(
            shlex.split(args.cmd), env=env,
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
            start_new_session=True)
        time.sleep(args.wait)
        # dismiss a startup modal alert (Close/OK button via AT-SPI
        # action) so the main window realizes and allocates its widgets
        try:
            code = (
                "import pyatspi, time\n"
                f"PID = {app_proc.pid}\n"
                "d = pyatspi.Registry.getDesktop(0)\n"
                "def find(node):\n"
                "    for j in range(node.childCount):\n"
                "        c = node.getChildAtIndex(j)\n"
                "        if c.get_role_name() == 'alert':\n"
                "            return c\n"
                "        r = find(c)\n"
                "        if r is not None:\n"
                "            return r\n"
                "    return None\n"
                "for i in range(d.childCount):\n"
                "    a = d.getChildAtIndex(i)\n"
                "    try:\n"
                "        if a.get_process_id() != PID: continue\n"
                "    except Exception:\n"
                "        continue\n"
                "    al = find(a)\n"
                "    if al is None: continue\n"
                "    stack = [al]\n"
                "    while stack:\n"
                "        node = stack.pop()\n"
                "        for j in range(node.childCount):\n"
                "            c = node.getChildAtIndex(j)\n"
                "            stack.append(c)\n"
                "            if c.get_role_name() == 'button' and c.name in ('Close', 'OK'):\n"
                "                for k in range(c.get_n_actions()):\n"
                "                    if c.get_action_name(k) in ('click', 'press', 'activate'):\n"
                "                        c.do_action(k)\n"
                "                        print('dismissed alert')\n"
                "                        raise SystemExit\n"
            )
            subprocess.run([sys.executable, "-c", code], env=env,
                           capture_output=True, text=True, timeout=30)
            time.sleep(2.5)
        except Exception:
            pass
        raw, conns = parse_log(logpath) if os.path.exists(logpath) else ([], [])
        widgets = []
        for rw in raw:
            conf = 0.9 if (rw["w"] and rw["h"]) else 0.8
            w = appmodel.widget(
                f"gptr{rw['inst']}", name=rw["type"], role=rw["type"],
                text=rw["text"],
                geometry={"x": rw["x"], "y": rw["y"], "w": rw["w"], "h": rw["h"]},
                state={"sensitive": rw["sensitive"]},
                provenance={"extractor": "gtrace",
                            "source": f"from {rw['type']}@{rw['inst']}"},
                confidence=conf)
            w["kind"] = kind_of(rw["type"])
            widgets.append(w)
        screen = {
            "id": args.app_name or "gtkapp",
            "title": next((w["text"] for w in widgets if w["text"]), ""),
            "kind": "window",
            "geometry": {"x": 0, "y": 0, "w": int(w_px), "h": int(h_px)},
            "widgets": widgets,
            "provenance": {"extractor": "gtrace",
                           "source": "LD_PRELOAD gtrace log"},
            "confidence": 0.9 if widgets else 0.5,
        }
        model["screens"] = [screen] if widgets else []
        model["connections"] = conns
        appmodel.add_extractor(
            model, "gtrace", "ok" if widgets else "failed",
            f"{len(widgets)} widgets, {len(conns)} signal connections")
        print(f"gtrace: {len(widgets)} widgets, {len(conns)} connections",
              flush=True)
    except Exception as e:
        appmodel.add_extractor(model, "gtrace", "failed",
                               f"{type(e).__name__}: {e}")
        print(f"gtrace FAILED: {e}", flush=True)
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
