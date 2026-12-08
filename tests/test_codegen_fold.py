"""lifter/codegen.py AG_LIFT_ADDRFOLD on synthetic code, no game data: every base + immediate access form is rewritten
and nothing else, A64_PTR_O(b, o) is A64_PTR(b + o) for tagged and untagged guest addresses, and scripts/knob_diff.py
finds folded lifts the same as plain ones (alone and with register locals) but catches a wrong offset.

    python -m unittest tests.test_codegen_fold   (the C parts: clang on PATH or in CC; knob_diff: Windows)
    python tests/test_codegen_fold.py lift <folder>   (one synthetic --only lift under the AG_LIFT_* knobs now set)
"""
import os
import re
import shutil
import subprocess
import sys
import tempfile
import unittest

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(REPO, "scripts"))
import env  # noqa: E402
sys.path[:0] = env.LIFTER_PATHS

M, Q = 0x80001000, 0x80002000
RET = 0xD65F03C0


def ldst(op, scale):
    return lambda t, n, off: op | (off // scale) << 10 | n << 5 | t


ldr_x, str_x, ldr_w, str_w = ldst(0xF9400000, 8), ldst(0xF9000000, 8), ldst(0xB9400000, 4), ldst(0xB9000000, 4)
ldrb, strb, ldrh, strh = ldst(0x39400000, 1), ldst(0x39000000, 1), ldst(0x79400000, 2), ldst(0x79000000, 2)


def unscaled(op):
    return lambda t, n, off: op | (off & 0x1FF) << 12 | n << 5 | t


ldur_x, stur_x, ldr_pre_x, ldr_post_x = unscaled(0xF8400000), unscaled(0xF8000000), unscaled(0xF8400C00), unscaled(0xF8400400)


def pair(op, scale):
    return lambda t1, t2, n, off: op | (off // scale & 0x7F) << 15 | t2 << 10 | n << 5 | t1


ldp_x, stp_x, ldp_w, stp_w = pair(0xA9400000, 8), pair(0xA9000000, 8), pair(0x29400000, 4), pair(0x29000000, 4)


def ldr_reg_x(t, n, m):
    return 0xF8606800 | m << 16 | n << 5 | t


def bl(at, to):
    return 0x94000000 | ((to - at) // 4 & 0x3FFFFFF)


def program():
    code = {}

    def put(at, words):
        for k, w in enumerate(words):
            code[at + 4 * k] = w(at + 4 * k) if callable(w) else w
    # M: every access form from x1 (source) and x2 (destination), the stack, a writeback pair and a register offset
    put(M, [ldr_x(0, 1, 16), ldr_w(3, 1, 4), ldrb(4, 1, 1), ldrh(5, 1, 2), ldur_x(6, 1, -8),
            str_x(0, 2, 8), str_w(3, 2, 12), strb(4, 2, 1), strh(5, 2, 2), stur_x(6, 2, -16),
            ldp_x(7, 8, 1, 32), stp_x(7, 8, 2, 48), ldp_w(9, 10, 1, 8), stp_w(9, 10, 2, -8),
            str_x(0, 31, 16), stp_x(7, 8, 31, 32), ldr_x(11, 31, 16),
            ldr_pre_x(12, 1, 8), ldr_post_x(13, 1, 8), ldr_reg_x(14, 1, 5), RET])
    # Q: x19-based accesses around a call of M
    put(Q, [ldr_x(0, 19, 16), lambda at: bl(at, M), str_x(0, 19, 24), RET])
    return code


class Img:
    def __init__(self, code):
        self.code = code
        self.entries = {M, Q}
        self.hooks = {}
        self.names = {}
        self.eh_starts = sorted(self.entries)

    def in_code(self, a):
        return a in self.code

    def word(self, a):
        return self.code[a]


def lift(out, chosen=(M, Q)):
    """lift.py --only's steps on the synthetic program; KD_TEST_BREAK=1 moves one folded load by 8 bytes"""
    import a64_lift
    import a64_rtgen
    import codegen
    import rtgen
    codegen.install()
    L = a64_lift.Lifter(Img(program()))
    L.funcs = {e: L.walk(e) for e in sorted(L.img.entries)}
    L._ag_wrap = {}
    codegen.prepare(L)
    gen = os.path.join(out, "gen")
    os.makedirs(gen, exist_ok=True)
    codegen.presummarize(L, chosen)
    L.funcs = {e: L.funcs[e] for e in chosen}
    a64_rtgen.write(gen)
    rtgen.write(gen)
    with open(os.path.join(gen, "a64.h"), "a", newline="\n") as f:   # (lift.py's two lines)
        f.write("\nvoid hos_trace_plt(struct GuestContext *c, unsigned int idx);\n\nextern int hos_plt_trace_on;\n")
    L.write(gen)
    if os.environ.get("KD_TEST_BREAK"):
        p = os.path.join(gen, "code_000.c")
        with open(p) as f:
            text, n = re.subn(r"(recomp_load64_o\(c,[^,]+,)16\)", r"\g<1>24)", f.read(), count=1)
        assert n == 1, "KD_TEST_BREAK: no folded load at +16"
        with open(p, "w", newline="\n") as f:
            f.write(text)
    with open(os.path.join(gen, "lift_knobs.txt"), "w", newline="\n") as f:
        f.write(codegen.summary() + "\n")
    with open(os.path.join(out, "only.txt"), "w", newline="\n") as f:
        f.writelines("%x\n" % e for e in chosen)
    print("codegen stats: %s" % dict(sorted(codegen.stats.items())))


def run_lift(out, knobs):
    e = {k: v for k, v in os.environ.items() if not k.startswith(("AG_LIFT_", "A64_", "KD_TEST_"))}
    e.update(knobs)
    r = subprocess.run([sys.executable, os.path.abspath(__file__), "lift", out], capture_output=True, text=True, env=e)
    if r.returncode:
        raise AssertionError("lift %s: %s" % (knobs, r.stdout + r.stderr))
    return r.stdout


def read(out, name):
    with open(os.path.join(out, "gen", name)) as f:
        return f.read()


def clang():
    return os.environ.get("CC") or shutil.which("clang")


class TestFold(unittest.TestCase):
    def test_rewrite_forms(self):
        import codegen
        cases = [
            ("c->x[0]=recomp_load64(c,c->x[19] + 16);", "c->x[0]=recomp_load64_o(c,c->x[19],16);"),
            ("recomp_store32(c,c->x[19] + 136,c->x[9]);", "recomp_store32_o(c,c->x[19],136,c->x[9]);"),
            ("recomp_store8(c,c->x[2] + 0,(uint8_t)1);", "recomp_store8_o(c,c->x[2],0,(uint8_t)1);"),
            ("recomp_store64_sp(c,(c->x[31]+16ULL),_v);", "recomp_store64_sp_o(c,c->x[31],16,_v);"),
            ("x=recomp_load64(c,(c->x[29]+18446744073709551600ULL));", "x=recomp_load64_o(c,c->x[29],-16);"),
            ("recomp_ldp64(c,(_b+_o),&_p0,&_p1);", "recomp_ldp64_o(c,_b,_o,&_p0,&_p1);"),
            ("recomp_ldp32(c,(c->x[1]+8ULL),&a,&b);", "recomp_ldp32_o(c,c->x[1],8,&a,&b);"),
            ("recomp_stp64_sp(c,(_b+_o),c->x[29],c->x[30]);", "recomp_stp64_sp_o(c,_b,_o,c->x[29],c->x[30]);"),
            ("recomp_stp32(c,(_b+_o),(uint32_t)0,(uint32_t)0);", "recomp_stp32_o(c,_b,_o,(uint32_t)0,(uint32_t)0);"),
            ("y=recomp_load16(c,c->x[3] + 16777215);", "y=recomp_load16_o(c,c->x[3],16777215);"),
        ]
        same = ["recomp_load64(c,(c->x[1] + c->x[2]));", "recomp_load64(c,_b);", "recomp_store32(c,_b,c->x[1]);",
                "recomp_load64(c,c->x[1] + 16777216);", "recomp_load64(c,(c->x[1]+18446744073692774400ULL));",
                "recomp_load64(c,c->x[1] + 16 + c->x[2]);", "recomp_load64(c,(c->x[1] + ((c->x[2]) << 3)));",
                "recomp_ldxr(c,c->x[1] + 8, 8);", "recomp_load32(c,_a+4);"]
        before = codegen.stats["addr_fold"]
        for text, want in cases:
            self.assertEqual(codegen.addr_fold(text), want)
        for text in same:
            self.assertEqual(codegen.addr_fold(text), text)
        self.assertEqual(codegen.stats["addr_fold"] - before, len(cases))

    def test_lifted_c(self):
        with tempfile.TemporaryDirectory() as t:
            a, f, bf = (os.path.join(t, k) for k in ("a", "f", "bf"))
            run_lift(a, {})
            out = run_lift(f, {"AG_LIFT_ADDRFOLD": "1"})
            run_lift(bf, {"AG_LIFT_ADDRFOLD": "1", "AG_LIFT_REGLOCALS": "all"})
            self.assertNotIn("_o(c,", read(a, "code_000.c"))
            self.assertNotIn("A64_PTR_O", read(a, "a64.h"))
            self.assertNotIn("address fold", read(a, "lift_knobs.txt"))
            self.assertIn("address fold on", read(f, "lift_knobs.txt"))
            self.assertIn("A64_INLINE uint64_t recomp_load64_o(", read(f, "a64.h"))
            code = read(f, "code_000.c")
            for want in ("recomp_load64_o(c,c->x[1],16)", "recomp_load32_o(c,c->x[1],4)", "recomp_load8_o(c,c->x[1],1)",
                         "recomp_load16_o(c,c->x[1],2)", "int64_t _o=-8; c->x[6]=recomp_load64_o(c,_b,_o);",
                         "recomp_store64_o(c,c->x[2],8,", "recomp_store32_o(c,c->x[2],12,", "recomp_store8_o(c,c->x[2],1,",
                         "recomp_store16_o(c,c->x[2],2,", "int64_t _o=-16; recomp_store64_o(c,_b,_o,", "recomp_ldp64_o(c,",
                         "recomp_stp64_o(c,", "recomp_ldp32_o(c,", "recomp_stp32_o(c,", "recomp_store64_sp_o(c,c->x[31],16,",
                         "recomp_stp64_sp_o(c,", "recomp_load64_o(c,c->x[31],16)", "recomp_load64_o(c,c->x[19],16)",
                         "recomp_store64_o(c,c->x[19],24,"):
                self.assertIn(want, code)
            self.assertRegex(code, r"recomp_load64\(c,\(c->x\[1\] \+ ")   # (the register offset stays)
            n = int(re.search(r"'addr_fold': (\d+)", out).group(1))
            self.assertEqual(n, code.count("_o(c,"))
            self.assertIn("recomp_load64_o(c,x1_,16)", read(bf, "code_000.c"))   # (folded, then the locals)

    def test_ptr_o_same(self):
        cc = clang()
        if not cc:
            self.skipTest("no clang")
        with tempfile.TemporaryDirectory() as t:
            run_lift(t, {"AG_LIFT_ADDRFOLD": "1"})
            src = os.path.join(t, "ptr_o.c")
            with open(src, "w", newline="\n") as f:
                f.write(r'''#include "a64.h"
#include <stdio.h>
int main(void) {
    static const uint64_t tags[] = {0, 1ull << 56, 0x7full << 56, 0xffull << 56};
    static const uint64_t lows[] = {16ull << 20, (16ull << 20) + 4095, 0x80000000ull, 0x7ffffff000ull, (1ull << 39) - 1};
    static const int64_t offs[] = {-(1ll << 24) + 1, -4096, -16, -1, 0, 1, 8, 4095, 4096, (1ll << 24) - 1};
    int n = 0, bad = 0;
    for (int i = 0; i < 4; i++) for (int j = 0; j < 5; j++) for (int k = 0; k < 10; k++) {
        uint64_t b = tags[i] | lows[j], a = lows[j] + (uint64_t)offs[k];
        if (a < (16ull << 20) || a >= (1ull << 39)) continue;   /* (in the guest window only) */
        n++;
        if (A64_PTR_O(b, offs[k]) != A64_PTR(b + (uint64_t)offs[k]) || A64_AT_O(b, offs[k]) != b + (uint64_t)offs[k]) {
            bad++;
            printf("differ: b %llx o %lld\n", (unsigned long long)b, (long long)offs[k]);
        }
    }
    printf("checked %d bad %d\n", n, bad);
    return bad != 0 || n < 100;
}
''')
            exe = os.path.join(t, "ptr_o.exe")
            r = subprocess.run([cc, "-O2", "-w", "-I", os.path.join(t, "gen"), src, "-o", exe], capture_output=True, text=True)
            self.assertEqual(r.returncode, 0, r.stderr[-3000:])
            r = subprocess.run([exe], capture_output=True, text=True)
            self.assertEqual(r.returncode, 0, r.stdout)
            self.assertIn("bad 0", r.stdout)

    @unittest.skipUnless(os.name == "nt", "knob_diff's runtime is Windows only")
    def test_knob_diff(self):
        cc = clang()
        if not cc:
            self.skipTest("no clang")
        tool = [sys.executable, os.path.join(REPO, "scripts", "knob_diff.py"), "--cc", cc, "--states", "48"]
        with tempfile.TemporaryDirectory() as t:
            d = {k: os.path.join(t, k) for k in ("a", "f", "b", "bf", "x")}
            run_lift(d["a"], {})
            run_lift(d["f"], {"AG_LIFT_ADDRFOLD": "1"})
            run_lift(d["b"], {"AG_LIFT_REGLOCALS": "all"})
            run_lift(d["bf"], {"AG_LIFT_REGLOCALS": "all", "AG_LIFT_ADDRFOLD": "1"})
            run_lift(d["x"], {"AG_LIFT_ADDRFOLD": "1", "KD_TEST_BREAK": "1"})

            def kd(x, y, *more):
                r = subprocess.run(tool + [d[x], d[y]] + list(more), capture_output=True, text=True)
                return r.returncode, r.stdout + r.stderr
            rc, out = kd("a", "f", "--x86")
            self.assertEqual(rc, 0, out)
            self.assertIn("2 functions the same, 0 differ", out)
            self.assertIn("address fold in a lift", out)
            self.assertRegex(out, r"states: [1-9]\d* returned")   # (not every state faulted)
            rc, out = kd("b", "bf")
            self.assertEqual(rc, 0, out)
            self.assertIn("2 functions the same, 0 differ", out)
            rc, out = kd("a", "x")
            self.assertEqual(rc, 1, out)
            self.assertIn("DIFF f_%08x" % M, out)


if __name__ == "__main__":
    if len(sys.argv) == 3 and sys.argv[1] == "lift":
        lift(sys.argv[2])
    else:
        unittest.main()
