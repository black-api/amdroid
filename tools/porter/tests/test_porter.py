"""Porter pilot tests: analyzer routing, C++ pilot conversion+run, gaps."""
import contextlib
import os
import shutil
import subprocess
import sys
import tempfile
import unittest

# no /tmp: test scratch dirs live next to the tests and are cleaned up
_SCRATCH_ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), ".scratch")


@contextlib.contextmanager
def scratch_dir():
    os.makedirs(_SCRATCH_ROOT, exist_ok=True)
    td = tempfile.mkdtemp(dir=_SCRATCH_ROOT)
    try:
        yield td
    finally:
        shutil.rmtree(td, ignore_errors=True)
        try:
            os.rmdir(_SCRATCH_ROOT)
        except OSError:
            pass

HERE = os.path.dirname(os.path.abspath(__file__))
PORTER = os.path.dirname(HERE)
sys.path.insert(0, PORTER)

import analyzer          # noqa: E402
import cpp_frontend      # noqa: E402
import wrappers          # noqa: E402
import electron2fuss     # noqa: E402

MATHROUTINE = "/home/shimba/porter/fps/src/common/mathRoutine.cxx"


@unittest.skipUnless(os.path.exists(MATHROUTINE), "bzflag fps tree not present")
class TestAnalyzer(unittest.TestCase):
    def test_cpp_file_route(self):
        r = analyzer.analyze(MATHROUTINE)
        self.assertEqual(r["input_kind"], "cpp-file")
        self.assertEqual(r["routes"][0]["strategy"], "transpile-cpp-pilot")
        # "C++" in a comment must not count as operator++
        self.assertNotIn("cpp.increment", r["cpp_constructs"])

    def test_bzflag_zip_route(self):
        z = "/home/shimba/Downloads/bzflag-2.4.32.zip"
        if not os.path.exists(z):
            self.skipTest("bzflag zip not present")
        r = analyzer.analyze(z)
        self.assertEqual(r["input_kind"], "source-archive")
        self.assertGreater(r["inventory"]["cpp_file_count"], 100)


class TestCppPilot(unittest.TestCase):
    @unittest.skipUnless(os.path.exists(MATHROUTINE), "bzflag fps tree not present")
    def test_mathroutine_converts_and_runs(self):
        text, gaps, notes, unsupported = cpp_frontend.convert_file(MATHROUTINE)
        self.assertIsNotNone(text)
        self.assertEqual(unsupported, 0, f"gaps={gaps} notes={notes}")
        self.assertIn("fn bzInverseSqrt(x)", text)

        fussc = wrappers.find_fussc()
        if not fussc:
            self.skipTest("fussc not found")
        with scratch_dir() as td:
            fas = os.path.join(td, "mathRoutine.fas")
            harness = os.path.join(td, "harness.fas")
            exe = os.path.join(td, "harness")
            open(fas, "w").write(text)
            open(harness, "w").write(
                f'import "{fas}"\n'
                "print(bzInverseSqrt(4))\n"
                "print(bzInverseSqrt(0))\n")
            subprocess.run([fussc, harness, "-o", exe], check=True,
                           capture_output=True, text=True)
            out = subprocess.run([exe], check=True,
                                 capture_output=True, text=True).stdout
            # C++ reference: 1/sqrt(4)=0.5 ; guard returns 1.0E6
            self.assertEqual(out.split(), ["0.5", "1000000"])


PACK = "/home/shimba/porter/fps/src/net/Pack.cxx"


class TestPackPilot(unittest.TestCase):
    @unittest.skipUnless(os.path.exists(PACK), "bzflag fps tree not present")
    def test_pack_converts_and_roundtrips(self):
        text, gaps, notes, unsupported = cpp_frontend.convert_file(PACK)
        self.assertIsNotNone(text)
        self.assertEqual(unsupported, 0, f"gaps={gaps} notes={notes}")
        self.assertIn("pack_u16", text)
        self.assertIn("unpack_f32", text)
        # string/vector variants now convert too (Fuss 2.4 bulk helpers)
        self.assertIn("fn nboPackStdString", text)
        self.assertIn("fn nboUnpackVector", text)

        fussc = wrappers.find_fussc()
        if not fussc:
            self.skipTest("fussc not found")
        with scratch_dir() as td:
            fas = os.path.join(td, "Pack.fas")
            harness = os.path.join(td, "harness.fas")
            exe = os.path.join(td, "harness")
            with open(fas, "w") as f:
                f.write(text)
            with open(harness, "w") as f:
                f.write(
                    f'import "{fas}"\n'
                    "b = bytes(0)\n"
                    "off = nboPackUShort(b, 0, 4660)\n"
                    "off = nboPackInt(b, off, -2)\n"
                    "off = nboPackFloat(b, off, 1.5)\n"
                    "print(off, b[0], b[1])\n"
                    "r = nboUnpackUShort(b, 0)\nprint(r[0], r[1])\n"
                    "r = nboUnpackInt(b, 2)\nprint(r[0], r[1])\n"
                    "r = nboUnpackFloat(b, 6)\nprint(r[0], r[1])\n"
                    "nboSetBufferLength(3)\n"
                    "print(nboGetBufferLength(), nboGetBufferError())\n"
                    "off = nboPackVector(b, off, [1.5, 2.5, 3.5])\n"
                    "v = nboUnpackVector(b, 10)\n"
                    "print(v[0][0], v[0][2], v[1])\n"
                    "off = nboPackStdString(b, off, \"hi\")\n"
                    "s = nboUnpackStdString(b, 22)\n"
                    "print(s[0], nboStdStringPackSize(\"hi\"))\n")
            subprocess.run([fussc, harness, "-o", exe], check=True,
                           capture_output=True, text=True)
            out = subprocess.run([exe], check=True,
                                 capture_output=True, text=True).stdout
            # offsets: scalars end at 10; vector +12 -> 22; stdstring +6 -> 28
            self.assertEqual(out.splitlines(), [
                "10 18 52", "4660 2", "-2 6", "1.5 10", "3 false",
                "1.5 3.5 22", "hi 6"])


class TestSyntaxSugar(unittest.TestCase):
    """Fuss 2.4 ++/+=/method emission from the C++ frontend."""

    SNIPPET = (
        "int f(int x) { x++; x += 2; return x; }\n"
        "struct Player { int x; void move(int d); };\n"
        "int g(Player *p) { p->move(3); return p->x; }\n"
    )

    def test_emits_native_syntax_and_method_call(self):
        with scratch_dir() as td:
            src = os.path.join(td, "mc.cpp")
            with open(src, "w") as fh:
                fh.write(self.SNIPPET)
            text, gaps, notes, unsupported = cpp_frontend.convert_file(src)
            self.assertIsNotNone(text)
            self.assertIn("x++", text)
            self.assertIn("x += 2", text)
            self.assertIn("p.move(3)", text)


class TestClassFrontend(unittest.TestCase):
    SRC = (
        "struct Player { int x; void move(int d); };\n"
        "void Player::move(int d) { x += d; }\n"
        "enum Color { RED, GREEN = 5, BLUE };\n"
        "int f(Player *p) { p->move(3); p->x++; return p->x; }\n"
        "int pick(int c) { switch (c) { case RED: return 1; "
        "case BLUE: return 3; default: return 9; } }\n"
        "int t(int x) { return x > 15 ? 1 : 0; }\n"
    )

    def test_class_enum_switch_ternary(self):
        text_gaps = None
        with scratch_dir() as td:
            src = os.path.join(td, "ct.cpp")
            with open(src, "w") as fh:
                fh.write(self.SRC)
            text, gaps, notes, unsupported = cpp_frontend.convert_file(src)
            self.assertIsNotNone(text)
            self.assertEqual(unsupported, 0, f"gaps={gaps} notes={notes}")
            self.assertIn("struct Player { x }", text)
            self.assertIn("fn Player_move(self, d)", text)
            self.assertIn("self.x += d", text)
            self.assertIn("p.move(3)", text)
            self.assertIn("BLUE = 6", text)
            self.assertIn("switch c", text)
            self.assertIn("? 1 : 0", text)

            fussc = wrappers.find_fussc()
            if not fussc:
                self.skipTest("fussc not found")
            fas = os.path.join(td, "ct.fas")
            harness = os.path.join(td, "h.fas")
            exe = os.path.join(td, "h")
            with open(fas, "w") as f:
                f.write(text)
            with open(harness, "w") as f:
                f.write(
                    f'import "{fas}"\n'
                    "p = Player(10)\n"
                    "r = f(p)\n"
                    "print(r, p.x)\n"
                    "print(BLUE, pick(BLUE), pick(1), t(20), t(3))\n")
            subprocess.run([fussc, harness, "-o", exe], check=True,
                           capture_output=True, text=True)
            out = subprocess.run([exe], check=True,
                                 capture_output=True, text=True).stdout
            # Player::move(3) then x++ (FUSS postfix, statement) -> 14
            self.assertEqual(out.splitlines(), ["14 14", "6 3 9 1 0"])


class TestConstructorFactory(unittest.TestCase):
    SRC = (
        "struct Player { int x; int hp; "
        "Player() : x(0), hp(3) {} "
        "Player(int v) { x = v; hp = 10; } "
        "void move(int d) { x += d; } };\n"
        "int f() { Player a; Player b(5); a.move(2); b.move(1); "
        "return a.x + b.x; }\n"
    )

    def test_ctor_factories_convert_and_run(self):
        with scratch_dir() as td:
            src = os.path.join(td, "ctor.cpp")
            with open(src, "w") as fh:
                fh.write(self.SRC)
            text, gaps, notes, unsupported = cpp_frontend.convert_file(src)
            self.assertEqual(unsupported, 0, f"gaps={gaps} notes={notes}")
            self.assertIn("fn Player_new()", text)
            self.assertIn("fn Player_new2(v)", text)
            self.assertIn("a = Player_new()", text)
            self.assertIn("b = Player_new2(5)", text)
            fussc = wrappers.find_fussc()
            if not fussc:
                self.skipTest("fussc not found")
            fas = os.path.join(td, "ctor.fas")
            harness = os.path.join(td, "h.fas")
            exe = os.path.join(td, "h")
            with open(fas, "w") as f:
                f.write(text)
            with open(harness, "w") as f:
                f.write(f'import "{fas}"\nprint(f())\n')
            subprocess.run([fussc, harness, "-o", exe], check=True,
                           capture_output=True, text=True)
            out = subprocess.run([exe], check=True,
                                 capture_output=True, text=True).stdout
            self.assertEqual(out.strip(), "8")  # (0+2) + (5+1)


class TestForLoop(unittest.TestCase):
    def test_for_loops_desugar_and_run(self):
        src_text = ("int f(int n) { int s = 0; "
                    "for (int i = 0; i < n; i++) s += i; "
                    "for (int j = n; j > 0; j--) s -= j; return s; }\n")
        with scratch_dir() as td:
            src = os.path.join(td, "for.cpp")
            with open(src, "w") as fh:
                fh.write(src_text)
            text, gaps, notes, unsupported = cpp_frontend.convert_file(src)
            self.assertEqual(unsupported, 0, f"gaps={gaps} notes={notes}")
            self.assertIn("i++", text)
            self.assertIn("j--", text)
            fussc = wrappers.find_fussc()
            if not fussc:
                self.skipTest("fussc not found")
            fas = os.path.join(td, "for.fas")
            harness = os.path.join(td, "h.fas")
            exe = os.path.join(td, "h")
            with open(fas, "w") as f:
                f.write(text)
            with open(harness, "w") as f:
                f.write(f'import "{fas}"\nprint(f(5))\n')
            subprocess.run([fussc, harness, "-o", exe], check=True,
                           capture_output=True, text=True)
            out = subprocess.run([exe], check=True,
                                 capture_output=True, text=True).stdout
            self.assertEqual(out.strip(), "-5")  # (0+1+2+3+4) - (5+4+3+2+1)


class TestStaticMembers(unittest.TestCase):
    SRC = (
        "struct S { static int vals[2]; int x; static int get(); "
        "static void setv(int v); };\n"
        "int S::vals[2] = {3, 4};\n"
        "int S::get() { return vals[1]; }\n"
        "void S::setv(int v) { vals[1] = v; }\n"
        "int f() { return S::get() + S::vals[0]; }\n"
    )

    def test_statics_convert_and_run(self):
        with scratch_dir() as td:
            src = os.path.join(td, "st.cpp")
            with open(src, "w") as fh:
                fh.write(self.SRC)
            text, gaps, notes, unsupported = cpp_frontend.convert_file(src)
            self.assertEqual(unsupported, 0, f"gaps={gaps} notes={notes}")
            self.assertIn("S_vals = [3, 4]", text)
            self.assertIn("fn S_get()", text)       # static: no self param
            self.assertIn("S_vals[1]", text)
            self.assertIn("S_get() + S_vals[0]", text)
            # static assignment inside a method must persist (global, not local)
            self.assertIn("global S_vals", text)
            fussc = wrappers.find_fussc()
            if not fussc:
                self.skipTest("fussc not found")
            fas = os.path.join(td, "st.fas")
            harness = os.path.join(td, "h.fas")
            exe = os.path.join(td, "h")
            with open(fas, "w") as f:
                f.write(text)
            with open(harness, "w") as f:
                f.write(f'import "{fas}"\nS_setv(9)\nprint(f())\n')
            subprocess.run([fussc, harness, "-o", exe], check=True,
                           capture_output=True, text=True)
            out = subprocess.run([exe], check=True,
                                 capture_output=True, text=True).stdout
            self.assertEqual(out.strip(), "12")  # setv(9): get()=9 + vals[0]=3


class TestPermscan(unittest.TestCase):
    """Permission auto-detection (tools/permscan.py), mirroring the
    kernel installer's blocking scan."""

    @classmethod
    def setUpClass(cls):
        sys.path.insert(0, os.path.dirname(PORTER))  # tools/
        import permscan
        cls.permscan = permscan

    def test_detects_blocking_storage_and_network(self):
        ps = self.permscan
        self.assertEqual(
            ps.detect_perms(['fb_rect(0,0,1,1,0)\npoll_key()\nwrite_file("x", "y")']),
            ["framebuffer", "input", "storage"])
        self.assertIn("network", ps.detect_perms(['tcp_connect("h", 80)']))
        self.assertIn("network", ps.detect_perms(['x = net_up()']))
        self.assertEqual(ps.detect_perms(["just some prose about files"]), [])

    def test_detect_perms_c_suggestions(self):
        ps = self.permscan
        got = ps.detect_perms_c(
            ['f = fopen("x", "r"); s = socket(AF_INET, 0, 0); gtk_init(0);'])
        self.assertEqual(got, ["framebuffer", "input", "storage", "network"])

    def test_analyzer_suggests_perms(self):
        with scratch_dir() as td:
            tree = os.path.join(td, "tree")
            os.makedirs(tree)
            with open(os.path.join(tree, "app.c"), "w") as fh:
                fh.write('int f(void) { return fopen("x", "r") != 0; }\n')
            r = analyzer.analyze(tree)
            self.assertIn("storage", r.get("suggested_perms") or [])

    def test_la_convertor_detects_perms(self):
        la = os.path.join(PORTER, "..", "la-convertor.py")
        with scratch_dir() as td:
            tree = os.path.join(td, "tree")
            os.makedirs(tree)
            with open(os.path.join(tree, "probe.desktop"), "w") as fh:
                fh.write("[Desktop Entry]\nType=Application\nName=Probe\n"
                         "Exec=probe\nComment=A probe app\nCategories=Utility;\n")
            out = os.path.join(td, "PROBE.ADP")
            r = subprocess.run([sys.executable, la, tree, "-o", out],
                               capture_output=True, text=True, timeout=180)
            self.assertEqual(r.returncode, 0, r.stdout[-2000:] + r.stderr[-2000:])
            perms = self.permscan.adp_perms(out) or ""
            self.assertIn("framebuffer", perms)
            self.assertIn("input", perms)
            self.assertIn("perms (auto-detected", r.stdout)


class TestSourceViewWidget(unittest.TestCase):
    """GtkSourceView -> Fuss SrcView widget (lib/SRCVIEW.FAS)."""

    def test_analyzer_detects_sourceview(self):
        with scratch_dir() as td:
            tree = os.path.join(td, "tree")
            os.makedirs(tree)
            with open(os.path.join(tree, "editor.c"), "w") as fh:
                fh.write("GtkSourceView *v = gtk_source_view_new_with_buffer(b);\n")
            r = analyzer.analyze(tree)
            self.assertIn("sourceview", r.get("widgets") or [])

    def test_ensure_sourceview_copies_lib(self):
        import porter
        with scratch_dir() as td:
            dst = porter.ensure_sourceview(td)
            self.assertIsNotNone(dst)
            self.assertTrue(os.path.isfile(os.path.join(td, "SRCVIEW.FAS")))
            canonical = porter.find_sourceview_lib()
            vendored = os.path.join(PORTER, "lib", "SRCVIEW.FAS")
            if canonical and os.path.isfile(vendored):
                self.assertEqual(open(canonical, "rb").read(),
                                 open(vendored, "rb").read(),
                                 "vendored SRCVIEW.FAS must match Fuss lib copy")

    def test_cpp_convert_ships_widget_and_runs(self):
        import porter
        fussc = wrappers.find_fussc()
        if not fussc:
            self.skipTest("fussc not found")
        with scratch_dir() as td:
            src = os.path.join(td, "editor.c")
            with open(src, "w") as fh:
                fh.write('int setup(int v) { gtk_source_buffer_set_text(v, '
                         '"hello shim", 10); return 1; }\n')
            out_fas = os.path.join(td, "editor.fas")
            actions, converted, verification = [], [], []
            porter.do_cpp_convert(src, out_fas, actions, converted,
                                  verification, dry=False)
            self.assertTrue(os.path.isfile(os.path.join(td, "SRCVIEW.FAS")))
            text = open(out_fas).read()
            self.assertTrue(text.startswith('import "SRCVIEW.FAS"'))
            self.assertTrue(any("sourceview" in a for a in actions))
            harness = os.path.join(td, "run.fas")
            exe = os.path.join(td, "run")
            with open(harness, "w") as f:
                f.write("fn fb_rect(x, y, w, h, c) { ret 0 }\n"
                        "fn fb_text(x, y, s, fg, bg) { ret 0 }\n"
                        'import "editor.fas"\n'
                        "v = gtk_source_view_new()\n"
                        "setup(v)\n"
                        "print(gtk_text_buffer_get_text(v, 0, 0, 0))\n"
                        'sv_insert_text(v, "!")\n'
                        "print(sv_text(v))\n")
            subprocess.run([fussc, harness, "-o", exe], check=True,
                           capture_output=True, text=True)
            out = subprocess.run([exe], check=True,
                                 capture_output=True, text=True).stdout
            self.assertEqual(out.splitlines(), ["hello shim", "!hello shim"])


class TestGuiParts(unittest.TestCase):
    """lib/parts GUI widgets: detection, copy-with-deps, shim calls."""

    def test_analyzer_detects_gui_parts(self):
        with scratch_dir() as td:
            tree = os.path.join(td, "tree")
            os.makedirs(tree)
            with open(os.path.join(tree, "app.c"), "w") as fh:
                fh.write("GtkMenuBar *m; GtkTreeView *t; GtkSpinButton *s;\n")
            r = analyzer.analyze(tree)
            self.assertIn("guikit", r.get("widgets") or [])
            for part in ("MENUBAR.FAS", "TREEVIEW.FAS", "SPINBOX.FAS"):
                self.assertIn(part, r.get("gui_parts") or [])

    def test_ensure_parts_copies_deps(self):
        import porter
        with scratch_dir() as td:
            dsts = porter.ensure_parts(td, ["FILEDLG.FAS"])
            for name in ("FILEDLG.FAS", "THEME.FAS", "FIELD.FAS", "DIALOG.FAS"):
                self.assertTrue(os.path.isfile(os.path.join(td, name)), name)
            vendored = os.path.join(PORTER, "lib", "parts", "FILEDLG.FAS")
            canonical = porter.find_lib_file("FILEDLG.FAS")
            if canonical and os.path.isfile(vendored):
                self.assertEqual(open(canonical, "rb").read(),
                                 open(vendored, "rb").read())

    def test_cpp_spin_shim_converts_and_runs(self):
        import porter
        fussc = wrappers.find_fussc()
        if not fussc:
            self.skipTest("fussc not found")
        with scratch_dir() as td:
            src = os.path.join(td, "spin.c")
            with open(src, "w") as fh:
                fh.write("int make(int v) { return gtk_spin_button_new_with_range(0, 10, 1); }\n")
            out_fas = os.path.join(td, "spin.fas")
            actions, converted, verification = [], [], []
            porter.do_cpp_convert(src, out_fas, actions, converted,
                                  verification, dry=False)
            self.assertTrue(os.path.isfile(os.path.join(td, "SPINBOX.FAS")))
            self.assertTrue(os.path.isfile(os.path.join(td, "THEME.FAS")))
            self.assertIn('import "SPINBOX.FAS"', open(out_fas).read())
            harness = os.path.join(td, "run.fas")
            exe = os.path.join(td, "run")
            with open(harness, "w") as f:
                f.write("fn fb_rect(x, y, w, h, c) { ret 0 }\n"
                        "fn fb_rrect(x, y, w, h, r, c) { ret 0 }\n"
                        "fn fb_text(x, y, s, fg, bg) { ret 0 }\n"
                        'import "spin.fas"\n'
                        "s = make(0)\n"
                        "print(gui_spin_value(s))\n"
                        "gui_spin_set(s, 99)\n"
                        "print(gui_spin_value(s))\n")
            subprocess.run([fussc, harness, "-o", exe], check=True,
                           capture_output=True, text=True)
            out = subprocess.run([exe], check=True,
                                 capture_output=True, text=True).stdout
            self.assertEqual(out.splitlines(), ["0", "10"])


class TestGapRegistryIdempotent(unittest.TestCase):
    def test_rerecord_does_not_double_count(self):
        from gaps import GapRegistry
        with scratch_dir() as td:
            reg = GapRegistry(os.path.join(td, "gaps.json"))
            reg.record("app1", {"cpp.increment": 10}, {})
            reg.record("app1", {"cpp.increment": 10}, {})
            reg.record("app2", {"cpp.increment": 5}, {})
            reg.save()
            self.assertEqual(reg.data["constructs"]["cpp.increment"]["count"], 15)


class TestElectron2Fuss(unittest.TestCase):
    """electron2fuss-lite + package-webview staging (docs/webapps.md)."""

    HTML = """<!DOCTYPE html><html><head><title>Timer</title>
<style>.row{display:flex;gap:8px}.card{padding:12px}</style></head>
<body><div class="card"><h1>Timer</h1><p id="out">Ready</p>
<div class="row"><button id="start" onclick="startTimer()">Start</button>
<button onclick="resetTimer()">Reset</button></div>
<input id="mins" type="range" min="1" max="60" value="5">
<input id="name" type="text" placeholder="Name">
<label><input id="loop" type="checkbox" checked> Loop</label>
<canvas id="dial"></canvas>
<script src="app.js"></script></div></body></html>
"""

    def _write_app(self, td):
        app = os.path.join(td, "timerapp")
        os.makedirs(app)
        with open(os.path.join(app, "index.html"), "w") as f:
            f.write(self.HTML)
        with open(os.path.join(app, "app.js"), "w") as f:
            f.write("var count = 0;\n"
                    "function startTimer() {\n"
                    "  count++;\n"
                    "  document.getElementById(\"out\").textContent = \"started \" + count;\n"
                    "}\n"
                    "function resetTimer() {\n"
                    "  count = 0;\n"
                    "  document.getElementById(\"out\").textContent = \"reset\";\n"
                    "  Math.random();\n"
                    "}\n")
        return app

    def test_analyzer_detects_web_app(self):
        with scratch_dir() as td:
            app = self._write_app(td)
            r = analyzer.analyze(app)
            self.assertEqual(r["input_kind"], "web-app")
            strategies = [x["strategy"] for x in r["routes"]]
            self.assertIn("convert-web", strategies)
            self.assertIn("package-webview", strategies)
            self.assertTrue(r["web"]["entry"].endswith("index.html"))

    def test_lite_convert_maps_widgets_and_gaps(self):
        with scratch_dir() as td:
            app = self._write_app(td)
            text, gaps, notes = electron2fuss.convert_file(
                os.path.join(app, "index.html"))
            self.assertIn('aw_button("start", "Start", 0)', text)
            self.assertIn('aw_slider("mins", 1, 60, 5)', text)
            self.assertIn('aw_textfield("name", "Name")', text)
            self.assertIn('aw_check("loop", 1', text)
            self.assertIn('aw_row()', text)          # .row{display:flex}
            self.assertIn('aw_card()', text)         # class="card"
            # phase 4: simple JS handlers actually translate now
            self.assertIn("count = count + 1", text)
            self.assertIn('aw_text(n4, "started " + count)', text)
            self.assertIn('aw_text(n4, "reset")', text)
            self.assertIsNone(gaps.get("web.inline_handler"))
            self.assertIsNone(gaps.get("web.script"))
            self.assertEqual(gaps.get("web.canvas"), 1)
            self.assertEqual(gaps.get("web.js_untranslated"), 1)  # Math.random()
            # the stub harness compiles under the host fussc
            fussc = wrappers.find_fussc()
            if fussc:
                fas = os.path.join(td, "main.fas")
                harness = os.path.join(td, "harness.fas")
                exe = os.path.join(td, "harness")
                with open(fas, "w") as f:
                    f.write(text)
                with open(harness, "w") as f:
                    f.write(electron2fuss.stub_prelude(text)
                            + 'import "main.fas"\nprint(1)\n')
                subprocess.run([fussc, harness, "-o", exe], check=True,
                               capture_output=True, text=True)

    def test_webview_staging_renames_and_rewrites(self):
        with scratch_dir() as td:
            app = self._write_app(td)
            out = os.path.join(td, "staged")
            entry, gaps, notes = electron2fuss.stage_webview_app(
                app, os.path.join(app, "index.html"), out)
            self.assertEqual(entry, "INDEX.HTM")
            self.assertTrue(os.path.isfile(os.path.join(out, "APP.JS")))
            html = open(os.path.join(out, "INDEX.HTM")).read()
            self.assertIn('src="APP.JS"', html)
            main = electron2fuss.webview_main(entry)
            self.assertIn('aw_webview("wv", "INDEX.HTM")', main)

    def test_analyzer_suggests_bridge_perms(self):
        with scratch_dir() as td:
            app = self._write_app(td)
            with open(os.path.join(app, "app.js"), "w") as f:
                f.write('amdroid.storage.set("k", "v");\n'
                        'amdroid.dialog.confirm("t", "m");\n'
                        'fetch("https://example.com/x");\n')
            r = analyzer.analyze(app)
            perms = r.get("suggested_perms") or []
            for p in ("storage", "system", "network"):
                self.assertIn(p, perms)

    def test_porter_convert_webview_builds_adp(self):
        with scratch_dir() as td:
            app = self._write_app(td)
            out_adp = os.path.join(td, "TIMER.ADP")
            r = subprocess.run(
                [sys.executable, os.path.join(PORTER, "porter.py"),
                 "convert", app, "-o", out_adp, "--webview", "--id", "TIMER"],
                capture_output=True, text=True, timeout=180,
                cwd=td)
            self.assertEqual(r.returncode, 0, r.stdout[-1500:] + r.stderr[-1500:])
            self.assertTrue(os.path.isfile(out_adp))
            names = open(out_adp, "rb").read().decode("utf-8", "ignore")
            self.assertIn("MAIN.FAS", names)
            self.assertIn("INDEX.HTM", names)


if __name__ == "__main__":
    unittest.main()
