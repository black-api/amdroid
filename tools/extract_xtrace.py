#!/usr/bin/env python3
"""Layer 2 extractor (Xlib): run an app under Xvfb with the xtrace
LD_PRELOAD interposer and turn its window lifecycle log into an
AppModel IR fragment (windows with parents, final geometries, names).

Usage:
  extract_xtrace.py --cmd "<command line>" --out model.json [--wait 5]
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
LIB = os.path.join(HERE, "xtrace", "libxtrace.so")


def ensure_lib():
    if not os.path.exists(LIB):
        subprocess.run(["sh", os.path.join(HERE, "xtrace", "build.sh")],
                       check=True, capture_output=True, text=True, timeout=120)
    return LIB


def parse_log(path):
    wins = {}
    order = []
    for line in open(path, errors="replace"):
        line = line.strip()
        m = re.match(r"(CREATE|CONFIGURE|NAME) id=(\d+)(.*)", line)
        if not m:
            continue
        ev, wid = m.group(1), m.group(2)
        rest = m.group(3)
        if wid not in wins:
            wins[wid] = {"id": wid, "parent": "0", "x": 0, "y": 0,
                         "w": 0, "h": 0, "border": 0, "name": "",
                         "configured": False}
            order.append(wid)
        st = wins[wid]
        if ev == "NAME":
            nm = re.search(r'"(.*)"\s*$', rest)
            if nm:
                st["name"] = nm.group(1)
            continue
        for k in ("x", "y", "w", "h", "border"):
            km = re.search(rf"\b{k}=(-?\d+)", rest)
            if km:
                st[k] = int(km.group(1))
        pm = re.search(r"\bparent=(\d+)", rest)
        if pm and ev == "CREATE":
            st["parent"] = pm.group(1)
        if ev == "CONFIGURE":
            st["configured"] = True
    return [wins[i] for i in order]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--cmd", required=True)
    ap.add_argument("--out", required=True)
    ap.add_argument("--wait", type=float, default=5.0)
    ap.add_argument("--size", default="1024x768")
    ap.add_argument("--app-name", default="")
    ap.add_argument("--timeout", type=float, default=60.0)
    args = ap.parse_args()

    lib = ensure_lib()
    tmp = tempfile.mkdtemp(prefix="xtrace-extract-")
    env = dict(os.environ)
    env["HOME"] = tmp
    env["XDG_RUNTIME_DIR"] = tmp
    env["LD_PRELOAD"] = lib
    logpath = os.path.join(tmp, "xtrace.log")
    env["AM_XTRACE"] = logpath
    w_px, h_px = args.size.split("x")
    try:
        os.unlink("/tmp/.X11-unix/X99")  # stale socket from a dead Xvfb
    except OSError:
        pass
    xvfb = subprocess.Popen(
        ["Xvfb", ":99", "-screen", "0", f"{w_px}x{h_px}x24", "-nolisten", "tcp"],
        env=env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    env["DISPLAY"] = ":99"
    model = appmodel.new_model(app_name=args.app_name or args.cmd,
                               source=f"xtrace:{args.cmd}")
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
        wins = parse_log(logpath) if os.path.exists(logpath) else []
        widgets = []
        for st in wins:
            wid = f"xwin{st['id']}"
            parent = f"xwin{st['parent']}" if st["parent"] != "0" else None
            conf = 0.9 if (st["configured"] or
                           (st["w"] and st["h"] and st["parent"] != "0")) else 0.85
            w = appmodel.widget(
                wid, name=st["name"] or wid, role="window",
                text=st["name"],
                geometry={"x": st["x"], "y": st["y"],
                          "w": st["w"], "h": st["h"]},
                parent_id=parent,
                provenance={"extractor": "xtrace",
                            "source": f"Xlib window {st['id']}"},
                confidence=conf)
            widgets.append(w)
        screen = {
            "id": args.app_name or "x11app",
            "title": next((w["text"] for w in widgets if w["text"]), ""),
            "kind": "window",
            "geometry": {"x": 0, "y": 0, "w": int(w_px), "h": int(h_px)},
            "widgets": widgets,
            "provenance": {"extractor": "xtrace",
                           "source": "LD_PRELOAD Xlib interposer log"},
            "confidence": 0.9 if widgets else 0.5,
        }
        model["screens"] = [screen] if widgets else []
        appmodel.add_extractor(
            model, "xtrace", "ok" if widgets else "failed",
            f"{len(widgets)} X windows, "
            f"{sum(1 for w in widgets if w['confidence'] >= 0.9)} configured")
        print(f"xtrace: {len(widgets)} windows logged", flush=True)
    except Exception as e:
        appmodel.add_extractor(model, "xtrace", "failed",
                               f"{type(e).__name__}: {e}")
        print(f"xtrace FAILED: {e}", flush=True)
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
