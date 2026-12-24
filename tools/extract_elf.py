#!/usr/bin/env python3
"""ELF scan extractor: pull candidate action/menu labels from a
binary's string table into AppModel IR (low confidence by design:
strings alone don't prove widget intent -> static name matching in
the backend must confirm, and <0.90 widgets never override geometry).

Usage:
  extract_elf.py --binary <path> --out model.json [--app-name NAME]
"""
import argparse
import json
import os
import re
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import appmodel


def elf_strings(blob, cap=4000):
    out = []
    cur = bytearray()
    for b in blob:
        if 32 <= b < 127:
            cur.append(b)
        else:
            if len(cur) >= 4:
                out.append(cur.decode("ascii", "replace"))
            cur = bytearray()
    if len(cur) >= 4:
        out.append(cur.decode("ascii", "replace"))
    return out[:cap]


_DICT = None


def _words():
    global _DICT
    if _DICT is None:
        _DICT = set()
        for p in ("/usr/share/dict/words", "/usr/share/dict/american-english"):
            try:
                with open(p, errors="replace") as f:
                    _DICT = {ln.strip().lower() for ln in f}
                break
            except OSError:
                continue
    return _DICT


def candidates(strings):
    seen = set()
    out = []
    dictionary = _words()
    for s in strings:
        s = s.strip()
        if not (4 <= len(s) <= 40) or "%" in s:
            continue
        if s in seen:
            continue
        # menu/action label shape: Title Case words, mostly letters,
        # at least one vowel, no digits, no parenthesis/symbol soup
        if re.search(r"\d", s) or re.search(r"[^A-Za-z &'.,-]", s):
            continue
        if sum(c.isalpha() for c in s) < 0.85 * len(s.replace(" ", "")):
            continue
        if not re.search(r"[aeiou]", s.lower()):
            continue
        words = s.replace("&", "").split()
        if not words or not all(len(w) >= 2 for w in words):
            continue
        if dictionary and not all(w.strip(".,").lower() in dictionary for w in words):
            continue
        if not any(w[0].isupper() for w in words):
            continue
        if len(words) == 1 and not (words[0][0].isupper() and
                                    any(c.islower() for c in words[0])):
            continue
        seen.add(s)
        out.append(s)
        if len(out) >= 80:
            break
    return out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--binary", required=True)
    ap.add_argument("--out", required=True)
    ap.add_argument("--app-name", default="")
    args = ap.parse_args()
    blob = open(args.binary, "rb").read()
    strs = elf_strings(blob, cap=200000)
    cands = candidates(strs)
    model = appmodel.new_model(
        app_name=args.app_name or os.path.basename(args.binary),
        source=f"elf:{args.binary}")
    widgets = []
    for i, text in enumerate(cands):
        w = appmodel.widget(
            f"elf-{i}", name=text, role="push button", text=text,
            provenance={"extractor": "elf-scan",
                        "source": f"string @{text!r}"},
            confidence=0.4)
        w["kind"] = "button"
        widgets.append(w)
    screen = {
        "id": "elf-strings",
        "title": args.app_name or os.path.basename(args.binary),
        "kind": "window",
        "geometry": {"x": 0, "y": 0, "w": 600, "h": 290},
        "widgets": widgets,
        "provenance": {"extractor": "elf-scan",
                       "source": "binary string table"},
        "confidence": 0.4,
    }
    model["screens"] = [screen]
    appmodel.add_extractor(model, "elf-scan", "ok" if widgets else "failed",
                            f"{len(widgets)} candidate labels from "
                            f"{len(strs)} strings")
    with open(args.out, "w") as f:
        json.dump(model, f, indent=1)
    print(f"elf-scan: {len(widgets)} candidate labels -> {args.out}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
