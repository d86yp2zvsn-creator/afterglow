"""lifter/bodycache.py (AG_LIFT_BODYCACHE) on a synthetic program, no game data: a compact Body answers every mapping
question as the walk's dict does (key order with out-of-order runs and a gap, kinds, lookups, views, pickling, kinds
the cache holds that classify no longer gives), the .bodies file is used only while the pickle is unchanged, and
lift.py's lift_only writes the same C from compact bodies as from dicts, with no knob and with the codegen knobs.

    python -m unittest tests.test_bodycache
    python tests/test_bodycache.py lift <folder> <0|1>   (lift_only on the synthetic program; 1 = compact bodies)
"""
import os
import pickle
import subprocess
import sys
import tempfile
import time
import unittest

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(REPO, "scripts"))
import env  # noqa: E402
sys.path[:0] = env.LIFTER_PATHS

A, B = 0x80001000, 0x80002000
RET, NOP = 0xD65F03C0, 0xD503201F


def program():
    """A: a forward cbz, a loop, a forward b over a gap (A+0x20 is never reached), an SDIV and a call of B. The walk
    adds A's runs out of order: A+0x00..0x10, then A+0x24..0x28, then A+0x14..0x1c."""
    code = {
        A + 0x00: 0xB4000000 | 5 << 5,                      # cbz x0, A+0x14
        A + 0x04: 0xF9400822,                               # ldr x2, [x1, #16]
        A + 0x08: 0xF1000421,                               # subs x1, x1, #1
        A + 0x0C: 0x54000001 | ((-2) & 0x7FFFF) << 5,       # b.ne A+0x04
        A + 0x10: 0x14000000 | 5,                           # b A+0x24
        A + 0x14: 0x9AC50C83,                               # sdiv x3, x4, x5
        A + 0x18: 0x94000000 | ((B - (A + 0x18)) // 4 & 0x3FFFFFF),   # bl B
        A + 0x1C: RET,
        A + 0x20: NOP,                                      # (never reached)
        A + 0x24: 0xF9000422,                               # str x2, [x1, #8]
        A + 0x28: RET,
        B + 0x00: 0xF9400A60,                               # ldr x0, [x19, #16]
        B + 0x04: RET,
    }
    return code


class Img:
    def __init__(self, code):
        self.code = code
        self.entries = {A, B}
        self.hooks = {}
        self.names = {}
        self.eh_starts = sorted(self.entries)

    def in_code(self, a):
        return a in self.code

    def word(self, a):
        return self.code[a]


def lifter():
    import a64_lift
    import codegen
    import insn
    insn.install()
    codegen.install()
    L = a64_lift.Lifter(Img(program()))
    L.funcs = {e: L.walk(e) for e in sorted(L.img.entries)}
    L._ag_wrap = {}
    codegen.prepare(L)
    return L


def lift(out, compact):
    import bodycache
    import lift as lift_py
    L = lifter()
    if compact:
        bodycache.compact(L.funcs)
        assert all(isinstance(b, bodycache.Body) for b, _ in L.funcs.values())
    gen = os.path.join(out, "gen")
    os.makedirs(gen, exist_ok=True)
    spec = os.path.join(out, "chosen.txt")
    with open(spec, "w") as f:
        f.write("%x\n%x\n" % (A, B))
    lift_py.lift_only(L, spec, out, gen)


def run_lift(out, compact, knobs):
    e = {k: v for k, v in os.environ.items() if not k.startswith(("AG_LIFT_", "A64_"))}
    e.update(knobs)
    r = subprocess.run([sys.executable, os.path.abspath(__file__), "lift", out, "1" if compact else "0"],
                       capture_output=True, text=True, env=e)
    if r.returncode:
        raise AssertionError("lift %s compact %s: %s" % (knobs, compact, r.stdout + r.stderr))
    return r.stdout


def files(out):
    got = {}
    for d, _, names in os.walk(out):
        for n in names:
            if n != "chosen.txt":
                with open(os.path.join(d, n), "rb") as f:
                    got[os.path.relpath(os.path.join(d, n), out)] = f.read()
    return got


class TestBody(unittest.TestCase):
    def setUp(self):
        import bodycache
        self.bc = bodycache
        self.L = lifter()
        self.d = self.L.funcs[A][0]

    def test_walk_order_has_out_of_order_runs(self):
        self.assertEqual(list(self.d), [A + o for o in (0, 4, 8, 12, 16, 0x24, 0x28, 0x14, 0x18, 0x1C)])

    def test_mapping(self):
        d, b = self.d, self.bc.Body.from_dict(self.d)
        self.assertIsNone(b.exc)
        self.assertEqual(len(b), len(d))
        self.assertEqual(list(b), list(d))
        self.assertEqual(list(b.keys()), list(d.keys()))
        self.assertEqual(list(b.items()), list(d.items()))
        self.assertEqual(list(b.values()), list(d.values()))
        self.assertEqual(len(b.items()), len(d))
        self.assertEqual(sorted(b.items()), sorted(d.items()))
        for pc in d:
            self.assertIn(pc, b)
            self.assertEqual(b[pc], d[pc])
        for x in (A - 4, A + 0x20, A + 0x2C, A + 1, B, -4, 0, 2 ** 64, "x", None, 1.5):
            self.assertNotIn(x, b)
            self.assertIsNone(b.get(x))
        with self.assertRaises(KeyError):
            b[A + 0x20]
        self.assertFalse({A + 0x20, A + 0x24}.isdisjoint(b.keys()))
        self.assertTrue({A + 0x20, B}.isdisjoint(b))
        self.assertEqual({A + 0x20, A + 0x24, A + 4} & b.keys(), {A + 0x24, A + 4})
        self.assertEqual(b, d)
        m = dict(b.items())
        self.assertEqual(list(m.items()), list(d.items()))
        c = pickle.loads(pickle.dumps(b, protocol=pickle.HIGHEST_PROTOCOL))
        self.assertEqual(list(c.items()), list(d.items()))

    def test_kinds_classify_no_longer_gives(self):
        d = dict(self.d)
        d[A + 0x08] = (("trap",), d[A + 0x08][1])          # an op the cache holds as a trap
        d[A + 0x1C] = (("op",), d[A + 0x1C][1])            # a ret the cache holds as an op
        b = self.bc.Body.from_dict(d)
        self.assertEqual(b.exc, {A + 0x08: ("trap",)})
        self.assertEqual(list(b.items()), list(d.items()))

    def test_compact_and_materialize(self):
        funcs = dict(self.L.funcs)
        labels = {e: set(lb) for e, (_, lb) in funcs.items()}
        self.bc.compact(funcs)
        m = self.bc.materialize(funcs)
        for e in self.L.funcs:
            self.assertIs(type(m[e][0]), dict)
            self.assertEqual(list(m[e][0].items()), list(self.L.funcs[e][0].items()))
            self.assertEqual(m[e][1], labels[e])
        plain = {A: self.L.funcs[A]}
        self.assertIs(self.bc.materialize(plain)[A][0], self.L.funcs[A][0])   # (dicts and sets pass as they are)
        self.assertIs(self.bc.materialize(plain)[A][1], self.L.funcs[A][1])

    def test_bodies_file_follows_the_pickle(self):
        with tempfile.TemporaryDirectory() as t:
            pkl = os.path.join(t, "discovered_funcs.pkl")
            with open(pkl, "wb") as f:
                pickle.dump({"funcs": self.L.funcs}, f)
            self.assertIsNone(self.bc.load(pkl))
            want = {e: list(b.items()) for e, (b, _) in self.L.funcs.items()}
            self.bc.save(pkl, self.L)
            self.assertTrue(os.path.exists(os.path.join(t, "discovered_funcs.bodies")))
            self.assertFalse(os.path.exists(os.path.join(t, "discovered_funcs.bodies.tmp")))
            d = self.bc.load(pkl)
            self.assertEqual({e: list(b.items()) for e, (b, _) in d["funcs"].items()}, want)
            self.assertEqual(sorted(d), ["funcs", "jt", "plt", "src", "stats"])
            st = os.stat(pkl)
            os.utime(pkl, ns=(st.st_atime_ns, st.st_mtime_ns + 1_000_000_000))
            self.assertIsNone(self.bc.load(pkl))   # (another pickle: the .bodies file is not used)


class TestLiftOnly(unittest.TestCase):
    def test_same_c(self):
        for knobs in ({}, {"AG_LIFT_SDIVSAFE": "0"}, {"AG_LIFT_REGLOCALS": "all", "AG_LIFT_FLAGLOCALS": "1"},
                      {"AG_LIFT_REGLOCALS": "6", "AG_LIFT_FLAGLOCALS": "1", "AG_LIFT_CALLABI": "sum",
                       "AG_LIFT_CALLABI_UNSAFE": "1"},
                      {"AG_LIFT_ADDRFOLD": "1", "AG_LIFT_HLEDIRECT": "1"}):
            with tempfile.TemporaryDirectory() as t:
                a, b = os.path.join(t, "a"), os.path.join(t, "b")
                run_lift(a, False, knobs)
                run_lift(b, True, knobs)
                fa, fb = files(a), files(b)
                self.assertTrue(any(n.startswith(os.path.join("gen", "code_")) for n in fa), sorted(fa))
                self.assertEqual(sorted(fa), sorted(fb), knobs)
                for n in fa:
                    self.assertEqual(fa[n], fb[n], "%s differs under %s" % (n, knobs))


if __name__ == "__main__":
    if sys.argv[1:2] == ["lift"]:
        lift(sys.argv[2], sys.argv[3] == "1")
    else:
        unittest.main()
