"""electron2fuss-lite — simple HTML/CSS (+ light JS) -> native AW Fuss.

The honest subset (see docs/webapps.md): static layout and form widgets
become an AW layout tree (the same tree a hand-written AW app builds);
simple JS (declarations, assignments/increments, getElementById writes,
named functions, click listeners, onload) translates to Fuss handler
bodies — anything outside the subset is a counted gap, never a silent
mistranslation. Framework/bundled apps take the package-webview route
instead (Husser hosts the original assets unchanged).

convert_file(html_path) -> (fuss_text, gaps, notes)
    gaps: {construct: count} for the Porter gap registry (web.* keys).
"""
import os
import re
from html.parser import HTMLParser

VOID = {"area", "base", "br", "col", "embed", "hr", "img", "input",
        "link", "meta", "param", "source", "track", "wbr"}
TEXT_TAGS = {"h1", "h2", "h3", "h4", "h5", "h6", "p", "span", "label",
             "li", "td", "th", "legend", "caption", "a", "strong", "em",
             "small", "code", "title"}
CONTAINER_TAGS = {"div", "section", "article", "main", "header", "footer",
                  "nav", "ul", "ol", "form", "fieldset", "body", "html",
                  "figure", "blockquote", "dl"}
PLACEHOLDER_TAGS = {"canvas": "web.canvas", "video": "web.video",
                    "audio": "web.audio", "iframe": "web.iframe",
                    "table": "web.table", "svg": "web.svg",
                    "select": None}  # select maps to aw_list, handled below


class Node:
    __slots__ = ("tag", "attrs", "children", "text")

    def __init__(self, tag, attrs):
        self.tag = tag
        self.attrs = dict(attrs)
        self.children = []
        self.text = []

    def all_text(self):
        out = ["".join(self.text)]
        for c in self.children:
            out.append(c.all_text())
        return " ".join(x for x in out if x).strip()

    def find(self, tag):
        if self.tag == tag:
            return self
        for c in self.children:
            r = c.find(tag)
            if r is not None:
                return r
        return None

    def walk(self, tag):
        if self.tag == tag:
            yield self
        for c in self.children:
            yield from c.walk(tag)


class _Parser(HTMLParser):
    def __init__(self):
        super().__init__(convert_charrefs=True)
        self.root = Node("#root", [])
        self.stack = [self.root]

    def handle_starttag(self, tag, attrs):
        n = Node(tag, attrs)
        self.stack[-1].children.append(n)
        if tag not in VOID:
            self.stack.append(n)

    def handle_startendtag(self, tag, attrs):
        self.stack[-1].children.append(Node(tag, attrs))

    def handle_endtag(self, tag):
        for i in range(len(self.stack) - 1, 0, -1):
            if self.stack[i].tag == tag:
                del self.stack[i:]
                return

    def handle_data(self, data):
        self.stack[-1].text.append(data)


def _parse_css(text):
    """Tiny CSS subset: {selector: {prop: value}} for class/tag selectors,
    plus <style> text. Only display/flex-direction/gap/padding matter here."""
    rules = {}
    for sel, body in re.findall(r"([^{}]+)\{([^{}]*)\}", text or ""):
        props = {}
        for decl in body.split(";"):
            if ":" in decl:
                k, v = decl.split(":", 1)
                props[k.strip().lower()] = v.strip().lower()
        for s in sel.split(","):
            s = s.strip()
            if s:
                rules[s] = {**rules.get(s, {}), **props}
    return rules


def _px(v):
    m = re.search(r"(-?\d+)", v or "")
    return int(m.group(1)) if m else None


def _fuss_str(s):
    return '"' + (s or "").replace("\\", "\\\\").replace('"', '\\"') \
        .replace("\n", " ").replace("\r", " ") + '"'


# ------------------------------------------------- tiny JS subset -> Fuss
# Phase 4: simple handlers actually translate. Supported statements:
# var/let/const decls, NAME =/+=/-=/++/--, getElementById(...).textContent/
# .value = expr, console.log(expr). Expressions: literals, known variables,
# + - * / % with parens, String(x), getElementById reads (.value/.textContent).
# Function declarations, addEventListener("click", ...) on a widget, and
# window.onload / DOMContentLoaded bodies. Everything else is a gap
# (web.js_untranslated per statement) — never a silent mistranslation.

def _js_split_stmts(body):
    out, cur, q, esc, paren, brace = [], "", None, False, 0, 0
    for ch in body or "":
        if q:
            cur += ch
            if esc:
                esc = False
            elif ch == "\\":
                esc = True
            elif ch == q:
                q = None
            continue
        if ch in "\"'":
            q = ch
            cur += ch
            continue
        if ch == "(":
            paren += 1
        elif ch == ")":
            paren -= 1
        elif ch == "{":
            brace += 1
        elif ch == "}":
            brace -= 1
        if ch == ";" and paren == 0 and brace == 0:
            if cur.strip():
                out.append(cur.strip())
            cur = ""
            continue
        cur += ch
    if cur.strip():
        out.append(cur.strip())
    return out


def _js_brace_body(text, open_idx):
    depth, q, esc = 0, None, False
    for i in range(open_idx, len(text)):
        ch = text[i]
        if q:
            if esc:
                esc = False
            elif ch == "\\":
                esc = True
            elif ch == q:
                q = None
            continue
        if ch in "\"'":
            q = ch
        elif ch == "{":
            depth += 1
        elif ch == "}":
            depth -= 1
            if depth == 0:
                return text[open_idx + 1:i], i + 1
    return None, len(text)


def parse_js(texts, gaps):
    """JS sources -> {funcs, by_click, onload, globals} of raw statements."""
    funcs, by_click, onload, globals_ = {}, {}, [], []
    for text in texts:
        text = re.sub(r"/\*.*?\*/", "", text or "", flags=re.S)
        text = re.sub(r"//[^\n]*", "", text)
        spans = []

        def take(m, store):
            body, end = _js_brace_body(text, m.end() - 1)
            if body is None:
                gaps["web.js_untranslated"] = gaps.get("web.js_untranslated", 0) + 1
                return
            tail = re.match(r"\s*\)\s*;", text[end:])   # addEventListener(...) close
            if tail:
                end += tail.end()
            spans.append((m.start(), end))
            store(_js_split_stmts(body))

        for m in re.finditer(r"function\s+([A-Za-z_$][\w$]*)\s*\(([^)]*)\)\s*\{", text):
            name, params = m.group(1), m.group(2).strip()
            def store(stmts, name=name, params=params):
                if params:
                    gaps["web.js_untranslated"] = \
                        gaps.get("web.js_untranslated", 0) + len(stmts)
                    funcs[name] = None
                else:
                    funcs[name] = stmts
            take(m, store)
        for m in re.finditer(
                r"(?:document\s*\.\s*)?getElementById\(\s*[\"']([^\"']+)[\"']\s*\)\s*\.\s*"
                r"addEventListener\(\s*[\"']click[\"']\s*,\s*function\s*\([^)]*\)\s*\{",
                text):
            take(m, lambda stmts, eid=m.group(1): by_click.__setitem__(eid, stmts))
        for m in re.finditer(
                r"(?:window\s*\.\s*)?onload\s*=\s*function\s*\([^)]*\)\s*\{", text):
            take(m, lambda stmts: onload.extend(stmts))
        for m in re.finditer(
                r"addEventListener\(\s*[\"']DOMContentLoaded[\"']\s*,\s*"
                r"function\s*\([^)]*\)\s*\{", text):
            take(m, lambda stmts: onload.extend(stmts))
        rest, pos = [], 0
        for s0, e0 in sorted(spans):
            if s0 < pos:
                continue
            rest.append(text[pos:s0])
            pos = e0
        rest.append(text[pos:])
        globals_.extend(_js_split_stmts("".join(rest)))
    return {"funcs": funcs, "by_click": by_click,
            "onload": onload, "globals": globals_}


def _js_tokens(e):
    toks, i = [], 0
    while i < len(e):
        c = e[i]
        if c.isspace():
            i += 1
            continue
        if c in "\"'":
            j, buf = i + 1, ""
            while j < len(e) and e[j] != c:
                if e[j] == "\\" and j + 1 < len(e):
                    esc = e[j + 1]
                    buf += {"n": "\n", "t": "\t", "r": "\r"}.get(esc, esc)
                    j += 2
                else:
                    buf += e[j]
                    j += 1
            if j >= len(e):
                return None
            toks.append(("str", buf))
            i = j + 1
            continue
        if c.isdigit() or (c == "." and i + 1 < len(e) and e[i + 1].isdigit()):
            j = i
            while j < len(e) and (e[j].isdigit() or e[j] == "."):
                j += 1
            toks.append(("num", e[i:j]))
            i = j
            continue
        if c.isalpha() or c in "_$":
            j = i
            while j < len(e) and (e[j].isalnum() or e[j] in "_$"):
                j += 1
            toks.append(("id", e[i:j]))
            i = j
            continue
        if c in "+-*/%()":
            toks.append(("op", c))
            i += 1
            continue
        return None
    return toks


class _JsTr:
    def __init__(self, idmap, gaps):
        self.idmap = idmap        # dom id -> (fuss var, kind)
        self.gaps = gaps
        self.vars = set()

    def prescan(self, stmt_lists):
        for stmts in stmt_lists:
            for s in stmts:
                m = re.match(r"(?:(?:var|let|const)\s+)?([A-Za-z_$][\w$]*)\s*"
                             r"(?:\+\+|--|\+=|-=|=(?!=))", s.strip())
                if m:
                    self.vars.add(m.group(1))

    def gap(self):
        self.gaps["web.js_untranslated"] = self.gaps.get("web.js_untranslated", 0) + 1

    def expr(self, e):
        subs = []

        def sub(m):
            ent = self.idmap.get(m.group(2))
            if ent is None:
                return m.group(0)
            var, kind = ent
            fn = "aw_value" if kind == "value" else "aw_get_text"
            subs.append(f"({fn}({var}))")
            return f" __aw{subs.__len__() - 1} "

        e2 = re.sub(r"document\.getElementById\(\s*(['\"])(.*?)\1\)\s*\.\s*"
                    r"(?:textContent|innerText|innerHTML|value)", sub, e.strip())
        toks = _js_tokens(e2)
        if toks is None:
            return None
        out, i = [], 0
        while i < len(toks):
            kind, val = toks[i]
            if kind == "id" and val == "String" and i + 1 < len(toks) \
                    and toks[i + 1] == ("op", "("):
                depth = 1
                i += 2
                inner = []
                while i < len(toks) and depth:
                    if toks[i] == ("op", "("):
                        depth += 1
                    elif toks[i] == ("op", ")"):
                        depth -= 1
                        if depth == 0:
                            break
                    inner.append(toks[i])
                    i += 1
                sub_tr = self._from_tokens(inner, subs)
                if sub_tr is None:
                    return None
                out.append(sub_tr)
            else:
                one = self._one_token(kind, val, subs)
                if one is None:
                    return None
                out.append(one)
            i += 1
        return " ".join(out) if out else None

    def _one_token(self, kind, val, subs):
        if kind == "str":
            return _fuss_str(val)
        if kind == "num":
            return val
        if kind == "op":
            return val
        if val == "true":
            return "1"
        if val == "false":
            return "0"
        if val.startswith("__aw") and val[5:].isdigit() \
                and int(val[5:]) < len(subs):
            return subs[int(val[5:])]
        if val in self.vars:
            return val
        return None

    def _from_tokens(self, toks, subs):
        out = []
        for kind, val in toks:
            one = self._one_token(kind, val, subs)
            if one is None:
                return None
            out.append(one)
        return " ".join(out) if out else None

    def stmt(self, s):
        s = s.strip()
        m = re.match(r"^(?:var|let|const)\s+([A-Za-z_$][\w$]*)\s*=\s*(.+)$", s, re.S)
        if m:
            self.vars.add(m.group(1))
            e = self.expr(m.group(2))
            return [f"{m.group(1)} = {e}"] if e else None
        m = re.match(r"^document\.getElementById\(\s*(['\"])(.*?)\1\)\s*\.\s*"
                     r"(?:textContent|innerText|innerHTML|value)\s*=\s*(.+)$", s, re.S)
        if m:
            ent = self.idmap.get(m.group(2))
            e = self.expr(m.group(3)) if ent else None
            if ent and e:
                var, kind = ent
                fn = "aw_set" if kind == "value" else "aw_text"
                return [f"{fn}({var}, {e})"]
            return None
        m = re.match(r"^([A-Za-z_$][\w$]*)\s*(\+\+|--)$", s)
        if m:
            self.vars.add(m.group(1))
            op = "+" if m.group(2) == "++" else "-"
            return [f"{m.group(1)} = {m.group(1)} {op} 1"]
        m = re.match(r"^([A-Za-z_$][\w$]*)\s*(\+=|-=)\s*(.+)$", s, re.S)
        if m:
            self.vars.add(m.group(1))
            e = self.expr(m.group(3))
            if e:
                op = "+" if m.group(2) == "+=" else "-"
                return [f"{m.group(1)} = {m.group(1)} {op} ({e})"]
            return None
        m = re.match(r"^console\.log\((.+)\)$", s, re.S)
        if m:
            e = self.expr(m.group(1))
            return [f"print({e})"] if e else None
        m = re.match(r"^([A-Za-z_$][\w$]*)\s*=\s*(.+)$", s, re.S)
        if m:
            self.vars.add(m.group(1))
            e = self.expr(m.group(2))
            return [f"{m.group(1)} = {e}"] if e else None
        return None

    def block(self, stmts):
        lines = []
        for s in stmts:
            t = self.stmt(s)
            if t is None:
                self.gap()
            else:
                lines += t
        return lines


class _Emit:
    def __init__(self, css_rules, gaps):
        self.css = css_rules
        self.gaps = gaps
        self.lines = []
        self.n = 0
        self.handlers = []          # (node_var, onclick source)
        self.used_ids = set()
        self.idmap = {}             # DOM id -> (fuss var, kind) for JS bridge

    def reg(self, node, var, kind):
        dom_id = node.attrs.get("id")
        if dom_id:
            self.idmap[dom_id] = (var, kind)

    def gap(self, key, n=1):
        self.gaps[key] = self.gaps.get(key, 0) + n

    def var(self):
        self.n += 1
        return f"n{self.n}"

    def wid(self, raw, fallback="w"):
        base = re.sub(r"[^A-Za-z0-9_]", "_", raw or "").strip("_") or fallback
        base = base[:24]
        wid, k = base, 0
        while wid in self.used_ids:
            k += 1
            wid = f"{base}_{k}"
        self.used_ids.add(wid)
        return wid

    def style_of(self, node):
        st = {}
        st.update(self.css.get(node.tag, {}))
        for cls in (node.attrs.get("class") or "").split():
            st.update(self.css.get("." + cls, {}))
        st.update(_parse_css("x{" + (node.attrs.get("style") or "") + "}")
                  .get("x", {}) if node.attrs.get("style") else {})
        return st

    def add(self, parent, var, indent="    "):
        if parent:
            self.lines.append(f"{indent}aw_add({parent}, {var})")

    # -- recursive emit; returns the node var (or None for skipped) --
    def emit(self, node, parent):
        st = self.style_of(node)
        if st.get("display") == "none":
            return None
        tag = node.tag
        onclick = node.attrs.get("onclick")

        if tag == "script":
            return None   # collected + translated-or-gapped in convert_file
        if tag in ("style", "link", "meta", "head", "br"):
            return None
        if tag == "title":
            return None

        if tag in PLACEHOLDER_TAGS and PLACEHOLDER_TAGS[tag]:
            self.gap(PLACEHOLDER_TAGS[tag])
            v = self.var()
            self.lines.append(f"{v} = aw_image({_fuss_str('[' + tag + ']')})")
            self.add(parent, v)
            return v

        if tag == "button" or (tag == "input" and
                               (node.attrs.get("type") or "").lower()
                               in ("submit", "button")):
            label = node.all_text() or node.attrs.get("value") or "Button"
            cls = node.attrs.get("class") or ""
            kind = 3 if re.search(r"danger|delete|red", cls) else \
                2 if re.search(r"plain|ghost|link", cls) else \
                1 if re.search(r"secondary|tonal|light", cls) else 0
            v = self.var()
            self.lines.append(
                f'{v} = aw_button({_fuss_str(self.wid(node.attrs.get("id"), "btn"))}, '
                f'{_fuss_str(label)}, {kind})')
            self.add(parent, v)
            self.reg(node, v, "text")
            if onclick:
                self.handlers.append((v, onclick))
            return v

        if tag == "input":
            typ = (node.attrs.get("type") or "text").lower()
            v = self.var()
            wid = _fuss_str(self.wid(node.attrs.get("id"), "in"))
            if typ == "checkbox":
                lbl = node.attrs.get("aria-label") or node.attrs.get("value") or ""
                self.lines.append(
                    f"{v} = aw_check({wid}, {1 if 'checked' in node.attrs else 0}, "
                    f"{_fuss_str(lbl)})")
            elif typ == "radio":
                self.lines.append(
                    f"{v} = aw_chip({wid}, {_fuss_str(node.attrs.get('value') or 'on')}, 0)")
            elif typ == "range":
                lo = _px(node.attrs.get("min")) or 0
                hi = _px(node.attrs.get("max")) or 100
                val = _px(node.attrs.get("value"))
                self.lines.append(
                    f"{v} = aw_slider({wid}, {lo}, {hi}, "
                    f"{lo if val is None else max(lo, min(hi, val))})")
            else:
                init = node.attrs.get("value") or node.attrs.get("placeholder") or ""
                self.lines.append(f"{v} = aw_textfield({wid}, {_fuss_str(init)})")
            self.add(parent, v)
            self.reg(node, v, "value" if typ in ("checkbox", "radio", "range") else "field")
            return v

        if tag == "textarea":
            v = self.var()
            self.lines.append(
                f"{v} = aw_textfield({_fuss_str(self.wid(node.attrs.get('id'), 'ta'))}, "
                f"{_fuss_str(node.all_text())})")
            self.add(parent, v)
            self.reg(node, v, "field")
            return v

        if tag == "select":
            opts = [o.all_text() for o in node.children if o.tag == "option"]
            v = self.var()
            items = ", ".join(_fuss_str(o) for o in opts) or '""'
            self.lines.append(
                f"{v} = aw_list({_fuss_str(self.wid(node.attrs.get('id'), 'sel'))}, "
                f"[{items}], 0)")
            self.add(parent, v)
            self.reg(node, v, "value")
            return v

        if tag == "img":
            v = self.var()
            cap = node.attrs.get("alt") or os.path.basename(
                node.attrs.get("src") or "image")
            self.lines.append(f"{v} = aw_image({_fuss_str(cap)})")
            self.add(parent, v)
            return v

        if tag == "hr":
            v = self.var()
            self.lines.append(f"{v} = aw_sep()")
            self.add(parent, v)
            return v

        if tag == "progress":
            v = self.var()
            mx = _px(node.attrs.get("max")) or 100
            val = _px(node.attrs.get("value")) or 0
            pct = int(100 * val / mx) if mx else 0
            self.lines.append(
                f"{v} = aw_progress({_fuss_str(node.attrs.get('aria-label') or '')}, "
                f"{max(0, min(100, pct))})")
            self.add(parent, v)
            self.reg(node, v, "value")
            return v

        if tag in TEXT_TAGS:
            text = node.all_text()
            href = node.attrs.get("href") or ""
            if tag == "a" and href and text:
                text = f"{text} <{href}>"
            if text:
                v = self.var()
                if tag in ("h1", "h2"):
                    self.lines.append(f"{v} = aw_title({_fuss_str(text)})")
                elif tag in ("h3", "h4", "h5", "h6"):
                    self.lines.append(f"{v} = aw_section({_fuss_str(text)})")
                else:
                    self.lines.append(f"{v} = aw_label({_fuss_str(text)})")
                self.add(parent, v)
                self.reg(node, v, "text")
                # widget children inside a label (rare) still emit
                for c in node.children:
                    if c.tag in ("input", "button", "select", "textarea"):
                        self.emit(c, parent)
                return v
            # empty text tag: fall through to children handling

        if tag in CONTAINER_TAGS or tag not in TEXT_TAGS:
            if tag == "form":
                self.gap("web.form")
            if tag not in CONTAINER_TAGS and tag not in TEXT_TAGS:
                self.gap("web.unknown_element")
            cls = node.attrs.get("class") or ""
            is_row = st.get("display") == "flex" and \
                st.get("flex-direction", "row") != "column"
            v = self.var()
            if re.search(r"\bcard\b", cls):
                self.lines.append(f"{v} = aw_card()")
            elif is_row:
                self.lines.append(f"{v} = aw_row()")
            elif tag == "body":
                self.lines.append(f"{v} = aw_col()")
            else:
                self.lines.append(f"{v} = aw_col()")
            gap = _px(st.get("gap"))
            if gap is not None:
                self.lines.append(f"aw_gap({v}, {gap})")
            pad = _px(st.get("padding"))
            if pad is not None:
                self.lines.append(f"aw_pad({v}, {pad})")
            self.add(parent, v)
            for c in node.children:
                self.emit(c, v)
            return v
        return None


def convert_file(html_path):
    """HTML file -> (fuss_text, gaps, notes)."""
    with open(html_path, encoding="utf-8", errors="ignore") as f:
        html = f.read()
    p = _Parser()
    p.feed(html)
    root = p.root
    gaps, notes = {}, []

    # CSS: <style> blocks + linked stylesheets that exist next to the page
    css_texts = []
    for s in root.walk("style"):
        css_texts.append("".join(s.text))
    base = os.path.dirname(os.path.abspath(html_path))
    for link in root.walk("link"):
        href = link.attrs.get("href") or ""
        if (link.attrs.get("rel") or "") == "stylesheet" and href and \
                "://" not in href:
            cand = os.path.join(base, href)
            if os.path.isfile(cand):
                with open(cand, encoding="utf-8", errors="ignore") as f:
                    css_texts.append(f.read())
            else:
                gaps["web.external_css"] = gaps.get("web.external_css", 0) + 1
    css = _parse_css("\n".join(css_texts))

    title_node = root.find("title")
    title = title_node.all_text() if title_node else ""
    body = root.find("body") or root.find("html") or root

    # JS: inline bodies + linked files that exist next to the page
    js_texts = []
    seen_src = set()
    for s in root.walk("script"):
        src = s.attrs.get("src") or ""
        if src and "://" not in src:
            cand = os.path.join(base, src)
            if os.path.isfile(cand):
                if os.path.abspath(cand) in seen_src:
                    continue
                seen_src.add(os.path.abspath(cand))
                with open(cand, encoding="utf-8", errors="ignore") as f:
                    js_texts.append(f.read())
            else:
                gaps["web.script"] = gaps.get("web.script", 0) + 1
        elif src:
            gaps["web.script"] = gaps.get("web.script", 0) + 1
        else:
            js_texts.append("".join(s.text))
    js = parse_js(js_texts, gaps) if js_texts else \
        {"funcs": {}, "by_click": {}, "onload": [], "globals": []}

    em = _Emit(css, gaps)
    em.lines.append("root = aw_scrolly()")
    em.lines.append("aw_pad(root, 12)")
    em.lines.append("aw_gap(root, 8)")
    em.emit(body, "root")
    if title and not list(root.walk("h1")):
        em.lines.insert(3, f"aw_add(root, aw_title({_fuss_str(title)}))")

    # translate the JS subset against the emitted widgets
    tr = _JsTr(em.idmap, gaps)
    tr.prescan([js["globals"], js["onload"]] + list(js["funcs"].values()) +
               list(js["by_click"].values()))
    startup = tr.block(js["globals"]) + tr.block(js["onload"])
    handler_blocks = []    # (fuss var, [lines] or None, label)
    for var, onclick in em.handlers:
        m = re.match(r"^\s*([A-Za-z_$][\w$]*)\s*\(\s*\)\s*;?\s*$", onclick or "")
        body_lines = None
        if m and js["funcs"].get(m.group(1)) is not None:
            body_lines = tr.block(js["funcs"][m.group(1)])
        if body_lines is None:
            gaps["web.inline_handler"] = gaps.get("web.inline_handler", 0) + 1
            handler_blocks.append((var, None, onclick))
        else:
            handler_blocks.append((var, body_lines, m.group(1) + "()"))
    for elem_id, stmts in js["by_click"].items():
        ent = em.idmap.get(elem_id)
        if ent:
            handler_blocks.append((ent[0], tr.block(stmts), f"click#{elem_id}"))
        else:
            gaps["web.js_untranslated"] = gaps.get("web.js_untranslated", 0) + len(stmts)

    out = [f"# electron2fuss-lite conversion of {os.path.basename(html_path)}",
           "# Layout + widgets became a native AW tree; simple JS handlers",
           "# were translated (web.js_untranslated gaps = statements that",
           "# were not). The package-webview route instead keeps the",
           "# original page running unchanged in Husser.", ""]
    out += em.lines
    if startup:
        out += ["", "# translated top-level/onload JS"] + startup
    out += ["", "running = true", "none = 0 - 1", "while running {"]
    for var, lines, label in handler_blocks:
        if lines is None:
            out.append(f"    if aw_clicked({var}) {{ }}  # onclick: {label}")
        else:
            out.append(f"    if aw_clicked({var}) {{  # {label}")
            out += [f"        {ln}" for ln in lines]
            out.append("    }")
    out += ["    aw_show(root)",
            "    fb_present()",
            "    k = poll_key()",
            "    while k != none {",
            "        if k == 27 or k == 113 or k == 81 { running = false }",
            "        k = poll_key()",
            "    }",
            "    sleep_ms(16)",
            "}",
            ""]
    n_tr = sum(1 for _, lines, _ in handler_blocks if lines is not None)
    if handler_blocks:
        notes.append(f"{n_tr} JS handler(s) translated, "
                     f"{len(handler_blocks) - n_tr} kept as comments")
    return "\n".join(out), gaps, notes


def stub_prelude(fuss_text):
    """Host-fussc stubs for the kernel builtins the generated code calls,
    at the arities it calls them with (verify like Porter's other GUI
    conversions)."""
    code = "\n".join(ln.split("#", 1)[0] for ln in fuss_text.splitlines())
    arity = {}
    for name, args in re.findall(r"([A-Za-z_][A-Za-z0-9_]*)\s*\(([^()]*)\)", code):
        if name in ("if", "while", "for", "fn"):
            continue
        n = 0 if not args.strip() else args.count(",") + 1
        arity[name] = max(arity.get(name, 0), n)
    lines = []
    for name in sorted(arity):
        params = ", ".join(f"a{i}" for i in range(arity[name]))
        lines.append(f"fn {name}({params}) {{ ret 0 }}")
    return "\n".join(lines) + ("\n" if lines else "")


# ---------------------------------------------------------------- webview

def webview_main(entry_name):
    """MAIN.FAS for the package-webview route: host the bundled page in
    Husser via the aw_webview node (local assets only — see docs/webapps.md)."""
    return (
        "# Generated by Porter (package-webview): the original HTML/CSS/JS\n"
        "# runs unchanged in the Husser renderer (aw_webview). Local assets\n"
        "# only: http(s) fetch/navigation from the page is refused.\n"
        "root = aw_col()\n"
        f'wv = aw_webview("wv", {_fuss_str(entry_name)})\n'
        "aw_weight(wv, 1)\n"
        "aw_add(root, wv)\n"
        "\n"
        "running = true\n"
        "none = 0 - 1\n"
        "while running {\n"
        "    aw_show(root)\n"
        "    fb_present()\n"
        "    k = poll_key()\n"
        "    while k != none {\n"
        "        if k == 27 or k == 113 or k == 81 { running = false }\n"
        "        k = poll_key()\n"
        "    }\n"
        "    sleep_ms(16)\n"
        "}\n"
    )


def _83(name, taken):
    """Mangle a filename to a flat 8.3 .adp name; returns (new, changed)."""
    stem, _, ext = os.path.basename(name).partition(".")
    # keep the LAST extension when the stem itself contains dots
    if "." in os.path.basename(name):
        stem, ext = name.rsplit(".", 1)[0].rsplit(".", 1)[-1], \
            name.rsplit(".", 1)[1]
        stem = os.path.basename(name)[: -(len(ext) + 1)]
    stem = re.sub(r"[^A-Za-z0-9_]", "_", stem).upper() or "FILE"
    ext = re.sub(r"[^A-Za-z0-9_]", "", ext).upper()[:3]
    cand = f"{stem[:8]}.{ext}" if ext else stem[:8]
    if cand in taken:
        for k in range(1, 100):
            s = f"{stem[:6]}{k}"
            c2 = f"{s}.{ext}" if ext else s
            if c2 not in taken:
                cand = c2
                break
    taken.add(cand)
    return cand, cand != os.path.basename(name).upper()


def stage_webview_app(src_dir, entry_html, outdir):
    """Copy a web app tree flat into outdir with 8.3 names, rewriting
    src/href/url() references in the HTML/CSS/JS text files to match.
    Returns (entry_name_in_outdir, gaps, notes)."""
    skip_dirs = {".git", "node_modules", "__pycache__"}
    files = []
    for dirpath, dirnames, filenames in os.walk(src_dir):
        dirnames[:] = [d for d in dirnames if d not in skip_dirs]
        for fn in sorted(filenames):
            files.append(os.path.join(dirpath, fn))
    taken = set()
    mapping = {}   # original relpath + basename -> staged name
    gaps, notes = {}, []
    BIG = 4 << 20
    staged = []
    for p in files:
        rel = os.path.relpath(p, src_dir).replace(os.sep, "/")
        if os.path.getsize(p) > BIG:
            gaps["web.asset_too_large"] = gaps.get("web.asset_too_large", 0) + 1
            notes.append(f"skipped (over 4 MiB): {rel}")
            continue
        new, changed = _83(os.path.basename(p), taken)
        mapping[rel] = new
        mapping[os.path.basename(p)] = new
        staged.append((p, new, changed, rel))
        if changed:
            notes.append(f"renamed for 8.3 packaging: {rel} -> {new}")
    entry_rel = os.path.relpath(entry_html, src_dir).replace(os.sep, "/")
    entry_name = mapping.get(entry_rel) or mapping.get(
        os.path.basename(entry_html), "INDEX.HTM")

    os.makedirs(outdir, exist_ok=True)
    text_exts = {".htm", ".html", ".css", ".js", ".json", ".txt", ".svg"}
    for p, new, changed, rel in staged:
        if os.path.splitext(p)[1].lower() in text_exts:
            with open(p, encoding="utf-8", errors="ignore") as f:
                body = f.read()
            def repl(m):
                ref = m.group(2)
                key = ref.split("?", 1)[0].split("#", 1)[0].lstrip("./")
                hit = mapping.get(key) or mapping.get(os.path.basename(key))
                return f"{m.group(1)}{hit}{m.group(3)}" if hit else m.group(0)
            body = re.sub(r"((?:src|href)\s*=\s*[\"'])"
                          r"([^\"']+)([\"'])", repl, body)
            body = re.sub(r"(url\(\s*[\"']?)([^)'\"]+)([\"']?\s*\))", repl, body)
            with open(os.path.join(outdir, new), "w", encoding="utf-8") as f:
                f.write(body)
        else:
            import shutil
            shutil.copyfile(p, os.path.join(outdir, new))
    pkg = os.path.join(src_dir, "package.json")
    if os.path.isfile(pkg):
        gaps["web.node_main"] = 1
        notes.append("package.json present: an Electron main process "
                     "(ipcMain/BrowserWindow) does not convert — rewrite "
                     "it in Fuss; the renderer is packaged as-is")
        if os.path.join(outdir, "PACKAGE.JSO") in \
                [os.path.join(outdir, n) for n in os.listdir(outdir)]:
            pass
        if os.path.isfile(os.path.join(outdir, "PACKAGE.JSO")):
            os.remove(os.path.join(outdir, "PACKAGE.JSO"))
    return entry_name, gaps, notes
