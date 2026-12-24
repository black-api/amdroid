#!/usr/bin/env python3
"""Porter — smart converter: any app -> an Am-Droid (.adp) FUSS package.

    python3 porter.py analyze <input>
    python3 porter.py convert <input> [-o OUT] [--id ID] [--name NAME]
                                  [--recreate] [--dry-run] [--no-verify]
    python3 porter.py gaps
    python3 porter.py cpp <file.cxx> [-o OUT.fas]

Routes inputs through the existing tools (deb2fuss / la-convertor /
code-bominator), adds a pilot C/C++ frontend, and records every
unsupported construct in gaps.json + a per-run CONVERT_NOTES.md.
"""
import argparse
import json
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)

import analyzer
import wrappers
from gaps import GapRegistry, render_convert_notes
import cpp_frontend
import electron2fuss

with open(os.path.join(HERE, "rules.json")) as f:
    RULES = json.load(f)
CPP_CONSTRUCT_RULES = RULES.get("constructs", {})
PILOT_ALLOWLIST = RULES.get("pilot_allowlist", [])


SOURCEVIEW_MARKERS = analyzer.SOURCEVIEW_MARKERS


# Fuss GUI parts live one file per widget under lib/parts/; parts import
# their siblings (THEME always). Porter copies the used parts (+ deps)
# flat into the app root, where kernel imports and .adp packaging find
# them — each part stays separately updatable in the Fuss repo.
# With --system-flib, parts are NOT bundled: the .adp stays small and the
# kernel import falls back to the shared on-device USR/FLIB directory
# (the Fuss equivalent of /usr/lib). Bundled-in-app always wins at runtime.
SYSTEM_FLIB = False
PART_DEPS = {
    "SRCVIEW.FAS": [],
    "THEME.FAS": [],
    "FIELD.FAS": ["THEME.FAS"],
    "MENUBAR.FAS": ["THEME.FAS"],
    "TOOLBAR.FAS": ["THEME.FAS"],
    "STATUS.FAS": ["THEME.FAS"],
    "DIALOG.FAS": ["THEME.FAS"],
    "FIND.FAS": ["THEME.FAS", "FIELD.FAS", "DIALOG.FAS"],
    "FILEDLG.FAS": ["THEME.FAS", "FIELD.FAS", "DIALOG.FAS"],
    "TREEVIEW.FAS": ["THEME.FAS"],
    "SPINBOX.FAS": ["THEME.FAS"],
    "COMBOBOX.FAS": ["THEME.FAS"],
}


def find_lib_file(name):
    """Locate a Fuss lib file (SRCVIEW.FAS or a lib/parts/*.FAS).
    Search: $FUSS_LIB_DIR, ~/py/fuss/lib[/parts], then Porter's vendored
    copy (tools/porter/lib/), kept byte-identical."""
    env = os.environ.get("FUSS_LIB_DIR")
    cands = []
    if env:
        cands.append(os.path.join(env, name))
        cands.append(os.path.join(env, "parts", name))
    home_lib = os.path.expanduser("~/py/fuss/lib")
    rel_lib = os.path.normpath(os.path.join(
        HERE, "..", "..", "..", "py", "fuss", "lib"))
    for base in (home_lib, rel_lib):
        cands.append(os.path.join(base, name))
        cands.append(os.path.join(base, "parts", name))
    cands.append(os.path.join(HERE, "lib", name))
    cands.append(os.path.join(HERE, "lib", "parts", name))
    for c in cands:
        c = os.path.normpath(c)
        if os.path.isfile(c):
            return c
    return None


def find_sourceview_lib():
    return find_lib_file("SRCVIEW.FAS")


def ensure_parts(outdir, names):
    """Copy the named lib files (+ transitive PART_DEPS, deps first) into
    outdir flat. Returns list of destination paths copied/present."""
    if SYSTEM_FLIB:
        return []  # shared USR/FLIB at runtime; nothing to bundle
    import shutil
    os.makedirs(outdir, exist_ok=True)
    done, out = set(), []

    def visit(name):
        if name in done:
            return
        done.add(name)
        for dep in PART_DEPS.get(name, []):
            visit(dep)
        lib = find_lib_file(name)
        if not lib:
            out.append(None)
            return
        dst = os.path.join(outdir, name)
        if os.path.abspath(lib) != os.path.abspath(dst):
            shutil.copyfile(lib, dst)
        out.append(dst)

    for n in names:
        visit(n)
    return out


def ensure_sourceview(outdir):
    """Copy SRCVIEW.FAS into outdir (next to the entry .fas, where the
    kernel import and the .adp packager both find it at the app root).
    Returns the destination path or None."""
    dsts = ensure_parts(outdir, ["SRCVIEW.FAS"])
    return dsts[0] if dsts else None


def parts_used_by_text(text):
    """lib/parts files a C/C++ source text needs (analyzer markers)."""
    found = []
    for part, markers in analyzer.GUI_PART_MARKERS.items():
        if any(m in text for m in markers):
            found.append(part)
    return found


def uses_sourceview_text(text):
    return any(m in text for m in SOURCEVIEW_MARKERS)


def app_name(path):
    base = os.path.basename(os.path.abspath(path).rstrip("/"))
    return os.path.splitext(base)[0] or base


def do_cpp_convert(src, out_fas, actions, converted, verification, dry, partial=False):
    """Convert one C++ file; record gaps. Returns gaps delta dict."""
    text, gaps, notes, unsupported = cpp_frontend.convert_file(src)
    rel = os.path.basename(src)
    if text is None:
        actions.append(f"cpp_frontend {rel}: FAILED to parse (see gaps)")
        return gaps
    actions += [f"  note: {n}" for n in notes]
    if unsupported and not partial:
        actions.append(
            f"cpp_frontend {rel}: NOT emitted as runnable FUSS "
            f"({unsupported} unsupported constructs — needs FUSS features, see gaps)")
        return gaps
    if unsupported:
        actions.append(
            f"cpp_frontend {rel}: PARTIAL emission ({unsupported} unsupported "
            f"constructs stubbed/skipped — hand-finish before use)")
        text = ("# PARTIAL Porter conversion of " + rel + f" — {unsupported} "
                "unsupported constructs were skipped/stubbed; hand-finish.\n" + text)
    # GtkSourceView/GtkTextView: ship the Fuss SrcView widget alongside
    # and import it, so gtk_source_* calls hit the widget's shims.
    try:
        with open(src, "r", encoding="utf-8", errors="ignore") as f:
            src_text = f.read(1 << 18)
    except OSError:
        src_text = ""
    used_sv = (uses_sourceview_text(src_text) or "gtk_source" in text
               or "SrcView" in text)
    used_parts = parts_used_by_text(src_text + "\n" + text)
    outdir = os.path.dirname(os.path.abspath(out_fas))
    if dry:
        actions.append(f"(dry-run) cpp_frontend {rel} -> {out_fas} (would emit)")
        if used_sv:
            actions.append("  sourceview: would copy SRCVIEW.FAS + add import")
        if used_parts:
            actions.append(f"  guikit parts: would copy {used_parts} (+deps) + imports")
        converted.append(f"{rel} -> {out_fas} (dry-run)")
        return gaps
    imports = []
    if used_sv:
        dst = ensure_sourceview(outdir)
        imports.append("SRCVIEW.FAS")
        actions.append(f"  sourceview: SrcView widget -> {dst or '(lib not found!)'}")
    if used_parts:
        dsts = ensure_parts(outdir, used_parts)
        imports += used_parts
        actions.append(f"  guikit parts: {', '.join(used_parts)} (+deps) -> "
                       f"{outdir} ({len(dsts)} file(s), gtk_* shims resolve)")
    for imp in imports:
        if f'import "{imp}"' not in text:
            text = f'import "{imp}"\n' + text
    with open(out_fas, "w") as f:
        f.write(text)
    actions.append(f"cpp_frontend {rel} -> {out_fas}")
    converted.append(f"{rel} -> {out_fas}")
    if used_sv or used_parts:
        # host fussc has no fb_* builtins: verify through a stub harness
        # (on device the kernel provides fb_rect/fb_text/fb_rrect natively)
        stem = os.path.splitext(os.path.basename(out_fas))[0]
        harness = os.path.join(outdir, stem + "_svverify.fas")
        with open(harness, "w") as f:
            f.write("fn fb_rect(x, y, w, h, c) { ret 0 }\n"
                    "fn fb_rrect(x, y, w, h, r, c) { ret 0 }\n"
                    "fn fb_text(x, y, s, fg, bg) { ret 0 }\n"
                    f'import "{os.path.basename(out_fas)}"\nprint(1)\n')
        ok, msg = wrappers.verify_fas(harness)
        verification.append(msg if ok is None else
                            ("PASS " if ok else "FAIL ") + msg + " (via widget stub harness)")
        for junk in (harness, harness + ".c", harness + "c"):
            try:
                os.remove(junk)
            except OSError:
                pass
    elif "nboPack" in text or "nboUnpack" in text:
        # needs Pack.fas alongside: verify through an import harness
        outdir = os.path.dirname(os.path.abspath(out_fas))
        pack_fas = os.path.join(outdir, "Pack.fas")
        if os.path.exists(pack_fas):
            stem = os.path.splitext(os.path.basename(out_fas))[0]
            harness = os.path.join(outdir, stem + "_verify.fas")
            with open(harness, "w") as f:
                f.write(f'import "Pack.fas"\nimport "{os.path.basename(out_fas)}"\nprint(1)\n')
            ok, msg = wrappers.verify_fas(harness)
            verification.append(msg if ok is None else
                                ("PASS " if ok else "FAIL ") + msg + " (via Pack.fas harness)")
            for junk in (harness, harness + ".c", harness + "c"):
                try:
                    os.remove(junk)
                except OSError:
                    pass
        else:
            verification.append("SKIP Pack.fas not alongside output; standalone verify skipped")
    else:
        ok, msg = wrappers.verify_fas(out_fas)
        verification.append(msg if ok is None else
                            ("PASS " if ok else "FAIL ") + msg)
    return gaps


def pkg_id_for(name, given=None):
    pid = given or name
    pid = "".join(c for c in pid.upper() if c.isalnum() or c in "_-")[:8]
    return pid or "WEBAPP"


def write_manifest(outdir, pid, name, perms, desc="Converted by Porter"):
    lines = [f"id={pid}", f"name={name[:40]}", "version=1.0.0",
             "author=Porter", "icon=9", f"desc={desc}",
             "perms=" + ",".join(perms), "requires=amdroid1+",
             "entry=MAIN.FAS", ""]
    with open(os.path.join(outdir, "app.manifest"), "w") as f:
        f.write("\n".join(lines))


def do_web_convert(report, path, out, app, pkg_id, webview, actions,
                   converted, verification):
    """web-app route: electron2fuss-lite (native AW) by default, or
    --webview stages the original assets for Husser. Returns gaps delta."""
    entry = (report.get("web") or {}).get("entry") or path
    src_dir = entry if os.path.isfile(entry) else path
    if os.path.isfile(entry):
        src_dir = os.path.dirname(entry)
    wants_adp = bool(out and out.lower().endswith(".adp"))
    if webview:
        stage = out if (out and not wants_adp) else (app + "-webview")
        if wants_adp:
            import tempfile
            stage = tempfile.mkdtemp(prefix=app + "-webview-", dir="/tmp")
        entry_name, gaps, notes = electron2fuss.stage_webview_app(
            src_dir, entry, stage)
        actions += [f"  note: {n}" for n in notes]
        actions.append(f"  webview assets staged flat (8.3 names) -> {stage}")
        main_text = electron2fuss.webview_main(entry_name)
        with open(os.path.join(stage, "MAIN.FAS"), "w") as f:
            f.write(main_text)
        perms = wrappers.permscan.detect_perms([main_text])
        for p in (report.get("suggested_perms") or []):
            if p not in perms:
                perms.append(p)
        perms = [p for p in wrappers.permscan.ORDER if p in perms]
        write_manifest(stage, pkg_id_for(app, pkg_id), app, perms,
                       desc="Web app hosted in Husser (aw_webview)")
        if wants_adp:
            ok, log = wrappers.build_adp(stage, out)
            actions += log
            if ok:
                converted.append(f"{app}/ -> {out} (webview)")
        else:
            converted.append(f"{app}/ -> {stage} (webview staging dir)")
            actions.append("  package it with: python3 tools/adp-build.py "
                           f"{stage} -o {app}.ADP")
        return gaps

    text, gaps, notes = electron2fuss.convert_file(entry)
    actions += [f"  note: {n}" for n in notes]
    outdir = out if (out and not wants_adp) else (app + "-fuss")
    if wants_adp:
        import tempfile
        outdir = tempfile.mkdtemp(prefix=app + "-fuss-", dir="/tmp")
    os.makedirs(outdir, exist_ok=True)
    main_fas = os.path.join(outdir, "MAIN.FAS")
    with open(main_fas, "w") as f:
        f.write(text)
    perms = wrappers.permscan.detect_perms([text])
    for p in ("framebuffer", "input"):
        if p not in perms:
            perms.append(p)
    perms = [p for p in wrappers.permscan.ORDER if p in perms]
    write_manifest(outdir, pkg_id_for(app, pkg_id), app, perms,
                   desc="HTML/CSS app converted to native AW by electron2fuss-lite")
    actions.append(f"electron2fuss {os.path.basename(entry)} -> {main_fas} (+ app.manifest)")
    converted.append(f"{os.path.basename(entry)} -> {main_fas}")
    # host fussc has no aw_* builtins: verify through a stub harness
    harness = os.path.join(outdir, "main_verify.fas")
    with open(harness, "w") as f:
        f.write(electron2fuss.stub_prelude(text)
                + 'import "MAIN.FAS"\nprint(1)\n')
    ok, msg = wrappers.verify_fas(harness)
    verification.append(msg if ok is None else
                        ("PASS " if ok else "FAIL ") + msg + " (via aw_* stub harness)")
    for junk in (harness, harness + ".c", harness + "c"):
        try:
            os.remove(junk)
        except OSError:
            pass
    if wants_adp:
        ok, log = wrappers.build_adp(outdir, out)
        actions += log
        if ok:
            converted.append(f"{app} -> {out}")
    return gaps


def convert(args):
    path = os.path.abspath(args.input)
    report = analyzer.analyze(path)
    app = args.name or app_name(path)
    actions, converted, verification = [], [], []
    gaps_delta = {}

    def add_gaps(d):
        for k, v in (d or {}).items():
            gaps_delta[k] = gaps_delta.get(k, 0) + v

    add_gaps(report.get("cpp_constructs"))

    out = args.out
    kind = report["input_kind"]

    if args.dry_run:
        print(json.dumps(report, indent=1, default=str))
        print("\n(dry-run: nothing executed, registry untouched)")
        return 0

    if kind == "web-app":
        add_gaps(do_web_convert(report, path, out, app, args.pkg_id,
                                args.webview, actions, converted,
                                verification))
    elif kind == "deb-package":
        out_adp = out or (app + ".adp")
        ok, log = wrappers.convert_deb(path, out_adp, recreate=args.recreate)
        actions += log
        if ok:
            converted.append(f"{app}.deb -> {out_adp}")
    elif kind == "app-tree-gui":
        out_adp = out or (app + ".adp")
        ok, log = wrappers.convert_gui_tree(path, out_adp)
        actions += log
        if ok:
            converted.append(f"{app}/ -> {out_adp}")
    elif kind == "python-file":
        out_fas = out or (app + ".fas")
        ok, log = wrappers.convert_python(path, out_fas)
        actions += log
        if ok:
            converted.append(f"{os.path.basename(path)} -> {out_fas}")
            v_ok, msg = wrappers.verify_fas(out_fas)
            verification.append(msg)
    elif kind == "source-tree-python":
        outdir = out or (app + "-fuss")
        os.makedirs(outdir, exist_ok=True)
        for py in report["routes"][0]["inputs"] if report["routes"] else []:
            stem = os.path.splitext(os.path.basename(py))[0]
            ok, log = wrappers.convert_python(py, os.path.join(outdir, stem + ".fas"))
            actions += log
            if ok:
                converted.append(f"{os.path.basename(py)} -> {stem}.fas")
    elif kind == "cpp-file":
        out_fas = out or (app + ".fas")
        add_gaps(do_cpp_convert(path, out_fas, actions, converted,
                                verification, dry=False))
    elif kind == "source-tree-cpp" or kind == "app-tree":
        outdir = out or (app + "-fuss")
        os.makedirs(outdir, exist_ok=True)
        if "sourceview" in (report.get("widgets") or []):
            dst = ensure_sourceview(outdir)
            actions.append(
                f"  sourceview: GtkSourceView detected; SrcView widget -> "
                f"{dst or '(lib not found!)'} (converters emit import "
                f"\"SRCVIEW.FAS\"; gtk_source_* calls use its shims)")
        if report.get("gui_parts"):
            dsts = ensure_parts(outdir, report["gui_parts"])
            actions.append(
                f"  guikit parts: {', '.join(report['gui_parts'])} (+deps) -> "
                f"{outdir} ({len(dsts)} file(s); gtk_* shims resolve)")
        # Pilot stage only: allowlisted files convert; the rest is gaps.
        any_pilot = False
        for rel in PILOT_ALLOWLIST:
            cand = os.path.join(path, rel)
            if os.path.isfile(cand):
                any_pilot = True
                base = os.path.splitext(os.path.basename(cand))[0]
                add_gaps(do_cpp_convert(
                    cand, os.path.join(outdir, base + ".fas"),
                    actions, converted, verification, dry=False))
        if not any_pilot:
            actions.append(
                "cpp tree: no pilot-allowlisted files found; "
                "whole tree measured into gaps only (full-game conversion "
                "is deliberately not attempted yet)")
        # Python bits in a mixed tree still transpile.
        for r in report["routes"]:
            if r["strategy"] == "transpile-python":
                for py in r["inputs"]:
                    stem = os.path.splitext(os.path.basename(py))[0]
                    ok, log = wrappers.convert_python(
                        py, os.path.join(outdir, stem + ".fas"))
                    actions += log
                    if ok:
                        converted.append(f"{os.path.basename(py)} -> {stem}.fas")
    elif kind == "source-archive":
        actions.append(
            "source archive: extract it, then point Porter at the tree "
            "(pilot conversion works on extracted sources)")
    elif kind == "elf-binary":
        actions.append(
            "ELF: package it with deb2fuss-style wrapping (run_linux); "
            "binary recreating needs REA passes (future)")
    else:
        actions.append(f"nothing applicable for kind={kind}; see notes")

    # Registry + notes (always, even on partial success).
    registry = GapRegistry()
    registry.record(app, gaps_delta, CPP_CONSTRUCT_RULES)
    registry.save()

    notes = render_convert_notes(app, report, actions, converted,
                                 gaps_delta, verification, registry)
    notes_path = None
    if out and os.path.isdir(out):
        notes_path = os.path.join(out, "CONVERT_NOTES.md")
    elif out:
        notes_path = os.path.join(os.path.dirname(os.path.abspath(out)),
                                  "CONVERT_NOTES.md")
    else:
        notes_path = os.path.join(os.getcwd(), "CONVERT_NOTES.md")
    with open(notes_path, "w") as f:
        f.write(notes)

    print("\n".join(actions) or "(nothing done)")
    print(f"notes: {notes_path}")
    print(f"gaps registry updated: {registry.path}")
    return 0


def main():
    ap = argparse.ArgumentParser(
        description="Porter — smart converter: any app -> Am-Droid FUSS package")
    sub = ap.add_subparsers(dest="cmd", required=True)

    p = sub.add_parser("analyze", help="print the JSON conversion plan (no writes)")
    p.add_argument("input")

    p = sub.add_parser("convert", help="convert, write CONVERT_NOTES.md, update gaps.json")
    p.add_argument("input")
    p.add_argument("-o", "--out")
    p.add_argument("--id", dest="pkg_id")
    p.add_argument("--name")
    p.add_argument("--recreate", action="store_true",
                   help=".deb: recreate GUI+code in FUSS via la-convertor")
    p.add_argument("--webview", action="store_true",
                   help="web app: package original assets for Husser "
                        "(aw_webview) instead of converting to native AW")
    p.add_argument("--system-flib", action="store_true",
                   help="do not bundle lib/parts into the app; resolve them "
                        "from the shared on-device USR/FLIB at runtime")
    p.add_argument("--dry-run", action="store_true", help="plan only")

    sub.add_parser("gaps", help="show the ranked FUSS gap registry")

    p = sub.add_parser("cpp", help="pilot C/C++ frontend on one file")
    p.add_argument("input")
    p.add_argument("-o", "--out")
    p.add_argument("--partial", action="store_true",
                   help="emit the file anyway, with unsupported bodies skipped")

    args = ap.parse_args()

    if args.cmd == "analyze":
        print(json.dumps(analyzer.analyze(args.input), indent=1, default=str))
        return 0
    if args.cmd == "gaps":
        print(GapRegistry().render())
        return 0
    if args.cmd == "cpp":
        out = args.out or (app_name(args.input) + ".fas")
        actions, converted, verification = [], [], []
        gaps = do_cpp_convert(os.path.abspath(args.input), out,
                              actions, converted, verification, dry=False,
                              partial=args.partial)
        print("\n".join(actions))
        if gaps:
            print("gaps:", json.dumps(gaps, indent=1))
        return 0
    if args.cmd == "convert":
        if args.system_flib:
            global SYSTEM_FLIB
            SYSTEM_FLIB = True
        return convert(args)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
