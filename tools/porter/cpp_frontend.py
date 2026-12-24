"""Porter C/C++ -> FUSS frontend (pilot stage).

Pipeline: clang AST (JSON) -> FUSS source, driven by the hardcoded
instructions in rules.json (call_map / type_map / method_map).
Unknown constructs are *gaps*, never silent mistranslations: each one
is counted and returned so porter.py can feed the gap registry.

Supported subset (enough for mathRoutine.cxx-class files):
  free functions, numbers/strings/bools, arithmetic + comparisons +
  and/or/not, if/else, while, for, return/break/continue, assignment
  (incl. desugared +=, x++), array subscript, field access, calls.

Not supported (gap-recorded, file not emitted as runnable if the
unsupported-call count is non-zero): classes/templates/pointers/STL,
overloaded operators, member calls, exceptions, goto.
"""
import json
import os
import re
import subprocess

HERE = os.path.dirname(os.path.abspath(__file__))
with open(os.path.join(HERE, "rules.json")) as f:
    RULES = json.load(f)

FUSS_KW = {"fn", "while", "for", "in", "if", "else", "ret", "print",
           "and", "or", "not", "true", "false", "struct", "import",
           "break", "continue"}

# BZFlag Pack remaining API: hardcoded FUSS template bodies.
# Vector = 3 big-endian f32; StdString = u32 length + raw bytes (Pack.cxx:142).
PACK_EXTRA = {
    "nboPackVector": [
        "fn nboPackVector(buffer, offset, v) {",
        "  off = pack_f32(buffer, offset, v[0])",
        "  off = pack_f32(buffer, off, v[1])",
        "  ret pack_f32(buffer, off, v[2])",
        "}",
    ],
    "nboPackString": [
        "fn nboPackString(buffer, offset, src, len) {",
        "  ret pack_data(buffer, offset, src, len)",
        "}",
    ],
    "nboPackStdString": [
        "fn nboPackStdString(buffer, offset, str) {",
        "  off = pack_u32(buffer, offset, len(str))",
        "  ret pack_str(buffer, off, str)",
        "}",
    ],
    "nboUnpackVector": [
        "fn nboUnpackVector(buffer, offset) {",
        "  r0 = unpack_f32(buffer, offset)",
        "  r1 = unpack_f32(buffer, r0[1])",
        "  r2 = unpack_f32(buffer, r1[1])",
        "  ret [[r0[0], r1[0], r2[0]], r2[1]]",
        "}",
    ],
    "nboUnpackString": [
        "fn nboUnpackString(buffer, offset, len) {",
        "  ret unpack_bytes(buffer, offset, len)  # [bytes, new offset]",
        "}",
    ],
    "nboUnpackStdString": [
        "fn nboUnpackStdString(buffer, offset) {",
        "  r = unpack_u32(buffer, offset)",
        "  s = unpack_str(buffer, r[1], r[0])",
        "  ret [s[0], s[1]]",
        "}",
    ],
    "nboUnpackStdStringRaw": [
        "fn nboUnpackStdStringRaw(buffer, offset) {",
        "  # FUSS strings are C strings: embedded NULs truncate (C++ Raw keeps them)",
        "  r = unpack_u32(buffer, offset)",
        "  s = unpack_str(buffer, r[1], r[0])",
        "  ret [s[0], s[1]]",
        "}",
    ],
    "nboStdStringPackSize": [
        "fn nboStdStringPackSize(str) {",
        "  ret 4 + len(str)",
        "}",
    ],
}

# Method templates for cursor-style pack/unpack methods (Team::pack etc.):
# C++ void* cursor API -> FUSS (buffer, offset) API via Pack.fas templates.
PACK_METHOD_TEMPLATES = {
    ("Team", "pack"): [
        "fn Team_pack(self, buffer, offset) {",
        "  off = nboPackUShort(buffer, offset, self.size)",
        "  off = nboPackUShort(buffer, off, self.won)",
        "  ret nboPackUShort(buffer, off, self.lost)",
        "}",
    ],
    ("Team", "unpack"): [
        "fn Team_unpack(self, buffer, offset) {",
        "  r = nboUnpackUShort(buffer, offset)",
        "  self.size = r[0]",
        "  r = nboUnpackUShort(buffer, r[1])",
        "  self.won = r[0]",
        "  r = nboUnpackUShort(buffer, r[1])",
        "  self.lost = r[0]",
        "  ret r[1]",
        "}",
    ],
    ("FlagType", "pack"): [
        "fn FlagType_pack(self, buffer, offset) {",
        "  off = nboPackUByte(buffer, offset, len(self.flagAbbv) > 0 ? char_code_at(self.flagAbbv, 0) : 0)",
        "  ret nboPackUByte(buffer, off, len(self.flagAbbv) > 1 ? char_code_at(self.flagAbbv, 1) : 0)",
        "}",
    ],
    ("FlagType", "fakePack"): [
        "fn FlagType_fakePack(self, buffer, offset) {",
        "  off = nboPackUByte(buffer, offset, char_code_at(\"P\", 0))",
        "  ret nboPackUByte(buffer, off, char_code_at(\"Z\", 0))",
        "}",
    ],
    ("FlagType", "unpack"): [
        "fn FlagType_unpack(buffer, offset) {",
        "  s = unpack_str(buffer, offset, 2)",
        "  ret [Flag_getDescFromAbbreviation(s[0]), s[1]]",
        "}",
    ],
    ("FlagType", "packCustom"): [
        "fn FlagType_packCustom(self, buffer, offset) {",
        "  off = FlagType_pack(self, buffer, offset)",
        "  off = nboPackUByte(buffer, off, self.flagQuality)",
        "  off = nboPackUByte(buffer, off, self.flagShot)",
        "  off = nboPackStdString(buffer, off, self.flagName)",
        "  ret nboPackStdString(buffer, off, self.flagHelp)",
        "}",
    ],
    ("FlagType", "unpackCustom"): [
        "fn FlagType_unpackCustom(buffer, offset) {",
        "  s = unpack_str(buffer, offset, 2)",
        "  off = s[1]",
        "  r = nboUnpackUByte(buffer, off)",
        "  quality = r[0]",
        "  off = r[1]",
        "  r = nboUnpackUByte(buffer, off)",
        "  shot = r[0]",
        "  off = r[1]",
        "  r = nboUnpackStdString(buffer, off)",
        "  sName = r[0]",
        "  off = r[1]",
        "  r = nboUnpackStdString(buffer, off)",
        "  sHelp = r[0]",
        "  off = r[1]",
        "  e = quality == FlagBad ? FlagSticky : FlagUnstable",
        "  ret [FlagType_new(sName, s[0], e, shot, quality, NoTeam, sHelp, true), off]",
        "}",
    ],
    ("Flag", "pack"): [
        "fn Flag_pack(self, buffer, offset) {",
        "  off = FlagType_pack(self.type, buffer, offset)",
        "  off = nboPackUShort(buffer, off, self.status)",
        "  off = nboPackUShort(buffer, off, self.endurance)",
        "  off = nboPackUByte(buffer, off, self.owner)",
        "  off = nboPackVector(buffer, off, self.position)",
        "  off = nboPackVector(buffer, off, self.launchPosition)",
        "  off = nboPackVector(buffer, off, self.landingPosition)",
        "  off = nboPackFloat(buffer, off, self.flightTime)",
        "  off = nboPackFloat(buffer, off, self.flightEnd)",
        "  ret nboPackFloat(buffer, off, self.initialVelocity)",
        "}",
    ],
    ("Flag", "fakePack"): [
        "fn Flag_fakePack(self, buffer, offset) {",
        "  off = FlagType_fakePack(self.type, buffer, offset)",
        "  off = nboPackUShort(buffer, off, self.status)",
        "  off = nboPackUShort(buffer, off, self.endurance)",
        "  off = nboPackUByte(buffer, off, self.owner)",
        "  off = nboPackVector(buffer, off, self.position)",
        "  off = nboPackVector(buffer, off, self.launchPosition)",
        "  off = nboPackVector(buffer, off, self.landingPosition)",
        "  off = nboPackFloat(buffer, off, self.flightTime)",
        "  off = nboPackFloat(buffer, off, self.flightEnd)",
        "  ret nboPackFloat(buffer, off, self.initialVelocity)",
        "}",
    ],
    ("Flag", "unpack"): [
        "fn Flag_unpack(self, buffer, offset) {",
        "  r = FlagType_unpack(buffer, offset)",
        "  self.type = r[0]",
        "  off = r[1]",
        "  r = nboUnpackUShort(buffer, off)",
        "  self.status = r[0]",
        "  off = r[1]",
        "  r = nboUnpackUShort(buffer, off)",
        "  self.endurance = r[0]",
        "  off = r[1]",
        "  r = nboUnpackUByte(buffer, off)",
        "  self.owner = r[0]",
        "  off = r[1]",
        "  r = nboUnpackVector(buffer, off)",
        "  self.position = r[0]",
        "  off = r[1]",
        "  r = nboUnpackVector(buffer, off)",
        "  self.launchPosition = r[0]",
        "  off = r[1]",
        "  r = nboUnpackVector(buffer, off)",
        "  self.landingPosition = r[0]",
        "  off = r[1]",
        "  r = nboUnpackFloat(buffer, off)",
        "  self.flightTime = r[0]",
        "  off = r[1]",
        "  r = nboUnpackFloat(buffer, off)",
        "  self.flightEnd = r[0]",
        "  off = r[1]",
        "  r = nboUnpackFloat(buffer, off)",
        "  self.initialVelocity = r[0]",
        "  ret r[1]",
        "}",
    ],
}

# Whole-function templates keyed by emit name (free fns and methods).
METHOD_TEMPLATES = {
    "mousepad_util_config_name": [
        "fn mousepad_util_config_name(name) {",
        "  config = \"\"",
        "  upper = true",
        "  for s in range(0, len(name)) {",
        "    c = name[s]",
        "    if c == \"-\" {",
        "      upper = true",
        "    } else if upper {",
        "      config += upper(c)",
        "      upper = false",
        "    } else {",
        "      config += lower(c)",
        "    }",
        "  }",
        "  ret config",
        "}",
    ],
    "mousepad_util_key_name": [
        "fn mousepad_util_key_name(name) {",
        "  key = \"\"",
        "  for s in range(0, len(name)) {",
        "    c = name[s]",
        "    if lower(c) != c and s != 0 {",
        "      key += \"-\"",
        "    }",
        "    key += lower(c)",
        "  }",
        "  ret key",
        "}",
    ],
    "mousepad_util_escape_underscores": [
        "fn mousepad_util_escape_underscores(str) {",
        "  result = \"\"",
        "  for s in range(0, len(str)) {",
        "    if str[s] == \"_\" {",
        "      result += \"__\"",
        "    } else {",
        "      result += str[s]",
        "    }",
        "  }",
        "  ret result",
        "}",
    ],
    "FlagType_getFlagMap": [
        "FlagType_flagMap = {}",
        "fn FlagType_getFlagMap() {",
        "  ret FlagType_flagMap",
        "}",
    ],
    "Flag_getDescFromAbbreviation": [
        "fn Flag_getDescFromAbbreviation(abbreviation) {",
        "  abbvString = \"\"",
        "  i = 0",
        "  while i < len(abbreviation) {",
        "    abbvString += upper(abbreviation[i])",
        "    i++",
        "  }",
        "  if has_key(FlagType_flagMap, abbvString) {",
        "    ret FlagType_flagMap[abbvString]",
        "  }",
        "  ret Flags_Null",
        "}",
    ],
    "clearCustomFlags": [
        "fn clearCustomFlags() {",
        "  global FlagType_customFlags, FlagType_flagSets",
        "  q = 0",
        "  while q < NumQualities {",
        "    i = 0",
        "    while i < len(FlagType_flagSets[q]) {",
        "      if FlagType_flagSets[q][i].custom {",
        "        FlagType_flagSets[q] = __arr_erase(FlagType_flagSets[q], i)",
        "      } else {",
        "        i++",
        "      }",
        "    }",
        "    q++",
        "  }",
        "  FlagType_customFlags = []",
        "}",
    ],
    "Flags_clearCustomFlags": [
        "fn Flags_clearCustomFlags() {",
        "  global FlagType_customFlags, FlagType_flagSets",
        "  q = 0",
        "  while q < NumQualities {",
        "    i = 0",
        "    while i < len(FlagType_flagSets[q]) {",
        "      if FlagType_flagSets[q][i].custom {",
        "        FlagType_flagSets[q] = __arr_erase(FlagType_flagSets[q], i)",
        "      } else {",
        "        i++",
        "      }",
        "    }",
        "    q++",
        "  }",
        "  FlagType_customFlags = []",
        "}",
    ],
}

BINOP_MAP = {
    "+": "+", "-": "-", "*": "*", "/": "/", "%": "%",
    "<": "<", ">": ">", "<=": "<=", ">=": ">=", "==": "==", "!=": "!=",
    "&&": "and", "||": "or",
}


def sanitize(name):
    name = re.sub(r"[^A-Za-z0-9_]", "_", name or "unnamed")
    if name and name[0].isdigit():
        name = "v_" + name
    if name in FUSS_KW:
        name += "_v"
    return name


def esc(s):
    return (s.replace("\\", "\\\\").replace('"', '\\"')
             .replace("\n", "\\n").replace("\t", "\\t"))


class CppToFuss:
    def __init__(self, src_path):
        self.src = os.path.abspath(src_path)
        self.gaps = {}              # construct -> count
        self.unsupported_calls = 0  # non-zero => do not emit runnable FUSS
        self.notes = []
        self.filtered_mode = False
        self.used_host_fns = set()     # stub fns from rules.json host_stub_fns
        self.used_host_globals = set() # globals from rules.json host_global_names

    def gap(self, key, n=1):
        self.gaps[key] = self.gaps.get(key, 0) + n

    # ---------- clang AST ----------
    def _include_dirs(self):
        """Best-effort -I discovery for real project trees (BZFlag-shaped):
        the file's own dir, <root>/include, <root>/MSVC/build (a pre-generated
        config.h, since autotools config.h only exists after ./configure),
        and every <root>/src/* subdir (BZFlag headers cross-include)."""
        dirs, seen = [], set()

        def add(d):
            if d and os.path.isdir(d) and d not in seen:
                seen.add(d)
                dirs.append(d)

        srcdir = os.path.dirname(self.src)
        add(srcdir)
        root = None
        up = srcdir
        for _ in range(5):
            if os.path.exists(os.path.join(up, "configure.ac")) or \
                    os.path.isdir(os.path.join(up, "include")):
                root = up
                break
            parent = os.path.dirname(up)
            if parent == up:
                break
            up = parent
        if root:
            add(os.path.join(root, "include"))
            # Porter stub config.h (Linux HAVE_* defines) before MSVC/build:
            # the MSVC config defines in_addr_t etc. as macros and breaks
            # Linux headers (netinet/in.h) on files including them.
            add(os.path.join(HERE, "stubs"))
            add(os.path.join(root, "MSVC", "build"))
        # system dev headers via pkg-config (gtk/glib/gtksourceview...)
        try:
            pkgs = "gtk+-3.0 gtksourceview-4 gio-2.0 gobject-2.0 glib-2.0"
            if subprocess.run(["pkg-config", "--exists", pkgs],
                              capture_output=True).returncode == 0:
                flags = subprocess.run(
                    ["pkg-config", "--cflags", pkgs],
                    capture_output=True, text=True).stdout
                for tok in flags.split():
                    if tok.startswith("-I"):
                        add(tok[2:])
        except OSError:
            pass
        # Qt dev headers (C++/Qt apps: QTerminal/QTermWidget-style code);
        # Qt6 first (current upstream), Qt5 fallback
        try:
            pkgs = "Qt6Core Qt6Gui"
            if subprocess.run(["pkg-config", "--exists", pkgs],
                              capture_output=True).returncode != 0:
                pkgs = "Qt5Core Qt5Gui"
            if subprocess.run(["pkg-config", "--exists", pkgs],
                              capture_output=True).returncode == 0:
                flags = subprocess.run(
                    ["pkg-config", "--cflags", pkgs],
                    capture_output=True, text=True).stdout
                for tok in flags.split():
                    if tok.startswith("-I"):
                        add(tok[2:])
        except OSError:
            pass
            src_root = os.path.join(root, "src")
            if os.path.isdir(src_root):
                for name in sorted(os.listdir(src_root)):
                    add(os.path.join(src_root, name))
        return dirs

    def _run_clang_capped(self, cmd, limit, salvage=False):
        """Run clang streaming stdout with a hard byte cap (kill past it).
        Returns (text|None, rc, err), text None when the cap was exceeded,
        unless salvage: then the partial output is returned (filtered-dump
        decoding salvages the complete decls before the cut)."""
        proc = subprocess.Popen(cmd, stdout=subprocess.PIPE,
                                stderr=subprocess.PIPE, text=True,
                                errors="replace")
        out = proc.stdout.read(limit + 1)
        if len(out) > limit:
            proc.kill()
            proc.wait()
            if salvage:
                return out[:limit], -1, "output over cap (salvaged prefix)"
            return None, -1, "output over cap"
        err = proc.stderr.read()
        proc.wait()
        return out, proc.returncode, err

    def _base_clang_cmd(self):
        # C files must parse as C (void* assignments are errors in C++)
        driver = "clang" if self.src.endswith(".c") else "clang++"
        cmd = [driver, "-w", "-Xclang", "-ast-dump=json", "-fsyntax-only"]
        for d in self._include_dirs():
            cmd += ["-I", d]
        return cmd

    def _filtered_ast(self):
        """Filtered dumps: one small JSON decl per discovered name, instead
        of the full TU (139 MB for mathRoutine, 328 MB for Team.cxx).
        Names are discovered from the source text (classes, Class::method
        definitions, static member definitions, free functions)."""
        try:
            with open(self.src, errors="replace") as fh:
                text = fh.read()
        except OSError:
            return None
        terms = []

        def add(t):
            if t and t not in terms and len(terms) < 32:
                terms.append(t)

        for cls, meth in re.findall(r"\b([A-Za-z_]\w*)::([A-Za-z_]\w*)\s*\(", text):
            add(cls); add(meth)
        for cls, var in re.findall(r"\b([A-Za-z_]\w*)::([A-Za-z_]\w*)\s*(?:\[|=|;)", text):
            add(cls); add(var)
        for name in re.findall(r"\b(?:class|struct|enum)\s+([A-Za-z_]\w*)", text):
            add(name)
        for m in re.finditer(
                r"(?m)^[ \t]*(?:[\w:<>*&]+[ \t]+)+([A-Za-z_]\w*)[ \t]*\([^;{}]*\)\s*\{",
                text, re.S):
            if m.group(1) not in ("if", "while", "for", "switch", "catch"):
                add(m.group(1))
        # K&R style: return type on its own line, name at line start
        for m in re.finditer(
                r"(?m)^([A-Za-z_]\w*)[ \t]*\([^;{}]*\)[ \t]*\n[ \t]*\{",
                text, re.S):
            if m.group(1) not in ("if", "while", "for", "switch", "catch"):
                add(m.group(1))
        # capitalized identifiers last (types/constants like NumTeams),
        # from comment/string-stripped code so license headers don't
        # exhaust the term cap before real names are reached
        code = re.sub(r"/\*.*?\*/", "", text, flags=re.S)
        code = re.sub(r"//.*", "", code)
        code = re.sub(r'"(?:\\.|[^"\\])*"', '""', code)
        for name in re.findall(r"(?<![\w.])([A-Z][A-Za-z0-9_]{1,})\b", code):
            add(name)
        if not terms:
            return None
        self._filter_terms = {sanitize(t) for t in terms}
        decls = {}
        for term in terms:
            cmd = self._base_clang_cmd() + \
                ["-Xclang", f"-ast-dump-filter={term}", self.src]
            out, rc, _err = self._run_clang_capped(cmd, 32 * 1024 * 1024,
                                                   salvage=True)
            if not out or not out.lstrip().startswith("{"):
                continue  # semantic errors still emit usable AST; accept it
            dec = json.JSONDecoder()
            idx = 0
            while idx < len(out):
                while idx < len(out) and out[idx] in " \t\r\n":
                    idx += 1
                if idx >= len(out):
                    break
                try:
                    obj, idx = dec.raw_decode(out, idx)
                except ValueError:
                    break
                if isinstance(obj, dict) and obj.get("kind"):
                    # dedupe by (kind, name, source offset): pointer ids
                    # differ between separate clang runs, offsets don't
                    loc_off = (obj.get("loc") or {}).get("offset")
                    rng_off = ((obj.get("range") or {}).get("begin") or {}).get("offset")
                    key = (obj.get("kind"), obj.get("name"), loc_off, rng_off)
                    decls.setdefault(key, obj)
        if not decls:
            return None
        self.filtered_mode = True
        self.notes.append(
            f"filtered clang AST ({len(terms)} terms, {len(decls)} decls)")
        return {"kind": "TranslationUnitDecl", "inner": list(decls.values())}

    def clang_ast(self):
        filtered = self._filtered_ast()
        if filtered is not None:
            return filtered
        cmd = self._base_clang_cmd() + [self.src]
        # Stream stdout with a hard cap: STL-heavy TUs are 300+ MB of JSON,
        # and capturing/loading that eats GBs of RAM. Kill clang past the
        # cap and record a gap instead of OOMing the machine.
        LIMIT = 192 * 1024 * 1024
        out, rc, err = self._run_clang_capped(cmd, LIMIT)
        if out is None:
            self.gap("cpp.ast_too_large")
            self.notes.append(
                f"clang AST exceeds {LIMIT // 1048576} MB cap (streamed, not loaded)")
            return None
        if not out.strip():
            self.gap("cpp.clang_failed")
            self.notes.append(
                f"clang failed on {self.src}: {err.strip().splitlines()[:2]}")
            return None
        if rc != 0:
            self.notes.append("clang reported errors but emitted AST; proceeding")
        return json.loads(out)

    @staticmethod
    def children(node):
        return node.get("inner", []) or []

    @staticmethod
    def unwrap(node):
        while node and node.get("kind") in (
                "ImplicitCastExpr", "ParenExpr", "MaterializeTemporaryExpr",
                "CStyleCastExpr", "CXXFunctionalCastExpr",
                "CXXStaticCastExpr", "CXXPointerCastExpr", "CXXReinterpretCastExpr",
                "ExprWithCleanups", "CXXBindTemporaryExpr", "CXXDefaultArgExpr"):
            inner = CppToFuss.children(node)
            if not inner:
                break
            node = inner[0]
        return node

    def ref_name(self, node):
        node = self.unwrap(node)
        if node is None:
            return None
        rd = node.get("referencedDecl") or {}
        return rd.get("name") or node.get("name")

    # ---------- expressions ----------
    def expr(self, node):
        if node is None:
            return "0"
        node = self.unwrap(node)
        kind = node.get("kind")

        if kind == "FloatingLiteral":
            return str(node.get("value", "0"))
        if kind == "IntegerLiteral":
            return str(node.get("value", "0"))
        if kind == "CharacterLiteral":
            v = node.get("value")
            if isinstance(v, int) and (32 <= v < 127 or v in (9, 10, 13)):
                return '"' + esc(chr(v)) + '"'
            return str(v) if isinstance(v, int) else "0"
        if kind == "CXXBoolLiteralExpr":
            return "true" if node.get("value") else "false"
        if kind == "CXXNullPtrLiteralExpr":   # nullptr -> Fuss null value 0
            return "0"
        if kind == "StringLiteral":
            # clang JSON: value is the quoted literal text itself ("x")
            raw = node.get("value") or ""
            parts = []
            for c in self.children(node):
                if c.get("kind") == "StringLiteral":
                    parts.append(c.get("value", ""))
            if parts:
                joined = "".join(parts).strip('"')
                return '"' + esc(joined) + '"'
            try:
                decoded = json.loads(raw) if raw.startswith('"') else raw
            except Exception:
                decoded = raw.strip('"')
            return '"' + esc(decoded) + '"'
        if kind == "CXXThisExpr":
            return "self"
        if kind == "GNUNullExpr":
            return "0"
        if kind == "UnaryExprOrTypeTraitExpr":
            # sizeof(T) / sizeof(expr): argType for types, inner type for exprs
            qual = ((node.get("argType") or {}).get("qualType") or "")
            if not qual:
                ic = self.children(node)
                if ic:
                    qual = ((ic[0].get("type") or {}).get("qualType") or "")
            qual = qual.replace("const", " ").strip()
            sizes = {"char": 1, "gchar": 1, "bool": 1, "gboolean": 1,
                     "short": 2, "unsigned short": 2, "int": 4, "gint": 4,
                     "guint": 4, "float": 4, "long": 8, "unsigned long": 8,
                     "double": 8, "long long": 8, "unsigned long long": 8,
                     "void *": 8, "char *": 8}
            if qual in sizes:
                return str(sizes[qual])
            if "*" in qual:
                return "8"
            self.notes.append(f"sizeof({qual}) approximated as 8")
            return "8"
        if kind == "CXXDeleteExpr":
            # FUSS values are GC-managed: delete is a no-op (leaks are freed)
            if not getattr(self, "_delete_noted", False):
                self._delete_noted = True
                self.notes.append("delete treated as no-op (GC value model)")
            return "0"
        if kind in ("SourceLocExpr", "PredefinedExpr"):
            return '""'
        if kind == "CXXNewExpr":
            inner = self.children(node)
            if node.get("isArray"):
                # new T[n]: kids[0] is the size, kids[1] the element ctor
                self.used_host_fns.add("__new_array")
                size_node = inner[0] if inner else None
                return f"__new_array({self.expr(size_node) if size_node else '0'})"
            construct = next((c for c in inner if c.get("kind") == "CXXConstructExpr"), None)
            if construct is not None:
                return self.expr(construct)
            self.used_host_fns.add("__new_array")
            size_node = inner[-1] if inner else None
            return f"__new_array({self.expr(size_node) if size_node else '0'})"
        if kind == "CXXConstructExpr":
            # Player(5) / Player b(5) -> Player_new2(5) factory (by arg count)
            qtype = ((node.get("type") or {}).get("qualType") or "")
            base = sanitize(qtype.replace("const", " ").strip().split(" ")[0].rstrip("*&"))
            args = [c for c in self.children(node)
                    if c.get("kind") not in ("CXXRecordDecl", "TypeLoc")]
            if base in ("std__string", "string", "std__string_view", "string_view"):
                # std::string(x) / string copy-construction is identity in FUSS
                return self.expr(args[0]) if args else '""'
            if base.startswith(("FlagSet", "std__set")):
                return "[]"
            if base.startswith(("FlagTypeMap", "std__map")):
                return "{}"
            if base.endswith("__iterator"):
                return "0"
            factories = getattr(self, "ctor_factories", {})
            fname = factories.get(base, {}).get(len(args))
            arg_s = ", ".join(self.expr(c) for c in args)
            if fname:
                return f"{fname}({arg_s})"
            fields = getattr(self, "class_fields", {}).get(base)
            if fields is not None and len(args) <= len(fields):
                padded = [self.expr(c) for c in args] + ["0"] * (len(fields) - len(args))
                return f"{base}({', '.join(padded)})"
            self.gap("cpp.class")
            self.unsupported_calls += 1
            self.notes.append(f"CXXConstructExpr({base}): no factory/fields known")
            return "0"
        if kind == "DeclRefExpr":
            rd = node.get("referencedDecl") or {}
            sg = getattr(self, "static_globals", {}).get(rd.get("id")) or \
                getattr(self, "static_names", {}).get(sanitize(self.ref_name(node)))
            if sg:
                return sg
            if getattr(self, "current_namespace", None) and \
                    rd.get("kind") in ("VarDecl", None):
                nsname = getattr(self, "ns_vars", {}).get(sanitize(self.ref_name(node)))
                if nsname:
                    return nsname
            hg = (RULES.get("host_global_names") or {}).get(self.ref_name(node))
            if hg:
                self.used_host_globals.add(self.ref_name(node))
                return hg.get("global", sanitize(self.ref_name(node)))
            if rd.get("kind") == "FieldDecl":
                # bare member access inside a method: x -> self.x
                return f"self.{sanitize(self.ref_name(node))}"
            return sanitize(self.ref_name(node))
        if kind in ("BinaryOperator", "CompoundAssignOperator"):
            return self.binary(node)
        if kind == "UnaryOperator":
            return self.unary(node)
        if kind == "CallExpr":
            return self.call(node)
        if kind == "ArraySubscriptExpr":
            inner = self.children(node)
            if len(inner) == 2:
                return f"{self.expr(inner[0])}[{self.expr(inner[1])}]"
        if kind == "MemberExpr":
            inner = self.children(node)
            field = node.get("name") or "?"
            base = self.expr(inner[0]) if inner else "0"
            return f"{base}.{sanitize(field)}"
        if kind == "InitListExpr":
            return "[" + ", ".join(self.expr(c) for c in self.children(node)) + "]"
        if kind == "ConstantExpr":
            inner = self.children(node)
            return self.expr(inner[0]) if inner else "0"
        if kind == "ConditionalOperator":
            inner = self.children(node)
            if len(inner) >= 3:
                return f"({self.expr(inner[0])} ? {self.expr(inner[1])} : {self.expr(inner[-1])})"
            self.gap("cpp.ternary")
            self.unsupported_calls += 1
            return "0"
        if kind == "CXXMemberCallExpr":
            # recv.method(args) — Fuss 2.4 method sugar dispatches on the
            # receiver's type to <Type>_<method>; porter emits the call and
            # fussc verification catches it if no such function exists.
            inner = self.children(node)
            if inner and inner[0].get("kind") == "MemberExpr":
                mname = inner[0].get("name")
                recv_inner = self.children(inner[0])
                if mname and recv_inner:
                    args = ", ".join(self.expr(c) for c in inner[1:])
                    # conversion operators are identity in dynamic FUSS:
                    # x.operator float() -> x ; x.operator==(y) -> (x == y)
                    if mname.startswith("operator"):
                        op = mname[len("operator"):].strip()
                        recv = self.expr(recv_inner[0])
                        if op in ("float", "double", "int", "bool", "long",
                                  "unsigned int", "unsigned short", "short"):
                            return recv
                        fop = BINOP_MAP.get(op, op)
                        if fop in ("+", "-", "*", "/", "%", "<", ">", "<=",
                                   ">=", "==", "!=", "and", "or",
                                   "+=", "-=", "*=", "/=", "%=") and inner[1:]:
                            return f"({recv} {fop} {args})"
                        if op == "[]":
                            return f"{recv}[{args}]"
                        if op == "()":
                            return f"{recv}({args})"
                    # host objects (rules.json): BZDB.instance().get(k) -> bzdb_get(k)
                    def root_name(nd):
                        nd = self.unwrap(nd)
                        if nd is None:
                            return None
                        if nd.get("kind") == "DeclRefExpr":
                            return self.ref_name(nd)
                        if nd.get("kind") == "MemberExpr":
                            ic = self.children(nd)
                            return root_name(ic[0]) if ic else None
                        if nd.get("kind") == "CXXMemberCallExpr":
                            ic = self.children(nd)
                            if ic and ic[0].get("kind") == "MemberExpr":
                                rc = self.children(ic[0])
                                return root_name(rc[0]) if rc else None
                        if nd.get("kind") == "CallExpr":
                            ic = self.children(nd)
                            if ic:
                                callee = self.unwrap(ic[0])
                                if callee and callee.get("kind") == "MemberExpr":
                                    rc = self.children(callee)
                                    return root_name(rc[0]) if rc else None
                        return None

                    recv_name = root_name(recv_inner[0])
                    mapped = (RULES.get("host_objects") or {}).get(recv_name, {}).get(mname)
                    if not mapped:
                        # singleton-accessor chains: BZDBCache::instance().get(k),
                        # emitted receiver text contains ".instance()"
                        recv_s = self.expr(recv_inner[0])
                        if ".instance()" in recv_s:
                            for host, methods in (RULES.get("host_objects") or {}).items():
                                if host.startswith("BZDB") and mname in methods:
                                    mapped = methods[mname]
                                    break
                    if mapped:
                        self.used_host_fns.add(mapped)
                        return f"{mapped}({args})"
                    recv = self.expr(recv_inner[0])
                    # container idioms -> array ops (iterators are indices)
                    if mname == "insert" and inner[1:]:
                        return f"push({recv}, {args})"
                    if mname == "begin":
                        return "0"
                    if mname == "end":
                        return f"len({recv})"
                    if mname == "clear":
                        self.used_host_fns.add("__arr_clear")
                        return f"__arr_clear({recv})"
                    if mname == "erase" and inner[1:]:
                        self.used_host_fns.add("__arr_erase")
                        return f"__arr_erase({recv}, {args})"
                    if mname in ("size", "length"):
                        return f"len({recv})"
                    if mname == "c_str":
                        return recv
                    if mname == "push_back" and inner[1:]:
                        return f"push({recv}, {args})"
                    if mname == "find_first_of" and inner[1:]:
                        self.used_host_fns.add("__find_first_of")
                        return f"__find_first_of({recv}, {args})"
                    return f"{recv}.{sanitize(mname)}({args})"
            self.gap("cpp.method_call")
            self.unsupported_calls += 1
            return "0"
        if kind == "CXXOperatorCallExpr":
            # a == b on std::string etc: callee is operator<sym>(lhs, rhs)
            inner = self.children(node)
            op_name = ""
            if len(inner) >= 3:
                callee = self.unwrap(inner[0])
                if callee and callee.get("kind") == "MemberExpr":
                    op_name = callee.get("name") or ""
                else:
                    rd = (callee or {}).get("referencedDecl") or {}
                    op_name = rd.get("name") or ""
                op = op_name.replace("operator", "", 1).strip()
                if op == "()":
                    return f"{self.expr(inner[1])}({', '.join(self.expr(c) for c in inner[2:])})"
                if op == "[]":
                    return f"{self.expr(inner[1])}[{self.expr(inner[2])}]"
                fop = BINOP_MAP.get(op, op)
                if fop in ("+", "-", "*", "/", "%", "<", ">", "<=", ">=",
                           "==", "!=", "and", "or", "=",
                           "+=", "-=", "*=", "/=", "%="):
                    return f"({self.expr(inner[1])} {fop} {self.expr(inner[2])})"
            self.gap("cpp.unsupported_call")
            self.unsupported_calls += 1
            self.notes.append(
                f"unsupported CXXOperatorCallExpr shape (callee={op_name!r}, "
                f"calleeKind={callee.get('kind') if 'callee' in dir() else '?'}, "
                f"fn={getattr(self, 'current_fn', '?')}, "
                f"kids={[c.get('kind') for c in inner]})")
            return "0"
            return "0"
        # anything else: honest gap
        kind = kind or "Unknown"
        key = "cpp.class" if "Class" in kind or "CXX" in kind else f"cpp.{kind}"
        self.gap(key if key in RULES["constructs"] else "cpp.unsupported_call")
        self.unsupported_calls += 1
        loc = (node.get("loc") or {}).get("line") or \
            ((node.get("range") or {}).get("begin") or {}).get("line", "?")
        self.notes.append(f"unsupported expr {kind} at line {loc}")
        return "0"

    def binary(self, node):
        op = node.get("opcode", "")
        inner = self.children(node)
        if len(inner) != 2:
            self.unsupported_calls += 1
            self.notes.append(
                f"binary op {op!r} with {len(inner)} operands in {getattr(self, 'current_fn', '?')}")
            return "0"
        left, right = inner
        if op == "=":
            return f"{self.expr(left)} = {self.expr(right)}"
        if op in ("+=", "-=", "*=", "/=", "%="):
            self.gap("cpp.compound_assign")
            target = self.expr(left)
            # only safe for simple targets; complex ones are re-evaluated
            # (documented limitation, recorded as a gap above)
            return f"{target} = {target} {op[0]} {self.expr(right)}"
        if op == "&":
            return f"band({self.expr(left)}, {self.expr(right)})"
        if op == "|":
            return f"bor({self.expr(left)}, {self.expr(right)})"
        if op == "^":
            return f"bxor({self.expr(left)}, {self.expr(right)})"
        if op == "<<":
            return f"shl({self.expr(left)}, {self.expr(right)})"
        if op == ">>":
            return f"shr({self.expr(left)}, {self.expr(right)})"
        if op in BINOP_MAP:
            return f"({self.expr(left)} {BINOP_MAP[op]} {self.expr(right)})"
        self.unsupported_calls += 1
        return "0"

    def unary(self, node):
        op = node.get("opcode", "")
        inner = self.children(node)
        base = self.expr(inner[0]) if inner else "0"
        if op == "!":
            return f"not({base})"
        if op == "-":
            return f"(-{base})"
        if op == "+":
            return base
        if op in ("++", "--"):
            # expression position: FUSS has no ++ yet; value after change.
            self.gap("cpp.increment")
            sign = "+" if op == "++" else "-"
            if node.get("isPostfix"):
                self.unsupported_calls += 1  # old value semantics differ
                self.notes.append(
                    f"postfix {op} in expression in {getattr(self, 'current_fn', '?')}")
                return base
            return f"({base} = {base} {sign} 1)"
        if op == "__extension__":
            return base
        if op == "*":
            # dynamic model: FUSS pointers are values, deref is identity
            self.notes.append("deref * treated as identity (dynamic value model)")
            return base
        if op == "&":
            self.notes.append("address-of & treated as identity (dynamic value model)")
            return base
        self.unsupported_calls += 1
        self.notes.append(
            f"unsupported unary op {op!r} in {getattr(self, 'current_fn', '?')}")
        return "0"

    def call(self, node):
        inner = self.children(node)
        if not inner:
            self.unsupported_calls += 1
            self.notes.append(
                f"empty CallExpr in {getattr(self, 'current_fn', '?')}")
            return "0"
        # bare/qualified method call: move(3) -> self.move(3) inside the
        # owning class; S::get() -> S_get() for statics (decl-id info map).
        callee = self.unwrap(inner[0])
        rd = (callee or {}).get("referencedDecl") or {}
        if rd.get("kind") == "CXXMethodDecl":
            margs = ", ".join(self.expr(c) for c in inner[1:])
            info = getattr(self, "method_info", {}).get(rd.get("id")) or \
                getattr(self, "method_info_by_name", {}).get(sanitize(rd.get("name")))
            if info:
                cls, is_static = info
                mname = sanitize(rd.get("name"))
                if is_static:
                    return f"{cls}_{mname}({margs})"
                if getattr(self, "current_class", None) == cls:
                    return f"self.{mname}({margs})"
                joined = f"self, {margs}" if margs else "self"
                return f"{cls}_{mname}({joined})"
            if getattr(self, "current_class", None):
                return f"self.{sanitize(rd.get('name'))}({margs})"
        name = self.ref_name(inner[0])
        args = ", ".join(self.expr(c) for c in inner[1:])
        if getattr(self, "current_namespace", None) and name and \
                sanitize(name) in getattr(self, "ns_fn_raw", set()):
            return f"{self.current_namespace}_{sanitize(name)}({args})"
        if name is None:
            self.gap("cpp.unsupported_call")
            self.unsupported_calls += 1
            return "0"
        if name == "assert":
            self.used_host_fns.add("__assert")
            return f"__assert({', '.join(self.expr(c) for c in inner[1:])})"
        if name in (RULES.get("host_stub_fns") or {}):
            self.used_host_fns.add(name)
        mapped = RULES.get("call_map", {}).get(name, name)
        if mapped == name and name not in RULES.get("call_map", {}):
            # unknown function: may be a converted sibling fn (ok if it is
            # defined in this file — checked by caller via defined set;
            # otherwise it is a host-API gap). Peek at module state.
            if hasattr(self, "defined") and sanitize(name) in self.defined:
                pass
            elif name in ("memcpy", "memmove", "memset", "malloc", "free"):
                self.gap("cpp.pointer")
                self.unsupported_calls += 1
            else:
                # Be optimistic for same-file helpers; porter verifies by
                # compiling with fussc, which rejects unknown functions.
                pass
        return f"{sanitize(mapped)}({args})"

    # ---------- statements ----------
    def stmt(self, node, ind):
        pad = "  " * ind
        if node is None:
            return []
        if node.get("kind") in ("ExprWithCleanups", "ImplicitCastExpr",
                                 "ParenExpr", "MaterializeTemporaryExpr"):
            inner = self.children(node)
            if inner:
                return self.stmt(inner[0], ind)
        node_u = node
        kind = node_u.get("kind")
        inner = self.children(node_u)

        if kind == "CompoundStmt":
            lines = []
            for c in inner:
                lines += self.stmt(c, ind)
            return lines
        if kind == "ReturnStmt":
            if inner:
                return [f"{pad}ret {self.expr(inner[0])}"]
            return [f"{pad}ret 0"]
        if kind == "IfStmt":
            # children: [cond?, then, else?] — clang may insert nulls
            kids = [c for c in inner if c is not None]
            if len(kids) == 2:
                cond, then = kids
                lines = [f"{pad}if {self.expr(cond)} {{"]
                lines += self.stmt(then, ind + 1)
                lines.append(f"{pad}}}")
                return lines
            if len(kids) == 3:
                cond, then, els = kids
                lines = [f"{pad}if {self.expr(cond)} {{"]
                lines += self.stmt(then, ind + 1)
                lines.append(f"{pad}}} else {{")
                lines += self.stmt(els, ind + 1)
                lines.append(f"{pad}}}")
                return lines
            self.unsupported_calls += 1
            self.notes.append(
                f"unsupported if shape ({len(inner)} kids) in {getattr(self, 'current_fn', '?')}")
            return [f"{pad}# unsupported if shape"]
        if kind == "DoStmt":
            # do { body } while (cond); -> body; while (cond) { body }
            if len(inner) == 2:
                lines = self.stmt(inner[0], ind)
                lines.append(f"{pad}while {self.expr(inner[1])} {{")
                lines += self.stmt(inner[0], ind + 1)
                lines.append(f"{pad}}}")
                return lines
        if kind == "WhileStmt":
            if len(inner) == 2:
                lines = [f"{pad}while {self.expr(inner[0])} {{"]
                lines += self.stmt(inner[1], ind + 1)
                lines.append(f"{pad}}}")
                return lines
        if kind == "ForStmt":
            # clang slots: [init, null, cond, inc, body] (nulls present in JSON)
            kids = list(inner)
            while len(kids) < 5:
                kids.append(None)
            init, _null, cond, inc, body = kids[:5]
            lines = []
            if init is not None:
                lines += self.stmt(init, ind)
            lines.append(f"{pad}while {self.expr(cond) if cond else 'true'} {{")
            if body is not None:
                lines += self.stmt(body, ind + 1)
            if inc is not None:
                lines += self.stmt(inc, ind + 1)
            lines.append(f"{pad}}}")
            return lines
        if kind == "SwitchStmt":
            # clang: SwitchStmt [cond, CompoundStmt[CaseStmt|DefaultStmt|stmt...]]
            # siblings are flat: a CaseStmt starts a case, following siblings
            # belong to it until the next case; BreakStmt is implicit (no
            # fallthrough in FUSS). Default is last-resort in FUSS.
            if len(inner) != 2:
                self.unsupported_calls += 1
                return [f"{pad}# unsupported switch shape"]
            cond_node, body_node = inner
            cases = []  # (value_node|None, [stmt nodes])
            current = None
            for c in self.children(body_node):
                ck = c.get("kind")
                if ck == "CaseStmt":
                    ckids = self.children(c)
                    current = (ckids[0] if ckids else None, [])
                    cases.append(current)
                    for s in ckids[1:]:
                        current[1].append(s)
                elif ck == "DefaultStmt":
                    current = (None, [])
                    cases.append(current)
                    current[1].extend(self.children(c))
                elif ck == "BreakStmt":
                    continue  # case end is implicit in FUSS
                elif current is not None:
                    current[1].append(c)
                else:
                    self.gap("cpp.switch")
                    self.unsupported_calls += 1
            lines = [f"{pad}switch {self.expr(cond_node)} {{"]
            for value_node, stmts in cases:
                if value_node is None:
                    lines.append(f"{pad}  default {{")
                else:
                    lines.append(f"{pad}  case {self.expr(value_node)} {{")
                for s in stmts:
                    lines += self.stmt(s, ind + 2)
                lines.append(f"{pad}  }}")
            lines.append(f"{pad}}}")
            return lines
        if kind == "DeclStmt":
            lines = []
            for c in inner:
                if c.get("kind") == "VarDecl":
                    name = sanitize(c.get("name"))
                    init = self.children(c)
                    if init:
                        lines.append(f"{pad}{name} = {self.expr(init[0])}")
                    else:
                        # class-typed default construction: Player a;
                        qtype = ((c.get("type") or {}).get("qualType") or "")
                        base = sanitize(qtype.replace("const", " ").strip().split(" ")[0].rstrip("*&")) if qtype else ""
                        factories = getattr(self, "ctor_factories", {})
                        fields = getattr(self, "class_fields", {}).get(base)
                        if factories.get(base, {}).get(0):
                            lines.append(f"{pad}{name} = {factories[base][0]}()")
                        elif fields is not None:
                            lines.append(f"{pad}{name} = {base}({', '.join(['0'] * len(fields))})")
                        else:
                            lines.append(f"{pad}{name} = 0")
            return lines
        if kind == "BreakStmt":
            return [f"{pad}break"]
        if kind == "ContinueStmt":
            return [f"{pad}continue"]
        if kind == "NullStmt":
            return []
        if kind == "UnaryOperator" and node_u.get("opcode") in ("++", "--"):
            # statement position: Fuss 2.4 native ++/-- (no desugar, no gap)
            inner = self.children(node_u)
            if inner:
                return [f"{pad}{self.expr(inner[0])}{node_u.get('opcode')}"]
            return []
        if kind == "BinaryOperator" and node_u.get("opcode") == "=" and \
                len(inner) == 2 and inner[1].get("kind") == "CXXMemberCallExpr":
            # itr = set.erase(itr) -> set = __arr_erase(set, itr); itr stays
            rhs = inner[1]
            rinner = self.children(rhs)
            if rinner and rinner[0].get("kind") == "MemberExpr" and \
                    rinner[0].get("name") == "erase":
                recv_inner = self.children(rinner[0])
                if recv_inner and len(rinner) >= 2:
                    self.used_host_fns.add("__arr_erase")
                    recv_s = self.expr(recv_inner[0])
                    itr_s = self.expr(rinner[1])
                    lhs_s = self.expr(inner[0])
                    return [f"{pad}{recv_s} = __arr_erase({recv_s}, {itr_s})",
                            f"{pad}{lhs_s} = {itr_s}"]
        if kind in ("BinaryOperator", "CompoundAssignOperator") and \
                node_u.get("opcode") in ("+=", "-=", "*=", "/=", "%="):
            # statement position: Fuss 2.4 native compound assignment.
            # (In expression position expr() still desugars with a gap.)
            inner = self.children(node_u)
            if len(inner) == 2:
                return [f"{pad}{self.expr(inner[0])} {node_u.get('opcode')} {self.expr(inner[1])}"]
            return []
        if kind == "CXXOperatorCallExpr":
            # statement form: strip parens so FUSS compound assignment parses
            s = self.expr(node_u)
            if s.startswith("(") and s.endswith(")"):
                s = s[1:-1]
            return [f"{pad}{s}"]
        if kind in ("BinaryOperator", "UnaryOperator", "CallExpr",
                    "CXXOperatorCallExpr"):
            return [f"{pad}{self.expr(node_u)}"]
        # fallback: try as expression statement
        return [f"{pad}{self.expr(node_u)}"]

    # ---------- BZFlag Pack pilot: synthesized from hardcoded rules ----------
    def _pack_template_module(self):
        """If this source is the Pack API, emit the template module directly.

        Parsing Pack.cxx with clang pulls in all of libstdc++ through
        Pack.h/common.h (220 MB AST, macro collisions) — and pointless,
        since every body is replaced by a pack_*/unpack_* template.
        Detected by >=4 nboPack/nboUnpack names from rules.json.
        """
        try:
            with open(self.src, errors="replace") as fh:
                text = fh.read()
        except OSError:
            return None
        pack_map = RULES.get("nbo_pack_map", {})
        unpack_map = RULES.get("nbo_unpack_map", {})
        # definitions only (line-start return type), not calls: Flag.cxx
        # merely calls nboPack* and must go through the generic frontend
        defs = re.findall(
            r"(?m)^[A-Za-z_][\w:*& ]*\b(nboPack\w+|nboUnpack\w+)\s*\(", text)
        if len(set(defs) & (set(pack_map) | set(unpack_map))) < 4:
            return None
        state_fns = {
            "nboUseErrorChecking": "  _nbo_state[1] = checking\n",
            "nboGetBufferError": "  ret _nbo_state[0]\n",
            "nboClearBufferError": "  _nbo_state[0] = false\n",
            "nboSetBufferLength": "  _nbo_state[2] = length\n",
            "nboGetBufferLength": "  ret _nbo_state[2]\n",
        }
        lines = [
            f"# Converted by Porter cpp_frontend (pilot) from {os.path.basename(self.src)}",
            "# Hardcoded rules: rules.json nbo_pack_map/nbo_unpack_map (Pack pilot).",
            "# C++ void* cursor API -> FUSS (bytes buffer, offset) API.",
            "",
        ]
        if any(n in text for n in state_fns):
            lines.append("# [error, checking, length] — shared array (fn globals shadow in Fuss)")
            lines.append("_nbo_state = [false, false, 0]")
            lines.append("")
            order = ["nboUseErrorChecking", "nboGetBufferError",
                     "nboClearBufferError", "nboSetBufferLength",
                     "nboGetBufferLength"]
            sigs = {"nboUseErrorChecking": "checking",
                    "nboSetBufferLength": "length"}
            for name in order:
                if name in text:
                    lines.append(f"fn {name}({sigs.get(name, '')}) {{")
                    lines.append(state_fns[name].rstrip("\n"))
                    lines.append("}")
                    lines.append("")
        pack_order = ["nboPackUByte", "nboPackShort", "nboPackInt",
                      "nboPackUShort", "nboPackUInt", "nboPackFloat"]
        unpack_order = ["nboUnpackUByte", "nboUnpackShort", "nboUnpackInt",
                        "nboUnpackUShort", "nboUnpackUInt", "nboUnpackFloat"]
        for name in pack_order:
            if name in pack_map and name in text:
                lines.append(f"fn {name}(buffer, offset, v) {{")
                lines.append(f"  ret {pack_map[name]}(buffer, offset, v)")
                lines.append("}")
                lines.append("")
        for name in unpack_order:
            if name in unpack_map and name in text:
                lines.append(f"fn {name}(buffer, offset) {{")
                lines.append(f"  ret {unpack_map[name]}(buffer, offset)  # [value, new offset]")
                lines.append("}")
                lines.append("")
        for name, body in PACK_EXTRA.items():
            if name in text:
                lines += body
                lines.append("")
        for name in RULES.get("nbo_skip", []):
            if name in text:
                self.gap("cpp.pointer")
                self.notes.append(f"{name}: skipped (listed in rules.json nbo_skip)")
        return "\n".join(lines)

    # ---------- whole file ----------
    def convert(self):
        templated = self._pack_template_module()
        if templated is not None:
            return templated, self.gaps, self.notes
        ast = self.clang_ast()
        if ast is None:
            return None, self.gaps, self.notes
        # ---- collect free functions, classes, enums, out-of-line methods ----
        def loc_file(node):
            return (node.get("loc") or {}).get("file") or \
                ((node.get("range") or {}).get("begin") or {}).get("file")

        def same_file(node):
            f = loc_file(node)
            return f is None or os.path.abspath(f) == self.src

        def own_file(node):
            """Positively located in this source file (not just unknown)."""
            f = loc_file(node)
            return f is not None and os.path.abspath(f) == self.src

        def fn_parts(node):
            body, params = None, []
            for c in self.children(node):
                if c.get("kind") == "ParmVarDecl":
                    params.append(sanitize(c.get("name")))
                elif c.get("kind") == "CompoundStmt":
                    body = c
            return params, body

        def const_eval(node, env):
            if node is None:
                return None
            node = self.unwrap(node)
            k = node.get("kind")
            if k == "ConstantExpr":
                inner = self.children(node)
                return const_eval(inner[0], env) if inner else None
            if k == "IntegerLiteral":
                try:
                    return int(node.get("value", "0"), 0)
                except ValueError:
                    return None
            if k == "CharacterLiteral":
                v = node.get("value")
                return int(v) if isinstance(v, int) else None
            if k == "DeclRefExpr":
                return env.get(self.ref_name(node))
            if k == "UnaryOperator":
                inner = self.children(node)
                v = const_eval(inner[0], env) if inner else None
                if v is None:
                    return None
                return -v if node.get("opcode") == "-" else v
            if k == "BinaryOperator":
                inner = self.children(node)
                if len(inner) != 2:
                    return None
                a, b = const_eval(inner[0], env), const_eval(inner[1], env)
                if a is None or b is None:
                    return None
                op = node.get("opcode")
                try:
                    return {"+": a + b, "-": a - b, "*": a * b, "/": a // b,
                            "%": a % b, "<<": a << b, ">>": a >> b,
                            "|": a | b, "&": a & b, "^": a ^ b}[op]
                except Exception:
                    return None
            return None

        enums = []   # [(emit_name, int_value)]

        def collect_enum(node, prefix):
            if (node.get("name") or "").startswith("_"):
                return  # system-header enums (ctype etc.), not app code
            env, nxt = {}, 0
            for c in self.children(node):
                if c.get("kind") != "EnumConstantDecl":
                    continue
                raw = c.get("name")
                if (raw or "").startswith("_"):
                    continue  # system-header enumerators (ctype etc.)
                # implicit enumerators carry only comment children in JSON
                init = [x for x in self.children(c)
                        if x.get("kind") not in ("FullComment", "ParagraphComment")]
                v = const_eval(init[0], env) if init else nxt
                if v is None:
                    self.gap("cpp.enum")
                    v = nxt
                    self.notes.append(f"enum {prefix}{raw}: initializer not constant-folded")
                env[raw] = v
                nxt = v + 1
                enums.append((sanitize(prefix + raw), v))

        def collect_ctor(cnode, cls):
            """-> (factory_name, params, body, [(field, init_node)]) or None"""
            params, body, inits = [], None, []
            for c in self.children(cnode):
                if c.get("kind") == "ParmVarDecl":
                    params.append(sanitize(c.get("name")))
                elif c.get("kind") == "CompoundStmt":
                    body = c
                elif c.get("kind") == "CXXCtorInitializer":
                    any_init = c.get("anyInit") or {}
                    if any_init.get("kind") != "FieldDecl":
                        self.gap("cpp.class"); self.unsupported_calls += 1
                        self.notes.append(f"{cls['name']}: delegating/base initializer skipped")
                        continue
                    ic = self.children(c)
                    if ic:
                        inits.append((sanitize(any_init.get("name")), ic[0]))
            if body is None:
                return None
            n = len(cls["ctors"])
            fname = f"{cls['name']}_new" if n == 0 else f"{cls['name']}_new{n + 1}"
            return (fname, params, body, inits)

        record_names = {}   # clang id -> class name (for out-of-line methods)
        for node in self.children(ast):
            if node.get("kind") == "CXXRecordDecl" and node.get("name"):
                record_names[node.get("id")] = sanitize(node.get("name"))
        # Filtered AST dumps come from separate clang runs: pointer ids do
        # not match across runs, so parent lookup via id fails. Recover the
        # class from the source text's qualified definitions (Team::getName).
        try:
            with open(self.src, errors="replace") as fh:
                src_text = fh.read()
        except OSError:
            src_text = ""
        qualified = {}
        for cls_name, meth_name in re.findall(
                r"\b([A-Za-z_]\w*)::([A-Za-z_]\w*)\s*\(", src_text):
            qualified.setdefault(sanitize(meth_name), sanitize(cls_name))
        # gating uses definitions only (a call like BZDB::x() elsewhere in
        # the file must not drag that header class into this conversion)
        qualified_classes = {
            sanitize(c) for c, _m in re.findall(
                r"(?m)^[^\n;{}]*?\b([A-Za-z_]\w*)::([A-Za-z_]\w*)\s*\([^;{}]*\)\s*\{",
                src_text, re.S)}
        qualified_vars = {}
        for cls_name, var_name in re.findall(
                r"\b([A-Za-z_]\w*)::([A-Za-z_]\w*)\s*(?:\[|=)", src_text):
            qualified_vars.setdefault(sanitize(var_name), sanitize(cls_name))
        # classes that have out-of-line definitions in THIS file: collect
        # their records even when the class is defined in a header.
        ooline_parents = set()
        for node in self.children(ast):
            if node.get("kind") in ("CXXMethodDecl", "CXXConstructorDecl") \
                    and not node.get("isImplicit") and same_file(node):
                ooline_parents.add(node.get("parentDeclContextId"))

        fns = []       # free functions (emit_name, params, body, namespace|None)
        classes = []   # dicts: name, fields, methods[...], ctors[...]
        classes_by_name = {}
        extra_methods = []  # out-of-line methods whose class wasn't collected
        self.static_globals = {}  # VarDecl id -> FUSS global name (static members)
        self.static_names = {}    # raw name -> global (fallback across filtered dumps)
        self.method_info = {}     # CXXMethodDecl decl id -> (class, is_static)
        self.method_info_by_name = {}  # sanitized name -> (class, is_static)
        static_defs = []          # [(global_name, init_node|None, qualtype)] static definitions
        extra_globals = []        # [(name, init_node)] filtered-mode constants (NumTeams...)
        self.ns_vars = {}         # raw name -> prefixed global (namespace scope vars)
        ns_global_defs = []       # [(global_name, init_node|None)] namespace variables
        ns_fn_raw = set()         # raw names of namespace functions (dedupe)
        self.ns_fn_raw = ns_fn_raw
        # records first: out-of-line methods/ctors resolve against
        # classes_by_name, which filtered-decl order may not have filled yet
        decl_nodes = sorted(self.children(ast),
                            key=lambda n: 0 if n.get("kind") == "CXXRecordDecl" else 1)
        for node in decl_nodes:
            kind = node.get("kind")
            if kind == "FunctionDecl":
                if not same_file(node):
                    continue
                if getattr(self, "filtered_mode", False) and loc_file(node) is None \
                        and sanitize(node.get("name")) not in getattr(self, "_filter_terms", set()):
                    continue  # header decl matched by a broad filter term
                params, body = fn_parts(node)
                if body is not None:
                    fns.append((sanitize(node.get("name")), params, body, None))
            elif kind == "NamespaceDecl":
                if not own_file(node) and \
                        sanitize(node.get("name") or "") not in qualified_classes:
                    continue
                ns = sanitize(node.get("name") or "")
                for c in self.children(node):
                    if c.get("kind") == "FunctionDecl":
                        params, body = fn_parts(c)
                        if body is not None:
                            ename = f"{ns}_{sanitize(c.get('name'))}" if ns else sanitize(c.get("name"))
                            ns_fn_raw.add(sanitize(c.get("name")))
                            fns.append((ename, params, body, ns or None))
                    elif c.get("kind") == "VarDecl":
                        gname = f"{ns}_{sanitize(c.get('name'))}" if ns else sanitize(c.get("name"))
                        self.ns_vars[sanitize(c.get("name"))] = gname
                        cinit = self.children(c)
                        ns_global_defs.append((gname, cinit[0] if cinit else None))
            elif kind == "CXXMethodDecl":
                # out-of-line method definition: Player::move(...) { ... }
                if node.get("isImplicit") or not same_file(node):
                    continue
                params, body = fn_parts(node)
                if body is None:
                    continue
                # mangled name carries the class: _ZN8FlagType4packEPv, or
                # namespaced _ZN7Konsole14Vt102Emulation12receiveCharEv -
                # components are [namespace..., class, method]: class is
                # second-to-last, not the first component
                cls = None
                mangled = node.get("mangledName") or ""
                mm = re.match(r"_ZN(?:K)?(.*)", mangled)
                if mm:
                    rest, parts = mm.group(1), []
                    while rest:
                        dm = re.match(r"(\d+)([A-Za-z_]\w*)", rest)
                        if not dm or int(dm.group(1)) != len(dm.group(2)):
                            break
                        parts.append(dm.group(2))
                        rest = rest[dm.end():]
                    if len(parts) >= 2:
                        cls = sanitize(parts[-2])
                if not cls:
                    cls = record_names.get(node.get("parentDeclContextId")) or \
                        qualified.get(sanitize(node.get("name")))
                cls_entry = classes_by_name.get(cls) if cls else None
                if cls_entry is None:
                    # unrelated/header class: note only, never blocks this file
                    self.notes.append(
                        f"{cls}.{node.get('name')}: out-of-line method skipped (class not collected)")
                    continue
                decl = cls_entry.get("decls", {}).get(sanitize(node.get("name")), {})
                if node.get("virtual") or decl.get("virtual"):
                    # emitted as a plain method (no virtual dispatch;
                    # concrete-class method sugar wins), gap recorded
                    self.gap("cpp.class")
                is_static = decl.get("static") or node.get("storageClass") == "static"
                self.notes.append(
                    f"ooline {cls}.{node.get('name')} static={bool(is_static)} "
                    f"mangled={node.get('mangledName')}")
                self.method_info[node.get("id")] = (cls, bool(is_static))
                self.method_info_by_name.setdefault(
                    sanitize(node.get("name")), (cls, bool(is_static)))
                emit_name = f"{cls}_{sanitize(node.get('name'))}"
                if not is_static:
                    params = ["self"] + params
                extra_methods.append((emit_name, params, body))
            elif kind == "CXXConstructorDecl":
                if not node.get("isImplicit") and same_file(node):
                    cls_name = record_names.get(node.get("parentDeclContextId")) or \
                        qualified.get(sanitize(node.get("name")))
                    cls = classes_by_name.get(cls_name) if cls_name else None
                    if cls is None:
                        self.notes.append(
                            f"{node.get('name')}: out-of-line constructor skipped (class not collected)")
                    else:
                        entry = collect_ctor(node, cls)
                        if entry:
                            cls["ctors"].append(entry)
            elif kind == "VarDecl":
                # static data member definition: Team::tankColor[...] = {...}
                cls_name = record_names.get(node.get("parentDeclContextId")) or \
                    qualified_vars.get(sanitize(node.get("name")))
                cls_entry = classes_by_name.get(cls_name) if cls_name else None
                init = self.children(node)
                if cls_entry is not None and \
                        sanitize(node.get("name")) in cls_entry.get("statics", {}):
                    gname = cls_entry["statics"][sanitize(node.get("name"))]
                    # DeclRefs point at the definition id, not the declaration
                    self.static_globals[node.get("id")] = gname
                    self.static_names.setdefault(sanitize(node.get("name")), gname)
                    qual = (node.get("type") or {}).get("qualType", "")
                    # dedupe declaration+definition dumps: initialized wins
                    prev = next((i for i, (g, _n, _q) in enumerate(static_defs)
                                 if g == gname), None)
                    if init:
                        entry = (gname, init[0], qual)
                        if prev is None:
                            static_defs.append(entry)
                        else:
                            static_defs[prev] = entry
                    elif prev is None:
                        static_defs.append((gname, None, qual))
                elif getattr(self, "filtered_mode", False) and init and \
                        not node.get("parentDeclContextId") and \
                        sanitize(node.get("name")) in getattr(self, "_filter_terms", set()) and \
                        sanitize(node.get("name")) not in {g for g, _ in extra_globals}:
                    extra_globals.append((sanitize(node.get("name")), init[0]))
            elif kind == "EnumDecl":
                if same_file(node) or sanitize(node.get("name")) in \
                        getattr(self, "_filter_terms", set()):
                    collect_enum(node, "")
            elif kind == "CXXRecordDecl":
                if node.get("isImplicit") or not node.get("name"):
                    continue
                if not own_file(node) \
                        and sanitize(node.get("name")) not in qualified_classes:
                    # still register decl info (statics) for qualified calls
                    # from collected code, e.g. Team::getTankColor in Flag.cxx
                    for c in self.children(node):
                        if c.get("kind") == "CXXMethodDecl" and not c.get("isImplicit"):
                            self.method_info_by_name.setdefault(
                                sanitize(c.get("name")),
                                (sanitize(node.get("name")),
                                 c.get("storageClass") == "static"))
                    continue
                cname = sanitize(node.get("name"))
                fields, methods, ctors_tmp = [], [], []
                decls, statics = {}, {}
                base_names = []
                for b in node.get("bases") or []:
                    bt = ((b.get("type") or {}).get("qualType") or "")
                    bt = bt.split("::")[-1].strip()
                    bt = bt[6:].strip() if bt.startswith("class ") else bt
                    bt = bt.strip(" *&")
                    if bt:
                        base_names.append(sanitize(bt))
                if base_names:
                    # flattened below (post-pass): derived structs carry base
                    # fields first; missing bases (QObject) contribute none.
                    # No virtual dispatch - concrete-class method sugar wins.
                    self.gap("cpp.class")
                for c in self.children(node):
                    ck = c.get("kind")
                    if ck == "FieldDecl" and not c.get("isImplicit"):
                        fields.append(sanitize(c.get("name")))
                    elif ck == "VarDecl" and c.get("storageClass") == "static":
                        gname = f"{cname}_{sanitize(c.get('name'))}"
                        statics[sanitize(c.get('name'))] = gname
                        self.static_globals[c.get("id")] = gname
                        self.static_names.setdefault(sanitize(c.get("name")), gname)
                    elif ck == "CXXMethodDecl" and not c.get("isImplicit"):
                        decls[sanitize(c.get("name"))] = {
                            "static": c.get("storageClass") == "static",
                            "virtual": bool(c.get("virtual")),
                        }
                        self.method_info[c.get("id")] = (
                            cname, c.get("storageClass") == "static")
                        self.method_info_by_name.setdefault(
                            sanitize(c.get("name")),
                            (cname, c.get("storageClass") == "static"))
                        if c.get("virtual"):
                            # emitted as a plain method (no virtual dispatch;
                            # method sugar on the concrete struct picks it)
                            self.gap("cpp.class")
                        mname = c.get("name") or ""
                        if mname.startswith("operator"):
                            self.gap("cpp.class"); self.unsupported_calls += 1
                            self.notes.append(f"{cname}.{mname}: operator method skipped")
                            continue
                        params, body = fn_parts(c)
                        if body is None:
                            continue  # declared in-class, defined out-of-line
                        is_static = c.get("storageClass") == "static"
                        if not is_static:
                            params = ["self"] + params
                        methods.append((f"{cname}_{sanitize(mname)}", params, body))
                    elif ck == "CXXConstructorDecl" and not c.get("isImplicit"):
                        entry = collect_ctor(c, {"name": cname, "ctors": ctors_tmp})
                        if entry:
                            ctors_tmp.append(entry)
                    elif ck == "CXXDestructorDecl" and not c.get("isImplicit"):
                        self.notes.append(f"{cname}: destructor skipped (no FUSS equivalent needed)")
                    elif ck == "EnumDecl":
                        collect_enum(c, f"{cname}_")
                if fields or methods or ctors_tmp:
                    entry = {"name": cname, "fields": fields,
                             "methods": methods, "ctors": ctors_tmp,
                             "decls": decls, "statics": statics,
                             "bases": base_names}
                    classes.append(entry)
                    classes_by_name[cname] = entry
            elif kind in ("ClassTemplateDecl", "ClassTemplateSpecializationDecl"):
                if same_file(node):
                    self.gap("cpp.template")
                    self.unsupported_calls += 1
        # namespace-member fns also arrive as bare top-level dumps: keep
        # only the prefixed versions
        fns = [f for f in fns if f[3] is not None or f[0] not in ns_fn_raw]
        # single-inheritance flattening: base fields first (recursively),
        # missing bases (QObject &c) contribute none
        def merged_fields(cl, seen):
            out = []
            for bn in cl.get("bases") or []:
                if bn in seen:
                    continue
                seen.add(bn)
                base = classes_by_name.get(bn)
                if base:
                    out += merged_fields(base, seen)
            for f in cl["fields"]:
                if f not in out:
                    out.append(f)
            return out
        for cl in classes:
            cl["fields"] = merged_fields(cl, set())
        self.defined = {name for name, _, _, _ns in fns} | \
            {m[0] for cl in classes for m in cl["methods"]} | \
            {name for name, _, _ in extra_methods} | \
            {ctor[0] for cl in classes for ctor in cl.get("ctors", [])}
        # construction dispatch tables used by CXXConstructExpr / DeclStmt
        self.class_fields = {cl["name"]: cl["fields"] for cl in classes}
        self.ctor_factories = {}
        for cl in classes:
            by_argc = {}
            for fname, params, _body, _inits in cl.get("ctors", []):
                by_argc.setdefault(len(params), fname)
            self.ctor_factories[cl["name"]] = by_argc

        lines = [
            f"# Converted by Porter cpp_frontend (pilot) from {os.path.basename(self.src)}",
            "# Hardcoded rules: rules.json. Unsupported constructs are gaps, see CONVERT_NOTES.",
            "",
        ]
        enum_env = {}
        for ename, eval_ in enums:
            lines.append(f"{ename} = {eval_}")
            enum_env[ename] = eval_
        for gname, g_node in extra_globals:
            if gname in enum_env:
                continue
            v = const_eval(g_node, enum_env)
            if v is None:
                self.notes.append(f"global {gname}: initializer not constant-folded")
                continue
            lines.append(f"{gname} = {v}")
            enum_env[gname] = v
        if enums or extra_globals:
            lines.append("")
        for gname, init_node, qual in static_defs:
            if init_node is not None:
                lines.append(f"{gname} = {self.expr(init_node)}")
                continue
            # zero-initialized static (float T::shotColor[NumTeams][3];)
            dims = []
            ok = True
            for dtext in re.findall(r"\[([^\]]*)\]", qual or ""):
                dtext = dtext.strip()
                if dtext.isdigit():
                    dims.append(int(dtext))
                elif dtext in enum_env:
                    dims.append(enum_env[dtext])
                else:
                    ok = False
                    break

            def zeros(ds):
                if not ds:
                    return "0"
                return "[" + ", ".join(zeros(ds[1:]) for _ in range(ds[0])) + "]"

            if not dims and "FlagSet" in (qual or ""):
                lines.append(f"{gname} = []")
            elif not dims and "FlagTypeMap" in (qual or ""):
                lines.append(f"{gname} = {{}}")
            elif ok:
                lines.append(f"{gname} = {zeros(dims)}")
            else:
                self.notes.append(f"{gname}: cannot size zero-initialized static from {qual!r}")
                lines.append(f"{gname} = 0")
        if static_defs:
            lines.append("")
        for gname, init_node in ns_global_defs:
            if init_node is not None:
                lines.append(f"{gname} = {self.expr(init_node)}")
            else:
                lines.append(f"{gname} = 0")
        if ns_global_defs:
            lines.append("")
        for cl in classes:
            lines.append(f"struct {cl['name']} {{ {', '.join(cl['fields'])} }}")
        if classes:
            lines.append("")
        # --- BZFlag Pack pilot templates (rules.json: nbo_pack_map etc.) ---
        # C++ idiom:  void *nboPackUShort(void *b, uint16_t v)  // returns b+2
        # FUSS idiom: fn nboPackUShort(buffer, offset, v) { ret pack_u16(buffer, offset, v) }
        # Unpack returns [value, new_offset] instead of (advanced ptr, out-ref).
        pack_map = RULES.get("nbo_pack_map", {})
        unpack_map = RULES.get("nbo_unpack_map", {})
        skip_set = set(RULES.get("nbo_skip", []))
        state_fns = {
            "nboUseErrorChecking": "  _nbo_state[1] = checking\n",
            "nboGetBufferError": "  ret _nbo_state[0]\n",
            "nboClearBufferError": "  _nbo_state[0] = false\n",
            "nboSetBufferLength": "  _nbo_state[2] = length\n",
            "nboGetBufferLength": "  ret _nbo_state[2]\n",
        }
        if any(name in state_fns for name, _, _, _ns in fns):
            lines.append("# [error, checking, length] — shared array (fn globals shadow in Fuss)")
            lines.append("_nbo_state = [false, false, 0]")
            lines.append("")
        self.current_class = None
        self.current_namespace = None
        emitted_fns = set()
        # FUSS scoping: assignment inside a fn makes a local shadow, so
        # every emitted fn declares the shared globals it may touch.
        global_names = sorted(set(self.static_names.values()) |
                              set(getattr(self, "ns_vars", {}).values()))
        global_prelude = [f"  global {', '.join(global_names)}"] if global_names else []
        for name, params, body, ns in fns:
            if name in emitted_fns:
                continue
            emitted_fns.add(name)
            self.current_namespace = ns
            self.current_fn = name
            if name in METHOD_TEMPLATES:
                if name.endswith("clearCustomFlags"):
                    self.used_host_fns.add("__arr_erase")
                lines += METHOD_TEMPLATES[name]
                lines.append("")
                continue
            if name in skip_set:
                self.gap("cpp.pointer")
                self.notes.append(
                    f"{name}: skipped in pilot (needs string/vector pack helpers)")
                continue
            if name in pack_map:
                lines.append(f"fn {name}(buffer, offset, v) {{")
                lines += global_prelude
                lines.append(f"  ret {pack_map[name]}(buffer, offset, v)")
                lines.append("}")
                lines.append("")
                continue
            if name in unpack_map:
                lines.append(f"fn {name}(buffer, offset) {{")
                lines += global_prelude
                lines.append(f"  ret {unpack_map[name]}(buffer, offset)  # [value, new offset]")
                lines.append("}")
                lines.append("")
                continue
            if name in state_fns:
                sig = ", ".join(params)
                lines.append(f"fn {name}({sig}) {{")
                lines += global_prelude
                lines.append(state_fns[name].rstrip("\n"))
                lines.append("}")
                lines.append("")
                continue
            if name in PACK_EXTRA:
                lines += PACK_EXTRA[name]
                lines.append("")
                continue
            _ckpt = len(lines); _unsup0 = self.unsupported_calls
            lines.append(f"fn {name}({', '.join(params)}) {{")
            lines += global_prelude
            lines += self.stmt(body, 1)
            lines.append("}")
            lines.append("")
            if self.unsupported_calls > _unsup0:
                del lines[_ckpt:]
                self.unsupported_calls = _unsup0
                self.notes.append(f"{name}: skipped (unsupported constructs in body)")
                continue
        # class methods (in-class definitions) + out-of-line methods:
        # emit as <Class>_<method>(self, ...) — FUSS method sugar target.
        for cl in classes:
            self.current_class = cl["name"]
            self.current_namespace = None
            for fname, params, body, inits in cl.get("ctors", []):
                if fname in emitted_fns:
                    continue
                emitted_fns.add(fname)
                self.current_fn = fname
                _ckpt = len(lines); _unsup0 = self.unsupported_calls
                lines.append(f"fn {fname}({', '.join(params)}) {{")
                lines += global_prelude
                zeros = ", ".join(["0"] * len(cl["fields"]))
                lines.append(f"  self = {cl['name']}({zeros})")
                for field, init_node in inits:
                    lines.append(f"  self.{field} = {self.expr(init_node)}")
                lines += self.stmt(body, 1)
                lines.append("  ret self")
                lines.append("}")
                lines.append("")
                if self.unsupported_calls > _unsup0:
                    del lines[_ckpt:]
                    self.unsupported_calls = _unsup0
                    self.notes.append(f"{fname}: skipped (unsupported constructs in body)")
            for mname, params, body in cl["methods"]:
                if mname in emitted_fns:
                    continue
                emitted_fns.add(mname)
                self.current_fn = mname
                meth = mname[len(cl["name"]) + 1:] if mname.startswith(cl["name"] + "_") else mname
                tmpl = PACK_METHOD_TEMPLATES.get((cl["name"], meth))
                if tmpl:
                    lines += tmpl
                    lines.append("")
                    continue
                if mname in METHOD_TEMPLATES:
                    lines += METHOD_TEMPLATES[mname]
                    lines.append("")
                    continue
                _ckpt = len(lines); _unsup0 = self.unsupported_calls
                lines.append(f"fn {mname}({', '.join(params)}) {{")
                lines += global_prelude
                lines += self.stmt(body, 1)
                lines.append("}")
                lines.append("")
                if self.unsupported_calls > _unsup0:
                    del lines[_ckpt:]
                    self.unsupported_calls = _unsup0
                    self.notes.append(f"{mname}: skipped (unsupported constructs in body)")
        for mname, params, body in extra_methods:
            if mname in emitted_fns:
                continue
            emitted_fns.add(mname)
            self.current_fn = mname
            # longest-prefix class match (Flag vs FlagType ambiguity)
            self.current_class = max(
                (cl["name"] for cl in classes if mname.startswith(cl["name"] + "_")),
                key=len, default=None)
            meth = mname[len(self.current_class) + 1:] if self.current_class else mname
            tmpl = PACK_METHOD_TEMPLATES.get((self.current_class, meth)) if self.current_class else None
            if tmpl:
                lines += tmpl
                lines.append("")
                continue
            if mname in METHOD_TEMPLATES:
                lines += METHOD_TEMPLATES[mname]
                lines.append("")
                continue
            _ckpt = len(lines); _unsup0 = self.unsupported_calls
            lines.append(f"fn {mname}({', '.join(params)}) {{")
            lines += global_prelude
            lines += self.stmt(body, 1)
            lines.append("}")
            lines.append("")
            if self.unsupported_calls > _unsup0:
                del lines[_ckpt:]
                self.unsupported_calls = _unsup0
                self.notes.append(f"{mname}: skipped (unsupported constructs in body)")
        self.current_class = None
        # host stubs used by this file (rules.json) — emitted last; FUSS
        # function hoisting + top-level execution order make this safe.
        stub_lines = []
        for raw in sorted(self.used_host_globals):
            info = (RULES.get("host_global_names") or {}).get(raw, {})
            if info.get("global"):
                stub_lines.append(f"{info['global']} = {info.get('value', 0)}")
        for fname in sorted(self.used_host_fns):
            body = (RULES.get("host_stub_fns") or {}).get(fname)
            if body:
                stub_lines.append(body)
        if stub_lines:
            lines.append("# host stubs (rules.json)")
            lines += stub_lines
            lines.append("")
        return "\n".join(lines), self.gaps, self.notes


def convert_file(path):
    """-> (fuss_text | None, gaps dict, notes list, unsupported_calls)"""
    conv = CppToFuss(path)
    text, gaps, notes = conv.convert()
    return text, gaps, notes, conv.unsupported_calls
