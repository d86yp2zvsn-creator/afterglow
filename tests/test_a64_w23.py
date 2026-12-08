"""Desk tests for the Wave 23 VSIMD2 lift knob in third_party/a64-kit/lift/a64_lift.py, no game data.

* TestPatterns feeds the emitter's own C for the target opcodes through vectorize_vsimd2 and checks the helper
  call, then that AG_LIFT_VSIMD2 off and A64_NO_VSIMD2 leave the scalar loops.
* TestSemantics compiles third_party/a64-kit/tests/vsimd2_desk_test.c against the generated helper header and
  compares TBL/TBX (including index >= 16), EXT, ZIP/UZP/TRN, integer compares, BIT/BIF/BSL and 32-bit
  SCVTF/UCVTF/FCVTZS (NaN, saturation, two lanes and a non-default FPCR) with scalar references.
* TestHeaderGating and TestKnobSummary check the generated header and lift_knobs.txt.
"""
import contextlib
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
TOOLS = os.path.join(KIT, "tools")
TEST_C = os.path.join(KIT, "tests", "vsimd2_desk_test.c")
for p in (REPO, os.path.join(REPO, "lifter"), LIFT, TOOLS):
    if p not in sys.path:
        sys.path.insert(0, p)

KNOBS = ("AG_LIFT_VSIMD2", "A64_NO_VSIMD2")
WORDS = [
    (0x4E020020, "tbl one"), (0x4E032020, "tbl two"), (0x4E021020, "tbx one"), (0x4E033020, "tbx two"),
    (0x6E022820, "ext"), (0x2E021820, "ext 8b"), (0x4E023820, "zip1"), (0x4E027820, "zip2"),
    (0x4E021820, "uzp1"), (0x4E025820, "uzp2"), (0x4E022820, "trn1"), (0x4E026820, "trn2"),
    (0x4E423820, "zip1 8h"), (0x4E823820, "zip1 4s"), (0x4EC23820, "zip1 2d"),
    (0x4E421820, "uzp1 8h"), (0x4E821820, "uzp1 4s"), (0x4E422820, "trn1 8h"), (0x4E822820, "trn1 4s"),
    (0x4E21D820, "scvtf 4s"), (0x6E21D820, "ucvtf 4s"), (0x4EA1B820, "fcvtzs 4s"),
    (0x6EA1B820, "fcvtzu 4s"), (0x0E21D820, "scvtf 2s"), (0x2E21D820, "ucvtf 2s"),
    (0x0EA1B820, "fcvtzs 2s"), (0x2EA1B820, "fcvtzu 2s"),
    (0x4EA23C20, "cmge 4s"), (0x4EA23420, "cmgt 4s"), (0x6EA28C20, "cmeq 4s"),
    (0x6EA23420, "cmhi 4s"), (0x6EA23C20, "cmhs 4s"), (0x4E223C20, "cmge 16b"),
    (0x4E223420, "cmgt 16b"), (0x6E228C20, "cmeq 16b"), (0x6E223420, "cmhi 16b"),
    (0x6E223C20, "cmhs 16b"), (0x4E623C20, "cmge 8h"), (0x4E623420, "cmgt 8h"),
    (0x6E628C20, "cmeq 8h"), (0x6E623420, "cmhi 8h"), (0x6E623C20, "cmhs 8h"),
    (0x4EE23C20, "cmge 2d"), (0x4EE23420, "cmgt 2d"), (0x6EE28C20, "cmeq 2d"),
    (0x6EA21C20, "bit"), (0x6EE21C20, "bif"), (0x6E621C20, "bsl"),
]
PREAMBLE = r"""
#include <stdint.h>
#include <string.h>
typedef struct { uint64_t vreg[32][2]; uint64_t fpcr, fpsr; } Ctx;
static uint64_t recomp_fixed_to_fp(uint64_t a, unsigned ib, unsigned fb, unsigned fixed, unsigned s,
                                   uint64_t fpcr, uint64_t *fpsr) {
    (void)ib; (void)fb; (void)fixed; (void)fpcr; (void)fpsr;
    const float f = s ? (float)(int32_t)(uint32_t)a : (float)(uint32_t)a;
    uint32_t u; memcpy(&u, &f, 4); return u;
}
static uint64_t recomp_fp_to_int(uint64_t a, unsigned ib, unsigned fb, unsigned s, unsigned rm,
                                 uint64_t fpcr, uint64_t *fpsr) {
    (void)ib; (void)fb; (void)rm; (void)fpcr;
    float f; const uint32_t x = (uint32_t)a; memcpy(&f, &x, 4);
    if (!(f == f)) { *fpsr |= 1; return 0; }
    if (s) {
        if (f <= -2147483648.0f) { *fpsr |= 1; return 0x80000000u; }
        if (f >= 2147483648.0f) { *fpsr |= 1; return 0x7fffffffu; }
        return (uint64_t)(uint32_t)(int32_t)f;
    } else {
        if (f < 0.0f) { *fpsr |= 1; return 0; }
        if (f >= 4294967296.0f) { *fpsr |= 1; return 0xffffffffu; }
        return (uint64_t)(uint32_t)f;
    }
}
"""


def _load_kit():
    try:
        import a64_lift, a64emit  # noqa: F401
        a64emit.lib()
    except (Exception, SystemExit) as e:  # noqa: BLE001
        raise unittest.SkipTest("a64emit is not available: %s" % e)
    return a64_lift, a64emit


def _compiler():
    for name in (os.environ.get("CC"), "clang", "gcc", "cc"):
        if name and shutil.which(name):
            return shutil.which(name)
    return None


def _newline(path, text):
    with open(path, "w", encoding="utf-8", newline="\n") as f:
        f.write(text)


@contextlib.contextmanager
def _env(**kw):
    old = {k: os.environ.get(k) for k in kw}
    try:
        for k, v in kw.items():
            if v is None:
                os.environ.pop(k, None)
            else:
                os.environ[k] = v
        yield
    finally:
        for k, v in old.items():
            if v is None:
                os.environ.pop(k, None)
            else:
                os.environ[k] = v


class TestPatterns(unittest.TestCase):
    def setUp(self):
        self.lift, self.emit = _load_kit()

    def _out(self, words, env):
        kw = dict.fromkeys(KNOBS)
        kw.update(env)
        with _env(**kw):
            texts, _ = self.emit.translate([(0x10000 + 4 * i, w) for i, w in enumerate(words)])
            outs = []
            for t in texts:
                used = set()
                t = self.lift.outline_fpx(t, set())
                t = self.lift.vectorize_vsimd2(t, used)
                outs.append((t, used))
            return outs

    def test_every_op_gets_a_helper(self):
        out = self._out([w for w, _ in WORDS], {"AG_LIFT_VSIMD2": "1"})
        for (w, name), (text, used) in zip(WORDS, out):
            self.assertIn("a64_vsimd2_", text, "%s %#x" % (name, w))
            self.assertEqual(used, {"vsimd2"}, "%s %#x" % (name, w))
            self.assertNotIn("for(int _i=0;_i<", text, "%s %#x" % (name, w))

    def test_exact_calls(self):
        text = self._out([0x4E020020], {"AG_LIFT_VSIMD2": "1"})[0][0]
        self.assertIn("a64_vsimd2_tbl(c,c->vreg[0],c->vreg[1],c->vreg[2],1,0);", text)
        text = self._out([0x4E032020], {"AG_LIFT_VSIMD2": "1"})[0][0]
        self.assertIn("a64_vsimd2_tbl(c,c->vreg[0],c->vreg[1],c->vreg[3],2,0);", text)
        text = self._out([0x4E021020], {"AG_LIFT_VSIMD2": "1"})[0][0]
        self.assertIn("a64_vsimd2_tbl(c,c->vreg[0],c->vreg[1],c->vreg[2],1,1);", text)
        text = self._out([0x6E022820], {"AG_LIFT_VSIMD2": "1"})[0][0]
        self.assertIn("a64_vsimd2_ext(c,c->vreg[0],c->vreg[1],c->vreg[2],5);", text)
        text = self._out([0x4EA23C20], {"AG_LIFT_VSIMD2": "1"})[0][0]
        self.assertIn("a64_vsimd2_cmp(c,c->vreg[0],c->vreg[1],c->vreg[2],32,0);", text)
        text = self._out([0x4EA1B820], {"AG_LIFT_VSIMD2": "1"})[0][0]
        self.assertIn("a64_vsimd2_cvt(c,c->vreg[0],c->vreg[1],4,2);", text)
        text = self._out([0x6EA1B820], {"AG_LIFT_VSIMD2": "1"})[0][0]
        self.assertIn("a64_vsimd2_cvt(c,c->vreg[0],c->vreg[1],4,3);", text)

    def test_knob_off_and_no_switch(self):
        for env in ({}, {"AG_LIFT_VSIMD2": "0"}, {"AG_LIFT_VSIMD2": "1", "A64_NO_VSIMD2": "1"}):
            out = self._out([w for w, _ in WORDS], env)
            for text, used in out:
                self.assertNotIn("a64_vsimd2_", text)
                self.assertFalse(used)


class TestSemantics(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        if platform.machine().lower() not in ("amd64", "x86_64", "x64"):
            raise unittest.SkipTest("the helpers need x86-64")
        cls.cc = _compiler()
        if not cls.cc:
            raise unittest.SkipTest("no C compiler on PATH (set CC)")
        sys.path.insert(0, LIFT)
        import a64_lift
        cls.dir = tempfile.mkdtemp()
        try:
            _newline(os.path.join(cls.dir, "vsimd2_helpers.h"), PREAMBLE + a64_lift.VSIMD2_HEADER)
        except BaseException:
            shutil.rmtree(cls.dir, ignore_errors=True)
            raise
        cls.exe = os.path.join(cls.dir, "vsimd2_desk_test.exe" if os.name == "nt" else "vsimd2_desk_test")
        cmd = [cls.cc, "-std=c11", "-O2", "-march=x86-64-v3", "-Wall", "-Wextra", "-I", cls.dir, TEST_C, "-o",
               cls.exe]
        cls.build = subprocess.run(cmd, capture_output=True, text=True, timeout=120)
        if cls.build.returncode != 0:
            shutil.rmtree(cls.dir, ignore_errors=True)
            raise AssertionError("compile failed:\n%s" % (cls.build.stderr or cls.build.stdout))

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(getattr(cls, "dir", ""), ignore_errors=True)

    def test_helpers(self):
        r = subprocess.run([self.exe], capture_output=True, text=True, timeout=120)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn("ALL PASSED", r.stdout)


class TestHeaderGating(unittest.TestCase):
    def setUp(self):
        self.lift, _ = _load_kit()

    def test_header(self):
        with_header = self.lift.fpx_header(set(), set(), {}, set(), {"vsimd2"})
        self.assertIn("A64_VSIMD2_HOST", with_header)
        self.assertNotIn("A64_VSIMD2_HOST", self.lift.fpx_header(set(), set(), {}, set(), set()))


class TestKnobSummary(unittest.TestCase):
    def test_summary(self):
        import codegen
        with _env(AG_LIFT_VSIMD2="1"):
            self.assertIn("vsimd2 on", codegen.summary())
        with _env(AG_LIFT_VSIMD2=None):
            self.assertNotIn("vsimd2 on", codegen.summary())


if __name__ == "__main__":
    unittest.main()
