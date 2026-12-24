#!/usr/bin/env python3
"""Layer 4 (Qt): GUI crawler / Screen Graph builder.

Runs a Qt app under Xvfb with the qtrace LD_PRELOAD interposer
(periodic AGEOMETRY dumps, ADUMP-delimited), snapshots the visible
widget tree between xdotool clicks, deduplicates snapshots by
signature, and emits an AppModel IR fragment with crawler screens
+ screen_graph edges -- same shape as crawl_atspi.py's output, so
the backend's crawler page replacement applies unchanged.

Sandboxed like the other extractors: tmpfs $HOME/XDG_RUNTIME_DIR,
private D-Bus session, own process group, hard timeouts.

Usage:
  crawl_qtrace.py --cmd "..." --out graph.json [--app-name NAME]
                  [--wait 8] [--agree-xy 623,437] [--max-clicks 30]
"""
import argparse
import hashlib
import json
import os
import shlex
import signal
import subprocess
import sys
import tempfile
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import appmodel
import extract_qtrace as eq


def kill_stale_xvfb():
    """A leftover Xvfb on :99 makes new runs silently use the old
    screen size; clear it (in-process /proc scan, no shell pattern)."""
    me = str(os.getpid())
    for pid in os.listdir("/proc"):
        if not pid.isdigit() or pid == me:
            continue
        try:
            cmd = open(f"/proc/{pid}/cmdline", "rb").read().decode(
                "utf-8", "replace")
        except OSError:
            continue
        parts = cmd.split("\0")
        if len(parts) > 1 and parts[0].endswith("Xvfb") and ":99" in parts:
            try:
                os.kill(int(pid), signal.SIGTERM)
            except OSError:
                pass
    time.sleep(0.5)
    try:
        os.unlink("/tmp/.X11-unix/X99")
    except OSError:
        pass


def log_blocks(path):
    """AGEOMETRY blocks split by ADUMP markers -> list of raw lists."""
    try:
        lines = open(path, errors="replace").read().splitlines()
    except OSError:
        return []
    blocks, cur = [], None
    for ln in lines:
        if ln.strip() == "ADUMP":
            if cur is not None:
                blocks.append(cur)
            cur = []
            continue
        if cur is not None and ln.startswith("AGEOMETRY"):
            cur.append(ln)
    if cur:
        blocks.append(cur)
    return [b for b in blocks if b]


def snapshot_widgets(path, want_index=None):
    """IR widgets from the latest (or indexed) ADUMP block."""
    blocks = log_blocks(path)
    if not blocks:
        return [], -1
    idx = len(blocks) - 1 if want_index is None else want_index
    idx = max(0, min(idx, len(blocks) - 1))
    tmp = tempfile.NamedTemporaryFile("w", suffix=".log", delete=False)
    tmp.write("\n".join(blocks[idx]) + "\n")
    tmp.close()
    try:
        raw, _conns = eq.parse_log(tmp.name)
    finally:
        os.unlink(tmp.name)
    return eq.build_ir_widgets(raw), idx


def visible_named(widgets):
    out = []
    for w in widgets:
        if not w.get("state", {}).get("visible"):
            continue
        if not w.get("text"):
            continue
        g = w.get("geometry") or {}
        if g.get("w", 0) > 0 and g.get("h", 0) > 0:
            out.append(w)
    return out


def signature(widgets):
    # Digit-normalized: status-bar values (node counts, speeds) churn
    # between dumps and would otherwise mint spurious screens.
    import re as _re
    sig = sorted((w["kind"],
                  _re.sub(r"\d+", "#", w["text"].strip().lower()))
                 for w in visible_named(widgets))
    return hashlib.sha1(repr(sig).encode()).hexdigest()[:12]


def click_screen_xy(w):
    g = w["geometry"]
    ox, oy = (w.get("state") or {}).get("origin") or [0, 0]
    return ox + g["x"] + g["w"] // 2, oy + g["y"] + g["h"] // 2


def tab_row_buttons(widgets):
    """Visible named buttons sharing a y-band with >=2 others (tab
    bars/toolbars) -- used for phase-1 targets and restore clicks."""
    btns = [w for w in visible_named(widgets)
            if w["kind"] in ("button", "togglebutton")]
    rows = {}
    for w in btns:
        rows.setdefault(w["geometry"]["y"], []).append(w)
    out = []
    for _y, row in rows.items():
        if len(row) >= 3:
            out.extend(row)
    return out


def tab_targets(widgets):
    """Ordered tab-header click targets for a snapshot.

    Detection is by geometry/role, two tiers:
    1. an explicit QTabBar/QTabWidget header row: a visible QTabBar
       widget with real geometry whose y-band holds >=2 named
       buttons (in the qtrace dump the QTabBar itself reports 0x0 -
       Qt lays tab texts out as QPushButtons - so the bar's band is
       discovered from the buttons sharing its y), or a visible
       QTabWidget (the bar sits at its top edge); those buttons in
       x order are the tab indices.
    2. fallback: the tab_row_buttons y-band groups (>=3 same-y
       buttons), largest group, x order.
    Returns [] when no tab bar is present (non-tabbed windows keep
    the generic explore() path). Texts are the per-tab identity the
    sequential click loop re-finds in each fresh snapshot (tab
    geometry is stable across tab switches; positions are not
    trusted across clicks, texts are)."""
    def _vis(w):
        return bool((w.get("state") or {}).get("visible", True))
    def _geo(w):
        return w.get("geometry") or {}
    btns = [w for w in widgets if _vis(w) and w.get("text")
            and w.get("kind") in ("button", "togglebutton")
            and _geo(w).get("w", 0) > 0 and _geo(w).get("h", 0) > 0]
    if len(btns) < 2:
        return []
    rows = {}
    for w in btns:
        rows.setdefault(_geo(w)["y"], []).append(w)
    tab_rows = [sorted(r, key=lambda w: _geo(w)["x"])
                for r in rows.values() if len(r) >= 2]
    if not tab_rows:
        return []
    bars = [w for w in widgets if _vis(w)
            and (w.get("role") or "") in ("QTabBar", "QTabWidget")]
    if bars:
        for bar in bars:
            bg = _geo(bar)
            for row in tab_rows:
                ry = _geo(row[0])["y"]
                in_band = (ry >= bg.get("y", 0) - 2 and
                           (not bg.get("h") or ry < bg.get("y", 0) + bg.get("h", 0) + 30))
                zero_geo_bar = not bg.get("w")  # qtrace QTabBar dumps 0x0
                if in_band or zero_geo_bar:
                    # a 0x0 bar cannot localize; the widest same-y
                    # button row in the window is its header row
                    if zero_geo_bar and len(bar_rows_hint(tab_rows)) > 1:
                        return max(tab_rows, key=len)
                    if in_band:
                        return row
        return max(tab_rows, key=len)
    big = max(tab_rows, key=len)
    return big if len(big) >= 3 else []


def bar_rows_hint(tab_rows):
    return tab_rows


def clickable(w):
    if w["kind"] not in ("button", "togglebutton", "checkbox", "radio"):
        return False
    return w["text"].strip().lower() not in SKIP_TEXT


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--cmd", required=True)
    ap.add_argument("--out", required=True)
    ap.add_argument("--wait", type=float, default=8.0)
    ap.add_argument("--size", default="1024x768")
    ap.add_argument("--app-name", default="")
    ap.add_argument("--agree-xy", default="")
    ap.add_argument("--max-clicks", type=int, default=30)
    ap.add_argument("--timeout", type=float, default=600.0)
    args = ap.parse_args()
    t_end = time.time() + args.timeout

    kill_stale_xvfb()
    lib = eq.pick_lib(args.cmd)
    if not os.path.exists(lib):
        subprocess.run(["sh", os.path.join(eq.HERE, "qttrace", "build.sh")],
                       check=True, capture_output=True, text=True, timeout=180)
    tmp = tempfile.mkdtemp(prefix="qtcrawl-")
    env = dict(os.environ)
    env["HOME"] = tmp
    env["XDG_RUNTIME_DIR"] = tmp
    env["LD_PRELOAD"] = lib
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
    except Exception:
        pass

    model = appmodel.new_model(app_name=args.app_name or args.cmd,
                               source=f"qtcrawl:{args.cmd}")
    app_proc = None
    screens = {}   # sig -> {"widgets": [...], "label": str}
    edges = []
    clicks = [0]

    def fresh_snapshot(min_index):
        """Wait for an ADUMP block with index > min_index (next dump)."""
        while time.time() < t_end:
            ws, idx = snapshot_widgets(logpath)
            if idx > min_index and ws:
                return ws, idx
            if app_proc and app_proc.poll() is not None:
                return ws, idx
            time.sleep(0.4)
        ws, idx = snapshot_widgets(logpath)
        return ws, idx

    def do_click(w):
        x, y = click_screen_xy(w)
        r = subprocess.run(["xdotool", "mousemove", str(x), str(y), "click", "1"],
                           env=env, capture_output=True, timeout=15)
        clicks[0] += 1
        return r.returncode == 0

    def register(widgets, via_text=""):
        sig = signature(widgets)
        if sig not in screens:
            screens[sig] = {"widgets": widgets,
                            "label": via_text or sig}
        return sig

    def restart_app():
        """Kill + relaunch (modal file dialogs can trap the crawl:
        restore clicks land behind the modal and Escape may not
        reach it). Dump indices keep increasing (log is append)."""
        nonlocal app_proc
        try:
            os.killpg(app_proc.pid, signal.SIGTERM)
            app_proc.wait(timeout=5)
        except Exception:
            try:
                os.killpg(app_proc.pid, signal.SIGKILL)
            except Exception:
                pass
        time.sleep(1)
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
            time.sleep(2)
        print("crawl: app restarted", flush=True)

    def restore(widgets, tab_only):
        """Return to a tabbed base view: Close/Cancel, else first
        tab-row button, else Escape."""
        cands = [w for w in visible_named(widgets)
                 if w["text"].strip().lower() in ("close", "cancel", "&close",
                                                  "&cancel")]
        if not cands:
            cands = tab_row_buttons(widgets)[:1]
        if cands and clickable(cands[0]):
            do_click(cands[0])
            time.sleep(1.2)
            return True
        subprocess.run(["xdotool", "key", "Escape"], env=env,
                       capture_output=True, timeout=10)
        time.sleep(1.0)
        return True

    try:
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
            time.sleep(2)
        widgets, last_idx = snapshot_widgets(logpath)
        if not widgets:
            widgets, last_idx = fresh_snapshot(-1)
        cur_sig = register(widgets)
        print(f"crawl: initial snapshot {cur_sig} "
              f"({len(visible_named(widgets))} visible named, dump#{last_idx})",
              flush=True)

        def explore_tabs(max_clicks):
            """Click every detected tab index (QTabBar/QTabWidget
            header row) sequentially, capturing a distinct screen per
            tab. Inactive-page widgets are vis=0 in the dump (qtrace
            isVisibleTo), so signature() differs per tab instead of
            collapsing to one screen. Tab identity is by text:
            re-find the header in each fresh snapshot (geometry can
            shift with the page), never because the previous click
            landed. No restore between tabs - the bar stays visible;
            the first tab is re-clicked at the end."""
            nonlocal widgets, last_idx, cur_sig
            heads = tab_targets(widgets)
            if not heads:
                print("crawl: no QTabBar/QTabWidget header row detected", flush=True)
                return
            texts = []
            for _w in heads:
                if _w["text"] not in texts:
                    texts.append(_w["text"])
            print(f"crawl: tab bar indices {[0] * 0 + list(range(len(texts)))} "
                  f"texts={texts!r}", flush=True)
            for _ti, _txt in enumerate(texts):
                if clicks[0] >= max_clicks or time.time() >= t_end:
                    break
                if app_proc.poll() is not None:
                    print("crawl: app exited during tab sweep", flush=True)
                    return
                cur = next((w for w in tab_targets(widgets)
                            if w["text"] == _txt), None)
                if cur is None:
                    print(f"crawl: tab {_ti} {_txt!r} no longer present, skipping", flush=True)
                    continue
                do_click(cur)
                time.sleep(1.2)
                new_widgets, last_idx2 = fresh_snapshot(last_idx)
                last_idx = max(last_idx, last_idx2)
                if len(visible_named(new_widgets)) < 3:
                    subprocess.run(["xdotool", "key", "Escape"], env=env,
                                   capture_output=True, timeout=10)
                    time.sleep(1.0)
                    widgets, last_idx = fresh_snapshot(last_idx)
                    if widgets:
                        cur_sig = register(widgets)
                    print(f"crawl: tab {_ti} {_txt!r} -> transient, escaped", flush=True)
                    continue
                new_sig = register(new_widgets, via_text=_txt)
                edges.append({"from": cur_sig, "to": new_sig,
                              "via": {"text": _txt, "role": cur["role"],
                                      "tab_index": _ti}})
                print(f"crawl: tab {_ti} {_txt!r} -> {new_sig} "
                      f"({len(visible_named(new_widgets))} visible named, "
                      f"clicks={clicks[0]})", flush=True)
                widgets = new_widgets
                cur_sig = new_sig
            # leave the app on its first tab for the generic explore
            first = next((w for w in tab_targets(widgets)
                          if w["text"] == texts[0]), None) if texts else None
            if first is not None and clicks[0] < max_clicks:
                do_click(first)
                time.sleep(1.0)
                widgets, last_idx = fresh_snapshot(last_idx)
                if widgets:
                    cur_sig = register(widgets)

        def explore(tab_only, max_clicks):
            nonlocal widgets, last_idx, cur_sig
            attempted = set()
            noeffect = [0]
            while clicks[0] < max_clicks and time.time() < t_end:
                if app_proc.poll() is not None:
                    print("crawl: app exited, stopping", flush=True)
                    return
                pool = tab_row_buttons(widgets) if tab_only else \
                    [w for w in visible_named(widgets) if clickable(w)]
                targets = [w for w in pool
                           if (w["kind"], w["text"]) not in attempted
                           and (w["kind"], w["text"]) != ("button", "")]
                if not targets:
                    break
                w = targets[0]
                attempted.add((w["kind"], w["text"]))
                do_click(w)
                time.sleep(1.2)
                new_widgets, last_idx2 = fresh_snapshot(last_idx)
                last_idx = max(last_idx, last_idx2)
                if len(visible_named(new_widgets)) < 3:
                    subprocess.run(["xdotool", "key", "Escape"], env=env,
                                   capture_output=True, timeout=10)
                    time.sleep(1.0)
                    widgets, last_idx = fresh_snapshot(last_idx)
                    if widgets:
                        cur_sig = register(widgets)
                    print(f"crawl: click {w['text']!r} -> transient, escaped",
                          flush=True)
                    continue
                new_sig = register(new_widgets, via_text=w["text"])
                edges.append({"from": cur_sig, "to": new_sig,
                              "via": {"text": w["text"], "role": w["role"]}})
                print(f"crawl: click {w['text']!r} -> {new_sig} "
                      f"({len(visible_named(new_widgets))} visible named, "
                      f"clicks={clicks[0]})", flush=True)
                if new_sig != cur_sig:
                    noeffect[0] = 0
                    restore(new_widgets, tab_only)
                    widgets, last_idx = fresh_snapshot(last_idx)
                    if widgets:
                        cur_sig = register(widgets)
                else:
                    widgets = new_widgets
                    noeffect[0] += 1
                    if noeffect[0] >= 2 and clicks[0] < max_clicks:
                        # trapped (e.g. modal dialog): restart fresh
                        # and continue with untried targets
                        print("crawl: stuck, restarting app", flush=True)
                        restart_app()
                        widgets, last_idx = fresh_snapshot(last_idx)
                        if widgets:
                            cur_sig = register(widgets)
                        noeffect[0] = 0

        explore_tabs(args.max_clicks)
        explore(tab_only=True, max_clicks=args.max_clicks)
        explore(tab_only=False, max_clicks=args.max_clicks)

        out_screens = []
        for sig, data in screens.items():
            out_screens.append({
                "id": f"screen-{sig}",
                "title": data["label"],
                "kind": "window",
                "geometry": {"x": 0, "y": 0, "w": int(w_px), "h": int(h_px)},
                "widgets": data["widgets"],
                "provenance": {"extractor": "crawler",
                               "source": f"snapshot {sig} via qtrace"},
                "confidence": 0.95,
            })
        model["screens"] = out_screens
        model["screen_graph"] = {"edges": edges}
        appmodel.add_extractor(
            model, "crawler", "ok" if out_screens else "failed",
            f"{len(out_screens)} unique screens, {len(edges)} edges")
        print(f"crawl: {len(out_screens)} unique screens, {len(edges)} edges",
              flush=True)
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
