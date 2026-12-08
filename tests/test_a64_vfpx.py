"""Desk tests for the Wave 17 FP vectorizers in third_party/a64-kit/lift/a64_lift.py.

    python -m unittest tests.test_a64_vfpx

Two groups, both GPU-free:

* TestGeneratedHelpers builds the generated a64_fpx.h/a64_suyu.h into a temp dir and compiles
  third_party/a64-kit/tests/vfpx_desk_test.c with a host C compiler. The test checks a64_vfpx_minmax,
  a64_vfpx_addp32, a64_vfpx_mul32_lane, a64_vfpx_fma32 and a64_vfcmp0 against a scalar reference
  built from the same scalar wrappers, and checks the fast-path decision for NaN, both signs of zero,
  subnormals under FZ, and every lane index (including the upper lanes a .2S op discards).
  Skipped when there is no x86-64 C compiler or the a64emit library cannot be loaded.

* TestPatterns feeds the emitter's own C for the instructions through outline_fpx + vectorize_fpx
  and checks the rigid replacement (register numbers, .2S/.4S lane counts, by-element lane offsets,
  min vs max, the vfcmp0 zero side, and the A64_NO_* knobs).
"""
import os
import platform
import shutil
import subprocess
import sys
import tempfile
import unittest

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
KIT = os.path.join(REPO, "third_party", "a64-kit")
LIFT = os.path.join(KIT, "lift")
RT = os.path.join(KIT, "rt")
TOOLS = os.path.join(KIT, "tools")
TEST_C = os.path.join(KIT, "tests", "vfpx_desk_test.c")
for p in (LIFT, TOOLS):
    if p not in sys.path:
        sys.path.insert(0, p)


def _load_kit():
    try:
        import a64_lift, a64_rtgen, a64emit  # noqa: F401
        a64emit.lib()                          # the emitter DLL must be present (built, not rebuilt)
    except (Exception, SystemExit) as e:       # noqa: BLE001
        raise unittest.SkipTest("a64emit is not available: %s" % e)
    return a64_lift, a64_rtgen, a64emit


def _compiler():
    for name in (os.environ.get("CC"), "clang", "gcc", "cc"):
        if name and shutil.which(name):
            return shutil.which(name)
    return None


def _newline(path, text):
    with open(path, "w", encoding="utf-8", newline="\n") as f:
        f.write(text)


class TestGeneratedHelpers(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        if sys.platform not in ("win32", "linux", "darwin"):
            raise unittest.SkipTest("no supported host")
        if platform.machine().lower() not in ("amd64", "x86_64", "x64"):
            raise unittest.SkipTest("the helpers need x86-64 SSE/SSE2/FMA")
        cls.cc = _compiler()
        if not cls.cc:
            raise unittest.SkipTest("no C compiler on PATH (set CC)")
        a64_lift, a64_rtgen, _ = _load_kit()
        cls.lift, cls.rtgen = a64_lift, a64_rtgen
        cls.dir = tempfile.mkdtemp()
        try:
            _newline(os.path.join(cls.dir, "a64_suyu.h"), a64_rtgen.runtime_h())
            used = {("add32", "add32", 2, 2), ("mul32", "fma32", 2, 3), ("fma32", "fma32", 3, 3)}
            vfpx = {"vfminmax", "vfaddp", "vfmul32_lane", "vffma32"}
            _newline(os.path.join(cls.dir, "a64_fpx.h"), a64_lift.fpx_header(used, vfpx))
        except BaseException:
            shutil.rmtree(cls.dir, ignore_errors=True)
            raise
        cls.exe = os.path.join(cls.dir, "vfpx_desk_test.exe" if os.name == "nt" else "vfpx_desk_test")
        cmd = [cls.cc, "-std=c11", "-O2", "-mfma", "-DA64_NO_MARKS", "-I", cls.dir, "-I", RT, TEST_C, "-o", cls.exe]
        cls.build = subprocess.run(cmd, capture_output=True, text=True, timeout=120)
        if cls.build.returncode != 0:
            shutil.rmtree(cls.dir, ignore_errors=True)
            raise AssertionError("compile failed:\n%s" % (cls.build.stderr or cls.build.stdout))

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(getattr(cls, "dir", ""), ignore_errors=True)

    def test_helpers(self):
        r = subprocess.run([self.exe], capture_output=True, text=True, timeout=60)
        self.assertEqual(r.returncode, 0, "test failed:\n%s%s" % (r.stdout, r.stderr))
        self.assertIn("all ok", r.stdout)

    def test_lifted_c(self):
        """The passes' output (guarded calls around the original blocks) compiles as lifted C."""
        A = 0x80000000
        words = [0x4EA2F423, 0x4E22F423, 0x0EA2F423, 0x0E22F423,   # FMIN/FMAX .4S/.2S
                 0x6E22D423, 0x2E22D423,                             # FADDP .4S/.2S
                 0x4F829023, 0x4FA29023, 0x4F821023,                 # FMUL/FMLA by element .4S
                 0x4E20C823, 0x6E20C823, 0x4E22D423,                 # FCMGT/FCMGE #0.0, FADD .4S
                 0xD65F03C0]                                          # RET
        code = {A + 4 * i: w for i, w in enumerate(words)}
        img = type("Img", (), {
            "entries": {A}, "hooks": {}, "names": {}, "eh_starts": None,
            "in_code": staticmethod(lambda a: a in code), "word": staticmethod(lambda a: code[a]),
        })()
        d = tempfile.mkdtemp(dir=self.dir)
        L = self.lift.Lifter(img)
        L.discover()
        L.write(d)
        with open(os.path.join(d, "code_000.c"), encoding="utf-8") as f:
            text = f.read()
        for helper in ("a64_vfpx_minmax", "a64_vfpx_addp32", "a64_vfpx_mul32_lane", "a64_vfpx_fma32", "a64_vfcmp0"):
            self.assertIn(helper, text)
        obj = os.path.join(d, "code_000.o")
        r = subprocess.run([self.cc, "-std=c11", "-O2", "-mfma", "-DA64_NO_MARKS", "-I", d, "-I", self.dir,
                            "-I", RT, "-c", os.path.join(d, "code_000.c"), "-o", obj],
                           capture_output=True, text=True, timeout=120)
        self.assertEqual(r.returncode, 0, "lifted C did not compile:\n%s" % (r.stderr or r.stdout))


class TestPatterns(unittest.TestCase):
    def setUp(self):
        self.lift, _, self.emit = _load_kit()

    @staticmethod
    def _word(base, rn=1, rm=2, rd=3, **bits):
        w = base | (rm << 16) | (rn << 5) | rd
        for name, on in bits.items():
            b = int(name[1:])
            w = (w | (1 << b)) if on else (w & ~(1 << b))
        return w

    def _out(self, words, env=None):
        old = {k: os.environ.get(k) for k in (env or {})}
        try:
            for k, v in (env or {}).items():
                if v is None:
                    os.environ.pop(k, None)
                else:
                    os.environ[k] = v
            texts, _ = self.emit.translate([(0x10000 + 4 * i, w) for i, w in enumerate(words)])
            outs = []
            for t in texts:
                used, vfpx = set(), set()
                outs.append((self.lift.vectorize_fpx(self.lift.outline_fpx(t, used), vfpx), used, vfpx))
            return outs
        finally:
            for k, v in old.items():
                if v is None:
                    os.environ.pop(k, None)
                else:
                    os.environ[k] = v

    def test_fminmax(self):
        words = [self._word(0x4EA0F400), self._word(0x4E20F400),      # FMIN/FMAX .4S
                 self._word(0x0EA0F400), self._word(0x0E20F400),      # FMIN/FMAX .2S
                 self._word(0x4EA0C400)]                              # FMINNM .4S: untouched
        out = self._out(words)
        self.assertEqual([f for _, _, f in out[:4]], [{"vfminmax"}] * 4)
        self.assertIn("a64_vfpx_minmax(c,c->vreg[3],c->vreg[1],c->vreg[2],4,0)", out[0][0])
        self.assertIn("a64_vfpx_minmax(c,c->vreg[3],c->vreg[1],c->vreg[2],4,1)", out[1][0])
        self.assertIn("a64_vfpx_minmax(c,c->vreg[3],c->vreg[1],c->vreg[2],2,0)", out[2][0])
        self.assertIn("a64_vfpx_minmax(c,c->vreg[3],c->vreg[1],c->vreg[2],2,1)", out[3][0])
        # the original exact block stays behind the guard
        self.assertIn("else if(_an||_bn) _v=(_an?_a:_b)|_quiet;", out[0][0])
        self.assertNotIn("a64_vfpx_minmax", out[4][0])
        self.assertEqual(out[4][2], set())

    def test_faddp(self):
        words = [self._word(0x6E20D400), self._word(0x2E20D400)]
        out = self._out(words)
        self.assertEqual([f for _, _, f in out], [{"vfaddp"}, {"vfaddp"}])
        self.assertIn("a64_vfpx_addp32(c,c->vreg[3],c->vreg[1],c->vreg[2],4)", out[0][0])
        self.assertIn("a64_vfpx_addp32(c,c->vreg[3],c->vreg[1],c->vreg[2],2)", out[1][0])
        self.assertIn(("add32", "add32", 2, 2), out[0][1])
        self.assertIn("a64_fpx_add32_add32(c,_a,_b)", out[0][0])   # the per-lane exact block is the fallback

    def test_byel(self):
        mul4 = [self._word(0x4F809000, rn=1, rm=2, rd=3, **{"b21": on == 1 or on == 3, "b11": on == 2 or on == 3})
                for on in (0, 1, 2, 3)]
        words = mul4 + [self._word(0x0F809000, b21=1),                # FMUL .2S, lane 2
                        self._word(0x4F801000, b21=1),                # FMLA .4S, lane 1
                        self._word(0x0F801000),                       # FMLA .2S, lane 0
                        self._word(0x4F805000)]                       # FMLS .4S: untouched
        out = self._out(words)
        for lane, (text, _, f) in enumerate(out[:4]):
            self.assertEqual(f, {"vfmul32_lane"})
            self.assertIn("a64_vfpx_mul32_lane(c,c->vreg[3],c->vreg[1],(const uint8_t*)c->vreg[2]+%d,4)" % (4 * lane),
                          text)
            self.assertIn("a64_fpx_mul32_fma32", text)          # the exact scalar loop stays behind the guard
        self.assertIn("a64_vfpx_mul32_lane(c,c->vreg[3],c->vreg[1],(const uint8_t*)c->vreg[2]+4,2)", out[4][0])
        self.assertIn("a64_vfpx_fma32(c,c->vreg[3],c->vreg[1],(const uint8_t*)c->vreg[2]+4,4)", out[5][0])
        self.assertIn("a64_vfpx_fma32(c,c->vreg[3],c->vreg[1],(const uint8_t*)c->vreg[2]+0,2)", out[6][0])
        self.assertNotIn("a64_vfpx_", out[7][0])
        self.assertEqual(out[7][2], set())
        self.assertIn(("fma32", "fma32", 3, 3), out[5][1])

    def test_vfcmp0(self):
        words = [self._word(0x4E20C800, rm=0),   # FCMGT .4S, #0.0
                 self._word(0x6E20C800, rm=0),   # FCMGE .4S, #0.0
                 self._word(0x4E20D800, rm=0),   # FCMEQ .4S, #0.0
                 self._word(0x4E20E800, rm=0),   # FCMLT .4S, #0.0 (operands swapped)
                 self._word(0x6E20D800, rm=0),   # FCMLE .4S, #0.0
                 self._word(0x0E20C800, rm=0)]   # FCMGT .2S, #0.0
        out = self._out(words)
        self.assertIn("a64_vfcmp0(c,c->vreg[3],c->vreg[1],4,1,0)", out[0][0])
        self.assertIn("a64_vfcmp0(c,c->vreg[3],c->vreg[1],4,0,0)", out[1][0])
        self.assertIn("a64_vfcmp0(c,c->vreg[3],c->vreg[1],4,2,0)", out[2][0])
        self.assertIn("a64_vfcmp0(c,c->vreg[3],c->vreg[1],4,1,1)", out[3][0])
        self.assertIn("a64_vfcmp0(c,c->vreg[3],c->vreg[1],4,0,1)", out[4][0])
        self.assertIn("a64_vfcmp0(c,c->vreg[3],c->vreg[1],2,1,0)", out[5][0])

    def test_knobs(self):
        fmin = self._word(0x4EA0F400)
        faddp = self._word(0x6E20D400)
        fmul = self._word(0x4F809000)
        for knob, hit in (("A64_NO_VFPX", (0, 1, 2)), ("A64_NO_VFMIN", (0,)),
                          ("A64_NO_VFADDP", (1,)), ("A64_NO_VFBYEL", (2,))):
            out = self._out([fmin, faddp, fmul], {knob: "1"})
            self.assertNotIn("a64_vfpx_", "".join(t for i, (t, _, _) in enumerate(out) if i in hit), knob)
            if knob != "A64_NO_VFPX":
                self.assertIn("a64_vfpx_", "".join(t for i, (t, _, _) in enumerate(out) if i not in hit), knob)
        self.assertIn("a64_vfpx_minmax", self._out([fmin])[0][0])

    def test_header_gating(self):
        nothing = self.lift.fpx_header(set(), set())
        self.assertNotIn("a64_vfpx_minmax", nothing)
        self.assertNotIn("a64_vfpx_addp32", nothing)
        self.assertNotIn("a64_vfpx_mul32_lane", nothing)
        only = self.lift.fpx_header({("add32", "add32", 2, 2)}, {"vfaddp"})
        self.assertIn("a64_vfpx_addp32", only)
        self.assertNotIn("a64_vfpx_minmax", only)
        self.assertNotIn("a64_vfpx_mul32_lane", only)


if __name__ == "__main__":
    unittest.main()
