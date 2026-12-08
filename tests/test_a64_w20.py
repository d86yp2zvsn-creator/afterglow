"""Desk tests for Wave 20's AG_LIFT_ORDERED_LOADS (third_party/a64-kit/lift/a64_lift.py, rt/a64.h).

    python -m unittest tests.test_a64_w20

* TestOrderedAtomics lifts LDARB/LDARH/LDAR/LDAR X/STLR of every width (and LDAR to XZR, whose acquire suyu writes
  nothing for) with the knob off and on: off is suyu's plain recomp_load / recomp_store text, on is a64_ldar* / a64_stlr*.
* TestSpinFence lifts a guest spin loop (LDR; CBZ back): with the knob the backward branch has
  __atomic_signal_fence(__ATOMIC_SEQ_CST) before it; a loop body with a call (SVC) or without a load gets none.
* TestKnobValue checks single-thread equivalence: the same function lifted off and on, run on the same seeded guest
  memory, gives the same registers and the same memory (the knob adds ordering only).
* TestSpinBoots compiles the lifted spin loop and runs it against a second host thread that sets the word: with the
  fence the loop sees the store and returns (a load hoisted out of the loop never would).
"""
import contextlib
import os
import shutil
import subprocess
import sys
import tempfile
import unittest

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
KIT = os.path.join(REPO, "third_party", "a64-kit")
LIFT = os.path.join(KIT, "lift")
RT = os.path.join(KIT, "rt")
for p in (LIFT, os.path.join(KIT, "tools")):
    if p not in sys.path:
        sys.path.insert(0, p)

ENTRY = 0x80000000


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


def _image(words):
    code = {ENTRY + 4 * i: w for i, w in enumerate(words)}
    return type("Img", (), {
        "entries": {ENTRY}, "hooks": {}, "names": {}, "eh_starts": None,
        "in_code": staticmethod(lambda a: a in code), "word": staticmethod(lambda a: code[a]),
    })()


def _lift(kit, words, knob):
    lift, rtgen, _ = kit
    d = tempfile.mkdtemp()
    with _env(AG_LIFT_ORDERED_LOADS=knob):
        L = lift.Lifter(_image(words))
        L.discover()
        L.write(d)
    rtgen.write(d)
    with open(os.path.join(d, "code_000.c"), encoding="utf-8") as f:
        return d, f.read()


def _compile(cc, d, driver, out):
    src = os.path.join(d, "main.c")
    with open(src, "w", encoding="utf-8", newline="\n") as f:
        f.write(driver)
    cmd = [cc, "-std=c11", "-O2", "-DA64_NO_MARKS", "-I", d, "-I", RT,
           os.path.join(d, "code_000.c"), os.path.join(d, "a64_suyu.c"), src, "-o", os.path.join(d, out)]
    r = subprocess.run(cmd, capture_output=True, text=True)
    if r.returncode != 0:
        raise AssertionError("compile failed:\n%s" % (r.stderr[-4000:] or r.stdout[-4000:]))
    return os.path.join(d, out)


# ---- LDAR / STLR of every width (suyu's text for each, and the acquire / release form) -----------------------------
LDAR_B, LDAR_H, LDAR_W, LDAR_X, LDAR_WZR = 0x08DFFC20, 0x48DFFC20, 0x88DFFC20, 0xC8DFFC20, 0x88DFFC3F
STLR_B, STLR_H, STLR_W, STLR_X = 0x089FFC20, 0x489FFC20, 0x889FFC20, 0xC89FFC20


class TestOrderedAtomics(unittest.TestCase):
    def setUp(self):
        self.kit = _load_kit()

    def test_knob_off_is_suyu_text(self):
        d, code = _lift(self.kit, [LDAR_W, STLR_W, LDAR_X, STLR_X, 0xD65F03C0], None)
        try:
            self.assertIn("recomp_load32(c,c->x[1])", code)
            self.assertIn("recomp_store32(c,c->x[1],c->x[0])", code)
            self.assertIn("recomp_load64(c,c->x[1])", code)
            self.assertIn("recomp_store64(c,c->x[1],c->x[0])", code)
            for c in ("a64_ldar", "a64_stlr", "__atomic_signal_fence"):
                self.assertNotIn(c, code)
        finally:
            shutil.rmtree(d, ignore_errors=True)

    def test_knob_on_is_an_atomic(self):
        words = [LDAR_B, LDAR_H, LDAR_W, LDAR_X, LDAR_WZR, STLR_B, STLR_H, STLR_W, STLR_X, 0xD65F03C0]
        d, code = _lift(self.kit, words, "1")
        try:
            for n in ("a64_ldar8(c,c->x[1])", "a64_ldar16(c,c->x[1])", "a64_ldar32(c,c->x[1])",
                      "a64_ldar64(c,c->x[1])"):
                self.assertIn(n, code)
            for n in ("a64_stlr8(c,c->x[1],c->x[0])", "a64_stlr16(c,c->x[1],c->x[0])",
                      "a64_stlr32(c,c->x[1],c->x[0])", "a64_stlr64(c,c->x[1],c->x[0])"):
                self.assertIn(n, code)
            # (Rt = XZR: suyu writes nothing at all; the acquire still has to happen)
            self.assertEqual(code.count("(void)a64_ldar32(c,c->x[1]);"), 1)
            self.assertNotIn("recomp_load", code)
            self.assertNotIn("recomp_store", code)
        finally:
            shutil.rmtree(d, ignore_errors=True)

    def test_plain_ldr_is_untouched(self):
        d, code = _lift(self.kit, [0xB9400020, 0xD65F03C0], "1")   # LDR W0, [X1]
        try:
            self.assertIn("recomp_load32(c,c->x[1] + 0)", code)
            self.assertNotIn("a64_ldar", code)
        finally:
            shutil.rmtree(d, ignore_errors=True)


# ---- the spin loop's fence -----------------------------------------------------------------------------------------
SPIN = [0xB9400020, 0x34FFFFE0, 0xD65F03C0]   # LDR W0, [X1]; CBZ W0, -4 (back to the LDR); RET
SPIN_CALL = [0xB9400020, 0xD4000001, 0x34FFFFA0, 0xD65F03C0]   # the same, with SVC #0 in the body
SPIN_NO_LOAD = [0x71000400, 0x54FFFFE1, 0xD65F03C0]   # SUBS W0, W0, #1; B.NE -4; RET


class TestSpinFence(unittest.TestCase):
    def setUp(self):
        self.kit = _load_kit()

    def _code(self, words, knob):
        d, code = _lift(self.kit, words, knob)
        shutil.rmtree(d, ignore_errors=True)
        return code

    def test_fence_on_a_loaded_loop(self):
        self.assertIn("__atomic_signal_fence(__ATOMIC_SEQ_CST);", self._code(SPIN, "1"))
        self.assertNotIn("__atomic_signal_fence", self._code(SPIN, None))

    def test_no_fence_with_a_call(self):
        code = self._code(SPIN_CALL, "1")
        self.assertIn("a64_svc(c, 0u);", code)
        self.assertNotIn("__atomic_signal_fence", code)

    def test_no_fence_without_a_load(self):
        self.assertNotIn("__atomic_signal_fence", self._code(SPIN_NO_LOAD, "1"))


# ---- single-thread equivalence off vs on ---------------------------------------------------------------------------
# LDR W0,[X1]; ADD W0,W0,#1; STLR W0,[X2]; LDAR W0,[X2]; RET
VALUE_WORDS = [0xB9400020, 0x11000400, 0x889FFC40, 0x88DFFC40, 0xD65F03C0]

VALUE_DRIVER = r"""
#include "a64.h"
#include <windows.h>
#include <stdio.h>
#include <string.h>
void f_80000000(Ctx *A64_NOESC);
int main(void) {
    if (!VirtualAlloc((void *)A64_HOST_BASE, 0x10000, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE)) return 3;
    static Ctx c;
    for (int t = 0; t < 64; t++) {
        memset(&c, 0, sizeof c);
        uint32_t a = 0x100 + (uint32_t)(t & 7) * 8, b = 0x200 + (uint32_t)(t & 3) * 8;
        *(uint32_t *)A64_PTR(a) = 0x1000u + (uint32_t)t;
        *(uint32_t *)A64_PTR(b) = 0x9000u + (uint32_t)t * 7u;
        c.x[1] = a, c.x[2] = b;
        f_80000000(&c);
        printf("%d %016llx %08x\n", t, (unsigned long long)c.x[0], *(uint32_t *)A64_PTR(b));
    }
    return 0;
}
"""


class TestKnobValue(unittest.TestCase):
    def test_off_and_on_agree(self):
        if os.name != "nt":
            self.skipTest("the guest window is mapped at A64_HOST_BASE with VirtualAlloc")
        cc = _compiler()
        if not cc:
            self.skipTest("no C compiler on PATH (set CC)")
        kit = _load_kit()
        outs = []
        for knob in (None, "1"):
            d, _ = _lift(kit, VALUE_WORDS, knob)
            try:
                exe = _compile(cc, d, VALUE_DRIVER, "run.exe")
                r = subprocess.run([exe], capture_output=True, text=True, timeout=120)
                self.assertEqual(r.returncode, 0, "%s:\n%s%s" % (knob, r.stdout[-2000:], r.stderr[-2000:]))
                outs.append(r.stdout)
            finally:
                shutil.rmtree(d, ignore_errors=True)
        self.assertTrue(outs[0].strip())
        self.assertEqual(outs[0], outs[1])


# ---- the hoist: the loop must see the other thread's store ---------------------------------------------------------
SPIN_DRIVER = r"""
#include "a64.h"
#include <windows.h>
#include <stdio.h>
#include <string.h>
void f_80000000(Ctx *A64_NOESC);
static DWORD WINAPI flip(void *p) {
    Sleep(50);
    *(volatile uint32_t *)A64_PTR((uint64_t)(uintptr_t)p) = 1;
    return 0;
}
static DWORD WINAPI watchdog(void *p) {
    Sleep(8000);
    printf("the spin never saw the store: its load was hoisted\n");
    ExitProcess(2);
    return 0;
}
int main(void) {
    if (!VirtualAlloc((void *)A64_HOST_BASE, 0x10000, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE)) return 3;
    static Ctx c;
    memset(&c, 0, sizeof c);
    c.x[1] = 0x100;
    *(volatile uint32_t *)A64_PTR(0x100) = 0;
    CreateThread(NULL, 0, flip, (void *)(uintptr_t)0x100, 0, NULL);
    CreateThread(NULL, 0, watchdog, NULL, 0, NULL);
    f_80000000(&c);
    printf("saw %#llx\n", (unsigned long long)c.x[0]);
    return c.x[0] == 1 ? 0 : 4;
}
"""


class TestSpinBoots(unittest.TestCase):
    def test_fenced_spin_sees_the_store(self):
        if os.name != "nt":
            self.skipTest("the test's flipper thread is Win32")
        cc = _compiler()
        if not cc:
            self.skipTest("no C compiler on PATH (set CC)")
        kit = _load_kit()
        d, code = _lift(kit, SPIN, "1")
        try:
            self.assertIn("__atomic_signal_fence(__ATOMIC_SEQ_CST);", code)
            exe = _compile(cc, d, SPIN_DRIVER, "spin.exe")
            r = subprocess.run([exe], capture_output=True, text=True, timeout=30)
            self.assertEqual(r.returncode, 0, "%s%s" % (r.stdout[-2000:], r.stderr[-2000:]))
            self.assertIn("saw 0x1", r.stdout)
        finally:
            shutil.rmtree(d, ignore_errors=True)


if __name__ == "__main__":
    unittest.main()
