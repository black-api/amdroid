#!/usr/bin/env python3
"""fuss-parity - keep the host compiler and the kernel interpreter in sync.

Fuss has two implementations that must agree:
  * host:    ~/py/fuss (fussc compiles Fuss to C; builtins table in src/codegen.c)
  * kernel:  src/kernel/fuss/lib.c (the in-kernel interpreter; registration table)

The kernel legitimately has extra builtins for the framebuffer, input devices
and OS services that make no sense on the host. Everything else must exist on
both sides with the same arity. This check fails (exit 1) if:
  * a host builtin is missing from the kernel, or has a different arity there
  * a kernel-only builtin is not in the known device/OS list below

Usage: python3 tools/fuss-parity.py [path-to-host-fuss]   (default ~/py/fuss)
"""
import os
import re
import sys

HOST = sys.argv[1] if len(sys.argv) > 1 else os.path.expanduser("~/py/fuss")
ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))

# Kernel-only by design: framebuffer/input/window primitives and OS services.
# Anything new the kernel grows must be classified here (or ported to the host).
KERNEL_ONLY_OK = {
    # framebuffer + windows (host tests stub these, see ~/py/fuss examples)
    "fb_alpha_rect", "fb_arc", "fb_bezier", "fb_blit_gray", "fb_blit_rgb",
    "fb_clear", "fb_clip", "fb_clip_end", "fb_disc", "fb_grad", "fb_height",
    "fb_image", "fb_line", "fb_present", "fb_rect", "fb_ring", "fb_rrect",
    "fb_rrect_b", "fb_shadow", "fb_text", "fb_width", "rgb", "img_gray", "md_draw",
    "md_html", "cursor_hide",
    # input devices
    "poll_key", "poll_click", "key_down", "shift_down", "mouse_x", "mouse_y",
    "mouse_down", "mouse_rdown", "held", "ticks",
    # camera / QR (kernel drivers)
    "cam_start", "cam_frame", "cam_gray", "cam_stop", "qr_decode",
    # OS services with no host meaning
    "files", "login", "adduser", "run_linux", "run_linux0", "run_linux_args",
    "hussertest", "memtest", "listen",
}


def host_builtins(path):
    src = open(os.path.join(path, "src", "codegen.c")).read()
    return {n: int(a) for n, a in
            re.findall(r'\{\s*"([a-z_0-9]+)",\s*"fuss_[a-z_0-9]+",\s*(-?\d+)', src)}


def kernel_builtins(path):
    src = open(os.path.join(path, "src", "kernel", "fuss", "lib.c")).read()
    return {n: int(a) for n, a, _f in
            re.findall(r'\{\s*"([a-z_0-9]+)",\s*(-?\d+),\s*bi_([a-z_0-9]+)', src)}


def main():
    host = host_builtins(HOST)
    kern = kernel_builtins(ROOT)
    bad = 0
    for name in sorted(set(host) - set(kern)):
        print(f"FAIL host-only builtin missing in kernel: {name}")
        bad = 1
    for name in sorted(set(host) & set(kern)):
        if host[name] != kern[name]:
            print(f"FAIL arity differs for {name}: host {host[name]} kernel {kern[name]}")
            bad = 1
    for name in sorted(set(kern) - set(host)):
        if name not in KERNEL_ONLY_OK:
            print(f"FAIL kernel-only builtin not classified (port it to the host or list it): {name}")
            bad = 1
    shared = set(host) & set(kern)
    print(f"host builtins: {len(host)}  kernel builtins: {len(kern)}  shared: {len(shared)}")
    print(f"kernel-only (device/OS, by design): {len(set(kern) - set(host))}")
    print("parity OK" if not bad else "parity FAILED")
    return bad


if __name__ == "__main__":
    sys.exit(main())
