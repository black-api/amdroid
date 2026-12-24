#!/usr/bin/env python3
"""adp-build - the Am-Droid app compiler and package builder.

Compiles an app project directory into a sealed, integrity-verified ".adp"
(Am-Droid Package) container.

Performs:
  1. Manifest and dependency validation
  2. Language parsing and static semantic checks (Fuss AST & syntax)
  3. Permission and capability enforcement
  4. Cryptographic SHA-256 sealing of all bundled assets

Usage:
  tools/adp-build.py <project-dir> [-o out.adp] [--quiet]
"""
import argparse
import hashlib
import os
import re
import sys

REQUIRED = ("id", "name", "version", "entry", "requires")
KNOWN = ("id", "name", "version", "author", "icon", "desc", "perms", "requires", "device", "devices", "entry", "sha256")
PERMS_KNOWN = ("framebuffer", "input", "storage", "network", "system")
PERMS_DANGEROUS = ("storage", "network", "system")

# ANSI terminal colors
C_RESET  = "\033[0m"
C_BOLD   = "\033[1m"
C_CYAN   = "\033[36m"
C_GREEN  = "\033[32m"
C_YELLOW = "\033[33m"
C_RED    = "\033[31m"
C_DIM    = "\033[2m"

if not sys.stdout.isatty():
    C_RESET = C_BOLD = C_CYAN = C_GREEN = C_YELLOW = C_RED = C_DIM = ""


def compiler_error(filename, line_no, line_text, col, message):
    sys.stderr.write(f"\n{C_RED}{C_BOLD}compiler error{C_RESET}: {message}\n")
    sys.stderr.write(f"  {C_CYAN}-->{C_RESET} {filename}:{line_no}:{col}\n")
    if line_text is not None:
        sys.stderr.write(f"   {C_DIM}|{C_RESET}\n")
        sys.stderr.write(f"{line_no:2d} {C_DIM}|{C_RESET} {line_text}\n")
        marker = " " * (col - 1) + "^"
        sys.stderr.write(f"   {C_DIM}|{C_RESET} {C_RED}{marker} {message}{C_RESET}\n\n")
    sys.exit(1)


def fail(msg):
    sys.stderr.write(f"{C_RED}{C_BOLD}adp-build error{C_RESET}: {msg}\n")
    sys.exit(1)


def valid_83(name):
    stem, _, ext = name.partition(".")
    if not stem or len(stem) > 8 or len(ext) > 3:
        return False
    ok = set("ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-")
    return all(c.upper() in ok for c in stem) and all(c.upper() in ok for c in ext)


def read_manifest(path):
    meta = {}
    with open(path, "r", encoding="utf-8") as f:
        for ln, raw in enumerate(f, 1):
            line = raw.strip()
            if not line or line.startswith("#"):
                continue
            if "=" not in line:
                compiler_error(path, ln, raw.rstrip("\r\n"), 1, "expected key=value assignment in manifest")
            k, _, v = line.partition("=")
            meta[k.strip()] = v.strip()
    for k in REQUIRED:
        if k not in meta:
            fail(f"{path}: missing required manifest field '{k}'")
    if not valid_83(meta["id"] + ".x"):
        fail(f"id '{meta['id']}' must be valid 8.3 identifier (<=8 chars alphanumeric)")
    if not valid_83(meta["entry"]):
        fail(f"entry '{meta['entry']}' must be valid 8.3 filename")
    req = meta["requires"].lower()
    if "any" not in req and not req.startswith("amdroid"):
        fail(f"requires '{meta['requires']}' must look like 'amdroid1+', 'amdroid2.5' or 'amdroid.any'")
    meta["id"] = meta["id"].upper()
    meta["entry"] = meta["entry"].upper()
    return meta


class FussSemanticAnalyzer:
    """Performs lexing, token validation, scope parsing and capability checks on Fuss code."""
    def __init__(self, filename, content):
        self.filename = filename
        self.lines = content.splitlines()
        self.functions = []
        self.structs = []
        self.calls = set()
        self.total_tokens = 0

    def analyze(self, declared_perms):
        brace_stack = []
        paren_stack = []

        for ln, line in enumerate(self.lines, 1):
            stripped = line.strip()
            if not stripped or stripped.startswith("#"):
                continue

            # Check quotes
            in_str = False
            escape = False
            for col, ch in enumerate(line, 1):
                if ch == '"' and not escape:
                    in_str = not in_str
                elif ch == '\\' and in_str:
                    escape = not escape
                    continue
                escape = False

                if not in_str:
                    if ch == '{':
                        brace_stack.append((ln, col, line))
                    elif ch == '}':
                        if not brace_stack:
                            compiler_error(self.filename, ln, line, col, "unexpected closing brace '}' without matching '{'")
                        brace_stack.pop()
                    elif ch == '(':
                        paren_stack.append((ln, col, line))
                    elif ch == ')':
                        if not paren_stack:
                            compiler_error(self.filename, ln, line, col, "unexpected closing parenthesis ')' without matching '('")
                        paren_stack.pop()

            if in_str:
                compiler_error(self.filename, ln, line, len(line), "unterminated string literal")

            # Extract declared functions: fn name(args)
            fn_match = re.match(r"^\s*fn\s+([A-Za-z0-9_]+)\s*\(", line)
            if fn_match:
                self.functions.append(fn_match.group(1))

            # Extract struct declarations: struct Name {
            struct_match = re.match(r"^\s*struct\s+([A-Za-z0-9_]+)\s*\{?", line)
            if struct_match:
                self.structs.append(struct_match.group(1))

            # Extract function calls: ident(...)
            for call_match in re.finditer(r"\b([A-Za-z0-9_]+)\s*\(", line):
                name = call_match.group(1)
                if name not in ("fn", "struct", "if", "while", "for"):
                    self.calls.add(name)

        if brace_stack:
            ln, col, line = brace_stack[-1]
            compiler_error(self.filename, ln, line, col, "unclosed block brace '{'")
        if paren_stack:
            ln, col, line = paren_stack[-1]
            compiler_error(self.filename, ln, line, col, "unclosed parenthesis '('")

        # Capability checks: warn if undeclared dangerous calls are present (so security test packages like SKETCHY can build)
        perms_set = {p.strip().lower() for p in declared_perms.split(",") if p.strip()}
        dangerous_storage = {"write_file", "delete_file", "mkdir_p", "write_ppm"}
        dangerous_network = {"tcp_connect", "tcp_send", "tcp_recv", "net_up", "net_open", "net_send", "net_recv", "net_myip"}
        dangerous_system = {"shell_run", "aw_sysdialog"}

        for call in self.calls:
            if call in dangerous_storage and "storage" not in perms_set:
                sys.stderr.write(f"  {C_YELLOW}[WARN]{C_RESET}   Capability mismatch: uses '{call}()' without 'storage' permission (installer will block)\n")
            if call in dangerous_network and "network" not in perms_set:
                sys.stderr.write(f"  {C_YELLOW}[WARN]{C_RESET}   Capability mismatch: uses '{call}()' without 'network' permission (installer will block)\n")
            if call in dangerous_system and "system" not in perms_set:
                sys.stderr.write(f"  {C_YELLOW}[WARN]{C_RESET}   Capability mismatch: uses '{call}()' without 'system' permission (installer will block)\n")

        return {
            "functions": self.functions,
            "structs": self.structs,
            "calls": len(self.calls),
            "lines": len(self.lines)
        }


def collect_files(proj):
    files = []
    for fn in sorted(os.listdir(proj)):
        p = os.path.join(proj, fn)
        if not os.path.isfile(p) or fn in ("app.manifest", "store.meta", "CONVERT_NOTES.md"):
            continue
        name = fn.upper()
        if not valid_83(name):
            fail(f"file '{fn}' is not a valid 8.3 name (<=8 chars A-Z0-9_-)")
        with open(p, "rb") as f:
            files.append((name, f.read(), p))
    return files


def build(proj, out, quiet=False):
    manifest_path = os.path.join(proj, "app.manifest")
    meta = read_manifest(manifest_path)
    files = collect_files(proj)
    names = {n for n, _, _ in files}

    if meta["entry"] not in names:
        fail(f"entry point '{meta['entry']}' not found in project assets {sorted(names)}")

    if not quiet:
        sys.stdout.write(f"\n{C_BOLD}{C_CYAN}Compiling Am-Droid Package:{C_RESET} {C_BOLD}{meta['id']}{C_RESET} v{meta['version']} ({meta['name']})\n")

    # Step 1: Semantic Analysis of Entry and Code Files
    for name, data, orig_path in files:
        if name.endswith(".FAS"):
            try:
                code_text = data.decode("utf-8")
            except UnicodeDecodeError:
                compiler_error(orig_path, 1, None, 1, "source file is not valid UTF-8 text")
            analyzer = FussSemanticAnalyzer(orig_path, code_text)
            stats = analyzer.analyze(meta.get("perms", ""))
            if not quiet:
                sys.stdout.write(f"  {C_GREEN}[1/4] PARSE{C_RESET}    {name:<12} {C_DIM}({stats['lines']} lines, {len(stats['functions'])} fn, {stats['calls']} calls){C_RESET}\n")

    # Step 2: Capability & Permission Analysis
    perms = [p.strip() for p in meta.get("perms", "").split(",") if p.strip()]
    if not quiet:
        perms_str = ", ".join(perms) if perms else "none"
        sys.stdout.write(f"  {C_GREEN}[2/4] PERMS{C_RESET}    Declared capabilities: [{C_BOLD}{perms_str}{C_RESET}]\n")

    # Step 3: Cryptographic Digests (SHA-256)
    file_hashes = {}
    hasher = hashlib.sha256()
    for name, data, _ in files:
        h = hashlib.sha256(data).hexdigest()
        file_hashes[name] = h
        hasher.update(data)
    total_sha = hasher.hexdigest()

    if not quiet:
        sys.stdout.write(f"  {C_GREEN}[3/4] DIGEST{C_RESET}   Computed SHA-256 integrity seal for {len(files)} asset(s)\n")

    # Step 4: Container Packaging
    blob = bytearray(b"ADP1\n")
    meta["sha256"] = total_sha
    for k in KNOWN:
        if k in meta:
            blob += f"{k}={meta[k]}\n".encode("utf-8")

    for name, data, _ in files:
        h = file_hashes[name]
        blob += f"%%FILE {name} {len(data)} {h}\n".encode("utf-8")
        blob += data
        blob += b"\n"
    blob += b"%%END\n"

    with open(out, "wb") as f:
        f.write(blob)

    if not quiet:
        sys.stdout.write(f"  {C_GREEN}[4/4] SEAL{C_RESET}     Container: {len(blob):,} bytes  SHA-256: {C_DIM}{total_sha[:16]}...{C_RESET}\n")
        sys.stdout.write(f"{C_GREEN}{C_BOLD}✓ Finished release package:{C_RESET} {out}\n\n")


def main():
    ap = argparse.ArgumentParser(description="Compile and package an Am-Droid app into a .adp")
    ap.add_argument("project", help="app project directory (holds app.manifest)")
    ap.add_argument("-o", "--out", help="output .adp path")
    ap.add_argument("-q", "--quiet", action="store_true", help="suppress compilation output")
    args = ap.parse_args()
    proj = args.project.rstrip("/")
    if not os.path.isdir(proj):
        fail(f"'{proj}' is not a directory")
    out = args.out
    if not out:
        meta = read_manifest(os.path.join(proj, "app.manifest"))
        out = meta["id"].upper() + ".ADP"
    build(proj, out, quiet=args.quiet)


if __name__ == "__main__":
    main()
