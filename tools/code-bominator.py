#!/usr/bin/env python3
"""code-bominator - turn code into code: transpile a Python subset to Fuss.

    python3 tools/code-bominator.py app.py [-o app.FAS] [--strict]

Supported (the useful everyday core):
  * assignments, augmented assignments, annotated assignments
  * if/elif/else, while, for x in range(...)/list/name, break, continue
  * def (plain args; defaults are dropped with a warning), return
  * expressions: arithmetic (+ - * / // %), comparisons (incl. chained),
    and/or/not, calls, subscripts, list/tuple literals, f-strings,
    method calls .append()/.pop() (mapped to Fuss push/pop)
  * builtins: print (as a statement), len, str, int/float (-> num),
    bool, range, input
Unsupported constructs (classes, with/try, dicts, slices, comprehensions,
attribute access, starred args, ...) become a comment in the output plus
a warning on stderr - never silent wrong code. --strict exits non-zero
if anything was unsupported.

Fuss semantics differ in one classic spot, flagged with a WARN comment:
a module-global scalar assigned inside a fn is a local shadow in Fuss,
so transpiled functions that assign globals will not update the outer
variable (mutating a list/dict/array still works, exactly like Python).
"""
import argparse
import ast
import os
import sys

FUSS_KW = {"fn", "while", "for", "in", "if", "else", "ret", "print", "and",
           "or", "not", "true", "false", "struct", "import", "break", "continue"}

def esc_str(s):
    out = []
    for ch in s:
        if ch == "\\":
            out.append("\\\\")
        elif ch == '"':
            out.append('\\"')
        elif ch == "\n":
            out.append("\\n")
        elif ch == "\t":
            out.append("\\t")
        elif 32 <= ord(ch) <= 126:
            out.append(ch)
        else:
            out.append("?")
    return '"' + "".join(out) + '"'

def ident(name):
    if name in FUSS_KW:
        return name + "_v"
    return name

class Bominator:
    def __init__(self):
        self.warns = []
        self.globals = set()      # top-level assigned names
        self.fn_depth = 0         # >0 inside a def
        self.fn_locals = set()    # params + names already assigned in current fn

    def warn(self, node, what):
        line = getattr(node, "lineno", "?")
        self.warns.append(f"line {line}: unsupported {what}")

    # ---------------- expressions ----------------
    def expr(self, n):
        m = getattr(self, "x_" + type(n).__name__, None)
        if m:
            return m(n)
        self.warn(n, type(n).__name__)
        return "0"

    def x_Constant(self, n):
        v = n.value
        if v is True:
            return "true"
        if v is False:
            return "false"
        if v is None:
            return "0"
        if isinstance(v, str):
            return esc_str(v)
        if isinstance(v, (int, float)):
            return repr(v)
        self.warn(n, "constant")
        return "0"

    def x_Name(self, n):
        return ident(n.id)

    def x_BinOp(self, n):
        op = {ast.Add: "+", ast.Sub: "-", ast.Mult: "*", ast.Div: "/",
              ast.Mod: "%", ast.FloorDiv: "//", ast.Pow: "**"}.get(type(n.op))
        if op is None:
            self.warn(n, "operator " + type(n.op).__name__)
            return "0"
        a = self.expr(n.left)
        b = self.expr(n.right)
        if op == "//":
            return f"floor({a} / {b})"
        if op == "**":
            return f"pow({a}, {b})"
        return f"({a} {op} {b})"

    def x_UnaryOp(self, n):
        if isinstance(n.op, ast.USub):
            return f"(0 - {self.expr(n.operand)})"
        if isinstance(n.op, ast.Not):
            return f"(not {self.expr(n.operand)})"
        if isinstance(n.op, ast.UAdd):
            return self.expr(n.operand)
        self.warn(n, "unary op")
        return "0"

    def x_BoolOp(self, n):
        word = "and" if isinstance(n.op, ast.And) else "or"
        return "(" + f" {word} ".join(self.expr(v) for v in n.values) + ")"

    CMP = {ast.Eq: "==", ast.NotEq: "!=", ast.Lt: "<", ast.LtE: "<=",
           ast.Gt: ">", ast.GtE: ">="}
    def x_Compare(self, n):
        parts = []
        left = self.expr(n.left)
        for op, comp in zip(n.ops, n.comparators):
            sym = self.CMP.get(type(op))
            if sym is None:
                self.warn(n, "comparison " + type(op).__name__)
                return "0"
            right = self.expr(comp)
            parts.append(f"({left} {sym} {right})")
            left = right
        return "(" + " and ".join(parts) + ")"

    def x_Call(self, n):
        if any(isinstance(a, ast.Starred) for a in n.args) or n.keywords:
            self.warn(n, "call with *args/**kwargs")
            return "0"
        args = [self.expr(a) for a in n.args]
        f = n.func
        if isinstance(f, ast.Name):
            name = f.id
            if name == "print":
                return "print(" + ", ".join(args) + ")"
            if name in ("str",):
                return f"str({', '.join(args)})"
            if name in ("int", "float"):
                return f"num({', '.join(args)})" if args else "0"
            if name == "bool":
                return f"bool({', '.join(args)})" if args else "false"
            if name == "range":
                # Fuss range(start, stop) takes exactly 2 args
                if len(args) == 1:
                    return f"range(0, {args[0]})"
                if len(args) == 2:
                    return f"range({args[0]}, {args[1]})"
                if len(args) >= 3:
                    self.warn(n, "range() step (dropped; using start..stop)")
                    return f"range({args[0]}, {args[1]})"
                return "range(0, 0)"
            if name == "input":
                if args:
                    self.warn(n, "input(prompt) prompt dropped")
                return "input()"
            return f"{ident(name)}({', '.join(args)})"
        if isinstance(f, ast.Attribute):
            obj = self.expr(f.value)
            if f.attr == "append" and len(args) == 1:
                return f"push({obj}, {args[0]})"
            if f.attr == "pop" and not args:
                return f"pop({obj})"
            self.warn(n, f"method call .{f.attr}()")
            return "0"
        self.warn(n, "call of non-name")
        return "0"

    def x_Subscript(self, n):
        if isinstance(n.slice, ast.Slice):
            self.warn(n, "slice")
            return "0"
        return f"{self.expr(n.value)}[{self.expr(n.slice)}]"

    def x_List(self, n):
        return "[" + ", ".join(self.expr(e) for e in n.elts) + "]"

    x_Tuple = x_List

    def x_JoinedStr(self, n):
        parts = []
        for v in n.values:
            if isinstance(v, ast.Constant):
                parts.append(esc_str(str(v.value)))
            elif isinstance(v, ast.FormattedValue):
                inner = self.expr(v.value)
                parts.append(f"str({inner})" if not _is_str_const(v.value) else inner)
            else:
                self.warn(n, "f-string part")
                return "0"
        return "(" + " + ".join(parts) + ")" if parts else '""'

    def x_IfExp(self, n):
        self.warn(n, "ternary if-expression")
        return self.expr(n.body)

    def x_Attribute(self, n):
        self.warn(n, "attribute access")
        return "0"

    # ---------------- statements ----------------
    def body(self, stmts, ind, out):
        if not stmts:
            out.append("    " * ind + "# (empty)")
            return
        for s in stmts:
            self.stmt(s, ind, out)

    def stmt(self, n, ind, out):
        pad = "    " * ind
        m = getattr(self, "s_" + type(n).__name__, None)
        if m:
            m(n, ind, out)
            return
        self.warn(n, type(n).__name__)
        out.append(pad + f"# bominator: unsupported {type(n).__name__} skipped")

    def _assign_target(self, t, value_expr, ind, out, in_fn):
        pad = "    " * ind
        if isinstance(t, ast.Name):
            name = ident(t.id)
            out.append(f"{pad}{name} = {value_expr}")
            if in_fn and t.id in self.globals and t.id not in self.fn_locals:
                out.append(pad + f"# bominator WARN: '{t.id}' is module-global; "
                                 "in Fuss this shadows it locally (mutate a list instead)")
            if in_fn:
                self.fn_locals.add(t.id)
        elif isinstance(t, ast.Subscript):
            out.append(f"{pad}{self.expr(t.value)}[{self.expr(t.slice)}] = {value_expr}")
        elif isinstance(t, (ast.Tuple, ast.List)):
            self.warn(t, "tuple unpacking")
            out.append(pad + "# bominator: tuple unpacking skipped")
        else:
            self.warn(t, "assignment target " + type(t).__name__)
            out.append(pad + "# bominator: unsupported assignment skipped")

    def s_Assign(self, n, ind, out):
        val = self.expr(n.value)
        for t in n.targets:
            self._assign_target(t, val, ind, out, in_fn=self.fn_depth > 0)

    def s_AnnAssign(self, n, ind, out):
        if n.value is not None:
            self._assign_target(n.target, self.expr(n.value), ind, out, in_fn=self.fn_depth > 0)

    def s_AugAssign(self, n, ind, out):
        pad = "    " * ind
        op = {ast.Add: "+", ast.Sub: "-", ast.Mult: "*", ast.Div: "/",
              ast.Mod: "%"}.get(type(n.op))
        rhs = self.expr(n.value)
        if op is None:
            self.warn(n, "augmented operator")
            out.append(pad + "# bominator: unsupported augmented assignment skipped")
            return
        if isinstance(n.target, ast.Name):
            out.append(f"{pad}{ident(n.target.id)} = {ident(n.target.id)} {op} {rhs}")
            if self.fn_depth > 0 and n.target.id in self.globals and n.target.id not in self.fn_locals:
                out.append(pad + f"# bominator WARN: '{n.target.id}' is module-global; "
                                 "in Fuss this shadows it locally (mutate a list instead)")
            if self.fn_depth > 0:
                self.fn_locals.add(n.target.id)
        elif isinstance(n.target, ast.Subscript):
            cur = f"{self.expr(n.target.value)}[{self.expr(n.target.slice)}]"
            out.append(f"{pad}{cur} = {cur} {op} {rhs}")
        else:
            self.warn(n, "augmented target")
            out.append(pad + "# bominator: unsupported augmented assignment skipped")

    def s_If(self, n, ind, out):
        pad = "    " * ind
        out.append(f"{pad}if {self.expr(n.test)} {{")
        self.body(n.body, ind + 1, out)
        # elif chains nest inside else
        rest = n.orelse
        while rest and len(rest) == 1 and isinstance(rest[0], ast.If):
            old = []
            self.s_If(rest[0], ind + 1, old)
            out.append(pad + "} else {")
            out.extend(old)
            out.append(pad + "}")
            return
        if rest:
            out.append(pad + "} else {")
            self.body(rest, ind + 1, out)
        out.append(pad + "}")

    def s_While(self, n, ind, out):
        pad = "    " * ind
        out.append(f"{pad}while {self.expr(n.test)} {{")
        self.body(n.body, ind + 1, out)
        out.append(pad + "}")
        if n.orelse:
            self.warn(n, "while-else")

    def s_For(self, n, ind, out):
        pad = "    " * ind
        if not isinstance(n.target, ast.Name):
            self.warn(n, "for target")
            out.append(pad + "# bominator: unsupported for target skipped")
            return
        out.append(f"{pad}for {ident(n.target.id)} in {self.expr(n.iter)} {{")
        self.body(n.body, ind + 1, out)
        out.append(pad + "}")
        if n.orelse:
            self.warn(n, "for-else")

    def s_FunctionDef(self, n, ind, out):
        pad = "    " * ind
        if n.decorator_list:
            self.warn(n, "decorators")
        a = n.args
        if a.vararg or a.kwarg or a.kwonlyargs:
            self.warn(n, "*args/**kwargs")
        if a.defaults:
            self.warn(n, "default argument values (dropped)")
        names = [ident(x.arg) for x in a.args]
        out.append(f"{pad}fn {ident(n.name)}({', '.join(names)}) {{")
        # assignments inside this fn get the Fuss-shadow warning where global
        save_locals = self.fn_locals
        self.fn_locals = {x.arg for x in a.args}
        self.fn_depth += 1
        for s in n.body:
            self.stmt(s, ind + 1, out)
        self.fn_depth -= 1
        self.fn_locals = save_locals
        out.append(pad + "}")

    s_AsyncFunctionDef = s_FunctionDef

    def s_Return(self, n, ind, out):
        pad = "    " * ind
        out.append(f"{pad}ret {self.expr(n.value) if n.value else '0'}")

    def s_Expr(self, n, ind, out):
        out.append("    " * ind + self.expr(n.value))

    def s_Break(self, n, ind, out):
        out.append("    " * ind + "break")

    def s_Continue(self, n, ind, out):
        out.append("    " * ind + "continue")

    def s_Pass(self, n, ind, out):
        out.append("    " * ind + "# pass")

    def s_Import(self, n, ind, out):
        out.append("    " * ind + "# bominator: import skipped (no Fuss equivalent)")

    s_ImportFrom = s_Import

    def s_ClassDef(self, n, ind, out):
        self.warn(n, "class definition (methods not transpiled)")
        out.append("    " * ind + f"# bominator: class {n.name} skipped")

    def module(self, tree):
        # top-level assigned names = Fuss globals (for shadow warnings)
        for s in tree.body:
            if isinstance(s, ast.Assign):
                for t in s.targets:
                    if isinstance(t, ast.Name):
                        self.globals.add(t.id)
        out = ["# transpiled by code-bominator (tools/code-bominator.py) - Python subset -> Fuss",
               "# unsupported constructs are comments marked 'bominator'.", ""]
        for s in tree.body:
            self.stmt(s, 0, out)
        return "\n".join(out) + "\n"

def _is_str_const(n):
    return isinstance(n, ast.Constant) and isinstance(n.value, str)

def transpile(src_text):
    tree = ast.parse(src_text)
    b = Bominator()
    return b.module(tree), b.warns

def main():
    ap = argparse.ArgumentParser(description="Transpile a Python subset to Fuss")
    ap.add_argument("src")
    ap.add_argument("-o", "--out")
    ap.add_argument("--strict", action="store_true")
    args = ap.parse_args()
    text = open(args.src, encoding="utf-8", errors="replace").read()
    out_text, warns = transpile(text)
    dest = args.out or (os.path.splitext(args.src)[0] + ".FAS")
    with open(dest, "w", encoding="utf-8") as f:
        f.write(out_text)
    for w in warns:
        print(f"code-bominator: WARN {w}", file=sys.stderr)
    print(f"code-bominator: {args.src} -> {dest} ({len(warns)} warnings)")
    return 3 if (args.strict and warns) else 0

if __name__ == "__main__":
    raise SystemExit(main())
