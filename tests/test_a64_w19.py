"""Desk tests for the Wave 19 lift knobs in third_party/a64-kit/lift/a64_lift.py, no game data.

    python -m unittest tests.test_a64_w19

* TestPatterns feeds the emitter's own C for NEON integer ADD/SUB/MUL, same-register FMLA/FMLS and FDIV through the
  new vectorizers and checks the rigid replacement (helper name, byte count, registers, the FMLS sign flip) and that
  AG_LIFT_VINT / AG_LIFT_VFMA / AG_LIFT_VFDIV off (and A64_NO_*) leaves the loops.
* TestSemantics compiles the generated a64_fpx.h helpers against the scalar per-lane helper they replace, for every
  integer width and both halves, and for FMLA/FMLS/FDIV over special and random float lanes under FZ on and off.
* TestLiftCompiles lifts the instructions through the real pipeline with the knobs on and compiles the result.
* TestHeaderGating and TestKnobSummary check the generated header and lift_knobs.txt.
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

KNOBS = ("AG_LIFT_VINT", "AG_LIFT_VFMA", "AG_LIFT_VFDIV", "A64_NO_VINT", "A64_NO_VFMA", "A64_NO_VFDIV",
         "A64_NO_VFPX")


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


# ADD/SUB/MUL .16B/.8H/.4S/.2D and the .8B/.4H/.2S forms; FMLA/FMLS and FDIV .4S/.2S.
INT_WORDS = [
    (0x4EA28423, "a64_vintx_add32(c,c->vreg[3],c->vreg[1],c->vreg[2],16);"),
    (0x4EE28423, "a64_vintx_add64(c,c->vreg[3],c->vreg[1],c->vreg[2],16);"),
    (0x4E628423, "a64_vintx_add16(c,c->vreg[3],c->vreg[1],c->vreg[2],16);"),
    (0x4E228423, "a64_vintx_add8(c,c->vreg[3],c->vreg[1],c->vreg[2],16);"),
    (0x0EA28423, "a64_vintx_add32(c,c->vreg[3],c->vreg[1],c->vreg[2],8);"),
    (0x0E628423, "a64_vintx_add16(c,c->vreg[3],c->vreg[1],c->vreg[2],8);"),
    (0x0E228423, "a64_vintx_add8(c,c->vreg[3],c->vreg[1],c->vreg[2],8);"),
    (0x6EA28423, "a64_vintx_sub32(c,c->vreg[3],c->vreg[1],c->vreg[2],16);"),
    (0x6EE28423, "a64_vintx_sub64(c,c->vreg[3],c->vreg[1],c->vreg[2],16);"),
    (0x2EA28423, "a64_vintx_sub32(c,c->vreg[3],c->vreg[1],c->vreg[2],8);"),
    (0x4EA29C23, "a64_vintx_mul32(c,c->vreg[3],c->vreg[1],c->vreg[2],16);"),
    (0x4E629C23, "a64_vintx_mul16(c,c->vreg[3],c->vreg[1],c->vreg[2],16);"),
    (0x4E229C23, "a64_vintx_mul8(c,c->vreg[3],c->vreg[1],c->vreg[2],16);"),
    (0x0EA29C23, "a64_vintx_mul32(c,c->vreg[3],c->vreg[1],c->vreg[2],8);"),
]
FMA_WORDS = [
    (0x4E22CC23, "a64_vfpx_fma32_reg(c,c->vreg[3],c->vreg[1],c->vreg[2],16,0);"),
    (0x4EA2CC23, "a64_vfpx_fma32_reg(c,c->vreg[3],c->vreg[1],c->vreg[2],16,1);"),
    (0x0E22CC23, "a64_vfpx_fma32_reg(c,c->vreg[3],c->vreg[1],c->vreg[2],8,0);"),
    (0x0EA2CC23, "a64_vfpx_fma32_reg(c,c->vreg[3],c->vreg[1],c->vreg[2],8,1);"),
]
DIV_WORDS = [
    (0x6E22FC23, "a64_vfpx_div32(c,c->vreg[3],c->vreg[1],c->vreg[2],16);"),
    (0x2E22FC23, "a64_vfpx_div32(c,c->vreg[3],c->vreg[1],c->vreg[2],8);"),
]


class TestPatterns(unittest.TestCase):
    def setUp(self):
        self.lift, _, self.emit = _load_kit()

    def _out(self, words, env):
        kw = dict.fromkeys(KNOBS)
        kw.update(env)
        with _env(**kw):
            texts, _ = self.emit.translate([(0x10000 + 4 * i, w) for i, w in enumerate(words)])
            used, vfpx, slow, vint = set(), set(), {}, set()
            outs = []
            for t in texts:
                t = self.lift.outline_fpx(t, used)
                t = self.lift.vectorize_fpx(t, vfpx, slow)
                t = self.lift.vectorize_vint(t, vint)
                t = self.lift.vectorize_vfma_reg(t, vfpx)
                t = self.lift.vectorize_vdiv(t, vfpx)
                outs.append((t, used, vfpx, vint))
            return outs

    def test_integer(self):
        out = self._out([w for w, _ in INT_WORDS], {"AG_LIFT_VINT": "1"})
        for (w, want), (text, _, _, vint) in zip(INT_WORDS, out):
            self.assertIn(want, text, hex(w))
            self.assertNotIn("for(int _i=0;_i<", text, hex(w))
            self.assertEqual(vint, {"vint"}, hex(w))
        # a 64-bit MUL is not a NEON form and is left alone
        text = self._out([0x4EE29C23], {"AG_LIFT_VINT": "1"})[0][0]
        self.assertNotIn("a64_vintx_", text)

    def test_fma(self):
        for w, want in FMA_WORDS:
            text, _, vfpx, _ = self._out([w], {"AG_LIFT_VFMA": "1"})[0]
            self.assertIn(want, text, hex(w))
            self.assertNotIn("a64_fpx_fma32_fma32(c,_a,_b,_z)", text, hex(w))
            self.assertEqual(vfpx, {("vfmls32_reg" if want.rstrip(";").endswith(",1)") else "vffma32_reg")},
                             hex(w))

    def test_fdiv(self):
        out = self._out([w for w, _ in DIV_WORDS], {"AG_LIFT_VFDIV": "1"})
        for (w, want), (text, _, vfpx, _) in zip(DIV_WORDS, out):
            self.assertIn(want, text, hex(w))
            self.assertNotIn("a64_fpx_div32_div32(c,_a,_b)", text, hex(w))
            self.assertEqual(vfpx, {"vfdiv32"}, hex(w))

    def test_knobs(self):
        words = [INT_WORDS[0][0], FMA_WORDS[0][0], DIV_WORDS[0][0]]
        for knob, want in (("AG_LIFT_VINT", "a64_vintx_"), ("AG_LIFT_VFMA", "a64_vfpx_fma32_reg"),
                           ("AG_LIFT_VFDIV", "a64_vfpx_div32(")):
            out = self._out(words, {"AG_LIFT_VINT": "1", "AG_LIFT_VFMA": "1", "AG_LIFT_VFDIV": "1", knob: "0"})
            self.assertNotIn(want, "".join(t for t, _, _, _ in out), knob)
        # (A64_NO_VFPX turns the FP passes off too, the integer one stays: it does not touch FP state)
        out = self._out(words, {"AG_LIFT_VINT": "1", "AG_LIFT_VFMA": "1", "AG_LIFT_VFDIV": "1",
                                "A64_NO_VFPX": "1"})
        self.assertIn("a64_vintx_add32", out[0][0])
        self.assertNotIn("a64_vfpx_", out[1][0] + out[2][0])
        # (the A64_NO_* fine-grained offs)
        for knob, idx, want in (("A64_NO_VINT", 0, "a64_vintx_"), ("A64_NO_VFMA", 1, "a64_vfpx_fma32_reg"),
                                ("A64_NO_VFDIV", 2, "a64_vfpx_div32(")):
            out = self._out(words, {"AG_LIFT_VINT": "1", "AG_LIFT_VFMA": "1", "AG_LIFT_VFDIV": "1", knob: "1"})
            self.assertNotIn(want, out[idx][0], knob)


class TestHeaderGating(unittest.TestCase):
    def setUp(self):
        self.lift, _, _ = _load_kit()

    def test_gating(self):
        nothing = self.lift.fpx_header(set(), set())
        for name in ("a64_vintx_mullo32", "A64_VINTX_BIN(add32", "a64_vfpx_fma32_reg", "a64_vfpx_div32"):
            self.assertNotIn(name, nothing)
        only_int = self.lift.fpx_header(set(), set(), None, {"vint"})
        self.assertIn("a64_vintx_mullo32", only_int)
        self.assertIn("A64_VINTX_BIN(add32, _mm_add_epi32", only_int)
        self.assertNotIn("a64_vfpx_fma32_reg", only_int)
        self.assertNotIn("a64_vfpx_div32", only_int)
        only_fma = self.lift.fpx_header({("fma32", "fma32", 3, 3)}, {"vffma32_reg"})
        self.assertIn("a64_vfpx_fma32_reg", only_fma)
        self.assertNotIn("a64_vfpx_div32", only_fma)
        only_div = self.lift.fpx_header({("div32", "div32", 2, 2)}, {"vfdiv32"})
        self.assertIn("a64_vfpx_div32", only_div)
        self.assertNotIn("a64_vfpx_fma32_reg", only_div)


SEM_C = r"""
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "a64.h"

static int fails;
#define CHECK(cond, ...) do { if (!(cond)) { fails++; printf("FAIL line %d: ", __LINE__); printf(__VA_ARGS__); \
                                            printf("\n"); } } while (0)

/* the exact bodies the generated wrappers call; only reached where a lane's fast path refuses */
uint64_t recomp_fpe_fma32(GuestContext *c, uint64_t a, uint64_t b, uint64_t z) {
    const uint32_t t = (uint32_t)recomp_fpx_fb(__builtin_fmaf(recomp_fpx_f(a), recomp_fpx_f(b), recomp_fpx_f(z)));
    if (RECOMP_FPX_FZ(c) && (t & 0x7fffffffu) && (t & 0x7fffffffu) < 0x00800000u) {
        c->fpsr |= 8u;
        return t & 0x80000000u;
    }
    return t;
}
uint64_t recomp_fpe_div32(GuestContext *c, uint64_t a, uint64_t b) {
    const uint32_t t = (uint32_t)recomp_fpx_fb(recomp_fpx_f(a) / recomp_fpx_f(b));
    if (RECOMP_FPX_FZ(c) && (t & 0x7fffffffu) && (t & 0x7fffffffu) < 0x00800000u) {
        c->fpsr |= 8u;
        return t & 0x80000000u;
    }
    return t;
}

static void state(Ctx *c, int fz) {
    memset(c, 0, sizeof *c);
    c->fpsr = 16;                       /* IXC: RECOMP_FPX_OPEN */
    c->fpcr = fz ? (1ULL << 24) : 0;    /* FZ */
}

static uint64_t mix(uint64_t x) {
    x += 0x9e3779b97f4a7c15ULL;
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
    return x ^ (x >> 31);
}

/* integer helpers: exact wrapping arithmetic for both the low half and the full vector */
#define INT_TEST(name, ty, expr) do { \
    for (int bytes = 8; bytes <= 16; bytes += 8) { \
        uint8_t ab[16], bb[16], ob[16], rb[16]; \
        for (int k = 0; k < 16; k++) { ab[k] = (uint8_t)mix((uint64_t)k * 3 + bytes); \
                                       bb[k] = (uint8_t)mix((uint64_t)k * 7 + bytes + 1); } \
        memset(ob, 0xaa, 16); memset(rb, 0, 16); \
        a64_vintx_##name(&c, (uint64_t *)ob, (const uint64_t *)ab, (const uint64_t *)bb, bytes); \
        const ty *pa = (const ty *)ab, *pb = (const ty *)bb; ty *pr = (ty *)rb; \
        for (int i = 0; i < bytes / (int)sizeof(ty); i++) pr[i] = (ty)(expr); \
        CHECK(memcmp(ob, rb, 16) == 0, #name " bytes %d", bytes); \
    } } while (0)

static void test_int(void) {
    Ctx c; state(&c, 0);
    INT_TEST(add8, uint8_t, pa[i] + pb[i]);
    INT_TEST(add16, uint16_t, pa[i] + pb[i]);
    INT_TEST(add32, uint32_t, pa[i] + pb[i]);
    INT_TEST(add64, uint64_t, pa[i] + pb[i]);
    INT_TEST(sub8, uint8_t, pa[i] - pb[i]);
    INT_TEST(sub16, uint16_t, pa[i] - pb[i]);
    INT_TEST(sub32, uint32_t, pa[i] - pb[i]);
    INT_TEST(sub64, uint64_t, pa[i] - pb[i]);
    INT_TEST(mul8, uint8_t, pa[i] * pb[i]);
    INT_TEST(mul16, uint16_t, pa[i] * pb[i]);
    INT_TEST(mul32, uint32_t, pa[i] * pb[i]);
}

/* an FMA/FMLS/FDIV vector against the per-lane scalar wrapper it replaces, output bytes and FPSR */
static void test_fp(void) {
    static const uint32_t sp[] = {
        0x00000000u, 0x80000000u, 0x7f800000u, 0xff800000u, 0x7fc00001u, 0x7f800001u, 0x00000001u,
        0x007fffffu, 0x00800000u, 0x3f800000u, 0xbf800000u, 0x7f7fffffu, 0xff7fffffu, 0x4b000000u,
        0xcb000000u, 0x40490fdbu, 0x3f000000u, 0x40000000u,
    };
    const int ns = (int)(sizeof sp / sizeof *sp);
    for (int fz = 0; fz <= 1; fz++) {
        for (int t = 0; t < 256; t++) {
            uint32_t ain[4], bin[4], zin[4];
            for (int j = 0; j < 4; j++) {
                ain[j] = sp[(t * 4 + j) % ns];
                bin[j] = sp[(t * 4 + j + 5) % ns];
                zin[j] = sp[(t * 4 + j + 11) % ns];
            }
            for (int bytes = 8; bytes <= 16; bytes += 8) {
                for (int fmls = 0; fmls <= 1; fmls++) {
                    Ctx c1, c2;
                    state(&c1, fz);
                    memcpy(c1.vreg[1], ain, 16); memcpy(c1.vreg[2], bin, 16); memcpy(c1.vreg[3], zin, 16);
                    c2 = c1;
                    a64_vfpx_fma32_reg(&c1, c1.vreg[3], c1.vreg[1], c1.vreg[2], bytes, fmls);
                    for (int j = 0; j < bytes / 4; j++) {
                        const uint32_t aa = fmls ? (ain[j] ^ 0x80000000u) : ain[j];
                        const uint32_t r = (uint32_t)a64_fpx_fma32_fma32(&c2, aa, bin[j], zin[j]);
                        c2.vreg[3][j >> 1] = (j & 1) ? ((c2.vreg[3][j >> 1] & 0xffffffffULL) | (uint64_t)r << 32)
                                                     : ((c2.vreg[3][j >> 1] & 0xffffffff00000000ULL) | r);
                    }
                    if (bytes == 8) c2.vreg[3][1] = 0;
                    CHECK(memcmp(c1.vreg[3], c2.vreg[3], 16) == 0, "fma fz %d t %d bytes %d fmls %d",
                          fz, t, bytes, fmls);
                    CHECK(c1.fpsr == c2.fpsr, "fma fpsr fz %d t %d bytes %d fmls %d", fz, t, bytes, fmls);
                }
                {
                    Ctx c1, c2;
                    state(&c1, fz);
                    memcpy(c1.vreg[1], ain, 16); memcpy(c1.vreg[2], bin, 16);
                    c2 = c1;
                    a64_vfpx_div32(&c1, c1.vreg[3], c1.vreg[1], c1.vreg[2], bytes);
                    for (int j = 0; j < bytes / 4; j++) {
                        const uint32_t r = (uint32_t)a64_fpx_div32_div32(&c2, ain[j], bin[j]);
                        c2.vreg[3][j >> 1] = (j & 1) ? ((c2.vreg[3][j >> 1] & 0xffffffffULL) | (uint64_t)r << 32)
                                                     : ((c2.vreg[3][j >> 1] & 0xffffffff00000000ULL) | r);
                    }
                    if (bytes == 8) c2.vreg[3][1] = 0;
                    CHECK(memcmp(c1.vreg[3], c2.vreg[3], 16) == 0, "div fz %d t %d bytes %d", fz, t, bytes);
                    CHECK(c1.fpsr == c2.fpsr, "div fpsr fz %d t %d bytes %d", fz, t, bytes);
                }
            }
        }
    }
}

int main(void) {
    test_int();
    test_fp();
    if (fails) return 1;
    printf("all ok\n");
    return 0;
}
"""


class TestSemantics(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        if sys.platform not in ("win32", "linux", "darwin"):
            raise unittest.SkipTest("no supported host")
        if platform.machine().lower() not in ("amd64", "x86_64", "x64"):
            raise unittest.SkipTest("the helpers need x86-64 SSE2/FMA")
        cls.cc = _compiler()
        if not cls.cc:
            raise unittest.SkipTest("no C compiler on PATH (set CC)")
        a64_lift, a64_rtgen, _ = _load_kit()
        cls.dir = tempfile.mkdtemp()
        try:
            _newline(os.path.join(cls.dir, "a64_suyu.h"), a64_rtgen.runtime_h())
            used = {("fma32", "fma32", 3, 3), ("div32", "div32", 2, 2)}
            vfpx = {"vffma32_reg", "vfmls32_reg", "vfdiv32"}
            _newline(os.path.join(cls.dir, "a64_fpx.h"), a64_lift.fpx_header(used, vfpx, None, {"vint"}))
            _newline(os.path.join(cls.dir, "sem.c"), SEM_C)
        except BaseException:
            shutil.rmtree(cls.dir, ignore_errors=True)
            raise
        cls.exe = os.path.join(cls.dir, "sem.exe" if os.name == "nt" else "sem")
        cls.exe_scalar = os.path.join(cls.dir, "sem_scalar.exe" if os.name == "nt" else "sem_scalar")
        for exe, extra in ((cls.exe, []), (cls.exe_scalar, ["-DRECOMP_NO_NATIVE_FP"])):
            cmd = [cls.cc, "-std=c11", "-O2", "-mfma", "-DA64_NO_MARKS"] + extra + \
                  ["-I", cls.dir, "-I", RT, os.path.join(cls.dir, "sem.c"), "-o", exe]
            r = subprocess.run(cmd, capture_output=True, text=True, timeout=120)
            if r.returncode != 0:
                shutil.rmtree(cls.dir, ignore_errors=True)
                raise AssertionError("compile failed (%s):\n%s" % (" ".join(extra), r.stderr or r.stdout))

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(getattr(cls, "dir", ""), ignore_errors=True)

    def test_semantics(self):
        for exe in (self.exe, self.exe_scalar):
            r = subprocess.run([exe], capture_output=True, text=True, timeout=120)
            self.assertEqual(r.returncode, 0, "%s: %s%s" % (exe, r.stdout[-4000:], r.stderr[-4000:]))
            self.assertIn("all ok", r.stdout)


class TestLiftCompiles(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.cc = _compiler()
        if not cls.cc:
            raise unittest.SkipTest("no C compiler on PATH (set CC)")
        cls.lift, cls.rtgen, _ = _load_kit()
        cls.dir = tempfile.mkdtemp()

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(getattr(cls, "dir", ""), ignore_errors=True)

    def test_lift_and_compile(self):
        words = [w for w, _ in INT_WORDS] + [w for w, _ in FMA_WORDS] + [w for w, _ in DIV_WORDS] + [0xD65F03C0]
        code = {0x80000000 + 4 * i: w for i, w in enumerate(words)}
        img = type("Img", (), {
            "entries": {0x80000000}, "hooks": {}, "names": {}, "eh_starts": None,
            "in_code": staticmethod(lambda a: a in code), "word": staticmethod(lambda a: code[a]),
        })()
        d = tempfile.mkdtemp(dir=self.dir)
        self.rtgen.write(d)
        with _env(AG_LIFT_VINT="1", AG_LIFT_VFMA="1", AG_LIFT_VFDIV="1", A64_NO_VFPX=None):
            L = self.lift.Lifter(img)
            L.discover()
            L.write(d)
        with open(os.path.join(d, "code_000.c"), encoding="utf-8") as f:
            text = f.read()
        for helper in ("a64_vintx_add32(c,", "a64_vintx_mul32(c,", "a64_vfpx_fma32_reg(c,",
                       "a64_vfpx_div32(c,"):
            self.assertIn(helper, text)
        with open(os.path.join(d, "a64_fpx.h"), encoding="utf-8") as f:
            header = f.read()
        for name in ("A64_VINTX_BIN(add32", "A64_VINTX_BIN(mul8", "a64_vfpx_fma32_reg", "a64_vfpx_div32"):
            self.assertIn(name, header)
        obj = os.path.join(d, "code_000.o")
        r = subprocess.run([self.cc, "-std=c11", "-O2", "-mfma", "-DA64_NO_MARKS", "-I", d, "-I", RT,
                            "-c", os.path.join(d, "code_000.c"), "-o", obj],
                           capture_output=True, text=True, timeout=120)
        self.assertEqual(r.returncode, 0, "lifted C did not compile:\n%s" % (r.stderr[-4000:] or r.stdout))


class TestKnobSummary(unittest.TestCase):
    def test_summary(self):
        sys.path.insert(0, os.path.join(REPO, "scripts"))
        sys.path.insert(0, os.path.join(REPO, "lifter"))
        import codegen  # noqa: E402
        with _env(AG_LIFT_VINT=None, AG_LIFT_VFMA=None, AG_LIFT_VFDIV=None):
            s = codegen.summary()
            for name in ("vint", "vfma", "vdiv"):
                self.assertNotIn(name, s)
        with _env(AG_LIFT_VINT="1", AG_LIFT_VFMA="1", AG_LIFT_VFDIV="1"):
            s = codegen.summary()
            self.assertIn(", vint on", s)
            self.assertIn(", vfma on", s)
            self.assertIn(", vdiv on", s)
        with _env(AG_LIFT_VINT="0", AG_LIFT_VFMA="0", AG_LIFT_VFDIV="0"):
            s = codegen.summary()
            for name in ("vint", "vfma", "vdiv"):
                self.assertNotIn(name, s)


if __name__ == "__main__":
    unittest.main()
