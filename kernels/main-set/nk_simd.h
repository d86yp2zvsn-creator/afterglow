/* The Arm vector operations the native kernels use, on SSE/FMA with the same results: round to nearest, fused
   multiply-add where the guest fuses, the Arm estimate tables. Not reproduced: FPSR flags, the bits of a NaN. */
#pragma once
#include "a64.h"
#include <immintrin.h>
#include <string.h>
#include "nk_tables.h"
#define NK static inline __attribute__((always_inline))
#define LIKELY(x) __builtin_expect(!!(x), 1)
#define UNLIKELY(x) __builtin_expect(!!(x), 0)
typedef __m128 F;
#define SW(v, a, b, c, d) _mm_shuffle_ps(v, v, _MM_SHUFFLE(d, c, b, a))   /* lanes in guest order */
NK F set1(float x) { return _mm_set1_ps(x); }
NK F bits1(uint32_t x) { return _mm_castsi128_ps(_mm_set1_epi32((int)x)); }
NK F mul(F a, F b) { return _mm_mul_ps(a, b); }
NK F add(F a, F b) { return _mm_add_ps(a, b); }
NK F sub(F a, F b) { return _mm_sub_ps(a, b); }
NK F fma_(F z, F a, F b) { return _mm_fmadd_ps(a, b, z); }    /* FMLA: z + a*b */
NK F fms_(F z, F a, F b) { return _mm_fnmadd_ps(a, b, z); }   /* FMLS: z - a*b */
NK F fabs_(F a) { return _mm_andnot_ps(bits1(0x80000000u), a); }
NK F fneg_(F a) { return _mm_xor_ps(bits1(0x80000000u), a); }
NK F ld(const uint8_t *p) { return _mm_loadu_ps((const float *)p); }
NK void st(uint8_t *p, F v) { _mm_storeu_ps((float *)p, v); }
NK F lane(F v, int i) { return i == 0 ? SW(v, 0, 0, 0, 0) : i == 1 ? SW(v, 1, 1, 1, 1) : i == 2 ? SW(v, 2, 2, 2, 2) : SW(v, 3, 3, 3, 3); }
NK F ins3(F v, F s) { return _mm_insert_ps(v, s, 0x30); }     /* v.s[3] = s.s[0] */
NK F zero3(F v) { return _mm_insert_ps(v, v, 0x08); }
NK F yzx(F v) { return SW(v, 1, 2, 0, 3); }                   /* ext #4 / ext #8 / rev64 / mov d[1] */
NK F yzxy(F v) { return SW(v, 1, 2, 0, 1); }                  /* ext #4 / mov d[1] */
NK F cross_(F a, F b) { return yzxy(fms_(mul(a, yzx(b)), b, yzx(a))); }   /* (lane 3 = lane 1, as the guest leaves it) */
NK F dot3(F p) {                                              /* (x + y) + z of a product, in every lane */
    F s = _mm_add_ss(_mm_add_ss(p, _mm_movehdup_ps(p)), _mm_movehl_ps(p, p));
    return SW(s, 0, 0, 0, 0);
}
NK F dot4(F p) {                                              /* (x + y) + (z + w), in every lane */
    F h = _mm_add_ps(p, _mm_movehdup_ps(p));                  /* x+y . z+w . */
    h = _mm_add_ss(h, _mm_movehl_ps(h, h));
    return SW(h, 0, 0, 0, 0);
}
/* inf * 0 in the step instructions: 2 and 1.5, not a NaN */
static __attribute__((noinline, cold)) F nk_step_fix(F r, F a, F b, float v) {
    const F inf = bits1(0x7f800000u), z = _mm_setzero_ps();
    const F m = _mm_or_ps(_mm_and_ps(_mm_cmpeq_ps(a, z), _mm_cmpeq_ps(fabs_(b), inf)),
                          _mm_and_ps(_mm_cmpeq_ps(b, z), _mm_cmpeq_ps(fabs_(a), inf)));
    return _mm_blendv_ps(r, set1(v), m);
}
NK F recps(F a, F b) {
    F r = _mm_fnmadd_ps(a, b, set1(2.0f));
    if (UNLIKELY(_mm_movemask_ps(_mm_cmpunord_ps(r, r)))) r = nk_step_fix(r, a, b, 2.0f);
    return r;
}
NK F rsqrts(F a, F b) {
    F r = _mm_mul_ps(_mm_fnmadd_ps(a, b, set1(3.0f)), set1(0.5f));
    if (UNLIKELY(_mm_movemask_ps(_mm_cmpunord_ps(r, r)))) r = nk_step_fix(r, a, b, 1.5f);
    return r;
}
static __attribute__((noinline, cold)) F nk_est_slow(Ctx *c, F a, int rsqrt) {   /* zero, subnormal, inf, NaN, huge, negative */
    uint32_t v[4];
    _mm_storeu_ps((float *)v, a);
    for (int i = 0; i < 4; i++) v[i] = (uint32_t)(rsqrt ? recomp_fp_estimate_rsqrt32(c, v[i]) : recomp_fp_estimate_recip32(c, v[i]));
    return _mm_loadu_ps((float *)v);
}
NK __m128i nk_ult(__m128i x, uint32_t k) {
    return _mm_cmpgt_epi32(_mm_set1_epi32((int)(k ^ 0x80000000u)), _mm_xor_si128(x, _mm_set1_epi32((int)0x80000000u)));
}
NK __m128i nk_tab4(const uint32_t *t, __m128i i) {
    const uint64_t lo = (uint64_t)_mm_cvtsi128_si64(i), hi = (uint64_t)_mm_extract_epi64(i, 1);
    const __m128i a = _mm_insert_epi32(_mm_cvtsi32_si128((int)t[(uint32_t)lo]), (int)t[lo >> 32], 1);
    const __m128i b = _mm_insert_epi32(_mm_cvtsi32_si128((int)t[(uint32_t)hi]), (int)t[hi >> 32], 1);
    return _mm_unpacklo_epi64(a, b);
}
/* FRECPE: exponent 253 - e, the table's 8 bits; four lanes */
NK F recpe4(Ctx *c, F a) {
    const __m128i x = _mm_castps_si128(a), s = _mm_and_si128(x, _mm_set1_epi32((int)0x80000000u)), m = _mm_xor_si128(x, s);
    if (UNLIKELY(_mm_movemask_epi8(nk_ult(_mm_sub_epi32(m, _mm_set1_epi32(0x00800000)), 0x7e000000u)) != 0xffff)) return nk_est_slow(c, a, 0);
    const __m128i e = nk_tab4(nk_recpe_tab, _mm_and_si128(_mm_srli_epi32(m, 15), _mm_set1_epi32(255)));
    const __m128i ex = _mm_slli_epi32(_mm_sub_epi32(_mm_set1_epi32(253), _mm_srli_epi32(m, 23)), 23);
    return _mm_castsi128_ps(_mm_or_si128(_mm_or_si128(ex, s), _mm_slli_epi32(e, 15)));
}
NK F rsqrte4(Ctx *c, F a) {
    const __m128i x = _mm_castps_si128(a);
    if (UNLIKELY(_mm_movemask_epi8(nk_ult(_mm_sub_epi32(x, _mm_set1_epi32(0x00800000)), 0x7f000000u)) != 0xffff)) return nk_est_slow(c, a, 1);
    const __m128i e = nk_tab4(nk_rsqrte_tab, _mm_and_si128(_mm_srli_epi32(x, 15), _mm_set1_epi32(511)));
    const __m128i ex = _mm_slli_epi32(_mm_srli_epi32(_mm_sub_epi32(_mm_set1_epi32(380), _mm_srli_epi32(x, 23)), 1), 23);
    return _mm_castsi128_ps(_mm_or_si128(ex, _mm_slli_epi32(e, 15)));
}
/* the same for a value that is equal in every lane */
NK F recpe1(Ctx *c, F a) {
    const uint32_t x = (uint32_t)_mm_cvtsi128_si32(_mm_castps_si128(a)), m = x & 0x7fffffffu;
    if (UNLIKELY(m - 0x00800000u >= 0x7e000000u)) return nk_est_slow(c, SW(a, 0, 0, 0, 0), 0);
    return bits1((x ^ m) | (253u - (m >> 23)) << 23 | nk_recpe_tab[m >> 15 & 255] << 15);
}
NK F rsqrte1(Ctx *c, F a) {
    const uint32_t x = (uint32_t)_mm_cvtsi128_si32(_mm_castps_si128(a));
    if (UNLIKELY(x - 0x00800000u >= 0x7f000000u)) return nk_est_slow(c, SW(a, 0, 0, 0, 0), 1);
    return bits1(((380u - (x >> 23)) >> 1) << 23 | nk_rsqrte_tab[x >> 15 & 511] << 15);
}
/* 1/x: estimate and two Newton steps */
NK F recip_nr(F x, F e) { e = mul(e, recps(x, e)); return mul(e, recps(x, e)); }
NK F recip1(Ctx *c, F x) { return recip_nr(x, recpe1(c, x)); }
NK F recip4(Ctx *c, F x) { return recip_nr(x, recpe4(c, x)); }
/* 1/sqrt(x) the same way; the guest's second form multiplies in the other order, which gives the same product */
NK F rsqrt_nr(F x, F e) { e = mul(e, rsqrts(x, mul(e, e))); return mul(rsqrts(x, mul(e, e)), e); }
NK F rsqrt1(Ctx *c, F x) { return rsqrt_nr(x, rsqrte1(c, x)); }
NK F rsqrt4(Ctx *c, F x) { return rsqrt_nr(x, rsqrte4(c, x)); }
NK F pos_only(F e, F x) { return _mm_andnot_ps(_mm_cmple_ps(x, _mm_setzero_ps()), e); }   /* FCMLE #0 / BIC */

/* quaternion q, vector v: half of the rotated vector, lane 3 as the guest leaves it */
NK F qrot_half(F q, F v) {
    F r = mul(v, SW(sub(mul(q, q), set1(0.5f)), 3, 3, 3, 3));
    r = fma_(r, q, dot3(mul(q, v)));
    return fma_(r, cross_(q, v), lane(q, 3));
}
/* q * r */
NK F qmul(F q, F r) {
    const F p = mul(q, r);
    F t = fma_(fma_(cross_(q, r), r, lane(q, 3)), q, lane(r, 3));
    return ins3(t, _mm_sub_ss(SW(p, 3, 3, 3, 3), dot3(p)));
}
/* Flush-to-zero as the guest has it (FPCR.FZ): the host's FTZ and DAZ around an out-of-line copy of the kernel (the
   compiler may move FP instructions across a control-register write, not across the call). Any other FPCR control
   bit: not handled, the lifted body runs. One difference: Arm flushes a result before rounding, the host after. */
#define NK_KERNEL(name) \
    NK int name##_body(Ctx *c); \
    static __attribute__((noinline)) int name##_fz(Ctx *c) { __asm__ volatile("" ::: "memory"); return name##_body(c); } \
    static __attribute__((noinline)) int name(Ctx *c) { \
        if (LIKELY(!(c->fpcr & 0x07C8FF07u))) return name##_body(c); \
        if (c->fpcr & 0x06C8FF07u) return 0; \
        const unsigned m = _mm_getcsr(); \
        _mm_setcsr(m | 0x8040u); \
        __asm__ volatile("" ::: "memory"); \
        const int r = name##_fz(c); \
        __asm__ volatile("" ::: "memory"); \
        _mm_setcsr(m); \
        return r; } \
    NK int name##_body(Ctx *c)
