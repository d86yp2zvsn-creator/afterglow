/* k5_fp.h: the lifted helpers' arithmetic without their guards: one SSE/FMA operation under the host's FTZ and DAZ when the
   guest flushes to zero. Not reproduced: FPSR flags. NaNs: the lifter's compares and selections are kept, the sign of a NaN
   made by an operation is x86's. */
#pragma once
#include "k5_model.h"
#define K5L(p) _mm_loadu_ps((const float *)(p))
/* A NaN the operation itself makes (0/0, the root of a negative number) is positive on Arm, negative on x86. Put right where
   it costs nothing next to the operation; sums and products only in the functions marked so (nx: K5_NX, k5_set.txt). */
static __attribute__((noinline, cold)) F k5_nan_fix(F r, F a, F b) {
    const F made = _mm_andnot_ps(_mm_cmpunord_ps(a, b), _mm_cmpunord_ps(r, r));
    return _mm_blendv_ps(r, bits1(0x7fc00000u), made);
}
NK F k5_nan(F r, F a, F b) { return UNLIKELY(_mm_movemask_ps(_mm_cmpunord_ps(r, r))) ? k5_nan_fix(r, a, b) : r; }
static __attribute__((noinline, cold)) F k5_nan_fix3(F r, F a, F b, F z) {   /* a * b + z: 0 * inf makes one whatever z is */
    const F inf = bits1(0x7f800000u), o = _mm_setzero_ps();
    const F bad = _mm_or_ps(_mm_and_ps(_mm_cmpeq_ps(a, o), _mm_cmpeq_ps(fabs_(b), inf)), _mm_and_ps(_mm_cmpeq_ps(b, o), _mm_cmpeq_ps(fabs_(a), inf)));
    const F made = _mm_andnot_ps(_mm_or_ps(_mm_cmpunord_ps(a, b), _mm_cmpunord_ps(z, z)), _mm_cmpunord_ps(r, r));
    return _mm_blendv_ps(r, bits1(0x7fc00000u), _mm_or_ps(made, bad));
}
NK F k5_nan3(F r, F a, F b, F z) { return UNLIKELY(_mm_movemask_ps(_mm_cmpunord_ps(r, r))) ? k5_nan_fix3(r, a, b, z) : r; }
/* -a as its own step: folded into FNMADD, a NaN in a would keep its sign, which Arm's FMLS turns over */
NK F k5_keep(F a) { __asm__("" : "+x"(a)); return a; }
/* the step instructions: one rounding of (3 - a * b) / 2. The product may pass the largest float where the half does not:
   then from the half of the larger operand */
static __attribute__((noinline, cold)) F k5_rsqrts_fix(F r, F a, F b) {
    const F inf = bits1(0x7f800000u), swap = _mm_cmplt_ps(fabs_(a), fabs_(b));
    const F hi = _mm_blendv_ps(a, b, swap), lo = _mm_blendv_ps(b, a, swap);
    const F q = _mm_fnmadd_ps(_mm_mul_ps(hi, set1(0.5f)), lo, set1(1.5f));
    r = _mm_blendv_ps(r, q, _mm_cmpeq_ps(fabs_(r), inf));
    return nk_step_fix(r, a, b, 1.5f);
}
NK F k5_rsqrts4(F a, F b) {
    const F r = _mm_mul_ps(_mm_fnmadd_ps(a, b, set1(3.0f)), set1(0.5f));
    if (UNLIKELY(_mm_movemask_ps(_mm_cmpnlt_ps(fabs_(r), bits1(0x7f800000u))))) return k5_rsqrts_fix(r, a, b);
    return r;
}
NK void k5_out(uint64_t *d, F r, int four) { if (four) _mm_storeu_ps((float *)d, r); else _mm_storeu_si128((__m128i *)d, _mm_move_epi64(_mm_castps_si128(r))); }
NK void k5_add(uint64_t *d, const uint64_t *n, const uint64_t *m, int k, int nx) { const F a = K5L(n), b = K5L(m), r = _mm_add_ps(a, b); k5_out(d, nx ? k5_nan(r, a, b) : r, k == 4); }
NK void k5_sub(uint64_t *d, const uint64_t *n, const uint64_t *m, int k, int nx) { const F a = K5L(n), b = K5L(m), r = _mm_sub_ps(a, b); k5_out(d, nx ? k5_nan(r, a, b) : r, k == 4); }
NK void k5_mul(uint64_t *d, const uint64_t *n, const uint64_t *m, int k, int nx) { const F a = K5L(n), b = K5L(m), r = _mm_mul_ps(a, b); k5_out(d, nx ? k5_nan(r, a, b) : r, k == 4); }
NK void k5_div(uint64_t *d, const uint64_t *n, const uint64_t *m, int bytes) {   /* (.2S: 0/0 above it is dropped, not put right) */
    const F a = K5L(n), b = K5L(m), r = _mm_div_ps(a, b);
    k5_out(d, UNLIKELY(_mm_movemask_ps(_mm_cmpunord_ps(r, r)) & (bytes == 16 ? 15 : 3)) ? k5_nan_fix(r, a, b) : r, bytes == 16);
}
NK F k5_el(const void *p) { return _mm_set1_ps(*(const float *)p); }
NK int k5_mul_lane(uint64_t *d, const uint64_t *n, const void *m, int k, int nx) { const F a = K5L(n), b = k5_el(m), r = _mm_mul_ps(a, b); k5_out(d, nx ? k5_nan(r, a, b) : r, k == 4); return 1; }
NK F k5_mla(F a, F b, F z, int nx) { const F r = _mm_fmadd_ps(a, b, z); return nx ? k5_nan3(r, a, b, z) : r; }
NK int k5_fma_lane(uint64_t *d, const uint64_t *n, const void *m, int k, int nx) { k5_out(d, k5_mla(K5L(n), k5_el(m), K5L(d), nx), k == 4); return 1; }
NK void k5_fmls_lane(uint64_t *d, const uint64_t *n, const void *m, int nx) { k5_out(d, k5_mla(k5_keep(fneg_(K5L(n))), k5_el(m), K5L(d), nx), 1); }
NK void k5_fma(uint64_t *d, const uint64_t *n, const uint64_t *m, int bytes, int fmls, int nx) {
    k5_out(d, k5_mla(fmls ? k5_keep(fneg_(K5L(n))) : K5L(n), K5L(m), K5L(d), nx), bytes == 16);
}
NK F k5_sum(F a, F b, int nx) { const F r = _mm_add_ps(a, b); return nx ? k5_nan(r, a, b) : r; }
NK int k5_addp(uint64_t *d, const uint64_t *n, const uint64_t *m, int k, int nx) {
    const F a = K5L(n), b = K5L(m);
    if (k == 4) { k5_out(d, k5_sum(_mm_shuffle_ps(a, b, 0x88), _mm_shuffle_ps(a, b, 0xDD), nx), 1); return 1; }
    const F q = _mm_unpacklo_ps(a, b);             /* a0 b0 a1 b1 */
    k5_out(d, k5_sum(q, _mm_movehl_ps(q, q), nx), 0);
    return 1;
}
/* FMIN / FMAX: -0 is below +0; a NaN operand gives a NaN */
NK int k5_minmax(uint64_t *d, const uint64_t *n, const uint64_t *m, int k, int is_max) {
    const F a = K5L(n), b = K5L(m), u = _mm_cmpunord_ps(a, b);
    const F r = is_max ? _mm_and_ps(_mm_max_ps(a, b), _mm_max_ps(b, a)) : _mm_or_ps(_mm_min_ps(a, b), _mm_min_ps(b, a));
    k5_out(d, _mm_blendv_ps(r, _mm_add_ps(a, b), u), k == 4);
    return 1;
}
NK F k5_cmp(F a, F b, int op) { return op == 0 ? _mm_cmpge_ps(a, b) : op == 1 ? _mm_cmpgt_ps(a, b) : _mm_cmpeq_ps(a, b); }
NK int k5_vcmp(uint64_t *d, const uint64_t *n, const uint64_t *m, int k, int op) { k5_out(d, k5_cmp(K5L(n), K5L(m), op), k == 4); return 1; }
NK int k5_vcmp0(uint64_t *d, const uint64_t *n, int k, int op, int zfirst) {
    const F a = K5L(n), z = _mm_setzero_ps();
    k5_out(d, zfirst ? k5_cmp(z, a, op) : k5_cmp(a, z, op), k == 4);
    return 1;
}
NK void k5_mul2(uint64_t *d, const uint64_t *n, const uint64_t *m, int nx) { k5_mul(d, n, m, 2, nx); }
/* scalars, as the lifted text passes them: bits in a 64-bit register */
NK F k5_s(uint64_t v) { return _mm_castsi128_ps(_mm_cvtsi32_si128((int)(uint32_t)v)); }
NK uint64_t k5_u(F v) { return (uint32_t)_mm_cvtsi128_si32(_mm_castps_si128(v)); }
NK __m128d k5_sd(uint64_t v) { return _mm_castsi128_pd(_mm_cvtsi64_si128((long long)v)); }
NK uint64_t k5_ud(__m128d v) { return (uint64_t)_mm_cvtsi128_si64(_mm_castpd_si128(v)); }
NK uint64_t k5_fma1(uint64_t a, uint64_t b, uint64_t z, int nx) { const F x = k5_keep(k5_s(a)), y = k5_s(b), w = k5_keep(k5_s(z)), r = _mm_fmadd_ss(x, y, w); return k5_u(nx ? k5_nan3(r, x, y, w) : r); }
NK uint64_t k5_add1(uint64_t a, uint64_t b, int nx) { const F x = k5_s(a), y = k5_s(b), r = _mm_add_ss(x, y); return k5_u(nx ? k5_nan(r, x, y) : r); }
NK uint64_t k5_sub1(uint64_t a, uint64_t b, int nx) { const F x = k5_s(a), y = k5_s(b), r = _mm_sub_ss(x, y); return k5_u(nx ? k5_nan(r, x, y) : r); }
NK uint64_t k5_mul1(uint64_t a, uint64_t b, int nx) { const F x = k5_s(a), y = k5_s(b), r = _mm_mul_ss(x, y); return k5_u(nx ? k5_nan(r, x, y) : r); }
NK uint64_t k5_div1(uint64_t a, uint64_t b) { const F x = k5_s(a), y = k5_s(b); return k5_u(k5_nan(_mm_div_ss(x, y), x, y)); }
NK uint64_t k5_sqrt1(uint64_t a) { const F x = k5_s(a); return k5_u(k5_nan(_mm_sqrt_ss(x), x, x)); }
NK uint32_t k5_fcmp32(const void *pa, const void *pb) {       /* 0: unordered, the lifted text's own block */
    float a, b;
    memcpy(&a, pa, 4), memcpy(&b, pb, 4);
    return __builtin_isunordered(a, b) ? 0 : 4u | (uint32_t)(a < b) | (uint32_t)(a == b) << 1;
}
NK uint32_t k5_fcmp64(const void *pa, const void *pb) {
    double a, b;
    memcpy(&a, pa, 8), memcpy(&b, pb, 8);
    return __builtin_isunordered(a, b) ? 0 : 4u | (uint32_t)(a < b) | (uint32_t)(a == b) << 1;
}
/* estimates: the table; a zero, common here (a vector of length 0), gives an infinity; the rest is the runtime's */
static __attribute__((noinline)) F k5_est_slow(Ctx *c, F a, int rsqrt) {
    const __m128i x = _mm_castps_si128(a), s = _mm_and_si128(x, _mm_set1_epi32((int)0x80000000u)), m = _mm_xor_si128(x, s);
    uint32_t v[4], r[4];
    _mm_storeu_si128((__m128i *)v, x);
    for (int i = 0; i < 4; i++) {
        const uint32_t q = v[i] & 0x7fffffffu;
        if (!q) r[i] = v[i] | 0x7f800000u;
        else if (rsqrt && v[i] - 0x00800000u < 0x7f000000u) r[i] = ((380u - (v[i] >> 23)) >> 1) << 23 | nk_rsqrte_tab[v[i] >> 15 & 511] << 15;
        else if (!rsqrt && q - 0x00800000u < 0x7e000000u) r[i] = (v[i] ^ q) | (253u - (q >> 23)) << 23 | nk_recpe_tab[q >> 15 & 255] << 15;
        else r[i] = (uint32_t)(rsqrt ? recomp_fp_estimate_rsqrt32(c, v[i]) : recomp_fp_estimate_recip32(c, v[i]));
    }
    (void)m;
    return _mm_loadu_ps((const float *)r);
}
NK F k5_rsqrte(Ctx *c, F a) {
    const __m128i x = _mm_castps_si128(a);
    if (UNLIKELY(_mm_movemask_epi8(nk_ult(_mm_sub_epi32(x, _mm_set1_epi32(0x00800000)), 0x7f000000u)) != 0xffff)) return k5_est_slow(c, a, 1);
    const __m128i e = nk_tab4(nk_rsqrte_tab, _mm_and_si128(_mm_srli_epi32(x, 15), _mm_set1_epi32(511)));
    return _mm_castsi128_ps(_mm_or_si128(_mm_slli_epi32(_mm_srli_epi32(_mm_sub_epi32(_mm_set1_epi32(380), _mm_srli_epi32(x, 23)), 1), 23), _mm_slli_epi32(e, 15)));
}
NK F k5_recpe(Ctx *c, F a) {
    const __m128i x = _mm_castps_si128(a), s = _mm_and_si128(x, _mm_set1_epi32((int)0x80000000u)), m = _mm_xor_si128(x, s);
    if (UNLIKELY(_mm_movemask_epi8(nk_ult(_mm_sub_epi32(m, _mm_set1_epi32(0x00800000)), 0x7e000000u)) != 0xffff)) return k5_est_slow(c, a, 0);
    const __m128i e = nk_tab4(nk_recpe_tab, _mm_and_si128(_mm_srli_epi32(m, 15), _mm_set1_epi32(255)));
    return _mm_castsi128_ps(_mm_or_si128(_mm_or_si128(_mm_slli_epi32(_mm_sub_epi32(_mm_set1_epi32(253), _mm_srli_epi32(m, 23)), 23), s), _mm_slli_epi32(e, 15)));
}
NK uint64_t k5_rsqrte1(Ctx *c, uint64_t v) {
    const uint32_t x = (uint32_t)v;
    if (UNLIKELY(x - 0x00800000u >= 0x7f000000u)) return k5_u(k5_est_slow(c, set1(*(const float *)&x), 1));
    return ((380u - (x >> 23)) >> 1) << 23 | nk_rsqrte_tab[x >> 15 & 511] << 15;
}
NK uint64_t k5_recpe1(Ctx *c, uint64_t v) {
    const uint32_t x = (uint32_t)v, m = x & 0x7fffffffu;
    if (UNLIKELY(m - 0x00800000u >= 0x7e000000u)) return k5_u(k5_est_slow(c, set1(*(const float *)&x), 0));
    return (x ^ m) | (253u - (m >> 23)) << 23 | nk_recpe_tab[m >> 15 & 255] << 15;
}
/* .2S: the low half twice, so what is above it never takes the slow way */
NK F k5_two(const uint64_t *n) { return _mm_castpd_ps(_mm_loaddup_pd((const double *)n)); }
NK void k5_est_rsqrt(Ctx *c, uint64_t *d, const uint64_t *n, int k) { k5_out(d, k5_rsqrte(c, k == 4 ? K5L(n) : k5_two(n)), k == 4); }
NK void k5_est_recip(Ctx *c, uint64_t *d, const uint64_t *n, int k) { k5_out(d, k5_recpe(c, k == 4 ? K5L(n) : k5_two(n)), k == 4); }
NK void k5_rsqrts(uint64_t *d, const uint64_t *n, const uint64_t *m, int k) { k5_out(d, k5_rsqrts4(K5L(n), K5L(m)), k == 4); }
NK void k5_recps(uint64_t *d, const uint64_t *n, const uint64_t *m, int k) { k5_out(d, recps(K5L(n), K5L(m)), k == 4); }
/* conversions */
NK uint64_t k5_itof(uint64_t v, unsigned fp, unsigned in, unsigned fbits, unsigned sgn, uint64_t fpcr) {
    if (fp == 32 && in == 32 && !fbits) return k5_u(sgn ? _mm_cvtsi32_ss(_mm_setzero_ps(), (int)(uint32_t)v) : _mm_cvtsi64_ss(_mm_setzero_ps(), (long long)(uint32_t)v));
    uint64_t flags = 0;
    return recomp_fixed_to_fp(v, fp, in, fbits, sgn, fpcr, &flags);
}
NK uint64_t k5_ftoi(uint64_t v, unsigned fp, unsigned in, unsigned sgn, unsigned mode, uint64_t fpcr) {
    if (fp == 32 && in == 32 && mode == 3) {
        if (sgn) { const int r = _mm_cvttss_si32(k5_s(v)); if (LIKELY(r != (int)0x80000000)) return (uint32_t)r; }
        else { const long long r = _mm_cvttss_si64(k5_s(v)); if (LIKELY((uint64_t)r <= 0xffffffffull)) return (uint64_t)r; }
    }
    uint64_t flags = 0;
    return recomp_fp_to_int(v, fp, in, sgn, mode, fpcr, &flags);
}
NK void k5_itof4(uint64_t *d, const uint64_t *n, int k, int sgn) {
    const __m128i x = _mm_loadu_si128((const __m128i *)n);
    k5_out(d, sgn ? _mm_cvtepi32_ps(x) : _mm_add_ps(_mm_mul_ps(_mm_cvtepi32_ps(_mm_srli_epi32(x, 16)), set1(65536.0f)), _mm_cvtepi32_ps(_mm_and_si128(x, _mm_set1_epi32(0xffff)))), k == 4);
}
NK void k5_ftoi4(uint64_t fpcr, uint64_t *d, const uint64_t *n, int k) {
    const F a = k == 4 ? K5L(n) : k5_two(n);
    const __m128i r = _mm_cvttps_epi32(a);
    if (LIKELY(!_mm_movemask_epi8(_mm_cmpeq_epi32(r, _mm_set1_epi32((int)0x80000000))))) { k5_out(d, _mm_castsi128_ps(r), k == 4); return; }
    uint32_t v[4], o[4];
    _mm_storeu_ps((float *)v, a);
    for (int i = 0; i < 4; i++) o[i] = (uint32_t)k5_ftoi(v[i], 32, 32, 1, 3, fpcr);
    k5_out(d, _mm_loadu_ps((const float *)o), k == 4);
}
/* register moves: the registers are locals here, so the lifter's whole-register stores need no barrier */
NK void k5_set(uint64_t *d, uint64_t lo, uint64_t hi) { _mm_storeu_si128((__m128i *)d, _mm_set_epi64x((long long)hi, (long long)lo)); }
NK void k5_set_lo(uint64_t *d, const void *s, int n) { uint64_t v = 0; memcpy(&v, s, n); k5_set(d, v, 0); }
