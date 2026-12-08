"""lifter/codegen.py (AG_LIFT_* lift knobs) on synthetic code, no game data: with no knob nothing is patched; the
dead-flag summaries drop a flag store before a tail call to a function that writes the flags first, and keep it
when the target reads them; the hash dispatch table finds every address (Python and the C lookup a64_rt.c gets).

    python3 -m unittest tests.test_codegen   (the C part needs clang; on Windows inside scripts/win_env.cmd)
"""
import os
import random
import shutil
import subprocess
import sys
import tempfile
import types
import unittest

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(REPO, "scripts"))
import env  # noqa: E402
sys.path[:0] = env.LIFTER_PATHS

import a64_lift  # noqa: E402
import codegen  # noqa: E402

A, B = 0x80003000, 0x80003100   # (A: cmp x0, #1; b B. B: cmp x1, #2 or tst ..., b.eq; ret)
CMP_X0_1, CMP_X1_2, RET = 0xF100041F, 0xF100083F, 0xD65F03C0


def b(at, to):
    return 0x14000000 | ((to - at) // 4 & 0x3FFFFFF)


def bcond_eq(at, to):
    return 0x54000000 | ((to - at) // 4 & 0x7FFFF) << 5


class Img:
    def __init__(self, code):
        self.code = code
        self.entries, self.hooks, self.names = {A, B}, {}, {}

    def in_code(self, a):
        return a in self.code

    def word(self, a):
        return self.code[a]


STUB = 0x849276a0   # (in main's PLT stub range: callee() keeps it)


def emit_a(code, deadflags, stub=False):
    import a64emit
    img = Img(code)
    L = a64_lift.Lifter(img)
    L.entries = {A, B} | ({STUB} if stub else set())
    L.funcs = {e: L.walk(e) for e in L.entries}
    if stub:
        L.plt = {STUB: (B, 0x85a11080)}
    texts = {}
    for body, _ in L.funcs.values():
        for pc, (k, w) in body.items():
            if k[0] == "op":
                texts[(w, pc) if a64_lift.pc_relative(w) else w] = a64emit.translate([(pc, w)])[0][0], 0
    if deadflags:
        L._ag_flag_live = codegen.entry_summaries(L, texts)
        L.dead_flags = types.MethodType(codegen.dead_flags, L)
    return L.emit_function(A, texts)[0]


class TestCodegen(unittest.TestCase):
    def test_no_knob(self):
        for k in [k for k in os.environ if k.startswith("AG_LIFT_")]:
            self.skipTest("%s is set" % k)
        before = (a64_lift.Lifter.emit_function, a64_lift.Lifter.dead_flags, a64_lift.localize_regs)
        codegen.install()
        self.assertEqual(before, (a64_lift.Lifter.emit_function, a64_lift.Lifter.dead_flags, a64_lift.localize_regs))

    def test_dead_flags_through_a_tail_call(self):
        writes_first = {A: CMP_X0_1, A + 4: b(A + 4, B),
                        B: CMP_X1_2, B + 4: bcond_eq(B + 4, B + 0xC), B + 8: RET, B + 0xC: RET}
        reads_first = dict(writes_first)
        reads_first[B] = bcond_eq(B, B + 0xC)   # (B reads Z before any write)
        reads_first[B + 4] = RET
        self.assertIn("c->z", emit_a(writes_first, False))      # (default: a tail call reads all four)
        self.assertNotIn("c->z=", emit_a(writes_first, True).replace(" ", ""))
        self.assertIn("c->z", emit_a(reads_first, True))
        self.assertNotIn("c->n=", emit_a(reads_first, True).replace(" ", ""))   # (only Z is read)

    def test_dead_flags_through_a_main_stub(self):
        reads_first = {A: CMP_X0_1, A + 4: b(A + 4, STUB), STUB: RET,
                       B: bcond_eq(B, B + 0xC), B + 4: RET, B + 8: RET, B + 0xC: RET}   # (B reads Z first)
        self.assertIn("c->z", emit_a(reads_first, True, stub=True))   # (the stub reads what B reads)
        self.assertNotIn("c->n=", emit_a(reads_first, True, stub=True).replace(" ", ""))

    def test_hash(self):
        rnd = random.Random(5)
        addrs = sorted({0x80000000 + 4 * rnd.randrange(1 << 22) for _ in range(20000)})
        bits, slots, longest = codegen.hash_table(addrs)
        self.assertLessEqual(len(addrs) * 2, len(slots))
        for i, a in enumerate(addrs):
            self.assertEqual(codegen.hash_lookup(addrs, bits, slots, a), i)
        misses = [a + 2 for a in addrs[:500]] + [0, 0x7FFFFFFC, 0xFFFFFFFC]
        self.assertTrue(all(codegen.hash_lookup(addrs, bits, slots, a) is None for a in misses))
        clang = shutil.which("clang")
        if not clang:
            return
        import toolchain
        with tempfile.TemporaryDirectory() as d:
            c = os.path.join(d, "hash_test.c")
            with open(c, "w", newline="\n") as f:
                f.write("#include <stdint.h>\n#include <stdio.h>\n")
                f.write("const uint32_t a64_fn_count = %d;\n" % len(addrs))
                f.write("const uint32_t a64_fn_addr[] = {%s};\n" % ",".join("%#x" % a for a in addrs))
                f.write("static const uint32_t probe[] = {%s};\n" % ",".join("%#x" % a for a in addrs + misses))
                f.write("static uint32_t find(uint32_t a) {   /* (a64_rt.c a64_lookup's types) */\n"
                        "    uint32_t lo = 0, hi = a64_fn_count;\n#define A64_FN_HASH 1\n")
                f.write(codegen.HASH_C)
                f.write("    return lo;\n}\n")
                codegen_c = os.path.join(d, "a64_table.c")
                open(codegen_c, "w").close()
                f.write('#include "a64_table.c"\n')
                f.write("int main(void) {\n    unsigned bad = 0;\n"
                        "    for (uint32_t i = 0; i < sizeof probe / sizeof *probe; i++)\n"
                        "        if (find(probe[i]) != (i < a64_fn_count ? i : a64_fn_count)) bad++;\n"
                        '    printf("wrong %u\\n", bad);\n    return bad != 0;\n}\n')
            codegen.write_hash(d, addrs)
            exe = os.path.join(d, "hash_test" + (".exe" if os.name == "nt" else ""))
            subprocess.run([clang] + toolchain.native_target() + ["-O1", "-w", c, "-o", exe], check=True)
            r = subprocess.run([exe], capture_output=True, text=True)
            self.assertEqual(r.returncode, 0, r.stdout + r.stderr)


if __name__ == "__main__":
    unittest.main()
