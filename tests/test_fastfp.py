"""Unit and compiled-C differential tests for lifter/fastfp.py (AG_LIFT_FASTFP=1).

    python -m unittest tests.test_fastfp
"""
import collections
import os
import re
import shutil
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(REPO, "scripts"))
import env  # noqa: E402
sys.path[:0] = env.LIFTER_PATHS

import a64_lift  # noqa: E402
import a64_rtgen  # noqa: E402
import chunks  # noqa: E402
import fastfp  # noqa: E402
import lifted_c  # noqa: E402
import rtgen  # noqa: E402


def _find_clang():
    cc = os.environ.get("CC") or shutil.which("clang")
    if not cc:
        return None
    try:
        out = subprocess.run([cc, "--version"], capture_output=True, text=True).stdout.lower()
    except OSError:
        return None
    return cc if "clang" in out else None


class TestFastFpPython(unittest.TestCase):
    def test_threshold_parsing(self):
        for val, exp in (("", 0), ("0", 0), ("off", 0), ("false", 0), ("no", 0),
                         ("1", fastfp.DEFAULT_MIN_OPS), ("on", fastfp.DEFAULT_MIN_OPS),
                         ("yes", fastfp.DEFAULT_MIN_OPS), ("2", 2), ("8", 8)):
            with mock.patch.dict(os.environ, {"AG_LIFT_FASTFP": val}):
                self.assertEqual(fastfp.threshold(), exp, val)

    def test_tables_shape_and_bounds(self):
        recpe = fastfp.armv8_recpe_table()
        rsqrte = fastfp.armv8_rsqrte_table()
        self.assertEqual(len(recpe), 256)
        self.assertEqual(len(rsqrte), 512)
        self.assertTrue(all(0 <= x <= 255 for x in recpe))
        self.assertTrue(all(0 <= x <= 255 for x in rsqrte))
        self.assertEqual(recpe[0], 255)
        self.assertEqual(recpe[255], 0)
        self.assertEqual(rsqrte[0], 105)
        self.assertEqual(rsqrte[255], 0)
        self.assertEqual(rsqrte[256], 255)
        self.assertEqual(rsqrte[511], 106)

    def test_rewrite_single_definition_and_call_sync(self):
        raw = (
            "void f_80001000(Ctx *__restrict A64_NOESC c) {\n"
            "    c->x[2] = c->tpidrro_el0;\n"
            "    a64_vfpx_add32(c, c->vreg[0], c->vreg[1], c->vreg[2], 4);\n"
            "    a64_vfpx_mul32(c, c->vreg[0], c->vreg[0], c->vreg[3], 4);\n"
            "    a64_vfpx_sub32(c, c->vreg[0], c->vreg[0], c->vreg[1], 4);\n"
            "    if (!a64_vfpx_fma32(c, c->vreg[0], c->vreg[1], c->vreg[2], 4)) a64_vfpx_fma32_slow4(c, c->vreg[0], c->vreg[1], c->vreg[2]);\n"
            "    f_80002000(c);\n"
            "    if (c->x[0]) return;\n"
            "}\n"
        )
        stats = collections.Counter()
        out, changed = fastfp.rewrite(raw, raw, 4, stats)
        self.assertTrue(changed)
        self.assertEqual(stats["fastfp_fp_functions"], 1)
        # Critical invariant: converter.rs ENTRY_HOOK splicer requires exactly ONE `void f_<addr>(...) {` definition
        defs = [l for l in out.splitlines() if l.startswith("void f_80001000(") and l.rstrip().endswith("{")]
        self.assertEqual(len(defs), 1, out)
        self.assertIn("c->tpidrro_el0=rc->tpidrro_el0;", out)
        self.assertIn("a64_ffp_vfpx_add32(", out)
        self.assertIn("a64_ffp_vfpx_mul32(", out)
        self.assertIn("a64_ffp_vfpx_sub32(", out)
        self.assertIn("a64_ffp_vfpx_fma32(", out)
        self.assertIn("f_80002000(rc);", out)
        self.assertNotIn("f_80002000(c);", out.split("void f_80001000(")[0])

    def test_rewrite_tailcall_fp_skipped_and_vec_musttail(self):
        fp_tail = (
            "void f_80001030(Ctx *__restrict A64_NOESC c) {\n"
            "    a64_vfpx_add32(c, c->vreg[0], c->vreg[1], c->vreg[2], 4);\n"
            "    a64_vfpx_add32(c, c->vreg[0], c->vreg[1], c->vreg[2], 4);\n"
            "    a64_vfpx_add32(c, c->vreg[0], c->vreg[1], c->vreg[2], 4);\n"
            "    a64_vfpx_add32(c, c->vreg[0], c->vreg[1], c->vreg[2], 4);\n"
            "    TAILCALL(f_80003000);\n"
            "}\n"
        )
        stats = collections.Counter()
        out, changed = fastfp.rewrite(fp_tail, fp_tail, 4, stats)
        self.assertFalse(changed)
        self.assertEqual(out, fp_tail)
        self.assertEqual(stats["fastfp_skipped"], 1)

        vec_lines = ["    a64_vst16(c->vreg[%d], c->vreg[%d]);" % (i % 4, (i + 1) % 4) for i in range(8)]
        vec_tail = "void f_80001040(Ctx *__restrict A64_NOESC c) {\n" + "\n".join(vec_lines) + "\n    TAILCALL(f_80003000);\n}\n"
        stats2 = collections.Counter()
        out2, changed2 = fastfp.rewrite(vec_tail, vec_tail, 4, stats2)
        self.assertTrue(changed2)
        self.assertEqual(stats2["fastfp_vec_functions"], 1)
        self.assertIn("__attribute__((musttail)) return f_80003000(rc);", out2)
        self.assertNotIn("TAILCALL(", out2.split("#else")[0])

    def test_rewrite_skips_unsafe_tokens(self):
        for tok in ("a64_svc(c, 1);", "c->fpcr = c->x[0];", "c->x[0] = c->fpsr;", "c->fpsr = c->x[0];", "a64_cas64(c, 0, 0, 0);"):
            raw = (
                "void f_80001010(Ctx *__restrict A64_NOESC c) {\n"
                "    a64_vfpx_add32(c, c->vreg[0], c->vreg[1], c->vreg[2], 4);\n"
                "    a64_vfpx_add32(c, c->vreg[0], c->vreg[1], c->vreg[2], 4);\n"
                "    a64_vfpx_add32(c, c->vreg[0], c->vreg[1], c->vreg[2], 4);\n"
                "    a64_vfpx_add32(c, c->vreg[0], c->vreg[1], c->vreg[2], 4);\n"
                "    %s\n"
                "}\n" % tok
            )
            stats = collections.Counter()
            out, changed = fastfp.rewrite(raw, raw, 4, stats)
            self.assertFalse(changed, tok)
            self.assertEqual(out, raw)
            self.assertEqual(stats["fastfp_skipped"], 1)

    def test_rewrite_keeps_itof4_and_fpsr_flag_updates(self):
        raw = (
            "void f_80001018(Ctx *__restrict A64_NOESC c) {\n"
            "    a64_vfpx_add32(c, c->vreg[0], c->vreg[1], c->vreg[2], 4);\n"
            "    a64_vfpx_add32(c, c->vreg[0], c->vreg[1], c->vreg[2], 4);\n"
            "    a64_vfpx_add32(c, c->vreg[0], c->vreg[1], c->vreg[2], 4);\n"
            "    { uint32_t _a[4],_r[4]={0}; memcpy(_a,c->vreg[1],16); "
            "for(int _i=0;_i<4;_i++) _r[_i]=(uint32_t)recomp_fixed_to_fp(_a[_i],32,32,0,1,c->fpcr,&c->fpsr); "
            "a64_vst16(c->vreg[0],_r); }\n"
            "    c->fpsr|=1;\n"
            "}\n"
        )
        stats = collections.Counter()
        out, changed = fastfp.rewrite(raw, raw, 4, stats)
        self.assertTrue(changed)
        self.assertEqual(stats["fastfp_fp_functions"], 1)
        self.assertIn("a64_ffp_itof4(c->vreg[0],c->vreg[1],4,1);", out)

    def test_rewrite_pure_vector_zero_fp(self):
        lines = ["    a64_vm_st(c->vreg[%d], A64_VM_LD(c->vreg[%d]));" % (i % 4, (i + 1) % 4) for i in range(8)]
        raw = "void f_80001020(Ctx *__restrict A64_NOESC c) {\n" + "\n".join(lines) + "\n}\n"
        stats = collections.Counter()
        out, changed = fastfp.rewrite(raw, raw, 4, stats)
        self.assertTrue(changed)
        self.assertEqual(stats["fastfp_vec_functions"], 1)
        self.assertNotIn("A64_FFP_FZ", out)
        defs = [l for l in out.splitlines() if l.startswith("void f_80001020(") and l.rstrip().endswith("{")]
        self.assertEqual(len(defs), 1)

    def test_split_big_keeps_fastfp_helper_with_wrapper(self):
        def make_fp_fn(addr, extra_ops=0):
            ops = ["    a64_vfpx_add32(c, c->vreg[0], c->vreg[1], c->vreg[2], 4);"] * (4 + extra_ops)
            raw = "void f_%s(Ctx *__restrict A64_NOESC c) {\n%s\n}\n" % (addr, "\n".join(ops))
            out, changed = fastfp.rewrite(raw, raw, 4)
            self.assertTrue(changed, addr)
            return out

        fn0 = make_fp_fn("80001000")
        fn1 = "void f_80001010(Ctx *__restrict A64_NOESC c) {\n    c->x[0] = c->x[1] + 1;\n}\n"
        fn2 = make_fp_fn("80001020", extra_ops=6)
        fn3 = (
            "static __attribute__((noinline, cold)) void f_84927690_trace(Ctx *A64_NOESC c) { "
            "hos_trace_plt(c, 0); TAILCALL(f_80002000); }\n"
            "void f_84927690(Ctx *__restrict A64_NOESC c) {\n"
            "    if (__builtin_expect(hos_plt_trace_on, 0)) TAILCALL(f_84927690_trace); TAILCALL(f_80002000);\n"
            "}\n"
        )
        fn4 = make_fp_fn("80001030", extra_ops=6)
        preamble = '#include "a64.h"\nvoid f_80002000(Ctx *A64_NOESC);\n'
        full = preamble + fn0 + fn1 + fn2 + fn3 + fn4

        # Check both LF and CRLF unit_starts detection (including a fastfp function at index 0)
        for nl_name, text in (("lf", full), ("crlf", full.replace("\n", "\r\n"))):
            starts = lifted_c.unit_starts(text)
            self.assertEqual(len(starts), 5, nl_name)
            self.assertEqual(text[:starts[0]], preamble.replace("\n", "\r\n" if nl_name == "crlf" else "\n"), nl_name)
            self.assertTrue(text[starts[0]:].startswith("void f_80001000(Ctx *__restrict A64_NOESC c);"), nl_name)
            self.assertTrue(text[starts[2]:].startswith("void f_80001020(Ctx *__restrict A64_NOESC c);"), nl_name)
            self.assertTrue(text[starts[3]:].startswith("static __attribute__((noinline, cold)) void f_84927690_trace("), nl_name)
            self.assertTrue(text[starts[4]:].startswith("void f_80001030(Ctx *__restrict A64_NOESC c);"), nl_name)

        with tempfile.TemporaryDirectory() as d:
            p0 = os.path.join(d, "code_000.c")
            with open(p0, "w", encoding="utf-8", newline="\n") as fh:
                fh.write(full)
            made = chunks.split_big(d, [p0], budget=100)
            self.assertEqual(len(made), 4, "expected each of the 5 functions in its own part")
            parts = [p0] + sorted(made)
            self.assertEqual([os.path.basename(p) for p in parts],
                             ["code_000.c", "code_000_1.c", "code_000_2.c", "code_000_3.c", "code_000_4.c"])
            rejoined = ""
            for idx, p in enumerate(parts):
                with open(p, encoding="utf-8") as fh:
                    txt = fh.read()
                self.assertTrue(txt.startswith(preamble), p)
                rejoined += txt if idx == 0 else txt[len(preamble):]
                defs = set(re.findall(r"static __attribute__\(\(noinline\)\) void (a64_ffp_b_[0-9a-f]{8})\(", txt))
                calls = set(re.findall(r"(?<!void )(a64_ffp_b_[0-9a-f]{8})\(", txt))
                self.assertEqual(calls, defs, "helper/wrapper split mismatch in %s" % p)
                for h in defs:
                    addr = h.rsplit("_", 1)[1]
                    self.assertIn("void f_%s(Ctx *__restrict A64_NOESC c) {" % addr, txt,
                                  "orphan helper %s in %s" % (h, p))
                if "TAILCALL(f_84927690_trace)" in txt:
                    self.assertIn("void f_84927690_trace(", txt, "split PLT trace helper in %s" % p)
                self.assertEqual(txt.count("#if A64_FASTFP_HOST"), txt.count("#endif"), p)
            self.assertEqual(rejoined, full)


_HARNESS_C = r"""
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "a64.h"

uint8_t *a64_mem = NULL;
uint8_t a64_dirty[A64_DIRTY_PAGES];

static uint32_t f2u(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }
static float u2f(uint32_t u) { float f; memcpy(&f, &u, 4); return f; }
static uint64_t d2u(double d) { uint64_t u; memcpy(&u, &d, 8); return u; }

static int eq32(uint32_t a, uint32_t b) {
    /* Bit-exact, including NaN sign (positive quiet NaN 0x7fc00000 for newly generated NaNs) */
    if (a == b) return 1;
    /* Propagated input NaNs: accept matching quiet-NaN status */
    if (((a & 0x7fffffffu) > 0x7f800000u) && ((b & 0x7fffffffu) > 0x7f800000u)) return 1;
    return 0;
}

static int eq64(uint64_t a, uint64_t b) {
    if (a == b) return 1;
    if (((a & 0x7fffffffffffffffULL) > 0x7ff0000000000000ULL) &&
        ((b & 0x7fffffffffffffffULL) > 0x7ff0000000000000ULL)) return 1;
    return 0;
}

static void callee_80002000(Ctx *__restrict A64_NOESC c) {
    /* Verify caller restored host MXCSR (FTZ/DAZ off) before outbound call */
    c->x[1] = (_mm_getcsr() & 0x8040u);
    c->x[0] += 7;
}
static void callee_80003000(Ctx *__restrict A64_NOESC c) {
    c->x[3] = c->x[2] + 1;
}
#define f_80002000 callee_80002000
#define f_80003000 callee_80003000

/* __GENERATED_FN__ */

int main(void) {
#if !A64_FASTFP_HOST
    printf("fallback-only host ok\n");
    return 0;
#else
    static const uint32_t vals[] = {
        0x00000000u, 0x80000000u, 0x3f800000u, 0xbf800000u, 0x40490fdbu, 0xc1200000u,
        0x00000001u, 0x80000001u, 0x007fffffu, 0x00800000u, 0x7f7fffffu, 0xff7fffffu,
        0x7f800000u, 0xff800000u, 0x7fc00000u, 0x7fc01234u, 0x3eaaaaabu, 0x42c80000u,
    };
    const int N = (int)(sizeof(vals) / sizeof(vals[0]));
    int errs = 0;

    /* 1. Verify all 256 FRECPE and 512 FRSQRTE normal exponents + special values against exact suyu */
    for (int i = 0; i < N; i++) {
        Ctx c1 = {0}, c2 = {0};
        uint64_t r1 = a64_ffp_recpe1(&c1, vals[i]);
        uint64_t r2 = recomp_fp_estimate_recip32(&c2, vals[i]);
        if (!eq32((uint32_t)r1, (uint32_t)r2)) {
            printf("recpe1 mismatch x=%08x fast=%08x ref=%08x\n", vals[i], (unsigned)r1, (unsigned)r2);
            errs++;
        }
        r1 = a64_ffp_rsqrte1(&c1, vals[i]);
        r2 = recomp_fp_estimate_rsqrt32(&c2, vals[i]);
        if (!eq32((uint32_t)r1, (uint32_t)r2)) {
            printf("rsqrte1 mismatch x=%08x fast=%08x ref=%08x\n", vals[i], (unsigned)r1, (unsigned)r2);
            errs++;
        }
    }
    for (uint32_t idx = 0; idx < 256; idx++) {
        Ctx c1 = {0}, c2 = {0};
        uint32_t x = (127u << 23) | (idx << 15) | 0x3a5u;
        uint32_t r1 = (uint32_t)a64_ffp_recpe1(&c1, x);
        uint32_t r2 = (uint32_t)recomp_fp_estimate_recip32(&c2, x);
        if (r1 != r2) { printf("recpe tab[%u] fast=%08x ref=%08x\n", idx, r1, r2); errs++; }
    }
    for (uint32_t idx = 0; idx < 512; idx++) {
        Ctx c1 = {0}, c2 = {0};
        uint32_t exp = (idx & 256) ? 127u : 128u;
        uint32_t x = (exp << 23) | ((idx & 255u) << 15) | 0x123u;
        uint32_t r1 = (uint32_t)a64_ffp_rsqrte1(&c1, x);
        uint32_t r2 = (uint32_t)recomp_fp_estimate_rsqrt32(&c2, x);
        if (r1 != r2) { printf("rsqrte tab[%u] fast=%08x ref=%08x\n", idx, r1, r2); errs++; }
    }

    /* 2. Verify scalar & vector FP ops (including NaN generation sign: 0/0, inf-inf, 0*inf, sqrt(-1)) */
    for (int fz = 0; fz <= 1; fz++) {
        unsigned old_csr = _mm_getcsr();
        if (fz) _mm_setcsr(old_csr | 0x8040u);
        for (int i = 0; i < N; i++) {
            for (int j = 0; j < N; j++) {
                Ctx c1 = {0}, c2 = {0};
                if (fz) c1.fpcr = c2.fpcr = A64_FFP_FZ;
                uint32_t a = vals[i], b = vals[j];
                /* add / sub / mul / div / rsqrts / recps */
                uint32_t fa = (uint32_t)a64_ffp_add32(&c1, a, b), ra = (uint32_t)a64_fpx_add32_add32(&c2, a, b);
                uint32_t fs = (uint32_t)a64_ffp_sub32(&c1, a, b), rs = (uint32_t)a64_fpx_sub32_sub32(&c2, a, b);
                uint32_t fm = (uint32_t)a64_ffp_mul32(&c1, a, b, 0), rm = (uint32_t)a64_fpx_mul32_fma32(&c2, a, b, (a ^ b) & 0x80000000u);
                uint32_t fd = (uint32_t)a64_ffp_div32(&c1, a, b), rd = (uint32_t)a64_fpx_div32_div32(&c2, a, b);
                uint32_t fq = (uint32_t)a64_ffp_rsqrts32(&c1, a, b), rq = (uint32_t)a64_fpx_rsqrts32_rsqrts32(&c2, a, b);
                uint32_t fp = (uint32_t)a64_ffp_recps32(&c1, a, b), rp = (uint32_t)a64_fpx_recps32_recps32(&c2, a, b);
                if (!eq32(fa, ra)) { printf("add fz=%d %08x %08x: %08x != %08x\n", fz, a, b, fa, ra); errs++; }
                if (!eq32(fs, rs)) { printf("sub fz=%d %08x %08x: %08x != %08x\n", fz, a, b, fs, rs); errs++; }
                if (!eq32(fm, rm)) { printf("mul fz=%d %08x %08x: %08x != %08x\n", fz, a, b, fm, rm); errs++; }
                if (!eq32(fd, rd)) { printf("div fz=%d %08x %08x: %08x != %08x\n", fz, a, b, fd, rd); errs++; }
                if (!eq32(fq, rq)) { printf("rsqrts fz=%d %08x %08x: %08x != %08x\n", fz, a, b, fq, rq); errs++; }
                if (!eq32(fp, rp)) { printf("recps fz=%d %08x %08x: %08x != %08x\n", fz, a, b, fp, rp); errs++; }
                if (errs > 20) break;
            }
            if (errs > 20) break;
        }
        /* Newly generated NaNs must be positive quiet NaN (0x7fc00000), never x86's negative 0xffc00000 */
        {
            Ctx c1 = {0};
            if (a64_ffp_div32(&c1, 0, 0) != 0x7fc00000u) { printf("0/0 NaN sign wrong\n"); errs++; }
            if (a64_ffp_sub32(&c1, 0x7f800000u, 0x7f800000u) != 0x7fc00000u) { printf("inf-inf NaN sign wrong\n"); errs++; }
            if (a64_ffp_mul32(&c1, 0, 0x7f800000u, 0) != 0x7fc00000u) { printf("0*inf NaN sign wrong\n"); errs++; }
            if (a64_ffp_sqrt32(&c1, 0xbf800000u) != 0x7fc00000u) { printf("sqrt(-1) NaN sign wrong\n"); errs++; }
            if (a64_ffp_fma32(&c1, 0, 0x7f800000u, 0x3f800000u) != 0x7fc00000u) { printf("fma 0*inf NaN sign wrong\n"); errs++; }
        }
        _mm_setcsr(old_csr);
    }

    /* 3. Verify generated function: normal, FTZ with MXCSR restore across call, and RMode fallback */
    for (int mode = 0; mode < 3; mode++) {
        Ctx c = {0};
        float a[4] = {1.5f, -2.25f, 3.0f, 0.5f};
        float b[4] = {2.0f, 4.0f, -1.0f, 8.0f};
        memcpy(c.vreg[1], a, 16);
        memcpy(c.vreg[2], b, 16);
        c.x[0] = 10;
        c.tpidrro_el0 = 0x123456789abcdef0ULL;
        if (mode == 1) c.fpcr = A64_FFP_FZ;
        if (mode == 2) c.fpcr = 1u << 22;  /* RP rounding mode -> exact fallback */
        unsigned csr_before = _mm_getcsr();
        f_80001000(&c);
        unsigned csr_after = _mm_getcsr();
        if (csr_before != csr_after) { printf("MXCSR leaked in mode %d\n", mode); errs++; }
        if (c.x[0] != 17) { printf("x0 sync failed mode %d: %llu\n", mode, (unsigned long long)c.x[0]); errs++; }
        if (c.x[1] != 0) { printf("callee saw dirty MXCSR in mode %d: %llu\n", mode, (unsigned long long)c.x[1]); errs++; }
        if (c.x[2] != 0x123456789abcdef0ULL) { printf("tpidrro_el0 lost mode %d: %#llx\n", mode, (unsigned long long)c.x[2]); errs++; }
        float r[4];
        memcpy(r, c.vreg[0], 16);
        /* Expected: ((a + b) * b) - a + a*b */
        for (int k = 0; k < 4; k++) {
            float exp = fmaf(a[k], b[k], (a[k] + b[k]) * b[k] - a[k]);
            if (f2u(r[k]) != f2u(exp)) {
                printf("fn mode %d lane %d: %f != %f\n", mode, k, r[k], exp);
                errs++;
            }
        }
    }

    /* 4. Verify pure-vector musttail function runs and preserves tpidrro_el0 + tail call */
    {
        Ctx c = {0};
        c.tpidrro_el0 = 0xfeedfacecafebeefULL;
        f_80001040(&c);
        if (c.x[3] != 0xfeedfacecafebef0ULL) {
            printf("vec musttail failed: x3=%#llx\n", (unsigned long long)c.x[3]);
            errs++;
        }
    }

    if (errs) {
        printf("FAILED (%d errors)\n", errs);
        return 1;
    }
    printf("all ok\n");
    return 0;
#endif
}
"""


class TestFastFpCompiled(unittest.TestCase):
    def test_compiled_v3_and_v2_fallback(self):
        clang = _find_clang()
        if not clang:
            self.skipTest("no clang available")
        import toolchain
        raw_fn = (
            "void f_80001000(Ctx *__restrict A64_NOESC c) {\n"
            "    c->x[2] = c->tpidrro_el0;\n"
            "    a64_vfpx_add32(c, c->vreg[0], c->vreg[1], c->vreg[2], 4);\n"
            "    a64_vfpx_mul32(c, c->vreg[0], c->vreg[0], c->vreg[2], 4);\n"
            "    a64_vfpx_sub32(c, c->vreg[0], c->vreg[0], c->vreg[1], 4);\n"
            "    a64_vfpx_fma32_reg(c, c->vreg[0], c->vreg[1], c->vreg[2], 16, 0);\n"
            "    f_80002000(c);\n"
            "}\n"
        )
        rewritten, changed = fastfp.rewrite(raw_fn, raw_fn, 4)
        self.assertTrue(changed)
        vec_lines = ["    a64_vst16(c->vreg[%d], c->vreg[%d]);" % (i % 4, (i + 1) % 4) for i in range(8)]
        vec_fn = (
            "void f_80001040(Ctx *__restrict A64_NOESC c) {\n"
            "    c->x[2] = c->tpidrro_el0;\n"
            + "\n".join(vec_lines) + "\n"
            "    TAILCALL(f_80003000);\n"
            "}\n"
        )
        rewritten_vec, changed_vec = fastfp.rewrite(vec_fn, vec_fn, 4)
        self.assertTrue(changed_vec)
        generated = rewritten + "\n" + rewritten_vec

        with tempfile.TemporaryDirectory() as d:
            a64_rtgen.write(d)
            rtgen.write(d)
            # Inject fastfp header into generated a64.h
            hpath = os.path.join(d, "a64.h")
            htxt = open(hpath, encoding="utf-8").read()
            anchor = '#include "a64_fpx.h"\n'
            self.assertIn(anchor, htxt)
            open(hpath, "w", encoding="utf-8", newline="\n").write(htxt.replace(anchor, anchor + fastfp.header_c(), 1))
            # Emit minimal a64_fpx.h with all scalar & vector ops used by the harness
            used = {
                ("add32", "add32", 2, 2), ("sub32", "sub32", 2, 2), ("mul32", "fma32", 2, 3),
                ("div32", "div32", 2, 2), ("fma32", "fma32", 3, 3), ("sqrt32", "sqrt32", 1, 1),
                ("rsqrts32", "rsqrts32", 2, 2), ("recps32", "recps32", 2, 2),
            }
            old_vfma = os.environ.get("AG_LIFT_VFMA")
            os.environ["AG_LIFT_VFMA"] = "1"
            try:
                fpx_txt = a64_lift.fpx_header(used) + a64_lift.VFPX_FMA_REG_HEADER
                with open(os.path.join(d, "a64_fpx.h"), "w", encoding="utf-8", newline="\n") as fh:
                    fh.write(fpx_txt)
            finally:
                if old_vfma is None:
                    os.environ.pop("AG_LIFT_VFMA", None)
                else:
                    os.environ["AG_LIFT_VFMA"] = old_vfma
            cpath = os.path.join(d, "harness.c")
            open(cpath, "w", encoding="utf-8", newline="\n").write(
                _HARNESS_C.replace("/* __GENERATED_FN__ */", generated)
            )
            suyu_c = os.path.join(d, "a64_suyu.c")
            link = ["-fuse-ld=lld", "-rtlib=compiler-rt"] if os.name == "nt" else ["-lm"]
            for tag, extra, expect in (
                ("v3", ["-march=x86-64-v3", "-mfma"], "all ok"),
                ("v2", ["-march=x86-64-v2"], "fallback-only host ok"),
            ):
                exe = os.path.join(d, "ffp_%s%s" % (tag, ".exe" if os.name == "nt" else ""))
                cmd = [clang] + toolchain.native_target() + ["-O2", "-ffp-contract=off", "-w", "-I" + d] + extra + [
                    cpath, suyu_c, "-o", exe
                ] + link
                r = subprocess.run(cmd, capture_output=True, text=True)
                self.assertEqual(r.returncode, 0, "clang %s failed:\n%s" % (tag, r.stderr))
                run = subprocess.run([exe], capture_output=True, text=True)
                self.assertEqual(run.returncode, 0, "%s run failed:\n%s%s" % (tag, run.stdout, run.stderr))
                self.assertIn(expect, run.stdout)

            # Verify split_big() parts with fastfp functions compile cleanly under both v3 and v2
            split_dir = os.path.join(d, "split")
            os.makedirs(split_dir)
            fp_a, _ = fastfp.rewrite(raw_fn, raw_fn, 4)
            fp_b, _ = fastfp.rewrite(raw_fn.replace("f_80001000", "f_80001010"), raw_fn.replace("f_80001000", "f_80001010"), 4)
            fp_c, _ = fastfp.rewrite(raw_fn.replace("f_80001000", "f_80001020"), raw_fn.replace("f_80001000", "f_80001020"), 4)
            p0 = os.path.join(split_dir, "code_000.c")
            with open(p0, "w", encoding="utf-8", newline="\n") as fh:
                fh.write('#include "a64.h"\nvoid f_80002000(Ctx *A64_NOESC);\n' + fp_a + fp_b + fp_c)
            made = chunks.split_big(split_dir, [p0], budget=100)
            self.assertEqual(len(made), 2, "expected 3 split parts")
            for part in [p0] + sorted(made):
                for tag, extra in (("v3", ["-march=x86-64-v3", "-mfma"]), ("v2", ["-march=x86-64-v2"])):
                    cmd = [clang] + toolchain.native_target() + ["-fsyntax-only", "-Werror=implicit-function-declaration",
                                                                 "-O2", "-ffp-contract=off", "-I" + d] + extra + [part]
                    r = subprocess.run(cmd, capture_output=True, text=True)
                    self.assertEqual(r.returncode, 0, "split part %s (%s) failed:\n%s" % (part, tag, r.stderr))


if __name__ == "__main__":
    unittest.main()
