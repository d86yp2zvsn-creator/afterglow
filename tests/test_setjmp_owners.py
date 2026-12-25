"""setjmp owners (a64_lift.py find_setjmp_owners) found through main's own PLT stub too, as the game's main calls setjmp
(synthetic code, no game data).

    python3 -m unittest tests.test_setjmp_owners
"""
import os
import sys
import unittest

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(REPO, "scripts"))
import env  # noqa: E402
sys.path[:0] = env.LIFTER_PATHS

import a64_lift  # noqa: E402

F, G = 0x80003000, 0x80003100       # (owners: F through main's PLT stub, G through another module's stub)
MAIN_STUB, SUB_STUB = 0x84927790, 0x80004010   # (callee() keeps the first, in main's stub range, unresolved)
SJ, SLOT = 0x8a7e3074, 0x85a11080
MOV, RET = 0xAA0103E0, 0xD65F03C0


def bl(at, to):
    return 0x94000000 | ((to - at) // 4 & 0x3FFFFFF)


CODE = {F: MOV, F + 4: bl(F + 4, MAIN_STUB), F + 8: MOV, F + 0xC: RET,
        G: bl(G, SUB_STUB), G + 4: RET}


class Img:
    entries, hooks = {F, G, SJ}, {}
    names = {SJ: "setjmp"}

    def in_code(self, a):
        return a in CODE

    def word(self, a):
        return CODE[a]


class TestSetjmpOwners(unittest.TestCase):
    def test_through_main_stub(self):
        L = a64_lift.Lifter(Img())
        L.funcs = {e: L.walk(e) for e in (F, G)}
        L.plt = {MAIN_STUB: (SJ, SLOT), SUB_STUB: (SJ, SLOT + 8)}
        self.assertEqual(L.callee(MAIN_STUB), MAIN_STUB)   # (calls still go through the traced stub)
        L.find_setjmp_owners()
        self.assertEqual(L.setjmp_owner, {F: [F + 8], G: [G + 4]})
        self.assertIn(F + 8, L.entries)
        self.assertIn(F + 8, L.funcs)


# (an owner reached by a tail call, by main's PLT stub, and by a plain call: the wrap must hold for all three)
O, X, P, Q, SJ2 = 0x80005000, 0x80005100, 0x80005200, 0x80005300, 0x80006000
STUB_O = 0x849277a0
TEXTS = {MOV: ("c->x[0] = c->x[1];\n", 0)}


def b(at, to):
    return 0x14000000 | ((to - at) // 4 & 0x3FFFFFF)


CODE2 = {SJ2: RET, O: MOV, O + 4: bl(O + 4, SJ2), O + 8: MOV, O + 0xC: RET,
         X: MOV, X + 4: b(X + 4, O), P: bl(P, STUB_O), P + 4: RET, Q: bl(Q, O), Q + 4: RET}


class Img2(Img):
    entries = {O, X, P, Q, SJ2, STUB_O}
    names = {SJ2: "setjmp"}

    def in_code(self, a):
        return a in CODE2

    def word(self, a):
        return CODE2[a]


class TestOwnerWrapper(unittest.TestCase):
    def lift(self):
        L = a64_lift.Lifter(Img2())
        L.funcs = {e: L.walk(e) for e in (O, X, P, Q, SJ2)}
        L.plt = {STUB_O: (O, SLOT)}
        L.find_setjmp_owners()
        self.assertEqual(L.setjmp_owner, {O: [O + 8]})
        return L, {e: L.emit_function(e, TEXTS) for e in sorted(L.funcs)}

    def test_every_way_in(self):
        L, out = self.lift()
        text = out[O][0]
        import lifted_c
        self.assertEqual(lifted_c.HEAD.findall(text), ["f_%08x" % O])   # (one definition line: chunks keep the body)
        self.assertTrue(text.startswith("void f_%08x(Ctx *__restrict A64_NOESC c) {\n" % O), text)
        self.assertIn("recomp_sj_push(c, 0x%xULL, 0x0ULL, 0x0ULL, 0x0ULL)" % (O + 8), text)
        self.assertIn("if (recomp_sj_setjmp(_sj) == 0) f_%08x_sj(c); else a64_icall(c, recomp_sj_target(_sj));" % O, text)
        self.assertIn("__attribute__((noinline)) void f_%08x_sj(Ctx *__restrict A64_NOESC c) {" % O, text)
        for e, way in ((X, "TAILCALL(f_%08x);" % O), (P, "f_%08x(c);" % STUB_O), (Q, "f_%08x(c);" % O)):
            self.assertIn(way, out[e][0])
            self.assertNotIn("recomp_sj_push", out[e][0])   # (the callers take no slot of their own)

    def test_compiles(self):
        import shutil
        import subprocess
        import tempfile
        clang = shutil.which("clang")
        if not clang:
            self.skipTest("no clang")
        import toolchain
        L, out = self.lift()
        refs = set().union(*(r for _, r in out.values())) | {"f_%08x" % STUB_O}
        with tempfile.TemporaryDirectory() as d:
            for h in ("a64_suyu.h", "a64_fpx.h"):
                open(os.path.join(d, h), "w").close()
            src = os.path.join(d, "code.c")
            with open(src, "w", newline="\n") as f:
                f.write('#include "a64.h"\n__attribute__((returns_twice)) int recomp_sj_setjmp(void **slot);\n')
                f.write("".join("void %s(Ctx *A64_NOESC);\n" % n for n in sorted(refs)))
                f.write("".join(t for t, _ in out.values()))
            r = subprocess.run([clang] + toolchain.native_target() + ["-fsyntax-only", "-Werror", "-Wno-unused-command-line-argument", "-I" + d,
                                "-I" + os.path.join(REPO, "third_party", "a64-kit", "rt"), src],
                               capture_output=True, text=True)
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)


if __name__ == "__main__":
    unittest.main()
