"""Desk tests for the Wave 24 VSIMD3 lift knob in third_party/a64-kit/lift/a64_lift.py, no game data."""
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
TEST_C = os.path.join(KIT, "tests", "vsimd3_desk_test.c")
for p in (REPO, os.path.join(REPO, "lifter"), LIFT, TOOLS):
    if p not in sys.path:
        sys.path.insert(0, p)

KNOBS = ("AG_LIFT_VSIMD3", "A64_NO_VSIMD3")
WORDS = [
    (0x4E20B820, "abs 16b"), (0x4E60B820, "abs 8h"), (0x4EA0B820, "abs 4s"),
    (0x6E20B820, "neg 16b"), (0x6E60B820, "neg 8h"), (0x6EA0B820, "neg 4s"), (0x4E226420, "smax 16b"),
    (0x4E626420, "smax 8h"), (0x4EA26420, "smax 4s"), (0x4E226C20, "smin 16b"), (0x4E626C20, "smin 8h"),
    (0x4EA26C20, "smin 4s"), (0x6E226420, "umax 16b"), (0x6E626420, "umax 8h"), (0x6EA26420, "umax 4s"),
    (0x6E226C20, "umin 16b"), (0x6E626C20, "umin 8h"), (0x6EA26C20, "umin 4s"),
]
PREAMBLE = r"""
#include <stdint.h>
#include <string.h>
typedef struct { uint64_t vreg[32][2]; uint64_t fpcr, fpsr; } Ctx;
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
                t = self.lift.vectorize_vsimd3(t, used)
                outs.append((t, used))
            return outs

    def test_every_op(self):
        out = self._out([w for w, _ in WORDS], {"AG_LIFT_VSIMD3": "1"})
        for (w, name), (text, used) in zip(WORDS, out):
            self.assertIn("a64_vsimd3_", text, "%s %#x" % (name, w))
            self.assertEqual(used, {"vsimd3"}, "%s %#x" % (name, w))
            self.assertNotIn("for(int _i=0;_i<", text, "%s %#x" % (name, w))

    def test_exact_calls(self):
        self.assertIn("a64_vsimd3_iabs(c,c->vreg[0],c->vreg[1],32,1);",
                      self._out([0x6EA0B820], {"AG_LIFT_VSIMD3": "1"})[0][0])
        self.assertIn("a64_vsimd3_iminmax(c,c->vreg[0],c->vreg[1],c->vreg[2],8,1,1);",
                      self._out([0x4E226420], {"AG_LIFT_VSIMD3": "1"})[0][0])

    def test_off(self):
        for env in ({}, {"AG_LIFT_VSIMD3": "0"}, {"AG_LIFT_VSIMD3": "1", "A64_NO_VSIMD3": "1"}):
            for text, used in self._out([w for w, _ in WORDS], env):
                self.assertNotIn("a64_vsimd3_", text)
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
            _newline(os.path.join(cls.dir, "vsimd3_helpers.h"), PREAMBLE + a64_lift.VSIMD3_HEADER)
        except BaseException:
            shutil.rmtree(cls.dir, ignore_errors=True)
            raise
        cls.exe = os.path.join(cls.dir, "vsimd3_desk_test.exe" if os.name == "nt" else "vsimd3_desk_test")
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
        self.assertIn("A64_VSIMD3_HOST", self.lift.fpx_header(set(), set(), {}, set(), set(), {"vsimd3"}))
        self.assertNotIn("A64_VSIMD3_HOST", self.lift.fpx_header(set(), set(), {}, set(), set(), set()))


class TestKnobSummary(unittest.TestCase):
    def test_summary(self):
        import codegen
        with _env(AG_LIFT_VSIMD3="1"):
            self.assertIn("vsimd3 on", codegen.summary())
        with _env(AG_LIFT_VSIMD3=None):
            self.assertNotIn("vsimd3 on", codegen.summary())


if __name__ == "__main__":
    unittest.main()
