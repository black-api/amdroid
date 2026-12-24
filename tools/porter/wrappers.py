"""Wrappers around the existing Am-Droid converters + fussc verification.

Porter does not reimplement deb2fuss / la-convertor / code-bominator;
it calls them and turns their output into actions + notes.
"""
import os
import shutil
import subprocess
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
TOOLS_DIR = os.path.dirname(HERE)               # Am-Droid/tools
import sys as _sys
_sys.path.insert(0, TOOLS_DIR)
import permscan  # noqa: E402  (manifest permission auto-detection readout)
DEB2FUSS = os.path.join(TOOLS_DIR, "deb2fuss.py")
LA_CONVERTOR = os.path.join(TOOLS_DIR, "la-convertor.py")
CODE_BOMINATOR = os.path.join(TOOLS_DIR, "code-bominator.py")


def find_fussc():
    env = os.environ.get("FUSSC")
    if env and os.path.exists(env):
        return env
    cand = os.path.expanduser("~/py/fuss/fussc")
    return cand if os.path.exists(cand) else None


def _run(cmd):
    p = subprocess.run(cmd, capture_output=True, text=True)
    log = (p.stdout or "") + (p.stderr or "")
    return p.returncode == 0, log.strip().splitlines()[-5:]


def convert_deb(deb_path, out_adp, recreate=False, dry=False):
    cmd = ["python3", DEB2FUSS, deb_path, "-o", out_adp]
    if recreate:
        cmd.append("--recreate")
    if dry:
        return True, ["(dry-run) would run: " + " ".join(cmd)]
    ok, tail = _run(cmd)
    lines = [f"deb2fuss{' --recreate' if recreate else ''} -> {out_adp}"]
    if ok:
        p = permscan.adp_perms(out_adp)
        if p:
            lines.append(f"  perms (auto-detected by converter): {p}")
    return ok, lines + ([] if ok else ["FAILED: " + " | ".join(tail)])


def convert_gui_tree(tree_path, out_adp, dry=False):
    cmd = ["python3", LA_CONVERTOR, tree_path, "-o", out_adp]
    if dry:
        return True, ["(dry-run) would run: " + " ".join(cmd)]
    ok, tail = _run(cmd)
    lines = [f"la-convertor -> {out_adp}"]
    if ok:
        p = permscan.adp_perms(out_adp)
        if p:
            lines.append(f"  perms (auto-detected by converter): {p}")
    return ok, lines + ([] if ok else ["FAILED: " + " | ".join(tail)])


def convert_python(py_path, out_fas, dry=False):
    cmd = ["python3", CODE_BOMINATOR, py_path, "-o", out_fas]
    if dry:
        return True, ["(dry-run) would run: " + " ".join(cmd)]
    ok, tail = _run(cmd)
    return ok, [f"code-bominator {os.path.basename(py_path)} -> {out_fas}"] + \
        ([] if ok else ["FAILED: " + " | ".join(tail)])


def build_adp(project_dir, out_adp, dry=False):
    """Package a staged app directory into a .adp with tools/adp-build.py."""
    cmd = ["python3", os.path.join(TOOLS_DIR, "adp-build.py"),
           project_dir, "-o", out_adp, "--quiet"]
    if dry:
        return True, ["(dry-run) would run: " + " ".join(cmd)]
    ok, tail = _run(cmd)
    return ok, [f"adp-build {project_dir} -> {out_adp}"] + \
        ([] if ok else ["FAILED: " + " | ".join(tail)])


def verify_fas(fas_path):
    """Compile-check a .fas with the host fussc. -> (ok, message)"""
    fussc = find_fussc()
    if not fussc:
        return None, "fussc not found (set $FUSSC or build ~/py/fuss)"
    with tempfile.TemporaryDirectory() as td:
        exe = os.path.join(td, "prog")
        p = subprocess.run([fussc, fas_path, "-o", exe],
                           capture_output=True, text=True)
        if p.returncode == 0:
            return True, f"fussc compile ok: {os.path.basename(fas_path)}"
        msg = (p.stderr or p.stdout).strip().splitlines()
        return False, f"fussc compile FAILED {os.path.basename(fas_path)}: {msg[:2]}"
