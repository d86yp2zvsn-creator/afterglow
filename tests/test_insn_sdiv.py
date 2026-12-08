"""lifter/insn.py AG_LIFT_SDIVSAFE on synthetic encodings, no game data: on by default, AG_LIFT_SDIVSAFE=0 gives SDIV
back to suyu; on, it emits SDIV for both widths and every register case, and the C gives A64's results (x / 0 = 0,
INT_MIN / -1 = INT_MIN, truncation toward zero) where suyu's C makes x86's idiv trap (0xC0000095).

    python -m unittest tests.test_insn_sdiv   (the C part: clang on PATH or in CC)
"""
import os
import shutil
import subprocess
import sys
import tempfile
import unittest

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(REPO, "scripts"))
import env  # noqa: E402
sys.path[:0] = env.LIFTER_PATHS
import insn  # noqa: E402


def sdiv_enc(sf, rd, rn, rm):
    return (0x9AC00C00 if sf else 0x1AC00C00) | rm << 16 | rn << 5 | rd


def ref(a, b, bits):
    """A64 SDIV on the low `bits` of a and b, as the 64-bit register value"""
    m = (1 << bits) - 1
    a, b = a & m, b & m
    a, b = a - (a >> (bits - 1) << bits), b - (b >> (bits - 1) << bits)
    if b == 0:
        return 0
    q = abs(a) // abs(b)
    return (q if (a < 0) == (b < 0) else -q) & m


CASES = [(-(1 << 63), -1), (-(1 << 63), 1), (-(1 << 63), 0), (-(1 << 63), 7), (-(1 << 63), -3), (7, -2), (-7, 2),
         (-7, -2), (0, -1), (1, -1), ((1 << 63) - 1, -1), (-(1 << 31), -1), (0xFFFFFFFF80000000, 0xFFFFFFFF),
         (0x123456789ABCDEF0, 0x10), (5, 0), (-(1 << 31), 2)]


def with_knob(value):
    old = os.environ.get("AG_LIFT_SDIVSAFE")
    if value is None:
        os.environ.pop("AG_LIFT_SDIVSAFE", None)
    else:
        os.environ["AG_LIFT_SDIVSAFE"] = value
    insn.install()
    return old


class TestSdiv(unittest.TestCase):
    def tearDown(self):
        os.environ.pop("AG_LIFT_SDIVSAFE", None)
        insn.install()

    def test_on_by_default_off_with_0(self):
        import codegen
        with_knob(None)
        self.assertIsNotNone(insn.emit(sdiv_enc(1, 0, 1, 2)))
        self.assertIn("sdiv safe on", codegen.summary())
        for off in ("0", "off", "no"):
            with_knob(off)
            self.assertIsNone(insn.emit(sdiv_enc(1, 0, 1, 2)), off)
            self.assertIsNone(insn.emit(sdiv_enc(0, 0, 1, 2)), off)
            self.assertNotIn("sdiv", codegen.summary(), off)
        with_knob("1")
        self.assertIsNotNone(insn.emit(sdiv_enc(0, 0, 1, 2)))

    def test_forms(self):
        with_knob("1")
        t = insn.emit(sdiv_enc(1, 3, 4, 5))
        self.assertEqual(t, "{ int64_t _a = (int64_t)c->x[4], _b = (int64_t)c->x[5]; "
                            "c->x[3] = _b == -1 ? 0 - (uint64_t)_a : (uint64_t)(_b ? _a / _b : 0); }")
        t = insn.emit(sdiv_enc(0, 3, 4, 5))
        self.assertIn("int32_t _a = (int32_t)(uint32_t)c->x[4], _b = (int32_t)(uint32_t)c->x[5];", t)
        self.assertIn("c->x[3] = (uint64_t)(_b == -1 ? 0u - (uint32_t)_a", t)
        self.assertNotIn("c->x[31]", insn.emit(sdiv_enc(1, 31, 4, 5)))          # Rd = XZR: no write
        self.assertIn("(int64_t)0ULL, _b = (int64_t)0ULL", insn.emit(sdiv_enc(1, 0, 31, 31)))   # Rn, Rm = XZR
        for w in (0x9AC20820, 0x1AC20820, 0x9AC22020, 0x9AC22820):    # UDIV, LSLV, ASRV: not SDIV
            self.assertIsNone(insn.emit(w), hex(w))

    def test_results(self):
        cc = os.environ.get("CC") or shutil.which("clang")
        if not cc:
            self.skipTest("no clang")
        with_knob("1")
        body = ["#include <stdint.h>", "#include <stdio.h>", "static struct { uint64_t x[32]; } ctx, *c = &ctx;",
                "static volatile uint64_t in_a, in_b;",
                "__attribute__((noinline)) static void s64(void) { %s }" % insn.emit(sdiv_enc(1, 0, 1, 2)),
                "__attribute__((noinline)) static void s32(void) { %s }" % insn.emit(sdiv_enc(0, 0, 1, 2)),
                "int main(void) {"]
        expect = []
        for a, b in CASES:
            for bits, fn in ((64, "s64"), (32, "s32")):
                body.append("  in_a = %#xull; in_b = %#xull; c->x[1] = in_a; c->x[2] = in_b; c->x[0] = 0x5555; %s(); "
                            "printf(\"%%016llx\\n\", (unsigned long long)c->x[0]);" % (a & (2 ** 64 - 1), b & (2 ** 64 - 1), fn))
                expect.append("%016x" % ref(a, b, bits))
        body.append("  return 0;\n}\n")
        with tempfile.TemporaryDirectory() as t:
            src, exe = os.path.join(t, "sdiv.c"), os.path.join(t, "sdiv.exe")
            with open(src, "w", newline="\n") as f:
                f.write("\n".join(body))
            r = subprocess.run([cc, "-O2", "-march=x86-64-v3", "-w", src, "-o", exe], capture_output=True, text=True)
            self.assertEqual(r.returncode, 0, r.stderr[-3000:])
            r = subprocess.run([exe], capture_output=True, text=True)
            self.assertEqual(r.returncode, 0, "the lifted SDIV trapped: %#x" % (r.returncode & 0xFFFFFFFF))
            self.assertEqual(r.stdout.split(), expect)


if __name__ == "__main__":
    unittest.main()
