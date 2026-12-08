"""scripts/knob_diff.py on two hand-written "lifts", no game data: a copy that forgets to write back a callee-saved
register before a call, x10 before the return (the safe sync writes x9-x15 back too) or a flag before the tested
function's tail call is caught there; a flag at a call is not; a folder compared with itself is the same; --focus
prints a line with the x86 size for each listed function.

    python -m unittest tests.test_knob_diff   (Windows: the runtime commits guest pages from an exception handler;
    needs clang on PATH or in CC)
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

GOOD = """#include "a64.h"
void f_80002000(Ctx *A64_NOESC);
void f_80001000(Ctx *__restrict A64_NOESC c) {
    uint64_t x19_ = c->x[19];
    x19_ = x19_ + c->x[0];
    *(uint64_t *)A64_PTR(c->x[1]) = x19_;
    c->x[19] = x19_;   /* (the bad copy leaves this out) */
    c->x[30] = 0x80001010ULL;
    f_80002000(c);
    c->x[0] = c->x[19] ^ *(uint64_t *)A64_PTR(c->x[1] + 8);
    return;
}
void f_80001100(Ctx *__restrict A64_NOESC c) {
    for (int i = 0; i < 4; i++) c->x[2] += *(uint32_t *)A64_PTR(c->x[3] + 4 * i);
    c->n = c->x[2] >> 63;
    A64_IJUMP(c, c->x[4]);
}
void f_80001200(Ctx *__restrict A64_NOESC c) {
    c->z = c->x[0] == 0;   /* (left out: the tail call's flags differ) */
    f_80002000(c);
    return;
}
void f_80001300(Ctx *__restrict A64_NOESC c) {
    c->z = 1;   /* (left out: flags are dead at a call) */
    c->x[30] = 0x80001310ULL;
    f_80002000(c);
    return;
}
void f_80001400(Ctx *__restrict A64_NOESC c) {
    c->x[10] = c->x[0] + 1;   /* (left out: x10 differs at the return) */
    return;
}
"""
BAD = "".join(line for line in GOOD.splitlines(True) if "(the bad copy" not in line and "(left out" not in line)


def fake_lift(d, code, knobs):
    import a64_lift
    import a64_rtgen
    import rtgen
    gen = os.path.join(d, "gen")
    a64_rtgen.write(gen)
    rtgen.write(gen)
    with open(os.path.join(gen, "a64_fpx.h"), "w", newline="\n") as f:
        f.write(a64_lift.fpx_header(set()))
    for name, text in (("code_000.c", code), ("lift_knobs.txt", knobs + "\n")):
        with open(os.path.join(gen, name), "w", newline="\n") as f:
            f.write(text)
    with open(os.path.join(d, "only.txt"), "w", newline="\n") as f:
        f.write("80001000\n80001100\n80001200\n80001300\n80001400\n")


@unittest.skipUnless(os.name == "nt", "knob_diff's runtime is Windows only")
class KnobDiff(unittest.TestCase):
    def test_catches_a_missing_write_back(self):
        cc = os.environ.get("CC") or shutil.which("clang")
        if not cc:
            self.skipTest("no clang")
        with tempfile.TemporaryDirectory() as t:
            a, b = os.path.join(t, "a"), os.path.join(t, "b")
            fake_lift(a, GOOD, "regs 0")
            fake_lift(b, BAD, "regs 6")
            tool = [sys.executable, os.path.join(REPO, "scripts", "knob_diff.py")]
            focus = os.path.join(t, "focus.txt")
            with open(focus, "w") as f:
                f.write("80001000 80001100  # hot\n80009999\n")
            r = subprocess.run(tool + [a, b, "--cc", cc, "--states", "32", "--focus", focus], capture_output=True, text=True)
            self.assertEqual(r.returncode, 1, r.stdout + r.stderr)
            self.assertIn("2 functions the same, 3 differ", r.stdout)
            self.assertRegex(r.stdout, r"focus f_80001000: C changed, DIFFER; x86 A [1-9]\d* insns, \d+ with memory, 1 calls")
            self.assertRegex(r.stdout, r"focus f_80001100: C unchanged, same \(\d+ of 32 states returned\)")
            self.assertIn("focus f_80009999: not tested (not in only.txt)", r.stdout)
            self.assertIn("DIFF f_80001000", r.stdout)
            self.assertIn("DIFF f_80001200", r.stdout)
            self.assertIn("DIFF f_80001400", r.stdout)
            self.assertIn("event 1:", r.stdout)
            r = subprocess.run(tool + [a, a, "--no-build", "--states", "32"], capture_output=True, text=True)
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
            self.assertIn("5 functions the same, 0 differ", r.stdout)


if __name__ == "__main__":
    unittest.main()
