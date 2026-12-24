#!/usr/bin/env python3
"""Layer 3: multi-size geometry sampling.

Runs the AT-SPI extractor at several window sizes, matches widgets by
tree path, and deduces layout behaviour per widget:
  fixed      - size unchanged across window sizes
  expand_h   - width grows (roughly) with window width
  expand_v   - height grows with window height
  move_h/v   - position shifts (anchored to far edge / follows sibling)
Emits a merged AppModel JSON: geometry from the LARGEST sample plus
per-widget `layout` weights (0..1) and `geometry_samples`.

Usage:
  sample_geometry.py --cmd "..." --out merged.json [--app-name NAME]
                     [--sizes 800x600,1024x768,1280x1024] [--wait 6]
"""
import argparse
import json
import os
import subprocess
import sys
import tempfile

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import appmodel


def run_extract(cmd, size, wait, app_name, extractor="atspi", agree_xy=""):
    fd, path = tempfile.mkstemp(prefix="atsample-", suffix=".json")
    os.close(fd)
    env = dict(os.environ)
    here = os.path.dirname(os.path.abspath(__file__))
    if extractor == "qtrace":
        argv = [sys.executable, os.path.join(here, "extract_qtrace.py"),
                "--cmd", cmd, "--out", path, "--wait", str(wait),
                "--size", size, "--window-size", size,
                "--app-name", app_name]
        if agree_xy:
            argv += ["--agree-xy", agree_xy]
    else:
        argv = [sys.executable, os.path.join(here, "extract_atspi.py"),
                "--cmd", cmd, "--out", path, "--wait", str(wait),
                "--size", size, "--window-size", size, "--app-name", app_name]
    subprocess.run(argv, env=env, capture_output=True, text=True, timeout=300)
    with open(path) as f:
        return json.load(f)


def classify(samples):
    """samples: list of (win_w, win_h, geo) -> layout dict."""
    ws = [s[2]["w"] for s in samples]
    hs = [s[2]["h"] for s in samples]
    xs = [s[2]["x"] for s in samples]
    ys = [s[2]["y"] for s in samples]
    win_ws = [s[0] for s in samples]
    win_hs = [s[1] for s in samples]
    def frac(vals, wins):
        rng = wins[-1] - wins[0]
        if rng <= 0:
            return 0.0
        return max(0.0, min(1.0, (vals[-1] - vals[0]) / rng))
    return {
        "expand_h": frac(ws, win_ws) > 0.2,
        "expand_v": frac(hs, win_hs) > 0.2,
        "weight_h": round(frac(ws, win_ws), 3),
        "weight_v": round(frac(hs, win_hs), 3),
        "move_h": round(frac(xs, win_ws), 3),
        "move_v": round(frac(ys, win_hs), 3),
        "fill": True,
    }


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--cmd", required=True)
    ap.add_argument("--out", required=True)
    ap.add_argument("--app-name", default="")
    ap.add_argument("--sizes", default="800x600,1024x768,1280x1024")
    ap.add_argument("--wait", type=float, default=6.0)
    ap.add_argument("--extractor", default="atspi", choices=["atspi", "qtrace"],
                    help="runtime extractor to sample (qtrace = Qt QWidget-tree walk)")
    ap.add_argument("--agree-xy", default="",
                    help="qtrace only: screen coords to click after --wait (first-run dialogs)")
    args = ap.parse_args()

    sizes = []
    for part in args.sizes.split(","):
        w, h = part.strip().split("x")
        sizes.append((int(w), int(h)))
    models = []
    for w, h in sizes:
        m = run_extract(args.cmd, f"{w}x{h}", args.wait, args.app_name,
                        extractor=args.extractor, agree_xy=args.agree_xy)
        n = sum(len(s["widgets"]) for s in m["screens"])
        print(f"sample {w}x{h}: {n} widgets, extractors={m['extractors_run']}",
              flush=True)
        # classify against the RUNTIME window size (screen geometry in
        # the IR), not the requested Xvfb size -- apps may not fill it
        _sg = (m["screens"][0].get("geometry") or {}) if m["screens"] else {}
        models.append((_sg.get("w") or w, _sg.get("h") or h, m))

    base = models[-1][2]  # largest sample is the merged base
    merged = appmodel.new_model(
        app_name=base["app"]["name"], app_id=base["app"]["id"],
        version=base["app"]["version"], source=f"sampling:{args.cmd}")
    appmodel.add_extractor(merged, "sampling", "ok",
                            f"sizes={[f'{w}x{h}' for w, h in sizes]}")
    for s in base["screens"]:
        screen = dict(s)
        by_path = {}
        for w2, h2, m2 in models:
            for s2 in m2["screens"]:
                if s2["id"] != s["id"]:
                    continue
                for wd in s2["widgets"]:
                    by_path.setdefault(wd.get("path", wd["id"]), []).append(
                        (w2, h2, wd["geometry"]))
        for wd in screen["widgets"]:
            samples = by_path.get(wd.get("path", wd["id"]), [])
            if len(samples) >= 2:
                wd["layout"] = classify(samples)
                wd["geometry_samples"] = [
                    {"win": [sw, sh], "geo": g} for sw, sh, g in samples]
        merged["screens"].append(screen)
    with open(args.out, "w") as f:
        json.dump(merged, f, indent=1)
    # summary
    allw = [w for s in merged["screens"] for w in s["widgets"]]
    sampled = [w for w in allw if "geometry_samples" in w]
    eh = [w for w in sampled if w["layout"]["expand_h"]]
    ev = [w for w in sampled if w["layout"]["expand_v"]]
    print(f"merged: {len(allw)} widgets, {len(sampled)} sampled across "
          f"{len(sizes)} sizes; expand_h={len(eh)} expand_v={len(ev)}")
    for w in eh[:8]:
        print("  expand_h:", w["role"], repr(w["text"][:28]),
              [(s["win"][0], s["geo"]["w"]) for s in w["geometry_samples"]])
    for w in ev[:5]:
        print("  expand_v:", w["role"], repr(w["text"][:28]),
              [(s["win"][1], s["geo"]["h"]) for s in w["geometry_samples"]])
    print(f"wrote {args.out}")


if __name__ == "__main__":
    main()
