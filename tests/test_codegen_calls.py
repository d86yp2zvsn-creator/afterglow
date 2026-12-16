"""lifter/codegen.py AG_LIFT_HLEDIRECT and AG_LIFT_CALLABI=sum on synthetic code, no game data: the HLE map leaves out
hooked and wrapped stubs, the rewrite keeps x16 / x17 and the trace path, the call summaries are a fixed point that
gives up on tail calls, indirect calls and setjmp owners; and scripts/knob_diff.py finds the narrowed and the direct
lifts the same as the plain ones, but catches a summary that misses a register and a run without its stub model.

    python -m unittest tests.test_codegen_calls   (the knob_diff part: Windows, clang on PATH or in CC)
    python tests/test_codegen_calls.py lift <folder>   (one synthetic --only lift under the AG_LIFT_* knobs now set)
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

F1, G, H, F2, F3, F4 = 0x80001000, 0x80002000, 0x80003000, 0x80004000, 0x80005000, 0x80006000
HOOK, STUB, SLOT = 0x80009000, 0x849276a0, 0x85a11388   # (STUB in main's PLT stub range)
RET = 0xD65F03C0


def add(d, n, m):
    return 0x8B000000 | m << 16 | n << 5 | d


def eor(d, n, m):
    return 0xCA000000 | m << 16 | n << 5 | d


def bl(at, to):
    return 0x94000000 | ((to - at) // 4 & 0x3FFFFFF)


def b(at, to):
    return 0x14000000 | ((to - at) // 4 & 0x3FFFFFF)


def blr(n):
    return 0xD63F0000 | n << 5


def program():
    code = {}

    def put(at, words):
        for k, w in enumerate(words):
            code[at + 4 * k] = w(at + 4 * k) if callable(w) else w
    # F1: changes x19, x2, x5, x1, calls G (touches x0 x1) and H (x0 x4), uses them after
    put(F1, [add(19, 19, 0), add(2, 2, 3), add(5, 5, 6), add(1, 1, 3), lambda at: bl(at, G), add(0, 0, 2),
             lambda at: bl(at, H), eor(0, 0, 19), add(0, 0, 5), RET])
    put(G, [add(0, 0, 1), RET])
    put(H, [add(0, 0, 4), RET])
    # F2: calls main's stub of the HLE, reads x16 / x17 after it, tail-calls the stub
    put(F2, [add(3, 3, 1), lambda at: bl(at, STUB), add(0, 0, 16), add(0, 0, 17), lambda at: b(at, STUB)])
    put(F3, [lambda at: bl(at, HOOK), add(0, 0, 1), RET])   # (the HLE's own f_ wrapper)
    put(F4, [lambda at: bl(at, F1), blr(8), RET])   # (an indirect call: no summary)
    return code


class Img:
    def __init__(self, code):
        self.code = code
        self.entries = {F1, G, H, F2, F3, F4}
        self.hooks = {HOOK: "imp_test_hle"}
        self.names = {}
        self.eh_starts = sorted(self.entries)

    def in_code(self, a):
        return a in self.code

    def word(self, a):
        return self.code[a]


def lifter(wrap=None, replace=None):
    import a64_lift
    import codegen
    L = a64_lift.Lifter(Img(program()))
    L.entries |= {STUB}
    L.funcs = {e: L.walk(e) for e in sorted(L.img.entries)}
    L.plt = {STUB: (HOOK, SLOT)}
    L._ag_wrap = wrap or {}
    for a, name in (replace or {}).items():
        L.hooks[a] = name
    codegen.prepare(L)
    return L


def lift(out, chosen=(F1, G, F2, F3)):
    """lift.py --only's steps on the synthetic program; KD_TEST_BREAK=1 drops x1 from G's summary"""
    import a64_lift
    import a64_rtgen
    import codegen
    import rtgen
    codegen.install()
    L = lifter()
    gen = os.path.join(out, "gen")
    os.makedirs(gen, exist_ok=True)
    codegen.presummarize(L, chosen)
    if os.environ.get("KD_TEST_BREAK") and L._ag_callabi.get(G):
        L._ag_callabi[G] = (L._ag_callabi[G][0] & ~2, L._ag_callabi[G][1])
    L.funcs = {e: L.funcs[e] for e in chosen}
    a64_rtgen.write(gen)
    rtgen.write(gen)
    with open(os.path.join(gen, "a64.h"), "a", newline="\n") as f:   # (lift.py's two lines)
        f.write("\nvoid hos_trace_plt(struct GuestContext *c, unsigned int idx);\n\nextern int hos_plt_trace_on;\n")
    L.write(gen)
    with open(os.path.join(gen, "lift_knobs.txt"), "w", newline="\n") as f:
        f.write(codegen.summary() + "\n")
    with open(os.path.join(out, "only.txt"), "w", newline="\n") as f:
        f.writelines("%x\n" % e for e in chosen)
    print("codegen stats: %s" % dict(sorted(codegen.stats.items())))
    _ = a64_lift

SUM = {"AG_LIFT_REGLOCALS": "all", "AG_LIFT_CALLABI": "sum", "AG_LIFT_CALLABI_UNSAFE": "1"}   # (refused without it)


def run_lift(out, knobs):
    e = {k: v for k, v in os.environ.items() if not k.startswith(("AG_LIFT_", "A64_", "KD_TEST_"))}
    e.update(knobs)
    r = subprocess.run([sys.executable, os.path.abspath(__file__), "lift", out], capture_output=True, text=True, env=e)
    if r.returncode:
        raise AssertionError("lift %s: %s" % (knobs, r.stdout + r.stderr))
    return r.stdout


def code_of(out):
    with open(os.path.join(out, "gen", "code_000.c")) as f:
        return f.read()


def fn(text, e):
    at = text.index("void f_%08x(Ctx *__restrict" % e)
    nxt = text.find("\nvoid f_", at + 1)
    return text[at:nxt if nxt > 0 else len(text)]


class TestCalls(unittest.TestCase):
    def test_hle_map(self):
        import codegen
        L = lifter()
        self.assertEqual(codegen.hle_map(L), {HOOK: (None, None, "imp_test_hle"), STUB: (SLOT, HOOK, "imp_test_hle")})
        self.assertEqual(codegen.hle_map(lifter(wrap={STUB: {"BEFORE": "x"}})), {HOOK: (None, None, "imp_test_hle")})
        self.assertEqual(codegen.hle_map(lifter(wrap={HOOK: {"AFTER": "x"}})), {})
        self.assertEqual(codegen.hle_map(lifter(replace={HOOK: "my_replacement"})), {})   # (an address hook's REPLACE)
        self.assertEqual(codegen.hle_map(lifter(replace={STUB: "my_stub"})), {HOOK: (None, None, "imp_test_hle")})

    def test_hle_rewrite(self):
        import codegen
        hle = {STUB: (SLOT, HOOK, "imp_h"), HOOK: (None, None, "imp_h")}
        text = ("c->x[30] = 0x1ULL; \x01C4\x01f_%08x(c);\x01B4\x01\n\x01T7\x01TAILCALL(f_%08x);\nf_80002000(c);\n"
                "if (RECOMP_LIKELY(_t == 0x2ULL)) f_%08x(c); else A64_ICALL(c, _t);\nf_%08x(c);\n"
                "TAILCALL(f_%08x_trace);\n" % (STUB, STUB, STUB, HOOK, STUB))
        codegen._hle_used.clear()
        out = codegen.hle_direct(text, hle)
        pre = "{ A64_PLT_X16_X17(c, 0x%xULL, 0x%xULL); if (__builtin_expect(hos_plt_trace_on, 0)) " % (SLOT, HOOK)
        self.assertIn("\x01C4\x01%sf_%08x(c); else imp_h(c); }\x01B4\x01" % (pre, STUB), out)
        self.assertIn("\x01T7\x01%sTAILCALL(f_%08x); TAILCALL(imp_h); }" % (pre, STUB), out)
        self.assertIn("\nf_80002000(c);\n", out)   # (not an HLE)
        self.assertIn("_t == 0x2ULL)) %sf_%08x(c); else imp_h(c); } else A64_ICALL" % (pre, STUB), out)
        self.assertIn("\nimp_h(c);\n", out)
        self.assertIn("TAILCALL(f_%08x_trace);" % STUB, out)
        self.assertEqual(codegen._hle_used, {"imp_h"})

    def test_summaries(self):
        import a64_lift
        import codegen
        L = lifter()
        texts = codegen.op_texts(L, L.funcs)
        s = codegen.call_summaries(L, texts)
        x = lambda *ns: sum(1 << n for n in ns)
        self.assertEqual(s[G], (x(0, 1), x(0)))
        self.assertEqual(s[H], (x(0, 4), x(0)))
        self.assertEqual(s[F1], (x(0, 1, 2, 3, 4, 5, 6, 19, 30), x(0, 1, 2, 5, 19, 30)))
        self.assertIsNone(s[F2])   # (a call of a PLT stub, and a tail call)
        self.assertIsNone(s[F3])   # (a call of an HLE)
        self.assertIsNone(s[F4])   # (an indirect call)
        L.setjmp_owner = {G: (0, 0, 0, 0)}
        s = codegen.call_summaries(L, texts)
        self.assertIsNone(s[G])
        self.assertIsNone(s[F1])   # (calls a setjmp owner)
        self.assertEqual(s[H], (x(0, 4), x(0)))
        _ = a64_lift

    def test_summaries_through_recursion(self):
        import a64_lift
        import codegen
        code = {}
        # A: add x0, x0, x1; bl B; ret. B: add x2, x2, x3; bl A; ret (each reaches the other's registers)
        A, B = 0x80001000, 0x80002000
        for at, ws in ((A, [add(0, 0, 1), bl(A + 4, B), RET]), (B, [add(2, 2, 3), bl(B + 4, A), RET])):
            for k, w in enumerate(ws):
                code[at + 4 * k] = w
        img = Img(code)
        img.entries, img.hooks, img.eh_starts = {A, B}, {}, [A, B]
        L = a64_lift.Lifter(img)
        L.funcs = {e: L.walk(e) for e in (A, B)}
        codegen.prepare(L)
        s = codegen.call_summaries(L, codegen.op_texts(L, L.funcs))
        both = (1 | 2 | 4 | 8 | 1 << 30, 1 | 4 | 1 << 30)
        self.assertEqual((s[A], s[B]), (both, both))

    def test_knobs_refused(self):
        for knobs, msg in (({"AG_LIFT_CALLABI": "regs", "AG_LIFT_REGLOCALS": "6"}, "only 'sum' is built"),
                           ({"AG_LIFT_CALLABI": "sum"}, "needs AG_LIFT_REGLOCALS"),
                           ({"AG_LIFT_CALLABI": "sum", "AG_LIFT_REGLOCALS": "6"}, "ENTRY_HOOKs"),
                           ({"AG_LIFT_REGLOCALS_BLR": "all"}, "needs AG_LIFT_REGLOCALS")):
            with tempfile.TemporaryDirectory() as t:
                with self.assertRaises(AssertionError) as cm:
                    run_lift(t, knobs)
                self.assertIn(msg, str(cm.exception))

    def test_emitted_c(self):
        with tempfile.TemporaryDirectory() as t:
            run_lift(os.path.join(t, "b"), {"AG_LIFT_REGLOCALS": "all"})
            out = run_lift(os.path.join(t, "d"), dict(SUM))
            self.assertIn("'callabi_sites': 2", out)
            b1, d1 = fn(code_of(os.path.join(t, "b")), F1), fn(code_of(os.path.join(t, "d")), F1)
            call_g = "x30_ = 0x%xULL; " % (F1 + 0x14)
            self.assertIn(call_g + "c->x[1] = x1_; c->x[2] = x2_;", b1)   # (the plain sync: every changed register)
            self.assertIn(call_g + "c->x[1] = x1_; c->x[30] = x30_; f_%08x(c);x0_ = c->x[0]; \n" % G, d1)
            self.assertIn("c->x[19] = x19_;", d1[d1.index("return;") - 200:])   # (written back at the return)
            with open(os.path.join(t, "d", "gen", "callabi.txt")) as f:
                self.assertIn("%08x %08x %08x" % (G, 3, 1), f.read())
            out = run_lift(os.path.join(t, "h"), {"AG_LIFT_HLEDIRECT": "1"})
            self.assertIn("'hle_direct_calls': 1", out)
            self.assertIn("'hle_direct_tails': 1", out)
            self.assertIn("'hle_wrapper_calls': 1", out)
            h = code_of(os.path.join(t, "h"))
            self.assertIn("void imp_test_hle(Ctx *A64_NOESC);", h)
            self.assertIn("else imp_test_hle(c); }", fn(h, F2))
            with open(os.path.join(t, "h", "gen", "a64.h")) as f:
                self.assertIn("#define A64_PLT_X16_X17(c, s, t)", f.read())
            run_lift(os.path.join(t, "a"), {})
            self.assertFalse(os.path.exists(os.path.join(t, "a", "gen", "hle_direct.txt")))
            with open(os.path.join(t, "a", "gen", "a64.h")) as f:
                self.assertNotIn("A64_PLT_X16_X17", f.read())

    @unittest.skipUnless(os.name == "nt", "knob_diff's runtime is Windows only")
    def test_knob_diff(self):
        cc = os.environ.get("CC") or shutil.which("clang")
        if not cc:
            self.skipTest("no clang")
        tool = [sys.executable, os.path.join(REPO, "scripts", "knob_diff.py"), "--cc", cc, "--states", "24"]
        with tempfile.TemporaryDirectory() as t:
            d = {k: os.path.join(t, k) for k in "abdxh"}
            run_lift(d["a"], {})
            run_lift(d["b"], {"AG_LIFT_REGLOCALS": "all"})
            run_lift(d["d"], dict(SUM))
            run_lift(d["x"], dict(SUM, KD_TEST_BREAK="1"))
            run_lift(d["h"], {"AG_LIFT_HLEDIRECT": "1"})

            def kd(x, y, *more):
                r = subprocess.run(tool + [d[x], d[y]] + list(more), capture_output=True, text=True)
                return r.returncode, r.stdout + r.stderr
            rc, out = kd("b", "d", "--x86")
            self.assertEqual(rc, 0, out)
            self.assertIn("4 functions the same, 0 differ", out)
            self.assertIn("call summaries", out)
            self.assertRegex(out, r"x86 of the 1 functions whose C changed: A [1-9]\d* insns, \d+ with memory, \d+ calls; "
                                  r"B [1-9]\d* insns")
            rc, out = kd("a", "h")
            self.assertEqual(rc, 0, out)
            self.assertIn("4 functions the same, 0 differ", out)
            rc, out = kd("b", "x")   # (G's summary misses x1: G reads it from the context, not written back)
            self.assertEqual(rc, 1, out)
            self.assertIn("DIFF f_%08x" % F1, out)
            for k, knob in (("d", "call ABI sum"), ("h", "HLE direct on")):   # (without the stub model)
                p = os.path.join(d[k], "gen", "lift_knobs.txt")
                with open(p) as f:
                    text = f.read()
                with open(p, "w", newline="\n") as f:
                    f.write(text.replace(knob, "model off"))
            rc, out = kd("b", "d")
            self.assertEqual(rc, 1, out)
            self.assertIn("DIFF f_%08x" % F1, out)
            rc, out = kd("a", "h")
            self.assertEqual(rc, 1, out)
            self.assertIn("DIFF f_%08x" % F2, out)


if __name__ == "__main__":
    if len(sys.argv) == 3 and sys.argv[1] == "lift":
        lift(sys.argv[2])
    else:
        unittest.main()
