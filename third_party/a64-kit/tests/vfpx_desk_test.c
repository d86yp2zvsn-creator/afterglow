/* Desk test for the Wave 17 FP vectorizers (a64_lift.py: vectorize_fminmax, vectorize_addp, vectorize_byel and
   a64_vfcmp0). A standalone main(): no game, no GPU, no Vulkan. The generated a64_fpx.h/a64_suyu.h are made into a
   temp dir by tests/test_a64_vfpx.py and compiled with this file.

   Every helper's fast path is compared with a scalar reference built from the same scalar wrapper the exact block
   calls, and the "can the fast path be taken" answer is checked for NaN, both signs of zero, subnormals under FZ, and
   every lane index (including the unused upper lanes of a .2S op). */
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include "a64.h"

static int failures;

#define CHECK(cond, ...) do { if (!(cond)) { failures++; printf("FAIL line %d: ", __LINE__); printf(__VA_ARGS__); \
                                            printf("\n"); } } while (0)

/* The exact bodies are only reached where the test expects the fast path to refuse; the wrappers call them then. */
uint64_t recomp_fpe_add32(GuestContext *c, uint64_t a, uint64_t b) {
    const uint32_t t = (uint32_t)recomp_fpx_fb(recomp_fpx_f(a) + recomp_fpx_f(b));
    if (RECOMP_FPX_FZ(c) && (t & 0x7fffffffu) && (t & 0x7fffffffu) < 0x00800000u) {
        c->fpsr |= 8u;
        return t & 0x80000000u;
    }
    return t;
}
uint64_t recomp_fpe_fma32(GuestContext *c, uint64_t a, uint64_t b, uint64_t z) {
    const uint32_t t = (uint32_t)recomp_fpx_fb(__builtin_fmaf(recomp_fpx_f(a), recomp_fpx_f(b), recomp_fpx_f(z)));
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

/* the helpers take the broadcast lane as a pointer, as the emitted call does */
static int mul_lane(Ctx *c, uint64_t *d, const uint64_t *n, uint32_t b, int k) {
    return a64_vfpx_mul32_lane(c, d, n, &b, k);
}
static int fma_lane(Ctx *c, uint64_t *d, const uint64_t *n, uint32_t b, int k) {
    return a64_vfpx_fma32(c, d, n, &b, k);
}

static uint32_t ref_minmax(uint32_t a, uint32_t b, int is_max, const Ctx *c, uint64_t *fpsr) {
    const uint32_t sign = 0x80000000u, exp = 0x7f800000u, frac = 0x7fffffu, quiet = 0x400000u;
    if (c->fpcr & (1ULL << 24)) {
        if (!(a & exp) && (a & frac)) { a &= sign; *fpsr |= 128u; }
        if (!(b & exp) && (b & frac)) { b &= sign; *fpsr |= 128u; }
    }
    const int an = (a & exp) == exp && (a & frac), bn = (b & exp) == exp && (b & frac);
    const int as = an && !(a & quiet), bs = bn && !(b & quiet);
    uint32_t v;
    if (as || bs) { *fpsr |= 1u; v = (as ? a : b) | quiet; }
    else if (an || bn) v = (an ? a : b) | quiet;
    else if (!((a | b) & ~sign)) v = is_max ? (a & b) : (a | b);
    else {
        const int less = ((a ^ b) & sign) ? !!(a & sign) : ((a & sign) ? a > b : a < b);
        v = is_max ? (less ? b : a) : (less ? a : b);
    }
    if ((c->fpcr & (1ULL << 25)) && (v & exp) == exp && (v & frac)) v = exp | quiet;
    return v;
}

/* the exact block's mask, EmitFPCompareMask, against a zero operand */
static uint32_t ref_cmp0(uint32_t a, int op, int zfirst, const Ctx *c, uint64_t *fpsr) {
    const uint32_t sign = 0x80000000u, exp = 0x7f800000u, frac = 0x7fffffu;
    const uint32_t z = 0;
    if (c->fpcr & (1ULL << 24)) {
        if (!(a & exp) && (a & frac)) { a &= sign; *fpsr |= 128u; }
    }
    const uint32_t x = zfirst ? z : a, y = zfirst ? a : z;
    const int an = (x & exp) == exp && (x & frac), bn = (y & exp) == exp && (y & frac);
    if (an || bn) { *fpsr |= 1u; return 0; }
    const int eq = x == y || !((x | y) & ~sign);
    const int gt = !eq && (((x ^ y) & sign) ? !(x & sign) : ((x & sign) ? x < y : x > y));
    const int r = op == 0 ? (eq || gt) : op == 1 ? gt : eq;
    return r ? 0xffffffffu : 0u;
}

static uint32_t lane(const void *p, int i) { uint32_t v; memcpy(&v, (const uint8_t *)p + 4 * i, 4); return v; }
static void setlane(uint64_t *p, int i, uint32_t v) { memcpy((uint8_t *)p + 4 * i, &v, 4); }

static void test_minmax(void) {
    static const uint32_t an[4] = {0x00000000u, 0x3f800000u, 0xc0400000u, 0x7f800000u};
    static const uint32_t bm[4] = {0x3f800000u, 0xbf800000u, 0x40400000u, 0xff800000u};
    Ctx c;
    for (int fz = 0; fz < 2; fz++)
        for (int is_max = 0; is_max < 2; is_max++)
            for (int k = 2; k <= 4; k += 2) {
                uint64_t n[2], m[2], d[2];
                memset(n, 0, sizeof n); memset(m, 0, sizeof m); memset(d, 0, sizeof d);
                for (int i = 0; i < k; i++) { setlane(n, i, an[i]); setlane(m, i, bm[i]); }
                state(&c, fz);
                const int r = a64_vfpx_minmax(&c, d, n, m, k, is_max);
                CHECK(r == 1, "minmax normals k=%d fz=%d max=%d: fast path refused", k, fz, is_max);
                CHECK(c.fpsr == 16, "minmax normals raised fpsr %llx", (unsigned long long)c.fpsr);
                for (int i = 0; i < k; i++) {
                    Ctx ref; state(&ref, fz);
                    uint64_t rf = 16;
                    const uint32_t want = ref_minmax(an[i], bm[i], is_max, &ref, &rf);
                    CHECK(lane(d, i) == want, "minmax lane %d k=%d fz=%d max=%d got %08x want %08x",
                          i, k, fz, is_max, lane(d, i), want);
                }
                for (int i = k; i < 4; i++) CHECK(lane(d, i) == 0, "minmax k=%d left lane %d = %08x", k, i, lane(d, i));
            }
    for (int i = 0; i < 4; i++) {           /* NaN in every lane: no fast path (IOC/NaN selection) */
        for (int nan = 0; nan < 2; nan++) {
            uint64_t n[2], m[2], d[2];
            memset(n, 0, sizeof n); memset(m, 0, sizeof m);
            for (int j = 0; j < 4; j++) { setlane(n, j, 0x3f800000u); setlane(m, j, 0xbf800000u); }
            setlane(n, i, nan ? 0x7fc00000u : 0x7f800001u);
            state(&c, 0);
            CHECK(a64_vfpx_minmax(&c, d, n, m, 4, 0) == 0, "minmax NaN lane %d nan=%d took the fast path", i, nan);
            CHECK(c.fpsr == 16, "minmax NaN lane %d changed fpsr", i);
        }
    }
    {   /* the upper lanes of a .2S op are discarded: a NaN there must not refuse the fast path */
        uint64_t n[2], m[2], d[2];
        memset(n, 0, sizeof n); memset(m, 0, sizeof m);
        setlane(n, 0, 0x3f800000u); setlane(n, 1, 0x40000000u); setlane(n, 3, 0x7fc00000u);
        setlane(m, 0, 0x40000000u); setlane(m, 1, 0x3f800000u);
        state(&c, 0);
        CHECK(a64_vfpx_minmax(&c, d, n, m, 2, 0) == 1, "minmax .2S refused for an unused-lane NaN");
        CHECK(lane(d, 0) == 0x3f800000u && lane(d, 1) == 0x3f800000u, "minmax .2S result %08x %08x",
              lane(d, 0), lane(d, 1));
    }
    for (int i = 0; i < 4; i++) {           /* +0 vs -0: SSE returns operand 2, ARM's zero rule differs */
        for (int t = 0; t < 2; t++)
            for (int is_max = 0; is_max < 2; is_max++) {
                uint64_t n[2], m[2], d[2];
                memset(n, 0, sizeof n); memset(m, 0, sizeof m);
                for (int j = 0; j < 4; j++) { setlane(n, j, 0x3f800000u); setlane(m, j, 0xbf800000u); }
                setlane(n, i, t ? 0x80000000u : 0x00000000u);
                setlane(m, i, t ? 0x00000000u : 0x80000000u);
                state(&c, 0);
                CHECK(a64_vfpx_minmax(&c, d, n, m, 4, is_max) == 0, "minmax +/-0 tie lane %d took the fast path", i);
            }
    }
    {   /* same-sign zeros are not a tie */
        uint64_t n[2], m[2], d[2];
        memset(n, 0, sizeof n); memset(m, 0, sizeof m);
        setlane(n, 0, 0x80000000u); setlane(m, 0, 0x80000000u);
        state(&c, 0);
        CHECK(a64_vfpx_minmax(&c, d, n, m, 4, 1) == 1 && lane(d, 0) == 0x80000000u, "minmax -0,-0 max");
        state(&c, 0);
        CHECK(a64_vfpx_minmax(&c, d, n, m, 4, 0) == 1 && lane(d, 0) == 0x80000000u, "minmax -0,-0 min");
    }
    for (int i = 0; i < 4; i++) {           /* a subnormal under FZ is flushed (and flagged) by the exact block */
        uint64_t n[2], m[2], d[2];
        memset(n, 0, sizeof n); memset(m, 0, sizeof m);
        for (int j = 0; j < 4; j++) { setlane(n, j, 0x3f800000u); setlane(m, j, 0xbf800000u); }
        setlane(n, i, 0x00000001u);
        state(&c, 1);
        CHECK(a64_vfpx_minmax(&c, d, n, m, 4, 0) == 0, "minmax subnormal lane %d under FZ took the fast path", i);
        state(&c, 0);
        CHECK(a64_vfpx_minmax(&c, d, n, m, 4, 0) == 1, "minmax subnormal lane %d without FZ refused", i);
    }
    {   /* .2S discards the upper lanes: a subnormal there does not matter either */
        uint64_t n[2], m[2], d[2];
        memset(n, 0, sizeof n); memset(m, 0, sizeof m);
        setlane(n, 0, 0x3f800000u); setlane(n, 3, 0x00000001u);
        state(&c, 1);
        CHECK(a64_vfpx_minmax(&c, d, n, m, 2, 0) == 1, "minmax .2S refused for an unused-lane subnormal");
    }
}

static void test_addp(void) {
    static const uint32_t an[4] = {0x3f800000u, 0xbf800000u, 0x3f000000u, 0x40000000u};
    static const uint32_t bm[4] = {0x40000000u, 0x3f800000u, 0xbf000000u, 0x40400000u};
    Ctx c;
    for (int fz = 0; fz < 2; fz++)
        for (int k = 2; k <= 4; k += 2) {
            uint64_t n[2], m[2], d[2];
            memset(n, 0, sizeof n); memset(m, 0, sizeof m); memset(d, 0, sizeof d);
            for (int i = 0; i < 4; i++) { setlane(n, i, an[i]); setlane(m, i, bm[i]); }
            state(&c, fz);
            const int r = a64_vfpx_addp32(&c, d, n, m, k);
            CHECK(r == 1, "addp normals k=%d fz=%d: fast path refused", k, fz);
            CHECK(c.fpsr == 16, "addp normals raised fpsr %llx", (unsigned long long)c.fpsr);
            for (int i = 0; i < k; i++) {
                Ctx ref; state(&ref, fz);
                const uint64_t *src = k == 2 ? (i == 0 ? n : m) : (i < 2 ? n : m);
                const int base = k == 2 ? 0 : 2 * (i & 1);
                const uint32_t want = (uint32_t)a64_fpx_add32_add32(&ref, lane(src, base), lane(src, base + 1));
                CHECK(lane(d, i) == want, "addp lane %d k=%d fz=%d got %08x want %08x", i, k, fz, lane(d, i), want);
            }
            for (int i = k; i < 4; i++) CHECK(lane(d, i) == 0, "addp k=%d left lane %d", k, i);
        }
    for (int i = 0; i < 4; i++) {           /* NaN and inf + -inf are not kept */
        for (int bad = 0; bad < 2; bad++) {
            uint64_t n[2], m[2], d[2];
            memset(n, 0, sizeof n); memset(m, 0, sizeof m);
            for (int j = 0; j < 4; j++) { setlane(n, j, 0x3f800000u); setlane(m, j, 0x3f800000u); }
            if (bad == 0) setlane(n, i, 0x7fc00000u); else { setlane(n, i, 0x7f800000u); setlane(m, i, 0xff800000u); }
            state(&c, 0);
            CHECK(a64_vfpx_addp32(&c, d, n, m, 4) == 0, "addp bad lane %d (%s) took the fast path", i,
                  bad ? "inf+-inf" : "NaN");
            CHECK(lane(d, 0) == 0 && lane(d, 1) == 0, "addp fallback wrote the destination");
        }
    }
    {   /* .2S uses a0,a1 and b0,b1 only */
        uint64_t n[2], m[2], d[2];
        memset(n, 0, sizeof n); memset(m, 0, sizeof m);
        setlane(n, 0, 0x3f800000u); setlane(n, 1, 0x40000000u); setlane(n, 3, 0x7fc00000u);
        setlane(m, 0, 0x40400000u); setlane(m, 1, 0x40800000u); setlane(m, 2, 0x7fc00000u);
        state(&c, 0);
        CHECK(a64_vfpx_addp32(&c, d, n, m, 2) == 1, "addp .2S refused for unused-lane NaNs");
        CHECK(lane(d, 0) == 0x40400000u && lane(d, 1) == 0x40e00000u, "addp .2S result %08x %08x",
              lane(d, 0), lane(d, 1));
    }
    for (int i = 0; i < 4; i++) {           /* a subnormal operand under FZ */
        uint64_t n[2], m[2], d[2];
        memset(n, 0, sizeof n); memset(m, 0, sizeof m);
        for (int j = 0; j < 4; j++) { setlane(n, j, 0x3f800000u); setlane(m, j, 0x3f800000u); }
        setlane(n, i, 0x00000001u);
        state(&c, 1);
        CHECK(a64_vfpx_addp32(&c, d, n, m, 4) == 0, "addp subnormal lane %d under FZ took the fast path", i);
        state(&c, 0);
        CHECK(a64_vfpx_addp32(&c, d, n, m, 4) == 1, "addp subnormal lane %d without FZ refused", i);
    }
    {   /* cancellation to a subnormal from normal inputs, under FZ: exact body flushes */
        uint64_t n[2], m[2], d[2];
        memset(n, 0, sizeof n); memset(m, 0, sizeof m);
        setlane(n, 0, 0x00800000u); setlane(n, 1, 0x80800001u);
        state(&c, 1);
        CHECK(a64_vfpx_addp32(&c, d, n, m, 4) == 0, "addp tiny sum under FZ took the fast path");
        state(&c, 0);
        CHECK(a64_vfpx_addp32(&c, d, n, m, 4) == 1 && lane(d, 0) == 0x80000001u, "addp tiny sum without FZ");
        setlane(n, 1, 0x80800000u);          /* +0 exactly */
        state(&c, 1);
        CHECK(a64_vfpx_addp32(&c, d, n, m, 4) == 1 && lane(d, 0) == 0, "addp zero sum under FZ");
        setlane(n, 1, 0x00000000u);          /* the smallest normal: not "big" for the scalar fast path */
        state(&c, 1);
        CHECK(a64_vfpx_addp32(&c, d, n, m, 4) == 0, "addp smallest-normal sum under FZ took the fast path");
    }
}

static void test_mul(void) {
    static const uint32_t an[4] = {0x3f800000u, 0xc0000000u, 0x3f000000u, 0x40400000u};
    static const uint32_t bs[4] = {0x40000000u, 0x3f000000u, 0xc0800000u, 0x3f800000u};
    Ctx c;
    for (int fz = 0; fz < 2; fz++)
        for (int k = 2; k <= 4; k += 2)
            for (int i = 0; i < k; i++) {
                uint64_t n[2], d[2];
                memset(n, 0, sizeof n); memset(d, 0, sizeof d);
                for (int j = 0; j < 4; j++) setlane(n, j, an[j]);
                state(&c, fz);
                const int r = mul_lane(&c, d, n, bs[i], k);
                CHECK(r == 1, "mul lane %d k=%d fz=%d: fast path refused", i, k, fz);
                for (int j = 0; j < k; j++) {
                    Ctx ref; state(&ref, fz);
                    const uint32_t want = (uint32_t)a64_fpx_mul32_fma32(&ref, lane(n, j), bs[i],
                                                                        (lane(n, j) ^ bs[i]) & 0x80000000u);
                    CHECK(lane(d, j) == want, "mul lane %d j=%d k=%d fz=%d got %08x want %08x",
                          i, j, k, fz, lane(d, j), want);
                }
                for (int j = k; j < 4; j++) CHECK(lane(d, j) == 0, "mul k=%d left lane %d", k, j);
            }
    for (int i = 0; i < 4; i++) {           /* NaN, inf*0, and a subnormal operand under FZ */
        uint64_t n[2], d[2];
        memset(n, 0, sizeof n); memset(d, 0, sizeof d);
        for (int j = 0; j < 4; j++) setlane(n, j, 0x3f800000u);
        setlane(n, i, 0x7fc00000u);
        state(&c, 0);
        CHECK(mul_lane(&c, d, n, 0x40000000u, 4) == 0, "mul NaN lane %d took the fast path", i);
        setlane(n, i, 0x7f800000u);
        state(&c, 0);
        CHECK(mul_lane(&c, d, n, 0x00000000u, 4) == 0, "mul inf*0 lane %d took the fast path", i);
        setlane(n, i, 0x00000001u);
        state(&c, 1);
        CHECK(mul_lane(&c, d, n, 0x40000000u, 4) == 0, "mul subnormal lane %d under FZ took the fast path", i);
        state(&c, 0);
        CHECK(mul_lane(&c, d, n, 0x40000000u, 4) == 0, "mul subnormal lane %d without FZ refused", i);
        CHECK(lane(d, 0) == 0 && lane(d, 1) == 0, "mul fallback wrote the destination");
    }
    {   /* tiny and smallest-normal products under FZ fall back; an exact zero keep does not */
        uint64_t n[2], d[2];
        memset(n, 0, sizeof n);
        setlane(n, 0, 0x00800000u);
        state(&c, 1);
        CHECK(mul_lane(&c, d, n, 0x3f000000u, 4) == 0, "mul tiny product under FZ took the fast path");
        CHECK(mul_lane(&c, d, n, 0x3f800000u, 4) == 0, "mul smallest-normal product under FZ took the fast path");
        setlane(n, 0, 0x00000000u);
        CHECK(mul_lane(&c, d, n, 0x3f800000u, 4) == 1 && lane(d, 0) == 0, "mul zero operand under FZ");
    }
    {   /* .2S upper lanes are ignored */
        uint64_t n[2], d[2];
        memset(n, 0, sizeof n);
        setlane(n, 0, 0x3f800000u); setlane(n, 1, 0x40000000u); setlane(n, 3, 0x7fc00000u);
        state(&c, 0);
        CHECK(mul_lane(&c, d, n, 0x40000000u, 2) == 1, "mul .2S refused for an unused-lane NaN");
        CHECK(lane(d, 0) == 0x40000000u && lane(d, 1) == 0x40800000u, "mul .2S result %08x %08x",
              lane(d, 0), lane(d, 1));
    }
}

static void test_fma(void) {
    Ctx c;
#if defined(__FMA__)
    const int want_fast = 1;
#else
    const int want_fast = 0;
#endif
    for (int fz = 0; fz < 2; fz++)
        for (int k = 2; k <= 4; k += 2) {
            uint64_t n[2], d[2], z[2];
            memset(n, 0, sizeof n); memset(d, 0, sizeof d);
            setlane(n, 0, 0x3f800000u); setlane(n, 1, 0xc0000000u);
            setlane(n, 2, 0x40400000u); setlane(n, 3, 0x3f000000u);
            setlane(d, 0, 0x40000000u); setlane(d, 1, 0xbf800000u);
            setlane(d, 2, 0x40800000u); setlane(d, 3, 0x00000000u);
            memcpy(z, d, sizeof z);
            state(&c, fz);
            const int r = fma_lane(&c, d, n, 0x40000000u, k);
            CHECK(r == want_fast, "fma k=%d fz=%d: fast path %d", k, fz, r);
            if (want_fast) {
                for (int j = 0; j < k; j++) {
                    Ctx ref; state(&ref, fz);
                    const uint32_t want = (uint32_t)a64_fpx_fma32_fma32(&ref, lane(n, j), 0x40000000u, lane(z, j));
                    CHECK(lane(d, j) == want, "fma j=%d k=%d fz=%d got %08x want %08x", j, k, fz, lane(d, j), want);
                }
            }
        }
    for (int i = 0; i < 4; i++) {           /* NaN in a or z; a subnormal addend under FZ */
        uint64_t n[2], d[2];
        memset(n, 0, sizeof n); memset(d, 0, sizeof d);
        for (int j = 0; j < 4; j++) { setlane(n, j, 0x3f800000u); setlane(d, j, 0x3f800000u); }
        setlane(n, i, 0x7fc00000u);
        state(&c, 0);
        CHECK(fma_lane(&c, d, n, 0x40000000u, 4) == 0, "fma NaN source lane %d took the fast path", i);
        setlane(n, i, 0x3f800000u); setlane(d, i, 0x7f800001u);
        state(&c, 0);
        CHECK(fma_lane(&c, d, n, 0x40000000u, 4) == 0, "fma NaN addend lane %d took the fast path", i);
        setlane(d, i, 0x00000001u);
        state(&c, 1);
        CHECK(fma_lane(&c, d, n, 0x40000000u, 4) == 0, "fma subnormal addend lane %d under FZ took the fast path", i);
        setlane(d, i, 0x3f800000u);
        state(&c, 0);
        CHECK(fma_lane(&c, d, n, 0x40000000u, 4) == want_fast, "fma normal lane %d", i);
    }
    {   /* a tiny fused result under FZ is flushed by the exact body */
        uint64_t n[2], d[2];
        memset(n, 0, sizeof n); memset(d, 0, sizeof d);
        setlane(n, 0, 0x00800000u);
        setlane(d, 0, 0x00000000u);
        state(&c, 1);
        CHECK(fma_lane(&c, d, n, 0x3f000000u, 4) == 0, "fma tiny result under FZ took the fast path");
    }
    {   /* .2S upper lanes are ignored */
        uint64_t n[2], d[2];
        memset(n, 0, sizeof n); memset(d, 0, sizeof d);
        setlane(n, 0, 0x3f800000u); setlane(n, 1, 0x40000000u); setlane(n, 3, 0x7fc00000u);
        state(&c, 0);
        CHECK(fma_lane(&c, d, n, 0x40000000u, 2) == want_fast, "fma .2S refused for an unused-lane NaN");
    }
}

static void test_cmp0(void) {
    static const uint32_t vals[8] = {0x00000000u, 0x80000000u, 0x3f800000u, 0xbf800000u,
                                     0x7f800000u, 0xff800000u, 0x00800000u, 0x80000001u};
    Ctx c;
    for (int op = 0; op < 3; op++)
        for (int zfirst = 0; zfirst < 2; zfirst++)
            for (int k = 2; k <= 4; k += 2) {
                uint64_t n[2], d[2];
                memset(n, 0, sizeof n); memset(d, 0, sizeof d);
                for (int i = 0; i < 4; i++) setlane(n, i, vals[(i + op + zfirst) & 7]);
                state(&c, 0);
                const int r = a64_vfcmp0(&c, d, n, k, op, zfirst);
                CHECK(r == 1, "vfcmp0 op=%d zfirst=%d k=%d: fast path refused", op, zfirst, k);
                for (int i = 0; i < k; i++) {
                    Ctx ref; state(&ref, 0);
                    uint64_t rf = 16;
                    const uint32_t want = ref_cmp0(lane(n, i), op, zfirst, &ref, &rf);
                    CHECK(lane(d, i) == want, "vfcmp0 op=%d zfirst=%d lane %d k=%d got %08x want %08x",
                          op, zfirst, i, k, lane(d, i), want);
                }
                for (int i = k; i < 4; i++) CHECK(lane(d, i) == 0, "vfcmp0 k=%d left lane %d", k, i);
            }
    for (int i = 0; i < 4; i++) {           /* NaN and a subnormal under FZ */
        uint64_t n[2], d[2];
        memset(n, 0, sizeof n); memset(d, 0, sizeof d);
        for (int j = 0; j < 4; j++) setlane(n, j, 0x3f800000u);
        setlane(n, i, 0x7f800001u);
        state(&c, 0);
        CHECK(a64_vfcmp0(&c, d, n, 4, 0, 0) == 0, "vfcmp0 NaN lane %d took the fast path", i);
        setlane(n, i, 0x00000001u);
        state(&c, 1);
        CHECK(a64_vfcmp0(&c, d, n, 4, 1, 0) == 0, "vfcmp0 subnormal lane %d under FZ took the fast path", i);
        state(&c, 0);
        CHECK(a64_vfcmp0(&c, d, n, 4, 1, 0) == 1, "vfcmp0 subnormal lane %d without FZ refused", i);
    }
    {   /* .2S upper lanes are ignored */
        uint64_t n[2], d[2];
        memset(n, 0, sizeof n);
        setlane(n, 0, 0x3f800000u); setlane(n, 1, 0xbf800000u); setlane(n, 3, 0x7fc00000u);
        state(&c, 0);
        CHECK(a64_vfcmp0(&c, d, n, 2, 1, 0) == 1, "vfcmp0 .2S refused for an unused-lane NaN");
        CHECK(lane(d, 0) == 0xffffffffu && lane(d, 1) == 0, "vfcmp0 .2S gt zero result %08x %08x",
              lane(d, 0), lane(d, 1));
    }
}

int main(void) {
    test_minmax();
    test_addp();
    test_mul();
    test_fma();
    test_cmp0();
    if (failures) {
        printf("%d failure(s)\n", failures);
        return 1;
    }
    printf("all ok\n");
    return 0;
}
