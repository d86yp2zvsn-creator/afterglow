"""Desk tests for the Wave 18 lift knobs in third_party/a64-kit/lift/a64_lift.py, no game data.

    python -m unittest tests.test_a64_w18

* TestBitopsPatterns feeds the emitter's own C for RBIT / REV16 / REV32 / REV / CLZ / CLS through bitops() and checks
  every form and width, that AG_LIFT_BITOPS=0 (and unset) leaves the loops, and that an adjacent RBIT + CLZ on one
  register fuses to one ctz (and that a different CLZ target does not).
* TestBitopsSemantics compiles BITOPS_HEADER (as fpx_header writes it) against the exact loop suyu emits, for 0, all
  ones, every single bit, alternating patterns and random values, 32 and 64 bits; the portable bit-reverse fallback
  is compiled the same way with the builtin turned off.
* TestFpxSlow checks that AG_LIFT_FPX_SLOW=1 outlines the vectorizers' inline exact blocks (per used shape, once in
  the generated header) and that a lift of FMIN/FADDP/FMUL-by-element gives the same registers and FPSR with the knob
  on and off on seeded states.
"""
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
RT = os.path.join(KIT, "rt")
TOOLS = os.path.join(KIT, "tools")
for p in (LIFT, TOOLS):
    if p not in sys.path:
        sys.path.insert(0, p)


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


def _newline(path, text):
    with open(path, "w", encoding="utf-8", newline="\n") as f:
        f.write(text)


def _dp1(sf, opcode, rd=3, rn=1):
    return (0xDAC00000 if sf else 0x5AC00000) | (opcode << 10) | (rn << 5) | rd


# (word, what its substitution must say, what stays with the knob off)
FORMS = [
    (_dp1(0, 0), "a64_bitrev32((uint32_t)_v)", "for(int _i=0;_i<32;_i++)"),
    (_dp1(1, 0), "a64_bitrev64(_v)", "for(int _i=0;_i<64;_i++)"),
    (_dp1(0, 1), "a64_rev16_32((uint32_t)_v)", "for(int _i=0;_i<32/8;_i++)"),
    (_dp1(1, 1), "a64_rev16_64(_v)", "for(int _i=0;_i<64/8;_i++)"),
    (_dp1(0, 2), "a64_rev32_32((uint32_t)_v)", "for(int _i=0;_i<4;_i++)"),
    (_dp1(1, 2), "a64_rev32_64(_v)", "for(int _i=0;_i<8;_i++){ int _p=((_i&4)|(3-(_i&3)))*8;"),
    (_dp1(1, 3), "a64_rev64(_v)", "for(int _i=0;_i<8;_i++){ _r|="),
    (_dp1(0, 4), "a64_clz32((uint32_t)_v)", "while(_n<32 &&"),
    (_dp1(1, 4), "a64_clz64(_v)", "while(_n<64 &&"),
    (_dp1(0, 5), "a64_cls32((uint32_t)_v)", "while(_n<32-1 &&"),
    (_dp1(1, 5), "a64_cls64(_v)", "while(_n<64-1 &&"),
]


class TestBitopsPatterns(unittest.TestCase):
    def setUp(self):
        self.lift, _, self.emit = _load_kit()
        self.texts, _ = self.emit.translate([(0x10000 + 4 * i, w) for i, (w, _, _) in enumerate(FORMS)])

    def test_forms_and_knob(self):
        with _env(AG_LIFT_BITOPS="1"):
            for (w, want, _), text in zip(FORMS, self.texts):
                out = self.lift.bitops(text)
                self.assertIn(want, out, hex(w))
                self.assertNotIn("for(int _i", out, hex(w))
                self.assertNotIn("while(_n", out, hex(w))
        for off in (None, "0", "off", "no"):
            with _env(AG_LIFT_BITOPS=off):
                for (w, _, loop), text in zip(FORMS, self.texts):
                    self.assertEqual(self.lift.bitops(text), text, "%s %s" % (off, hex(w)))
                    self.assertIn(loop, text, hex(w))

    def test_fusion(self):
        # (the forms read x1 and write x3; the bitmap scan's CLZ then reads the RBIT's x3)
        rbit_text = self.emit.translate([(0x10000, _dp1(1, 0, rn=1))])[0][0]
        clz_text = self.emit.translate([(0x10000, _dp1(1, 4, rn=3))])[0][0]
        rbit32, clz32 = self.emit.translate([(0x10000, _dp1(0, 0, rn=1)), (0x10004, _dp1(0, 4, rn=3))])[0]
        with _env(AG_LIFT_BITOPS="1"):
            fused = self.lift.fuse_rbit_clz(self.lift.bitops(rbit_text) + "\n" + self.lift.bitops(clz_text))
            self.assertIn("a64_ctz64(_v)", fused)
            self.assertNotIn("a64_bitrev", fused)
            self.assertNotIn("a64_clz", fused)
            fused = self.lift.fuse_rbit_clz(self.lift.bitops(rbit32) + "\n" + self.lift.bitops(clz32))
            self.assertIn("a64_ctz32((uint32_t)_v)", fused)
            self.assertNotIn("a64_bitrev", fused)
            # (CLZ of another register: the RBIT result stays observable at the return)
            other = self.texts[7].replace("c->x[3]", "c->x[4]").replace("c->x[1]", "c->x[3]")
            text = self.lift.bitops(rbit32) + "\n" + self.lift.bitops(other)
            self.assertEqual(self.lift.fuse_rbit_clz(text), text)
            # (a label or any other statement between them: not adjacent)
            self.assertEqual(self.lift.fuse_rbit_clz(self.lift.bitops(rbit_text) + "\nL_1:;\n"
                                                      + self.lift.bitops(clz_text)),
                             self.lift.bitops(rbit_text) + "\nL_1:;\n" + self.lift.bitops(clz_text))
        with _env(AG_LIFT_BITOPS=None):
            text = rbit_text + "\n" + clz_text
            self.assertEqual(self.lift.fuse_rbit_clz(text), text)

    def test_header_gating(self):
        with _env(AG_LIFT_BITOPS="1"):
            h = self.lift.fpx_header(set(), set())
            for name in ("a64_bitrev64", "a64_bitrev32", "a64_rev16_32", "a64_rev64", "a64_clz64", "a64_cls32"):
                self.assertIn(name, h)
        with _env(AG_LIFT_BITOPS=None):
            self.assertNotIn("a64_bitrev", self.lift.fpx_header(set(), set()))


REF_C = r"""
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "bitops.h"

static int fails;
#define CHECK(cond, ...) do { if (!(cond)) { printf(__VA_ARGS__); printf("\n"); fails++; } } while (0)

/* the exact loops suyu's arm64_to_c.h emits (RBIT, REV16, REV32, REV, CLZ, CLS) */
static uint64_t ref_rbit(uint64_t v, int w) { uint64_t r = 0; for (int i = 0; i < w; i++) r = (r << 1) | ((v >> i) & 1); return r; }
static uint64_t ref_rev16(uint64_t v, int w) {
    uint64_t r = 0; for (int i = 0; i < w / 8; i++) { int p = (i ^ 1) * 8; r |= ((v >> (i * 8)) & 0xff) << p; } return r; }
static uint64_t ref_rev32_32(uint64_t v) {
    uint64_t r = 0; for (int i = 0; i < 4; i++) r |= ((v >> (i * 8)) & 0xff) << ((3 - i) * 8); return r; }
static uint64_t ref_rev32_64(uint64_t v) {
    uint64_t r = 0; for (int i = 0; i < 8; i++) { int p = ((i & 4) | (3 - (i & 3))) * 8; r |= ((v >> (i * 8)) & 0xff) << p; } return r; }
static uint64_t ref_rev64(uint64_t v) {
    uint64_t r = 0; for (int i = 0; i < 8; i++) r |= ((v >> (i * 8)) & 0xff) << ((7 - i) * 8); return r; }
static uint64_t ref_clz(uint64_t v, int w) { int n = 0; while (n < w && !((v >> (w - 1 - n)) & 1)) n++; return (uint64_t)n; }
static uint64_t ref_cls(uint64_t v, int w) {
    int n = 0; while (n < w - 1 && (((v >> (w - 1 - n)) & 1) == ((v >> (w - 2 - n)) & 1))) n++; return (uint64_t)n; }

static void one(uint64_t v) {
    CHECK(a64_bitrev64(v) == ref_rbit(v, 64), "bitrev64 %016llx", (unsigned long long)v);
    CHECK((uint64_t)a64_bitrev32((uint32_t)v) == ref_rbit(v, 32), "bitrev32 %016llx", (unsigned long long)v);
    CHECK((uint64_t)a64_rev16_32((uint32_t)v) == ref_rev16(v, 32), "rev16_32 %016llx", (unsigned long long)v);
    CHECK(a64_rev16_64(v) == ref_rev16(v, 64), "rev16_64 %016llx", (unsigned long long)v);
    CHECK((uint64_t)a64_rev32_32((uint32_t)v) == ref_rev32_32(v), "rev32_32 %016llx", (unsigned long long)v);
    CHECK(a64_rev32_64(v) == ref_rev32_64(v), "rev32_64 %016llx", (unsigned long long)v);
    CHECK(a64_rev64(v) == ref_rev64(v), "rev64 %016llx", (unsigned long long)v);
    CHECK(a64_clz32((uint32_t)v) == ref_clz(v, 32), "clz32 %016llx", (unsigned long long)v);
    CHECK(a64_clz64(v) == ref_clz(v, 64), "clz64 %016llx", (unsigned long long)v);
    CHECK(a64_cls32((uint32_t)v) == ref_cls(v, 32), "cls32 %016llx", (unsigned long long)v);
    CHECK(a64_cls64(v) == ref_cls(v, 64), "cls64 %016llx", (unsigned long long)v);
    /* the bitmap scan's fusion: CLZ(RBIT(v)) is CTZ(v), and 0 counts the width */
    CHECK(a64_clz64(a64_bitrev64(v)) == a64_ctz64(v), "ctz64 %016llx", (unsigned long long)v);
    CHECK(a64_clz32(a64_bitrev32((uint32_t)v)) == a64_ctz32((uint32_t)v), "ctz32 %016llx", (unsigned long long)v);
    CHECK(a64_ctz64(v) == (v ? (uint64_t)__builtin_ctzll(v) : 64), "ctz64 host %016llx", (unsigned long long)v);
}

int main(void) {
    static const uint64_t seed[] = {
        0, 1, 2, 3, 4, 7, 8, 15, 16, 31, 32, 33, 63, 64,
        0xffffffffULL, 0xffffffffffffffffULL, 0x80000000ULL, 0x8000000000000000ULL,
        0x7fffffffULL, 0x7fffffffffffffffULL, 0x5555555555555555ULL, 0xaaaaaaaaaaaaaaaaULL,
        0x3333333333333333ULL, 0xccccccccccccccccULL, 0x0123456789abcdefULL, 0xfedcba9876543210ULL,
        0x00000000ffffffffULL, 0xffffffff00000000ULL, 0x8000000000000001ULL, 0x0000000180000000ULL,
    };
    for (size_t i = 0; i < sizeof seed / sizeof *seed; i++) one(seed[i]);
    for (int b = 0; b < 64; b++) one(1ULL << b);
    uint64_t x = 0x9e3779b97f4a7c15ULL;
    for (int i = 0; i < 4096; i++) {
        x = x * 6364136223846793005ULL + 1442695040888963407ULL;
        one(x);
    }
    if (fails) return 1;
    printf("all ok\n");
    return 0;
}
"""


class TestBitopsSemantics(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        if sys.platform not in ("win32", "linux", "darwin"):
            raise unittest.SkipTest("no supported host")
        if platform.machine().lower() not in ("amd64", "x86_64", "x64"):
            raise unittest.SkipTest("the helpers need x86-64")
        cls.cc = _compiler()
        if not cls.cc:
            raise unittest.SkipTest("no C compiler on PATH (set CC)")
        a64_lift, _, _ = _load_kit()
        cls.lift = a64_lift
        cls.dir = tempfile.mkdtemp()
        with _env(AG_LIFT_BITOPS="1"):
            assert "a64_bitrev64" in a64_lift.fpx_header(set(), set())
        h = a64_lift.BITOPS_HEADER
        # (the fallback: the same helper block with the bitreverse builtin turned off)
        fb = h.replace("#if __has_builtin(__builtin_bitreverse64)", "#if 0").replace(
            "#if __has_builtin(__builtin_bitreverse32)", "#if 0")
        if fb == h:
            raise AssertionError("the bitreverse guards are not in BITOPS_HEADER")
        os.makedirs(os.path.join(cls.dir, "gen"))
        os.makedirs(os.path.join(cls.dir, "fb"))
        _newline(os.path.join(cls.dir, "gen", "bitops.h"), h)
        _newline(os.path.join(cls.dir, "fb", "bitops.h"), fb)
        _newline(os.path.join(cls.dir, "ref.c"), REF_C)
        cls.exes = []
        for inc in ("gen", "fb"):
            exe = os.path.join(cls.dir, inc, "ref.exe" if os.name == "nt" else "ref")
            cmd = [cls.cc, "-std=c11", "-O2", "-DA64_NO_MARKS", "-I", os.path.join(cls.dir, inc),
                   os.path.join(cls.dir, "ref.c"), "-o", exe]
            r = subprocess.run(cmd, capture_output=True, text=True, timeout=120)
            if r.returncode != 0:
                shutil.rmtree(cls.dir, ignore_errors=True)
                raise AssertionError("compile failed (%s):\n%s" % (inc, r.stderr or r.stdout))
            cls.exes.append(exe)

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(getattr(cls, "dir", ""), ignore_errors=True)

    def test_semantics(self):
        for exe in self.exes:
            r = subprocess.run([exe], capture_output=True, text=True, timeout=120)
            self.assertEqual(r.returncode, 0, "%s:\n%s%s" % (exe, r.stdout, r.stderr))
            self.assertIn("all ok", r.stdout)


DRIVER_C = r"""
#include "a64.h"
#include <stdio.h>
#include <string.h>
void f_80000000(Ctx *A64_NOESC);
static uint64_t mix(uint64_t x) {
    x += 0x9e3779b97f4a7c15ULL;
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
    return x ^ (x >> 31);
}
static uint64_t hashv(const Ctx *c) {
    uint64_t h = 0xcbf29ce484222325ULL;
    for (size_t i = 0; i < sizeof c->vreg; i++) h = (h ^ ((const uint8_t *)c->vreg)[i]) * 0x100000001b3ULL;
    return h;
}
int main(void) {
    static const uint32_t special[] = {0x00000000u, 0x80000000u, 0x7f800000u, 0xff800000u, 0x7fc00001u,
                                       0x7f800001u, 0x00000001u, 0x007fffffu, 0x00800000u, 0x3f800000u,
                                       0xbf800000u, 0x7f7fffffu, 0xff7fffffu, 0x4b000000u, 0xcb000000u};
    static Ctx c;
    for (int t = 0; t < 96; t++) {
        memset(&c, 0, sizeof c);
        c.fpsr = (t & 4) ? 16u : 0u;              /* (IXC: RECOMP_FPX_OPEN) */
        c.fpcr = (t & 8) ? (1ULL << 24) : 0ULL;   /* (FZ) */
        if (t & 16) c.fpcr |= 1ULL << 25;         /* (DN) */
        for (int i = 0; i < 32; i++) {
            c.vreg[i][0] = mix((uint64_t)t << 32 | (uint64_t)i);
            c.vreg[i][1] = mix(0x1000 + ((uint64_t)t << 8 | (uint64_t)i));
        }
        for (int lane = 0; lane < 4; lane++) {    /* (every lane of the operands a NaN / zero / subnormal / normal) */
            uint32_t a = special[(t * 4 + lane) % (int)(sizeof special / sizeof *special)];
            uint32_t b = special[(t * 4 + lane + 7) % (int)(sizeof special / sizeof *special)];
            c.vreg[1][lane >> 1] = (lane & 1) ? (c.vreg[1][lane >> 1] & 0xffffffff00000000ULL) | a
                                              : (c.vreg[1][lane >> 1] & 0xffffffffULL) | (uint64_t)b << 32;
            c.vreg[2][lane >> 1] = (lane & 1) ? (c.vreg[2][lane >> 1] & 0xffffffff00000000ULL) | b
                                              : (c.vreg[2][lane >> 1] & 0xffffffffULL) | (uint64_t)a << 32;
        }
        c.fpsr |= 0x9fu & (uint64_t)(t & 0x7f);   /* (cumulative flags set at some points, as TOTK's threads) */
        f_80000000(&c);
        printf("%d %016llx %016llx %016llx %016llx %llx %llx\n", t,
               (unsigned long long)c.vreg[3][0], (unsigned long long)c.vreg[3][1],
               (unsigned long long)c.vreg[1][0] ^ (unsigned long long)c.vreg[2][0],
               (unsigned long long)c.vreg[1][1] ^ (unsigned long long)c.vreg[2][1],
               (unsigned long long)c.fpsr, (unsigned long long)hashv(&c));
    }
    /* (one state every guard rejects: a NaN lane, an infinite sum, an infinite product, so the slow helpers run) */
    memset(&c, 0, sizeof c);
    c.fpsr = 16u;
    for (int i = 0; i < 32; i++) {
        c.vreg[i][0] = 0x7fc00001u | 0x7fc00001ULL << 32;
        c.vreg[i][1] = 0x7fc00001u | 0x7fc00001ULL << 32;
    }
    c.vreg[1][0] = 0x7f800000u | 0x7f800000ULL << 32;   /* +inf, +inf */
    c.vreg[1][1] = 0xff800000u | 0x7f800000ULL << 32;   /* -inf, +inf */
    c.vreg[2][0] = 0x7fc00001u | 0x7f800001ULL << 32;   /* qNaN, sNaN */
    c.vreg[2][1] = 0x00000001u | 0x00800000ULL << 32;   /* subnormal, normal */
    f_80000000(&c);
    printf("x %016llx %016llx %016llx %016llx %llx %llx\n",
           (unsigned long long)c.vreg[3][0], (unsigned long long)c.vreg[3][1],
           (unsigned long long)c.vreg[1][0] ^ (unsigned long long)c.vreg[2][0],
           (unsigned long long)c.vreg[1][1] ^ (unsigned long long)c.vreg[2][1],
           (unsigned long long)c.fpsr, (unsigned long long)hashv(&c));
    return 0;
}
"""


class TestFpxSlow(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.dir = tempfile.mkdtemp()

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(cls.dir, ignore_errors=True)

    def setUp(self):
        self.lift, self.rtgen, self.emit = _load_kit()

    def _out(self, words, env):
        kw = {"A64_NO_VFPX": None}
        kw.update(env)
        with _env(**kw):
            texts, _ = self.emit.translate([(0x10000 + 4 * i, w) for i, w in enumerate(words)])
            used, vfpx, slow = set(), set(), {}
            outs = [self.lift.vectorize_fpx(self.lift.outline_fpx(t, used), vfpx, slow) for t in texts]
            return outs, used, vfpx, slow

    def test_outlined(self):
        words = [0x4EA2F423,                             # FMIN .4S
                 0x6E22D423,                             # FADDP .4S
                 0x4F829023,                             # FMUL .4S, lane 0
                 0x4F821023]                             # FMLA .4S, lane 0
        inline, _, _, _ = self._out(words, {})
        out, used, vfpx, slow = self._out(words, {"AG_LIFT_FPX_SLOW": "1"})
        self.assertIn("a64_vfpx_minmax_slow4(c,c->vreg[3],c->vreg[1],c->vreg[2])", out[0])
        self.assertIn("a64_vfpx_addp32_slow4(c,c->vreg[3],c->vreg[1],c->vreg[2])", out[1])
        self.assertIn("a64_vfpx_mul32_lane_slow4(c,c->vreg[3],c->vreg[1],(const uint8_t*)c->vreg[2]+0)", out[2])
        self.assertIn("a64_vfpx_fma32_slow4(c,c->vreg[3],c->vreg[1],(const uint8_t*)c->vreg[2]+0)", out[3])
        for text in out:
            self.assertNotIn("_quiet=0x400000ULL", text)          # (the fallback body is gone from the site)
        self.assertIn("_quiet=0x400000ULL", inline[0])            # (without the knob it stays inline)
        self.assertEqual(sorted(slow), ["a64_vfpx_addp32_slow4", "a64_vfpx_fma32_slow4",
                                        "a64_vfpx_minmax_slow4", "a64_vfpx_mul32_lane_slow4"])
        h = self.lift.fpx_header(used, vfpx, slow)
        for name in slow:
            self.assertIn(name, h)
        self.assertNotIn("a64_vfpx_minmax_slow4", self.lift.fpx_header(used, vfpx))
        # (A64_NO_VFPX still turns every vectorizer off: no guard, so nothing to outline)
        out, _, vfpx, slow = self._out(words, {"A64_NO_VFPX": "1", "AG_LIFT_FPX_SLOW": "1"})
        self.assertNotIn("a64_vfpx_", "".join(out))
        self.assertEqual(slow, {})
        self.assertIn("_quiet=0x400000ULL", out[0])

    def test_slow_body_is_the_original_block(self):
        # FADDP .4S: the outlined body is the emitter's own per-lane block with the register reads and write moved to
        # the pointer parameters (n, m, d), so it runs exactly the code the inline fallback ran.
        words = [0x6E22D423]
        inline, _, _, _ = self._out(words, {})
        _, used, vfpx, slow = self._out(words, {"AG_LIFT_FPX_SLOW": "1"})
        body = slow["a64_vfpx_addp32_slow4"][1]
        self.assertIn("memcpy(_n,n,16);memcpy(_m,m,16);", body)
        self.assertIn("{uint64_t _a=_n[0],_b=_n[1],_v=0;_v=a64_fpx_add32_add32(c,_a,_b);_r[0]=(uint32_t)_v;}", body)
        self.assertIn("{uint64_t _a=_m[0],_b=_m[1],_v=0;_v=a64_fpx_add32_add32(c,_a,_b);_r[2]=(uint32_t)_v;}", body)
        self.assertIn("memcpy(d,_r,16);}", body)
        self.assertNotIn("c->vreg[", body)
        self.assertEqual(inline[0].count("a64_fpx_add32_add32(c,_a,_b)"), body.count("a64_fpx_add32_add32(c,_a,_b)"))

    @staticmethod
    def _image(words):
        code = {0x80000000 + 4 * i: w for i, w in enumerate(words)}
        return type("Img", (), {
            "entries": {0x80000000}, "hooks": {}, "names": {}, "eh_starts": None,
            "in_code": staticmethod(lambda a: a in code), "word": staticmethod(lambda a: code[a]),
        })()

    def test_lift_agrees_with_inline_fallback(self):
        cc = _compiler()
        if not cc:
            self.skipTest("no C compiler on PATH (set CC)")
        words = [0x4EA2F423,        # FMIN .4S
                 0x6E22D423,        # FADDP .4S
                 0x4F829023,        # FMUL .4S, lane 0
                 0xD65F03C0]        # RET
        exes = []
        for knobs in ({}, {"AG_LIFT_FPX_SLOW": "1"}):
            d = tempfile.mkdtemp(dir=self.dir)
            self.rtgen.write(d)
            with _env(A64_NO_VFPX=None, AG_LIFT_BITOPS=None, **knobs):
                L = self.lift.Lifter(self._image(words))
                L.discover()
                L.write(d)
            with open(os.path.join(d, "code_000.c"), encoding="utf-8") as f:
                code = f.read()
            if knobs:
                self.assertIn("a64_vfpx_minmax_slow4(c,", code)
                self.assertIn("a64_vfpx_addp32_slow4(c,", code)
                with open(os.path.join(d, "a64_fpx.h"), encoding="utf-8") as f:
                    header = f.read()
                self.assertIn("void a64_vfpx_minmax_slow4(", header)
                self.assertIn("void a64_vfpx_addp32_slow4(", header)
            else:
                self.assertNotIn("_slow", code)
                self.assertIn("a64_vfpx_minmax(c,", code)
            _newline(os.path.join(d, "main.c"), DRIVER_C)
            exe = os.path.join(d, "run.exe" if os.name == "nt" else "run")
            cmd = [cc, "-std=c11", "-O2", "-mfma", "-DA64_NO_MARKS", "-I", d, "-I", RT,
                   os.path.join(d, "code_000.c"), os.path.join(d, "a64_suyu.c"), os.path.join(d, "main.c"),
                   "-o", exe]
            rt = subprocess.run([cc, "--rtlib=compiler-rt", "-print-libgcc-file-name"],
                                capture_output=True, text=True)
            if rt.returncode == 0 and os.path.exists(rt.stdout.strip()):   # (__cpu_model)
                cmd.append(rt.stdout.strip())
            r = subprocess.run(cmd, capture_output=True, text=True, timeout=180)
            if r.returncode != 0:
                self.fail("compile failed (%s):\n%s" % (knobs, r.stderr[-4000:] or r.stdout[-4000:]))
            exes.append((knobs, exe, d))
        outs = []
        for knobs, exe, _ in exes:
            r = subprocess.run([exe], capture_output=True, text=True, timeout=120)
            self.assertEqual(r.returncode, 0, "%s:\n%s%s" % (knobs, r.stdout[-2000:], r.stderr[-2000:]))
            self.assertTrue(r.stdout.strip(), knobs)
            outs.append(r.stdout)
        self.assertEqual(outs[0], outs[1])


class TestKnobSummary(unittest.TestCase):
    def test_summary(self):
        sys.path.insert(0, os.path.join(REPO, "scripts"))
        sys.path.insert(0, os.path.join(REPO, "lifter"))
        import codegen  # noqa: E402
        with _env(AG_LIFT_BITOPS=None, AG_LIFT_FPX_SLOW=None):
            s = codegen.summary()
            self.assertNotIn("bitops", s)
            self.assertNotIn("fpx slow", s)
        with _env(AG_LIFT_BITOPS="1", AG_LIFT_FPX_SLOW="1"):
            s = codegen.summary()
            self.assertIn(", bitops on", s)
            self.assertIn(", fpx slow on", s)
        with _env(AG_LIFT_BITOPS="0", AG_LIFT_FPX_SLOW="0"):
            s = codegen.summary()
            self.assertNotIn("bitops", s)
            self.assertNotIn("fpx slow", s)


class TestClz32RuntimeHeader(unittest.TestCase):
    """a64_clz32 in rt/a64.h must work whether AG_LIFT_BITOPS is off or on (no clash with BITOPS_HEADER)."""

    def test_a64_h_with_and_without_bitops(self):
        cc = _compiler()
        if not cc:
            self.skipTest("no C compiler")
        import a64_lift  # noqa: E402
        src = (
            '#include <stdio.h>\n'
            '#include "a64.h"\n'
            'int main(void) {\n'
            '    if (a64_clz32(0u) != 32u) return 1;\n'
            '    if (a64_clz32(1u) != 31u) return 2;\n'
            '    if (a64_clz32(0x80000000u) != 0u) return 3;\n'
            '    if (a64_clz32(0x00100000u) != 11u) return 4;\n'
            '    printf("ok\\n");\n'
            '    return 0;\n'
            '}\n'
        )
        for label, fpx_h in (("no_bitops", ""), ("with_bitops", a64_lift.BITOPS_HEADER)):
            with tempfile.TemporaryDirectory() as d:
                _newline(os.path.join(d, "a64_suyu.h"), "")
                _newline(os.path.join(d, "a64_fpx.h"), fpx_h)
                _newline(os.path.join(d, "t.c"), src)
                exe = os.path.join(d, "t.exe" if os.name == "nt" else "t")
                r = subprocess.run([cc, "-std=c11", "-O2", "-DA64_NO_MARKS", "-I", d, "-I", RT,
                                    os.path.join(d, "t.c"), "-o", exe],
                                   capture_output=True, text=True, timeout=60)
                self.assertEqual(r.returncode, 0, "%s:\n%s" % (label, r.stderr))
                run = subprocess.run([exe], capture_output=True, text=True, timeout=30)
                self.assertEqual(run.returncode, 0, "%s: %s" % (label, run.stderr))
                self.assertEqual(run.stdout.strip(), "ok")


if __name__ == "__main__":
    unittest.main()
