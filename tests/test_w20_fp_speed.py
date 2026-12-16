"""Desk tests for the Wave 20 FP speedups, no game data.

    python -m unittest tests.test_w20_fp_speed

* TestHelperFlags checks build_speed's default-on helper -O2 (-mfma, -ffp-contract=off, matching the chunks), the
  opt-outs (AFTERGLOW_HELPERS_O2=0, A64_FPX_FMA3=0) and the AFTERGLOW_FPX_PROBE define and object tags.
* TestEstimate compiles EstimateRuntimeC and compares the four specialised lane entries (single/double x
  reciprocal/rsqrt) and the generic dispatcher with the pre-split core on seeded operands and every FPCR mode
  (RMode, FZ, DN): same result bits and same FPSR.
* TestProbe compiles a64_suyu.h with -DRECOMP_FPX_PROBE_STATS and checks that RECOMP_FPX_OPEN and the native helpers
  report the gate cause (FPSR.IXC, FPCR bit) and the helper's own (NaN, subnormal) through recomp_fpx_probe.
"""
import contextlib
import os
import platform
import shutil
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
KIT = os.path.join(REPO, "third_party", "a64-kit")
LIFT = os.path.join(KIT, "lift")
RT = os.path.join(KIT, "rt")
TOOLS = os.path.join(KIT, "tools")
for p in (LIFT, TOOLS, os.path.join(REPO, "scripts")):
    if p not in sys.path:
        sys.path.insert(0, p)


def _load_kit():
    try:
        import a64_lift, a64_rtgen, a64emit  # noqa: F401
        a64emit.lib()                          # rebuilds the emitter when arm64_to_c.h changed
    except (Exception, SystemExit) as e:       # noqa: BLE001
        raise unittest.SkipTest("a64emit is not available: %s" % e)
    return a64_lift, a64_rtgen, a64emit


def _compiler():
    for name in (os.environ.get("CC"), "clang", "gcc", "cc"):
        if name and shutil.which(name):
            return shutil.which(name)
    return None


def _newline(path, text):
    with open(path, "w", encoding="utf-8", newline="\n") as f:
        f.write(text)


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


class TestHelperFlags(unittest.TestCase):
    def _speed(self, **kw):
        import build_speed
        env = dict(AFTERGLOW_HELPERS_O2=None, A64_FPX_FMA3=None, AFTERGLOW_CHUNK_MARCH=None,
                   AFTERGLOW_FPX_PROBE=None, AFTERGLOW_CHUNK_O3=None, AFTERGLOW_LTO=None,
                   AFTERGLOW_LTO_HOST=None, AFTERGLOW_PGO_GEN=None, AFTERGLOW_PGO_USE=None,
                   AFTERGLOW_FUNC_SECTIONS=None, AFTERGLOW_LINK_ORDER=None, AFTERGLOW_LINK_MAP=None,
                   AFTERGLOW_CHUNK_CAPTURE=None)
        env.update(kw)
        with _env(**env):
            return build_speed.Speed("O2")

    def test_default_o2_fma(self):
        import build_speed
        with mock.patch.object(build_speed, "MAC", False):
            s = self._speed()
            f = s.helper_flags(["-O1", "-g0"])
            self.assertIn("-O2", f)
            self.assertIn("-mfma", f)
            self.assertIn("-ffp-contract=off", f)
            self.assertIn("-march=x86-64-v3", f)
            self.assertEqual(s.helper_tag(), "_o2f")
            self.assertIn("helpers -O2 -mfma", s.describe())

    def test_mac_flags(self):
        import build_speed
        with mock.patch.object(build_speed, "MAC", True):
            f = self._speed().helper_flags(["-O1", "-g0"])
        self.assertIn("-mcpu=apple-m1", f)
        self.assertIn("-ffp-contract=off", f)
        self.assertNotIn("-mfma", f)
        self.assertNotIn("-march=x86-64-v3", f)

    def test_opt_out(self):
        s = self._speed(AFTERGLOW_HELPERS_O2="0")
        self.assertEqual(s.helper_flags(["-O1", "-g0"]), ["-O1", "-g0"])
        self.assertEqual(s.helper_tag(), "")
        self.assertNotIn("helpers -O2", s.describe())

    def test_no_fma(self):
        s = self._speed(A64_FPX_FMA3="0")
        f = s.helper_flags(["-O1", "-g0"])
        self.assertIn("-O2", f)
        self.assertNotIn("-mfma", f)
        self.assertEqual(s.helper_tag(), "_o2")

    def test_probe_knob(self):
        s = self._speed(AFTERGLOW_FPX_PROBE="1")
        f = s.helper_flags(["-O1", "-g0"])
        self.assertIn("-DRECOMP_FPX_PROBE_STATS", f)
        self.assertIn("-DRECOMP_FPX_PROBE_STATS", s.chunk_flags(["-O2", "-march=x86-64-v3"]))
        self.assertIn("_probe", s.chunk_tag())
        self.assertTrue(s.helper_tag().endswith("_probe"))
        self.assertIn("FPX probe", s.describe())


REF_EST = r"""
/* the pre-split lane core, kept here as the reference: width and rsqrt are run-time arguments */
static uint16_t recomp_ref_tab[2][1024];
static uint64_t recomp_fp_estimate_ref(GuestContext* c,uint64_t bits,unsigned width,int rsqrt){
 uint32_t fpcr=(uint32_t)c->fpcr;
 uint64_t *fpsr=&c->fpsr;
 const unsigned fracbits=width==32?23:52;
 const unsigned expbits=width==32?8:11;
 const int bias=width==32?127:1023,emin=1-bias;
 const uint64_t hidden=UINT64_C(1)<<fracbits;
 const uint64_t fracmask=hidden-1,expmask=((UINT64_C(1)<<expbits)-1)<<fracbits;
 const uint64_t sign=bits&(UINT64_C(1)<<(width-1));
 const uint64_t quiet=hidden>>1,defnan=expmask|quiet;
 uint64_t frac=bits&fracmask;
 unsigned rawexp=(unsigned)((bits&expmask)>>fracbits);
 if(rawexp==((1u<<expbits)-1)&&frac){
  if(!(frac&quiet))*fpsr|=1;
  return(fpcr&(1u<<25))?defnan:(bits|quiet);
 }
 if(!rawexp&&frac&&(fpcr&(1u<<24))){*fpsr|=128;frac=0;}
 if(!rawexp&&!frac){*fpsr|=2;return sign|expmask;}
 if(rsqrt&&sign){*fpsr|=1;return defnan;}
 if(rawexp==((1u<<expbits)-1))return sign;
 int exponent=rawexp?(int)rawexp-bias:emin;
 uint64_t mant=rawexp?(hidden|frac):frac;
 while(mant<hidden){mant<<=1;exponent--;}
 if(!rsqrt){
  if(exponent<emin-2){
   unsigned rm=(fpcr>>22)&3;
   int inf=rm==0||(rm==1&&!sign)||(rm==2&&sign);
   *fpsr|=4|16;return sign|(inf?expmask:(expmask-1));
  }
  if((fpcr&(1u<<24))&&exponent>=-emin){*fpsr|=8;return sign;}
  uint64_t scaled=mant>>(fracbits-8);
  uint64_t estimate;
  if(recomp_ref_tab[0][scaled&1023])estimate=recomp_ref_tab[0][scaled&1023]-1u;
  else{estimate=(((UINT64_C(1)<<19)/(2*scaled+1)+1)/2)&255;recomp_ref_tab[0][scaled&1023]=(uint16_t)(estimate+1);}
  int out_exp=-exponent-1;
  uint64_t sig=(256+estimate)<<(fracbits-8);
  if(out_exp<emin)return sign|(sig>>(emin-out_exp));
  return sign|((uint64_t)(out_exp+bias)<<fracbits)|(estimate<<(fracbits-8));
 }
 uint64_t a=mant>>(fracbits-((exponent%2==0)?7:8));
 a=a<256?2*a+1:2*(a|1);
 uint64_t estimate;
 if(recomp_ref_tab[1][a&1023])estimate=recomp_ref_tab[1][a&1023]-1u;
 else{
  unsigned lo=512,hi=1024;
  while(lo+1<hi){unsigned mid=(lo+hi)/2;if(a*mid*mid<(UINT64_C(1)<<28))lo=mid;else hi=mid;}
  estimate=((lo+1)/2)&255;
  recomp_ref_tab[1][a&1023]=(uint16_t)(estimate+1);
 }
 int neg=-exponent-1;
 int out_exp=neg>=0?neg/2:-((-neg+1)/2);
 return ((uint64_t)(out_exp+bias)<<fracbits)|(estimate<<(fracbits-8));
}
"""

EST_DRIVER = r"""
#include <stdint.h>
#include <stdio.h>
#include <string.h>
typedef struct { uint64_t fpcr, fpsr; } GuestContext;
__EST__
__REF__
static uint64_t mix(uint64_t x) {
    x += 0x9e3779b97f4a7c15ULL;
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
    return x ^ (x >> 31);
}
static uint64_t call(GuestContext *c, uint64_t bits, int dbl, int rsqrt) {
    if (dbl) return rsqrt ? recomp_fp_estimate_rsqrt64(c, bits) : recomp_fp_estimate_recip64(c, bits);
    return rsqrt ? recomp_fp_estimate_rsqrt32(c, bits) : recomp_fp_estimate_recip32(c, bits);
}
int main(void) {
    static const uint32_t s32[] = {0x00000000u, 0x80000000u, 0x7f800000u, 0xff800000u, 0x7fc00001u,
                                   0x7f800001u, 0x00000001u, 0x007fffffu, 0x00800000u, 0x3f800000u,
                                   0xbf800000u, 0x7f7fffffu, 0xff7fffffu, 0x4b000000u, 0xcb000000u};
    static const uint64_t s64[] = {UINT64_C(0), UINT64_C(0x8000000000000000), UINT64_C(0x7ff0000000000000),
                                   UINT64_C(0xfff0000000000000), UINT64_C(0x7ff8000000000001),
                                   UINT64_C(0x7ff0000000000001), UINT64_C(1), UINT64_C(0x000fffffffffffff),
                                   UINT64_C(0x0010000000000000), UINT64_C(0x3ff0000000000000),
                                   UINT64_C(0xbff0000000000000), UINT64_C(0x7fefffffffffffff),
                                   UINT64_C(0xffefffffffffffff), UINT64_C(0x4330000000000000),
                                   UINT64_C(0xc330000000000000)};
    uint64_t seed = 0x9e3779b97f4a7c15ULL, bad = 0, checks = 0;
    for (unsigned m = 0; m < 16; m++) {                 /* RMode x FZ x DN */
        const uint64_t fpcr = (uint64_t)(m & 3) << 22 | (uint64_t)((m >> 2) & 1) << 24 | (uint64_t)((m >> 3) & 1) << 25;
        for (int i = 0; i < 12000; i++) {
            const uint64_t r = mix(seed += 0x2545f4914f6cdd1dULL);
            for (int dbl = 0; dbl < 2; dbl++) {
                uint64_t bits = dbl ? (i < (int)(sizeof s64 / sizeof *s64) ? s64[i] : r) : (uint32_t)r;
                if (!dbl && i < (int)(sizeof s32 / sizeof *s32)) bits = s32[i];
                for (int rsqrt = 0; rsqrt < 2; rsqrt++) {
                    GuestContext a = {fpcr, 0}, b = {fpcr, 0}, g = {fpcr, 0};
                    const uint64_t got = call(&a, bits, dbl, rsqrt);
                    const uint64_t want = recomp_fp_estimate_ref(&b, bits, dbl ? 64u : 32u, rsqrt);
                    const uint64_t gen = recomp_fp_estimate(&g, bits, dbl ? 64u : 32u, rsqrt);
                    checks++;
                    if (got != want || a.fpsr != b.fpsr) {
                        if (bad < 8) printf("bad dbl=%d rsqrt=%d bits=%016llx got=%016llx want=%016llx fpsr %llx/%llx\n",
                                            dbl, rsqrt, (unsigned long long)bits, (unsigned long long)got,
                                            (unsigned long long)want, (unsigned long long)a.fpsr,
                                            (unsigned long long)b.fpsr);
                        bad++;
                    }
                    if (gen != want || g.fpsr != b.fpsr) bad++;
                }
            }
        }
    }
    printf("estimate checks %llu bad %llu\n", (unsigned long long)checks, (unsigned long long)bad);
    return bad != 0;
}
"""


class TestEstimate(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        if platform.machine().lower() not in ("amd64", "x86_64", "x64"):
            raise unittest.SkipTest("the estimate table test assumes a 64-bit host")
        cls.cc = _compiler()
        if not cls.cc:
            raise unittest.SkipTest("no C compiler on PATH (set CC)")
        _, _, emit = _load_kit()
        cls.emit = emit
        text = emit.runtime_text(2)
        if "recomp_fp_estimate_recip32" not in text:
            raise unittest.SkipTest("a64emit has no specialised estimates")
        cls.dir = tempfile.mkdtemp()
        src = os.path.join(cls.dir, "estimate_test.c")
        _newline(src, EST_DRIVER.replace("__EST__", text).replace("__REF__", REF_EST))
        cls.exe = os.path.join(cls.dir, "estimate_test" + (".exe" if os.name == "nt" else ""))
        r = subprocess.run([cls.cc, "-std=c11", "-O2", src, "-o", cls.exe],
                           capture_output=True, text=True, timeout=180)
        if r.returncode != 0:
            shutil.rmtree(cls.dir, ignore_errors=True)
            raise AssertionError("compile failed:\n%s" % (r.stderr[-4000:] or r.stdout))

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(getattr(cls, "dir", ""), ignore_errors=True)

    def test_matches_reference(self):
        r = subprocess.run([self.exe], capture_output=True, text=True, timeout=180)
        self.assertEqual(r.returncode, 0, r.stdout[-4000:] + r.stderr[-4000:])
        self.assertIn("bad 0", r.stdout)

    def test_generated_site(self):
        """FRECPE/FRSQRTE S/D lift to the specialised entry, not the run-time dispatcher."""
        words = [0x5EA1D823, 0x7EA1D823,   # FRECPE S, FRSQRTE S
                 0x5EE1D823, 0x7EE1D823]   # FRECPE D, FRSQRTE D
        texts, _ = self.emit.translate([(0x10000 + 4 * i, w) for i, w in enumerate(words)])
        for text, name in zip(texts, ("recomp_fp_estimate_recip32", "recomp_fp_estimate_rsqrt32",
                                      "recomp_fp_estimate_recip64", "recomp_fp_estimate_rsqrt64")):
            self.assertIn(name + "(c,_a[_i])", text)
            self.assertNotIn("recomp_fp_estimate(c,", text)


PROBE_C = r"""
#include "a64.h"
#include <stdio.h>
static unsigned count[8];
void recomp_fpx_probe(int reason) { count[reason & 7]++; }
int main(void) {
    Ctx c; uint64_t v = 0;
    memset(&c, 0, sizeof c);
    if (RECOMP_FPX_OPEN(&c)) return 1;                        /* FPSR.IXC clear */
    c.fpsr = 16; c.fpcr = 1ULL << 25;
    if (RECOMP_FPX_OPEN(&c)) return 2;                        /* an FPCR bit */
    c.fpcr = 0;
    recomp_fpx_add32(0x7f800000u, 0xff800000u, 0, &v);     /* inf + -inf: NaN */
    c.fpcr = 1ULL << 24;
    recomp_fpx_add32(0x00000001u, 0x3f800000u, 1, &v);     /* subnormal under FZ */
    printf("%u %u %u %u %u %u %u %u\n", count[0], count[1], count[2], count[3],
           count[4], count[5], count[6], count[7]);
    return 0;
}
"""


class TestProbe(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.cc = _compiler()
        if not cls.cc:
            raise unittest.SkipTest("no C compiler on PATH (set CC)")
        lift, rtgen, _ = _load_kit()
        cls.dir = tempfile.mkdtemp()
        try:
            _newline(os.path.join(cls.dir, "a64_suyu.h"), rtgen.runtime_h())
            _newline(os.path.join(cls.dir, "a64_fpx.h"), lift.fpx_header(set(), set()))
            src = os.path.join(cls.dir, "probe.c")
            _newline(src, PROBE_C)
            cls.exe = os.path.join(cls.dir, "probe" + (".exe" if os.name == "nt" else ""))
            r = subprocess.run([cls.cc, "-std=c11", "-O2", "-DA64_NO_MARKS", "-DRECOMP_FPX_PROBE_STATS",
                                "-I", cls.dir, "-I", RT, src, "-o", cls.exe],
                               capture_output=True, text=True, timeout=120)
            if r.returncode != 0:
                raise AssertionError("compile failed:\n%s" % (r.stderr[-4000:] or r.stdout))
            with open(os.path.join(cls.dir, "a64_suyu.h"), encoding="utf-8") as f:
                cls.header = f.read()
        except BaseException:
            shutil.rmtree(cls.dir, ignore_errors=True)
            raise

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(getattr(cls, "dir", ""), ignore_errors=True)

    def test_header_gate(self):
        self.assertIn("#if defined(RECOMP_FPX_PROBE_STATS)", self.header)
        self.assertIn("recomp_fpx_probe(0)", self.header)
        self.assertIn("recomp_fpx_probe(1)", self.header)

    def test_reasons(self):
        r = subprocess.run([self.exe], capture_output=True, text=True, timeout=60)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        n = [int(x) for x in r.stdout.split()]
        self.assertEqual(len(n), 8, r.stdout)
        self.assertEqual(n[0], 1)       # FPSR.IXC
        self.assertEqual(n[1], 1)       # FPCR bit
        self.assertGreaterEqual(n[2], 1)  # NaN
        self.assertGreaterEqual(n[3], 1)  # subnormal


if __name__ == "__main__":
    unittest.main()
