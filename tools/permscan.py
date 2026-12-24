#!/usr/bin/env python3
"""permscan — auto-detect .adp manifest permissions from Fuss source.

Converters (la-convertor, deb2fuss) used to hardcode
``perms=framebuffer,input,storage``. That over-declares for some apps
and — worse — under-declares for others: any bundled file containing
``write_file`` without the storage permission (or ``tcp_connect`` /
``net_*`` without network) is BLOCKED by the kernel installer's
security scan (src/kernel/pkg/pkg.c ``scan_body``).

This module mirrors that scan exactly for the blocking capabilities,
and additionally infers the honest non-blocking ones (framebuffer for
``fb_*`` drawing, input for key/mouse polling, storage for reads), so
the generated manifest always matches what the code actually does:

    fb_* / ui_begin / md_draw                     -> framebuffer
    poll_key/poll_click/key_down/mouse_*/shift    -> input
    write_file/delete_file/mkdir_p/write_ppm      -> storage (blocking)
    read_file/file_exists                         -> storage (honest)
    tcp_connect/tcp_send/tcp_recv/net_*           -> network (blocking)

Sensitive-path words (USERS/PASSWD/SHADOW//APPS//BOOT) always block in
the kernel regardless of permissions — those are the converters'
existing text-mangling job, not permscan's.

Usage:
    from permscan import detect_perms, detect_perms_in_dir
    perms = detect_perms_in_dir(workdir)     # ["framebuffer", "input", ...]
"""
import os
import re

# canonical manifest order
ORDER = ("framebuffer", "input", "storage", "network", "system")

_STORAGE_BLOCKING = ("write_file", "delete_file", "mkdir_p", "write_ppm")
_STORAGE_READ = ("read_file", "file_exists")
_NETWORK_WORDS = ("tcp_connect", "tcp_send", "tcp_recv")
_SYSTEM_WORDS = ("shell_run", "aw_sysdialog")


def _word_pat(words):
    return re.compile(r"(?<![A-Za-z0-9_])(" + "|".join(words) + r")(?![A-Za-z0-9_])")


_RE_STORAGE_BLOCK = _word_pat(_STORAGE_BLOCKING)
_RE_STORAGE_READ = _word_pat(_STORAGE_READ)
_RE_NETWORK_WORD = _word_pat(_NETWORK_WORDS)
_RE_SYSTEM_WORD = _word_pat(_SYSTEM_WORDS)
_RE_NETWORK_PREFIX = re.compile(r"(?<![A-Za-z0-9_])net_[A-Za-z0-9_]+")
_RE_FB = re.compile(r"(?<![A-Za-z0-9_])(fb_[A-Za-z0-9_]+|ui_begin|md_draw|md_html|aw_show|aw_webview)(?![A-Za-z0-9_])")
_RE_INPUT = re.compile(
    r"(?<![A-Za-z0-9_])(poll_key|poll_click|key_down|shift_down|mouse_[A-Za-z0-9_]+)(?![A-Za-z0-9_])")


def detect_perms(texts):
    """texts: iterable of str (file bodies). Returns canonical-ordered
    permission list inferred from all of them."""
    found = set()
    for text in texts:
        if not text:
            continue
        if _RE_STORAGE_BLOCK.search(text) or _RE_STORAGE_READ.search(text):
            found.add("storage")
        if _RE_NETWORK_WORD.search(text) or _RE_NETWORK_PREFIX.search(text):
            found.add("network")
        if _RE_SYSTEM_WORD.search(text):
            found.add("system")
        if _RE_FB.search(text):
            found.add("framebuffer")
        if _RE_INPUT.search(text):
            found.add("input")
    return [p for p in ORDER if p in found]


def detect_perms_in_dir(workdir, exclude=("app.manifest", "store.meta"),
                        max_file_bytes=64 << 20):
    """Scan every file adp-build would pack from workdir (mirroring the
    kernel scan, which reads every %%FILE body), return permissions."""
    texts = []
    for fn in sorted(os.listdir(workdir)):
        if fn in exclude:
            continue
        p = os.path.join(workdir, fn)
        if not os.path.isfile(p):
            continue
        try:
            if os.path.getsize(p) > max_file_bytes:
                continue
            with open(p, "rb") as f:
                texts.append(f.read().decode("utf-8", errors="ignore"))
        except OSError:
            continue
    return detect_perms(texts)


# --------------------------------------------------------- C-source hints
# For Porter's analyzer: suggest permissions from the ORIGINAL C/C++
# sources before conversion (the Fuss-side detector above is authoritative
# for the generated manifest).

_RE_C_STORAGE = _word_pat(("fopen", "freopen", "fwrite", "fread",
                           "unlink", "mkdir", "open64"))
_RE_C_NETWORK = _word_pat(("socket", "getaddrinfo", "gethostbyname",
                           "curl_easy_perform", "SSL_connect"))
_RE_C_GUI = _word_pat(("gtk_init", "XOpenDisplay", "SDL_Init",
                       "glfwInit", "glutInit", "CreateWindow"))
_RE_C_GUI_PREFIX = re.compile(r"(?<![A-Za-z0-9_])(gtk_|gdk_|SDL_|X[A-Z])")
_RE_C_STORAGE_PREFIX = re.compile(r"(?<![A-Za-z0-9_])(g_file_|g_key_file_|gio_)")
_RE_C_NETWORK_PREFIX = re.compile(r"(?<![A-Za-z0-9_])(g_socket|gsocket)")


def detect_perms_c(texts):
    """Suggested permissions from original C/C++ sources (advisory)."""
    found = set()
    for text in texts:
        if not text:
            continue
        if _RE_C_STORAGE.search(text) or _RE_C_STORAGE_PREFIX.search(text):
            found.add("storage")
        if _RE_C_NETWORK.search(text) or _RE_C_NETWORK_PREFIX.search(text):
            found.add("network")
        if _RE_C_GUI.search(text) or _RE_C_GUI_PREFIX.search(text):
            found.update(("framebuffer", "input"))
    return [p for p in ORDER if p in found]


def adp_perms(adp_path):
    """Read the perms= line from a built .adp header (ADP1 block)."""
    try:
        with open(adp_path, "rb") as f:
            head = f.read(1 << 16).decode("utf-8", errors="ignore")
    except OSError:
        return None
    for line in head.splitlines():
        if line.startswith("%%FILE"):
            break
        if line.startswith("perms="):
            return line[len("perms="):].strip()
    return None
