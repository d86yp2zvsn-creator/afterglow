"""V8 exception handlers: lifter/v8entry.py finds JSEntry's shape and InterpreterEntryTrampoline's dispatch, and
a64_lift.py wraps the trampoline call / the dispatch BLR; lifter/v8catch.py reads the builtins' handler tables and
a64_lift.py wraps the calls they name (synthetic code and tables, no game data); tests/v8_unwind_test.c runs those
wraps against host/hos_setjmp.c.

    python3 -m unittest tests.test_v8_unwind   (the C part needs clang; on Windows inside scripts/win_env.cmd)
"""
import os
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(REPO, "scripts"))
import env  # noqa: E402
sys.path[:0] = env.LIFTER_PATHS

import a64_lift  # noqa: E402
import v8catch  # noqa: E402
import v8entry  # noqa: E402

E, T = 0x80001000, 0x80001040   # (JSEntry and its trampoline)
MOV, RET = 0xAA0103E0, 0xD65F03C0   # mov x0, x1; ret


def b(at, to, link=False):
    return (0x94000000 if link else 0x14000000) | ((to - at) // 4 & 0x3FFFFFF)


CODE = {E: MOV, E + 4: b(E + 4, E + 0x18),                        # b invoke
        E + 8: MOV, E + 0xC: MOV, E + 0x10: MOV, E + 0x14: b(E + 0x14, E + 0x20),   # handler: ... b exit
        E + 0x18: b(E + 0x18, T, link=True), E + 0x1C: MOV,      # invoke: bl trampoline
        E + 0x20: MOV, E + 0x24: RET,                             # exit
        T: RET}


class Img:
    entries, hooks, names = {E, T}, {}, {}

    def in_code(self, a):
        return a in CODE

    def word(self, a):
        return CODE[a]


class TestV8Entry(unittest.TestCase):
    def setUp(self):
        self.img = Img()
        self.L = a64_lift.Lifter(self.img)
        self.L.funcs = {e: self.L.walk(e) for e in (E, T)}

    def test_find(self):
        self.assertEqual(v8entry.find(self.L, self.img, {E, T}), {E + 0x18: E + 8})

    def test_not_without_the_shape(self):
        CODE[E + 0x14] = MOV   # (the dead block no longer branches back)
        try:
            self.assertEqual(v8entry.find(self.L, self.img, {E, T}), {})
        finally:
            CODE[E + 0x14] = b(E + 0x14, E + 0x20)

    def test_wrap(self):
        v8entry.apply(self.L, self.img, {E, T})
        self.assertIn(E + 8, self.L.entries)
        handler = self.L.funcs[E + 8][0]
        self.assertTrue({E + 0x20, E + 0x24} <= set(handler))   # (the handler entry runs the exit and returns)
        import a64emit
        texts = {}
        for body, _ in self.L.funcs.values():
            for pc, (k, w) in body.items():
                if k[0] == "op":
                    texts[w] = a64emit.translate([(pc, w)])[0][0], 0
        text, refs = self.L.emit_function(E, texts)
        self.assertIn("recomp_v8_push(c, 0x%xULL, c->x[31], c->x[29])" % (E + 8), text)
        self.assertIn("if (recomp_sj_setjmp(_v8) == 0) { f_%08x(c); recomp_v8_pop(_v8); } "
                      "else { recomp_v8_pop(_v8); f_%08x(c); return; }" % (T, E + 8), text)
        self.assertTrue({"f_%08x" % T, "f_%08x" % (E + 8)} <= refs)


I, A, N = 0x80002000, 0x80002100, 0x80002200   # (InterpreterEntryTrampoline, -EnterAtBytecode, -EnterAtNextBytecode)
LDR_DISPATCH, BLR_X2, BR_X2, BR_X17 = 0xF8616AA2, 0xD63F0040, 0xD61F0040, 0xD61F0220   # ldr x2, [x21, x1]
TAIL = 0x91000000 | 0xC << 10 | 1 << 5 | 17   # add x17, x1, #0xc (I + 0xc: after the dispatch BLR)


def adr_lr(at, to):
    d = to - at
    return 0x10000000 | (d & 3) << 29 | (d >> 2 & 0x7FFFF) << 5 | 30


ICODE = {I: MOV, I + 4: LDR_DISPATCH, I + 8: BLR_X2, I + 0xC: MOV, I + 0x10: RET,
         A: MOV, A + 4: adr_lr(A + 4, A + 0x10), A + 8: MOV, A + 0xC: BR_X2, A + 0x10: TAIL, A + 0x14: BR_X17,
         N: b(N, N + 8), N + 4: MOV, N + 8: adr_lr(N + 8, N + 0x14), N + 0xC: MOV, N + 0x10: BR_X2,
         N + 0x14: TAIL, N + 0x18: BR_X17}


class IImg:
    entries, hooks, names = {I, N}, {}, {}

    def in_code(self, a):
        return a in ICODE

    def word(self, a):
        return ICODE.get(a, 0)


class TestV8Interpreter(unittest.TestCase):
    def setUp(self):
        self.img = IImg()
        self.L = a64_lift.Lifter(self.img)
        self.L.funcs = {e: self.L.walk(e) for e in (I, N)}
        self.L.entries = {I, N}

    def test_find(self):
        self.assertEqual(v8entry.find_interpreter(self.L, self.img, {I, A, N}), {I + 8: A})

    def test_not_found(self):
        for at, w in ((I + 4, LDR_DISPATCH & ~(31 << 5) | 20 << 5),   # (the table from x20: not the dispatch)
                      (N, MOV)):                                        # (two builtins start straight into adr x30)
            old, ICODE[at] = ICODE[at], w
            try:
                L = a64_lift.Lifter(self.img)
                L.funcs = {e: L.walk(e) for e in (I, N)}
                self.assertEqual(v8entry.find_interpreter(L, self.img, {I, A, N}), {})
                self.assertIn("interpreter dispatch NOT FOUND", v8entry.apply(L, self.img, {I, A, N}))
            finally:
                ICODE[at] = old

    def test_wrap(self):
        line = v8entry.apply(self.L, self.img, {I, A, N})
        self.assertIn("interpreter dispatch %#x -> %#x" % (I + 8, A), line)
        self.assertIn(A, self.L.entries)
        import a64emit
        texts = {}
        for body, _ in self.L.funcs.values():
            for pc, (k, w) in body.items():
                if k[0] == "op":
                    texts[w] = a64emit.translate([(pc, w)])[0][0], 0
        text, refs = self.L.emit_function(I, texts)
        self.assertIn("uint64_t _t = c->x[2]; c->x[30] = 0x%xULL;" % (I + 0xC), text)
        self.assertIn("{ void **_v8 = recomp_v8_push(c, 0x%xULL, c->x[31], c->x[29]); if (recomp_sj_setjmp(_v8) == 0) "
                      "{ A64_ICALL(c, _t); } else { f_%08x(c); } recomp_v8_pop(_v8); }" % (A, A), text)
        self.assertIn("f_%08x" % A, refs)
        self.assertEqual(self.L.stats.get("v8_entry_sites"), 1)


# ---- try / catch inside builtins (lifter/v8catch.py) ----
BLOB, LAYOUT = 0x80003000, 0x80004000
B0, B1, B2, B3 = BLOB, BLOB + 0x100, BLOB + 0x200, BLOB + 0x300
BLR_X2 = 0xD63F0040
BCODE = {B0: MOV, B0 + 4: b(B0 + 4, B1, link=True),        # bl B1      (returns to 0x08, handler 0x18)
         B0 + 8: MOV, B0 + 0xC: BLR_X2,                      # blr x2     (returns to 0x10, handler 0x18)
         B0 + 0x10: b(B0 + 0x10, B0 + 0x20), B0 + 0x14: MOV,
         B0 + 0x18: MOV, B0 + 0x1C: b(B0 + 0x1C, B0 + 0x20),  # handler: only the exception reaches it
         B0 + 0x20: b(B0 + 0x20, B1, link=True),               # bl B1      (handler = its return address 0x24)
         B0 + 0x24: MOV, B0 + 0x28: RET,
         B1: RET,
         B2: b(B2, B1, link=True), B2 + 4: RET,                # bl B1      (handler 0x08: an entry of its own)
         B2 + 8: MOV, B2 + 0xC: RET,
         B3: MOV, B3 + 4: RET}                                 # (its table names no call: left out)


def builtin_image(pairs):
    """{address: word} of the layout table and the metadata section: rows (start, length, safepoint (n, m), pairs)"""
    words, meta = {}, bytearray()
    rows = []
    for start, ln, (n, m), prs in pairs:
        moff = len(meta)
        if (n, m) != (None, None):
            blob = struct.pack("<2I", n, m) + bytes(12 * n + m * n)
            blob += bytes(-len(blob) % 4)
            for r, h in prs:
                blob += struct.pack("<2I", r, h)
            meta += blob
        rows.append((start - BLOB, ln, moff, len(meta) - moff))
    rows.append((0, 0, 0, 0))   # (the end: offsets only grow)
    for i, row in enumerate(rows):
        for k, v in enumerate(row):
            words[LAYOUT + 16 * i + 4 * k] = v
    at = LAYOUT + 16 * (len(rows) - 1)
    for k in range(0, len(meta), 4):
        words[at + k] = struct.unpack_from("<I", meta, k)[0]
    return words


TABLES = builtin_image([(B0, 0x2C, (2, 1), [(0x08, 0x18 << 3), (0x10, 0x18 << 3 | 1), (0x24, 0x24 << 3)]),
                        (B1, 4, (None, None), []),
                        (B2, 0x10, (0, 0), [(4, 8 << 3)]),
                        (B3, 8, (1, 3), [(4, 0)])])


class BImg:
    entries, hooks, names = {B0, B1, B2, B2 + 8, B3}, {}, {}

    def in_code(self, a):
        return a in BCODE

    def word(self, a):
        return BCODE.get(a, TABLES.get(a, 0))


def texts_of(L):
    import a64emit
    texts = {}
    for body, _ in L.funcs.values():
        for pc, (k, w) in body.items():
            if k[0] == "op":
                texts[w] = a64emit.translate([(pc, w)])[0][0], 0
    return texts


class TestV8Catch(unittest.TestCase):
    def setUp(self):
        self.img = BImg()
        self.L = a64_lift.Lifter(self.img)
        self.L.entries = set(BImg.entries)
        self.L.funcs = {e: self.L.walk(e) for e in sorted(BImg.entries)}

    def test_find(self):
        sites, per, bad = v8catch.find(self.img, BLOB, LAYOUT)
        self.assertEqual(sites, {B0 + 4: B0 + 0x18, B0 + 0xC: B0 + 0x18, B0 + 0x20: B0 + 0x24, B2: B2 + 8})
        self.assertEqual(per, {B0: [B0 + 4, B0 + 0xC, B0 + 0x20], B2: [B2]})
        self.assertEqual(len(bad), 1)
        self.assertIn("%#x: no call before return offset 0x4" % B3, bad[0])

    def test_walk_and_line(self):
        self.assertNotIn(B0 + 0x18, self.L.funcs[B0][0])   # (no branch reaches the handler)
        line = v8catch.apply(self.L, self.img, BLOB, LAYOUT)
        self.assertIn("V8 builtin catches: 4 call sites in 2 builtins, 3 handlers; 4 sites in lifted functions "
                      "(3 with the handler a label there, 1 handlers entries of their own)", line)
        self.assertIn("1 tables NOT read", line)
        body, labels = self.L.funcs[B0]
        self.assertTrue({B0 + 0x18, B0 + 0x1C} <= set(body))
        self.assertTrue({B0 + 0x18, B0 + 0x24} <= labels)
        self.assertNotIn(B2 + 8, self.L.funcs[B2][0])       # (an entry: cut, a tail call)

    def test_emit(self):
        v8catch.apply(self.L, self.img, BLOB, LAYOUT)
        texts = texts_of(self.L)
        text, refs = self.L.emit_function(B0, texts)
        plain = a64_lift.SYNC_MARK.sub("", text)
        wrap = ("{ void **_v8 = recomp_v8_push(c, 0x%xULL, c->x[31], c->x[29]); if (recomp_sj_setjmp(_v8) == 0) { %s "
                "recomp_v8_pop(_v8); } else { recomp_v8_pop(_v8); goto L_%08x; } }")
        self.assertIn("c->x[30] = 0x%xULL; " % (B0 + 8) + wrap % (B0 + 0x18, "f_%08x(c);" % B1, B0 + 0x18), plain)
        self.assertIn("{ uint64_t _t = c->x[2]; c->x[30] = 0x%xULL; " % (B0 + 0x10) +
                      wrap % (B0 + 0x18, "A64_ICALL(c, _t);", B0 + 0x18), plain)
        self.assertIn(wrap % (B0 + 0x24, "f_%08x(c);" % B1, B0 + 0x24), plain)   # (handler = the return address)
        self.assertIn("L_%08x:;" % (B0 + 0x18), plain)
        self.assertIn("L_%08x:;" % (B0 + 0x24), plain)
        self.assertIn("f_%08x" % B1, refs)
        self.assertEqual(self.L.stats.get("v8_catch_sites"), 3)
        text2, refs2 = self.L.emit_function(B2, texts)
        self.assertIn("else { recomp_v8_pop(_v8); TAILCALL(f_%08x); } }" % (B2 + 8),
                      a64_lift.SYNC_MARK.sub("", text2))
        self.assertIn("f_%08x" % (B2 + 8), refs2)

    def test_reload(self):   # (with registers as locals: the ones CEntry set are read again before the handler)
        os.environ["A64_LOCAL_REGS"] = "31"
        try:
            v8catch.apply(self.L, self.img, BLOB, LAYOUT)
            text = self.L.emit_function(B0, texts_of(self.L))[0]
        finally:
            del os.environ["A64_LOCAL_REGS"]
        self.assertIn("else { recomp_v8_pop(_v8); x0_ = c->x[0]; x1_ = c->x[1]; x2_ = c->x[2]; x29_ = c->x[29]; "
                      "x30_ = c->x[30]; x31_ = c->x[31]; goto L_%08x; }" % (B0 + 0x18), text)

    def test_devirt(self):
        v8catch.apply(self.L, self.img, BLOB, LAYOUT)
        self.L.devirt = {B0 + 0xC: B1}
        plain = a64_lift.SYNC_MARK.sub("", self.L.emit_function(B0, texts_of(self.L))[0])
        self.assertIn("if (recomp_sj_setjmp(_v8) == 0) { if (RECOMP_LIKELY(_t == 0x%xULL)) f_%08x(c); else "
                      "A64_ICALL(c, _t); recomp_v8_pop(_v8); }" % (B1, B1), plain)

    def test_off(self):
        os.environ["AG_LIFT_V8CATCH"] = "0"
        try:
            before = self.L.funcs[B0]
            self.assertIn("off (AG_LIFT_V8CATCH=0)", v8catch.apply(self.L, self.img, BLOB, LAYOUT))
            self.assertEqual(self.L.v8_catch, {})
            self.assertIs(self.L.funcs[B0], before)
            self.assertNotIn("recomp_v8_push", self.L.emit_function(B0, texts_of(self.L))[0])
        finally:
            del os.environ["AG_LIFT_V8CATCH"]

    def test_bad_metadata(self):
        old = dict(TABLES)
        try:
            meta0 = LAYOUT + 16 * 4   # (B0's metadata, right after the 4 rows: a safepoint count past its end)
            TABLES[meta0] = 9
            sites, per, bad = v8catch.find(self.img, BLOB, LAYOUT)
            self.assertNotIn(B0, per)
            self.assertIn(B2, per)
            self.assertTrue(any("%#x: metadata" % B0 in x for x in bad), bad)
        finally:
            TABLES.clear()
            TABLES.update(old)


class TestV8Unwind(unittest.TestCase):
    def test_host(self):
        clang = shutil.which("clang")
        if not clang:
            self.skipTest("no clang")
        import toolchain
        rt = os.path.join(REPO, "third_party", "a64-kit", "rt")
        with tempfile.TemporaryDirectory() as d:
            for h in ("a64_suyu.h", "a64_fpx.h"):   # (made by a lift; the test needs none of them)
                open(os.path.join(d, h), "w").close()
            exe = os.path.join(d, "v8_unwind_test" + (".exe" if os.name == "nt" else ""))
            inc = ["-I" + d, "-I" + rt, "-I" + os.path.join(REPO, "host")]
            if os.name != "nt":
                inc += ["-I" + os.path.join(REPO, "host", "posix")]
            srcs = [os.path.join(REPO, "tests", "v8_unwind_test.c"), os.path.join(REPO, "host", "hos_setjmp.c")]
            subprocess.run([clang] + toolchain.native_target() + ["-O2", "-w", "-o", exe] + inc + srcs, check=True)
            env = {k: v for k, v in os.environ.items() if k not in ("HOS_SETJMP_STATS", "HOS_PROFILE")}
            for stats in ({}, {"HOS_SETJMP_STATS": "1", "HOS_PROFILE": "1"}):   # (the knob off, then on)
                r = subprocess.run([exe], capture_output=True, text=True, env=dict(env, **stats))
                print(r.stdout)
                self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
                self.assertIn("all ok", r.stdout)
                self.assertEqual("ok setjmp stats" in r.stdout, bool(stats))


if __name__ == "__main__":
    unittest.main()
