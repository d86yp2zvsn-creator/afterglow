/* box2_kernel.c: HOS_NATIVE_KERNELS=...,box2[,count|,check] -- a native f_83e11420(world, ids, n), Havok's batched
   "integrate the body transform and refresh its broadphase box" of phase 54 (MainThread and the Havok workers).
   Its own group and its own knob parsing: off unless "box2" is in the list, so HOS_NATIVE_KERNELS=all is unchanged
   (all,box2 turns it on). Kept out of native_math.c on purpose: a new file moves the ENTRY_HOOK key of one chunk
   (code_050) only, and drops into any build that has nk_simd.h.

   Per body of the list, in list order (the bodies are independent; motions may be shared, their +48 is written only):
     1. at rest (motion +64/+80/+96/+112 all zero in x,y,z): flag word +72 = 0 (8 bytes); else flags 0x400 and the
        transform +0..+63 from the motion and the body quaternion +128, the 16-bit speeds +74/+76/+78
     2. [body+96] == 0: done. Else the shape's getAabb (vtable +40) on the new transform, a second getAabb on a
        predicted transform for a fast-turning body (property bit 17), the swept box, reach +124/+126, the motion's
        16-bit velocity +48..+53, the broadphase keys
     3. new keys: the guest may call [world+1776] slot 32 (the shape's box left its old fat box) and [world+1504] slot
        32 (the new box left the broadphase, returns at 0x83e12218). A body that would make either call -- or that
        has an unknown sort axis, or moves with no properties -- is DEFERRED: the kernel has written nothing for it
        yet (the transform it hands getAabb is a stack copy), so it runs that one body through the lifted
        f_83e11420(world, ids + i, 1) and carries on with the next. Nothing runs twice, the calls keep their order.
     4. the tail: the 16-bit sleep measure +174, flag bit +104.0 and 0x40 in +72, the 32-byte entry in [world+1216].
   check: native first with the guest calls held back (a deferred body is skipped), every body's written bytes kept
   and put back, then the lifted body; the bodies the native did are compared byte by byte. */
#if defined(__clang__)
#pragma clang attribute push(__attribute__((target("avx2,fma"))), apply_to = function)
#endif
#include "nk_simd.h"
#include "hos.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#pragma STDC FP_CONTRACT OFF

#define P(a) ((uint8_t *)A64_PTR(a))
#define R64(p) (*(const uint64_t *)(p))
#define R32(p) (*(const uint32_t *)(p))
#define R16(p) (*(const uint16_t *)(p))
#if defined(A64_MARK)
#define MARK(a, n) A64_MARK(a, n)
#else
#define MARK(a, n) ((void)0)
#endif

void f_83e11420(Ctx *A64_NOESC);

/* ---- the Arm vector operations, all four lanes (a .2s operation zeroes the upper half) ------------------------ */
typedef __m128i I;
#define CI(v) _mm_castps_si128(v)
#define CF(v) _mm_castsi128_ps(v)
NK F Z2(F v) { return CF(_mm_move_epi64(CI(v))); }
NK F zero4(void) { return _mm_setzero_ps(); }
NK F ld2(const uint8_t *p) { return _mm_castsi128_ps(_mm_loadl_epi64((const __m128i *)p)); }   /* ldr d */
#define EXT(a, b, n) CF(_mm_alignr_epi8(CI(b), CI(a), n))
NK F rev2(F v) { return Z2(SW(v, 1, 0, 0, 0)); }    /* REV64 .2s */
NK F insd1(F v, F u) { return _mm_movelh_ps(v, u); }  /* mov v.d[1], u.d[0] */
#define INSS(v, i, u, j) _mm_insert_ps(v, u, ((j) << 6) | ((i) << 4))   /* mov v.s[i], u.s[j] */
#define INS0(v, i) _mm_insert_ps(v, v, 1 << (i))                     /* mov v.s[i], wzr */
NK F dup2(F v, int i) { return Z2(lane(v, i)); }
NK F zip1_2(F a, F b) { return Z2(_mm_unpacklo_ps(a, b)); }
NK F faddp4(F a, F b) { return _mm_hadd_ps(a, b); }  /* (a0+a1, a2+a3, b0+b1, b2+b3) */
NK F faddp2(F a, F b) { return Z2(_mm_shuffle_ps(_mm_hadd_ps(a, b), _mm_hadd_ps(a, b), _MM_SHUFFLE(0, 0, 2, 0))); }
NK F mul2(F a, F b) { return Z2(mul(a, b)); }
NK F add2(F a, F b) { return Z2(add(a, b)); }
NK F sub2(F a, F b) { return Z2(sub(a, b)); }
NK F bic(F v, F m) { return _mm_andnot_ps(m, v); }
NK F amax(F a, F b) {                               /* FMAX: a NaN stays, +0 above -0 */
    return _mm_blendv_ps(_mm_and_ps(_mm_max_ps(a, b), _mm_max_ps(b, a)), add(a, b), _mm_cmpunord_ps(a, b));
}
NK F amin(F a, F b) { return _mm_or_ps(_mm_min_ps(a, b), _mm_min_ps(b, a)); }   /* FMIN: a NaN stays, -0 below +0 */
NK F cle0(F a) { return _mm_cmple_ps(a, _mm_setzero_ps()); }                     /* FCMLE #0 */
NK F ceq0(F a) { return _mm_cmpeq_ps(a, _mm_setzero_ps()); }                     /* FCMEQ #0 */
NK I to_i(F v) {                                    /* FCVTZS: saturates, a NaN gives 0 */
    const I r = _mm_xor_si128(_mm_cvttps_epi32(v), CI(_mm_cmpge_ps(v, set1(2147483648.0f))));
    return _mm_and_si128(r, CI(_mm_cmpord_ps(v, v)));
}
NK I to_u(F v) {                                    /* FCVTZU: saturates, negative and NaN give 0 */
    const F m = _mm_max_ps(v, _mm_setzero_ps()), two31 = set1(2147483648.0f);   /* (maxps: a NaN gives the 0) */
    const F big = _mm_cmpge_ps(m, two31);
    const I lo = _mm_cvttps_epi32(_mm_blendv_ps(m, sub(m, two31), big));
    const I r = _mm_xor_si128(lo, _mm_and_si128(CI(big), _mm_set1_epi32((int)0x80000000u)));
    return _mm_or_si128(r, CI(_mm_cmpge_ps(m, set1(4294967296.0f))));
}
/* FRSQRTE on four lanes: +-0 gives +-inf inline (the lanes a .2s or a scalar left zero), the rest as rsqrte4 */
NK F rsqe4(Ctx *c, F a) {
    const I x = CI(a), mag = _mm_and_si128(x, _mm_set1_epi32(0x7fffffff)), z = _mm_cmpeq_epi32(mag, _mm_setzero_si128());
    if (LIKELY(!_mm_movemask_ps(CF(z)))) return rsqrte4(c, a);
    const F e = rsqrte4(c, CF(_mm_blendv_epi8(x, _mm_set1_epi32(0x3f800000), z)));   /* (each lane on its own) */
    return _mm_blendv_ps(e, CF(_mm_or_si128(_mm_and_si128(x, _mm_set1_epi32((int)0x80000000u)), _mm_set1_epi32(0x7f800000))), CF(z));
}
NK F rsqe2(Ctx *c, F a) { return Z2(rsqe4(c, _mm_movelh_ps(a, a))); }   /* .2s: the upper lanes are not read */
NK F rsqs2(F a, F b) { return Z2(rsqrts(a, b)); }

/* one corner of the box as the broad phase keeps it (k_83e10c14's box_key) */
NK uint64_t bkey(I v, uint32_t axis, int high) {
    uint32_t a[4];
    _mm_storeu_si128((I *)a, v);
    const uint32_t p = a[axis + 1], q = a[2 - axis];
    return (uint64_t)((high ? (uint32_t)((int32_t)p >> 8) : p >> 8) | a[0] << 8) << 32 | (q | p << 24);
}
NK uint16_t sat_u16(int32_t v) { return (uint16_t)(v < 0 ? 0 : v > 65535 ? 65535 : v); }   /* SQXTUN */
static const uint64_t B_OVER = 0x8000008000800000ull, B_BIG = 0x7ffef07ffe7ffef0ull, B_SMALL = 0xfffffefffeffffffull;

/* ---- the knob, the counters ---------------------------------------------------------------------------------- */
enum { B2_OFF, B2_ON, B2_COUNT, B2_CHECK, B2_UNSET };
enum { D_NONE, D_1776, D_1504, D_AXIS, D_NOPROP, D_N };   /* why a body went to the lifted code */
static uint8_t b2_mode = B2_UNSET;
static _Thread_local int b2_inside, b2_dry;
static uint64_t b2_calls, b2_items, b2_max, b2_hist[6], b2_tl, b2_tn, b2_main, b2_def[D_N], b2_nan, b2_bad, b2_cmp,
                b2_rest, b2_moved, b2_fast, b2_newkeys, b2_big, b2_f0, b2_t0;
#define ADD(v, n) __atomic_fetch_add(&(v), (n), __ATOMIC_RELAXED)

static __attribute__((noinline, cold)) void b2_parse(void) {
    const char *e = getenv("HOS_NATIVE_KERNELS");
    char s[160] = ",";
    if (e) snprintf(s, sizeof s, ",%s,", e);
    const int m = !strstr(s, ",box2,") ? B2_OFF : strstr(s, ",check,") ? B2_CHECK : strstr(s, ",count,") ? B2_COUNT : B2_ON;
    __atomic_store_n(&b2_mode, (uint8_t)m, __ATOMIC_RELAXED);
    if (m != B2_OFF) hos_log("native kernels: box2 83e11420 %s", m == B2_CHECK ? "check" : m == B2_COUNT ? "count" : "on");
}

static void b2_report(void) {
    const uint64_t f = (uint64_t)hos_vi_presents(), t = __rdtsc();
    uint64_t f0 = __atomic_load_n(&b2_f0, __ATOMIC_RELAXED);
    if (f - f0 < 600 || !__atomic_compare_exchange_n(&b2_f0, &f0, f, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) return;
    static uint64_t q0;
    const uint64_t q = (uint64_t)hos_now_ns(), t0 = b2_t0;
    const double ghz = t0 && q > q0 ? (double)(t - t0) / (double)(q - q0) : 0;
    b2_t0 = t, q0 = q;
#define TAKE(v) __atomic_exchange_n(&(v), 0, __ATOMIC_RELAXED)
    const uint64_t n = TAKE(b2_calls), it = TAKE(b2_items), mx = TAKE(b2_max), tl = TAKE(b2_tl), tn = TAKE(b2_tn);
    const uint64_t mn = TAKE(b2_main), rest = TAKE(b2_rest), mv = TAKE(b2_moved), fast = TAKE(b2_fast), nk = TAKE(b2_newkeys);
    const uint64_t cmp = TAKE(b2_cmp), big = TAKE(b2_big);
    uint64_t h[6], d[D_N];
    for (int i = 0; i < 6; i++) h[i] = TAKE(b2_hist[i]);
    for (int i = 0; i < D_N; i++) d[i] = TAKE(b2_def[i]);
#undef TAKE
    if (!n || ghz == 0) return;
    const double per = (double)(f - f0);
    hos_log("native kernels: box2 83e11420 %.1f calls a frame (%.1f on MainThread), %.1f bodies a frame, list max %llu, "
            "lists of 1 / 2-4 / 5-16 / 17-64 / 65-256 / more: %llu %llu %llu %llu %llu %llu",
            n / per, mn / per, it / per, (unsigned long long)mx, (unsigned long long)h[0], (unsigned long long)h[1],
            (unsigned long long)h[2], (unsigned long long)h[3], (unsigned long long)h[4], (unsigned long long)h[5]);
    hos_log("native kernels: box2 83e11420 lifted %.4f ms a frame (%.0f ns a call), native %.4f ms a frame; bodies at rest "
            "%llu, moving %llu, fast-turning %llu, new keys %llu; to the lifted body: [world+1776] call %llu, [world+1504] "
            "call (0x83e12218) %llu, axis %llu, no properties %llu; lists too long to check %llu",
            tl / ghz / 1e6 / per, tl / ghz / n, tn / ghz / 1e6 / per, (unsigned long long)rest, (unsigned long long)mv,
            (unsigned long long)fast, (unsigned long long)nk, (unsigned long long)d[D_1776], (unsigned long long)d[D_1504],
            (unsigned long long)d[D_AXIS], (unsigned long long)d[D_NOPROP], (unsigned long long)big);
    if (b2_mode == B2_CHECK)
        hos_log("native kernels: 83e11420 %.1f calls a frame, lifted %.4f ms (%.0f ns a call), native %.4f ms, left to the "
                "lifted body %llu, NaN bits only %llu, DIFFERENT %llu (bodies compared %llu)", n / per,
                tl / ghz / 1e6 / per, tl / ghz / n, tn / ghz / 1e6 / per,
                (unsigned long long)(d[D_1776] + d[D_1504] + d[D_AXIS] + d[D_NOPROP]),
                (unsigned long long)__atomic_load_n(&b2_nan, __ATOMIC_RELAXED),
                (unsigned long long)__atomic_load_n(&b2_bad, __ATOMIC_RELAXED), (unsigned long long)cmp);
}

static void b2_note_call(uint32_t nn) {
    ADD(b2_calls, 1), ADD(b2_items, nn);
    const int hb = nn <= 1 ? 0 : nn <= 4 ? 1 : nn <= 16 ? 2 : nn <= 64 ? 3 : nn <= 256 ? 4 : 5;
    ADD(b2_hist[hb], 1);
    for (uint64_t m = __atomic_load_n(&b2_max, __ATOMIC_RELAXED);
         nn > m && !__atomic_compare_exchange_n(&b2_max, &m, nn, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED);) {}
    const char *tn = hos_thread_name(hos_self());
    if (tn && strstr(tn, "Main")) ADD(b2_main, 1);
}

/* ---- one body ------------------------------------------------------------------------------------------------ */
/* the shape's getAabb (vtable +40) of the transform at xf (guest), into box (guest); v0 as the guest has it there */
NK void b2_aabb(Ctx *c, const uint8_t *b, uint64_t xf, uint64_t box, uint64_t sp, F v0, uint64_t ret) {
    const uint64_t sh = R64(P(R64(b + 152) + 8 * (b[147] & 7))), lr = c->x[30];
    _mm_storeu_ps((float *)c->vreg[0], v0);
    c->x[31] = sp, c->x[0] = sh, c->x[1] = xf, c->x[2] = box, c->x[30] = ret;
    A64_ICALL(c, R64(P(R64(P(sh)) + 40)));
    c->x[30] = lr;
}

typedef struct { uint64_t world, W, props, t1824, bodies, motions, sp; } B2Env;

/* returns D_NONE when the body is done (all its bytes written), else why it must go to the lifted code; nothing of
   this body is written before that answer */
static int b2_one(Ctx *c, const B2Env *e, uint32_t id) {
    const uint64_t body = e->bodies + 0xb0ull * id;
    uint8_t *b = P(body);
    const uint32_t mi = R32(b + 64);
    const uint64_t mo = e->motions + 128ull * mi;
    const uint8_t *m = P(mo), *W = P(e->W);
    const F zero = zero4(), v8 = Z2(set1(1.0f)), v9 = zero, v10 = Z2(set1(0.5f));
    /* the guest's frame: sp-256.. the callee's, box1 at +48, box2 at +80, the transform at +112 (64) */
    const uint64_t fr = e->sp - 256, box1 = fr + 48, box2 = fr + 80, xf = fr + 112;
    uint16_t h72;
    int rest;
    F v0;
    F t0 = zero, t1 = zero, t2 = zero, t3 = zero;      /* the new transform (moving) */
    uint16_t h74 = 0, h76 = 0, h78 = 0;
    {   /* at rest: x,y,z of +80, +112, +64, +96 all compare equal to zero */
        F q = ceq0(ld(m + 80));
        F a = _mm_and_ps(_mm_and_ps(lane(q, 1), lane(q, 2)), q);
        rest = (uint32_t)_mm_cvtsi128_si32(CI(a)) != 0;
        if (rest) { q = ceq0(ld(m + 112)); a = _mm_and_ps(_mm_and_ps(lane(q, 1), lane(q, 2)), q); rest = (uint32_t)_mm_cvtsi128_si32(CI(a)) != 0; }
        if (rest) { q = ceq0(ld(m + 64)); a = _mm_and_ps(_mm_and_ps(lane(q, 1), lane(q, 2)), q); rest = (uint32_t)_mm_cvtsi128_si32(CI(a)) != 0; }
        if (rest) { q = ceq0(ld(m + 96)); a = _mm_and_ps(_mm_and_ps(lane(q, 1), lane(q, 2)), q); rest = (uint32_t)_mm_cvtsi128_si32(CI(a)) != 0; }
        v0 = a;
    }
    const uint64_t pp = R64(b + 96);
    if (rest) h72 = 0;
    else {   /* 0x83e11628: the transform from the motion's position (+0), the body quaternion (+128) */
        if (UNLIKELY(!pp)) return D_NOPROP;
        h72 = 0x400;
        F v1, v2, v3, v4, v5, v6, v7, v16, v17, v18, v19, v20, v21, v22, v23, v24, v25, v26, v27;
        v18 = bits1(0x28800000u);
        v0 = ld2(W + 1872); v0 = insd1(v0, v0);
        v2 = ld(b + 128);
        v1 = ld(m + 0); v3 = ld(m + 16);
        v4 = EXT(v3, v3, 4);
        v16 = EXT(v4, v4, 8);
        v5 = EXT(v2, v2, 4);
        v7 = ld(m + 96); v6 = ld(m + 112);
        v7 = mul(v7, v7);
        v16 = rev2(v16);
        v6 = mul(v6, v0);
        v4 = insd1(v4, v16);
        v16 = EXT(v5, v5, 8);
        v16 = rev2(v16);
        v6 = mul(v6, v6);
        v5 = insd1(v5, v16);
        v16 = faddp2(v6, v6);
        v6 = EXT(v6, v6, 8);
        v4 = mul(v2, v4);
        v4 = fms_(v4, v3, v5);
        v5 = add2(v6, v16);
        v6 = faddp2(v7, v7);
        v16 = zero;
        v7 = EXT(v7, v7, 8);
        v16 = INSS(v16, 0, v5, 0);
        v5 = add2(v7, v6);
        v6 = zero;
        v7 = mul(v3, v2);
        v6 = INSS(v6, 0, v5, 0);
        v5 = EXT(v4, v4, 4);
        v7 = faddp4(v7, v7);
        v5 = insd1(v5, v4);
        v5 = fms_(v5, v2, lane(v3, 3));
        v4 = rsqe4(c, v16);
        v5 = fma_(v5, v3, lane(v2, 3));
        v6 = add(v6, v18);
        v3 = faddp2(v7, v7);
        v17 = mul(v4, v4);
        v7 = v5;
        v18 = rsqe4(c, v6);
        v17 = rsqrts(v16, v17);
        v19 = mul(v18, v18);
        v2 = mul(v4, v17);
        v4 = rsqrts(v6, v19);
        v26 = cle0(v6);
        v17 = mul(v2, v2);
        v7 = INSS(v7, 3, v3, 0);
        v4 = mul(v18, v4);
        v18 = _mm_load_ss((const float *)(P(pp) + 28));
        const uint32_t w172 = (uint32_t)R16(b + 172) << 16;
        v17 = rsqrts(v16, v17);
        v19 = add(v7, v7);
        v7 = EXT(v7, v7, 8);
        v21 = CF(_mm_cvtsi32_si128((int)w172));
        v20 = mul(v4, v4);
        v18 = sub2(v21, v18);
        v22 = mul(v19, lane(v5, 0));
        v5 = mul(v19, lane(v5, 1));
        v3 = mul(v19, lane(v3, 0));
        v19 = EXT(v19, v19, 8);
        v21 = cle0(v16);
        v7 = mul2(v7, v19);
        v2 = mul(v17, v2);
        v19 = dup2(v5, 1);
        v23 = dup2(v3, 1);
        v5 = EXT(v5, v5, 8);
        v17 = dup2(v18, 0);
        v18 = rsqrts(v6, v20);
        v2 = bic(v2, v21);
        v20 = EXT(v22, v22, 8);
        v21 = add2(v19, v7);
        v7 = add2(v22, v7);
        v19 = add2(v22, v19);
        v22 = dup2(v22, 1);
        v25 = add2(v5, v3);
        v17 = Z2(amax(v17, v9));
        v2 = mul(v16, v2);
        v16 = EXT(v3, v3, 8);
        v24 = sub2(v20, v23);
        v3 = sub2(v5, v3);
        v27 = add2(v22, v16);
        v16 = sub2(v22, v16);
        v22 = set1(1.0f);
        v21 = sub2(v8, v21);
        v7 = sub2(v8, v7);
        v19 = sub2(v8, v19);
        v25 = INS0(v25, 1);
        v5 = zip1_2(v21, v27);
        v17 = insd1(v17, v17);
        v7 = zip1_2(v16, v7);
        v4 = mul(v18, v4);
        v18 = ld2(W + 1928);
        v24 = INS0(v24, 1);
        v4 = bic(v4, v26);
        v22 = amin(v2, v22);
        v18 = insd1(v18, v18);
        v19 = INS0(v19, 1);
        v7 = insd1(v7, v25);
        v17 = mul(v17, v22);
        v22 = ld(b + 32);
        v5 = insd1(v5, v24);
        v4 = mul(v6, v4);
        v6 = add2(v20, v23);
        v3 = zip1_2(v6, v3);
        v21 = mul(v18, v17);
        v6 = ld(b + 0); v16 = ld(b + 16);
        v17 = fma_(v17, v4, v0);
        v3 = insd1(v3, v19);
        v20 = mul(v7, lane(v16, 3));
        v7 = INSS(v7, 3, v16, 3);
        v19 = mul(v5, lane(v6, 3));
        v5 = INSS(v5, 3, v6, 3);
        v0 = mul(v18, v17);
        v4 = bits1(0x4722f8e0u), v18 = bits1(0x3f7fbe77u);
        v23 = mul(v3, lane(v22, 3));
        v19 = add(v19, v20);
        v3 = INSS(v3, 3, v22, 3);
        v17 = add(v21, v18);
        t0 = v5, t1 = v7;                              /* (stp q5, q7, [body]) */
        v0 = add(v0, v18);
        v2 = mul(v2, v4);
        v4 = add(v23, v19);
        I i0 = _mm_max_epi32(to_i(v0), _mm_setzero_si128());
        v1 = sub(v1, v4);
        v2 = add(v2, v18);
        I i4 = _mm_max_epi32(to_i(v17), _mm_setzero_si128());
        v1 = CF(_mm_insert_epi32(CI(v1), (int)R32(b + 60), 3));
        const I ffff = _mm_set1_epi32(0xffff);
        v2 = amin(v2, bits1(0x477fff00u));
        h76 = (uint16_t)_mm_cvtsi128_si32(_mm_min_epi32(i0, ffff));
        i0 = _mm_min_epi32(i4, ffff);
        h78 = (uint16_t)_mm_cvtsi128_si32(i0);
        t2 = v3, t3 = v1;                              /* (stp q3, q1, [body, #32]) */
        h74 = (uint16_t)_mm_cvtsi128_si32(to_u(v2));
        v0 = CF(i0);
    }
    if (!pp) {   /* 0x83e11874: no properties, nothing more */
        uint64_t w = h72;
        if (!rest) {
            st(b, t0), st(b + 16, t1), st(b + 32, t2), st(b + 48, t3);
            w = (uint64_t)h72 | (uint64_t)h74 << 16 | (uint64_t)h76 << 32 | (uint64_t)h78 << 48;
            MARK(body, 64);
        }
        memcpy(b + 72, &w, 8), MARK(body + 72, 8);
        return D_NONE;
    }
    const uint32_t axis = R32(W + 1376);
    if (UNLIKELY(axis > 2)) return D_AXIS;
    /* the first getAabb: the new transform (a stack copy) or, at rest, the body's own */
    if (!rest) { uint8_t *x = P(xf); st(x, t0), st(x + 16, t1), st(x + 32, t2), st(x + 48, t3); }
    b2_aabb(c, b, rest ? body : xf, box1, fr, v0, 0x83e118b8ull);
    F v1, v2, v3, v4, v5, v6, v7, v11, v12, v16, v17, v25;
    v1 = mul2(ld2(W + 1944), v10);
    v0 = Z2(_mm_load1_ps((const float *)(b + 60)));
    v3 = ld(m + 80);
    v12 = Z2(bits1(0x3f800347u));
    v17 = ld2(W + 1904);
    const uint32_t w24 = (uint32_t)R16(b + 172) << 16;
    v2 = sub2(v0, v1);
    v16 = Z2(amax(v2, v1));
    v2 = mul(v3, v3);
    v4 = dup2(v2, 2);
    v2 = faddp2(v2, v2);
    v4 = add2(v2, v4);
    v5 = rsqe2(c, v4);
    v2 = Z2(cle0(v4));
    const int angpos = _mm_comigt_ss(v4, zero);
    v6 = mul2(v5, v5);
    v6 = rsqs2(v4, v6);
    v5 = mul2(v5, v6);
    v2 = bic(v5, v2);
    v2 = mul2(v4, v2);
    v11 = mul2(v2, v12);
    if (angpos) {
        F s5 = _mm_load_ss((const float *)(P(pp) + 28));
        v2 = CF(_mm_cvtsi32_si128((int)w24));
        v2 = sub2(v2, s5);
        v5 = mul2(v17, v11);
        v2 = dup2(v2, 0);
        v5 = Z2(amin(v5, v8));
        v2 = Z2(amax(v2, v9));
        v2 = mul2(v2, v5);
        v16 = add2(v16, v2);
    }
    v2 = insd1(v17, v17);
    v25 = ld(m + 64);
    const uint32_t prop = R32(P(e->props + 48ull * b[105]) + 28);
    v5 = mul(v25, v2);
    const F lo1 = ld(P(box1)), hi1 = ld(P(box1) + 16);
    int fast = 0;
    if ((prop & 0x380) == 128) {   /* 0x83e11988: a ball round the middle of the way */
        F w0 = mul(v5, v5), w1 = dup2(w0, 2), w2, w3;
        w0 = faddp2(w0, w0);
        w0 = add2(w1, w0);
        w2 = rsqe2(c, w0);
        w1 = Z2(cle0(w0));
        w3 = mul2(w2, w2); w3 = rsqs2(w0, w3); w2 = mul2(w2, w3);
        w3 = mul2(w2, w2); w3 = rsqs2(w0, w3); w2 = mul2(w3, w2);
        w0 = mul2(w0, w2);
        w2 = mul(v5, set1(0.5f));
        w0 = mul2(w0, v10);
        w0 = bic(w0, w1);
        w0 = insd1(w0, w0);
        w1 = sub(w2, w0);
        w0 = add(w2, w0);
        w2 = insd1(v16, v16);
        w3 = sub(w1, w2);
        w2 = add(w2, w0);
        v6 = add(hi1, w2);
        v5 = add(lo1, w3);
    } else {
        int slow = 0;
        if (prop >> 17 & 1) {
            const F d6 = mul2(ld2(W + 1880), ld2(W + 1880));
            const F s6 = _mm_mul_ss(bits1(0x3c33abb1u), d6);
            slow = _mm_comigt_ss(v4, s6);
        }
        if (slow) {   /* 0x83e11a24: a fast-turning body: the box at the end of the step too */
            fast = 1;
            F w4 = mul2(v17, v10);
            const F s0 = Z2(amax(v0, v1));
            F w5, w6, w7, w16, w17, w18, w19, w20, w21, w22, w23, w24v;
            w4 = insd1(w4, w4);
            v3 = mul(v3, w4);
            v3 = INSS(v3, 3, set1(1.0f), 0);
            w4 = ld(m + 16);
            w5 = EXT(w4, w4, 4); w6 = EXT(v3, v3, 4); w7 = EXT(w5, w5, 8); w16 = EXT(w6, w6, 8);
            w7 = rev2(w7); w5 = insd1(w5, w7);
            w7 = rev2(w16); w6 = insd1(w6, w7);
            w6 = mul(w6, w4);
            w6 = fms_(w6, v3, w5);
            w5 = EXT(w6, w6, 4); w5 = insd1(w5, w6);
            w5 = fma_(w5, v3, lane(w4, 3));
            v3 = mul(v3, w4);
            w6 = EXT(v3, v3, 8);
            w5 = add(w4, w5);
            w4 = dup2(v3, 3);
            v3 = faddp2(v3, v3);
            v3 = add2(v3, w6);
            v3 = sub2(w4, v3);
            w5 = INSS(w5, 3, v3, 0);
            v3 = mul(w5, w5);
            v3 = faddp4(v3, v3);
            v3 = faddp2(v3, v3);
            w4 = rsqe2(c, v3);
            w6 = mul2(w4, w4); w6 = rsqs2(v3, w6); w4 = mul2(w4, w6);
            w6 = mul2(w4, w4); v3 = rsqs2(v3, w6); v3 = mul2(v3, w4);
            w4 = ld(b + 128);
            w6 = mul(w4, w4);
            v3 = insd1(v3, v3);
            w6 = faddp4(w6, w6);
            v3 = mul(v3, w5);
            w5 = faddp2(w6, w6);
            w6 = rsqe2(c, w5);
            w7 = mul2(w6, w6); w7 = rsqs2(w5, w7); w6 = mul2(w6, w7);
            w7 = mul2(w6, w6); w5 = rsqs2(w5, w7); w5 = mul2(w5, w6);
            w6 = EXT(v3, v3, 4);
            w16 = EXT(w6, w6, 8);
            w5 = insd1(w5, w5);
            w4 = mul(w4, w5);
            w5 = EXT(w4, w4, 4);
            w7 = EXT(w5, w5, 8);
            w7 = rev2(w7);
            w5 = insd1(w5, w7);
            w7 = rev2(w16);
            w6 = insd1(w6, w7);
            w6 = mul(w6, w4);
            w6 = fms_(w6, v3, w5);
            w5 = mul(v3, w4);
            w7 = EXT(w6, w6, 4);
            w5 = faddp4(w5, w5);
            w7 = insd1(w7, w6);
            w6 = ld(b + 44);
            w16 = faddp2(w5, w5);
            w5 = ld(b + 28);
            w7 = fms_(w7, w4, lane(v3, 3));
            w7 = fma_(w7, v3, lane(w4, 3));
            w4 = ld2(b + 12);
            v3 = ld(m + 0);
            v3 = fma_(v3, v25, v2);
            w17 = INSS(w7, 3, w16, 0);
            w18 = add(w17, w17);
            w17 = EXT(w17, w17, 8);
            w19 = mul(w18, lane(w7, 0));
            w21 = dup2(w19, 1);
            w7 = mul(w18, lane(w7, 1));
            w20 = dup2(w7, 1);
            w16 = mul(w18, lane(w16, 0));
            w18 = EXT(w18, w18, 8);
            w17 = mul2(w17, w18);
            w22 = EXT(w16, w16, 8);
            w24v = dup2(w19, 2);
            w7 = EXT(w7, w7, 8);
            w18 = add2(w20, w17);
            w23 = add2(w21, w22);
            w21 = sub2(w21, w22);
            w22 = dup2(w19, 0);
            w17 = add2(w19, w17);
            w18 = sub2(v8, w18);
            w17 = sub2(v8, w17);
            w18 = zip1_2(w18, w23);
            w23 = dup2(w16, 1);
            w17 = zip1_2(w21, w17);
            w24v = sub2(w24v, w23);
            w24v = INS0(w24v, 1);
            w18 = insd1(w18, w24v);
            w24v = EXT(w19, w19, 8);
            w19 = add2(w7, w16);
            w7 = sub2(w7, w16);
            w16 = add2(w22, w20);
            w19 = dup2(w19, 0);
            w16 = sub2(v8, w16);
            w19 = INS0(w19, 1);
            w4 = mul(w18, lane(w4, 0));
            w16 = INS0(w16, 1);
            w17 = insd1(w17, w19);
            w19 = add2(w24v, w23);
            w7 = zip1_2(w19, w7);
            w7 = insd1(w7, w16);
            w5 = mul(w17, lane(w5, 0));
            w4 = add(w4, w5);
            w6 = mul(w7, lane(w6, 0));
            w4 = add(w6, w4);
            const F w2 = sub(v3, w4);
            uint8_t *x = P(xf);
            st(x, w18), st(x + 16, w17), st(x + 32, w7), st(x + 48, w2);
            b2_aabb(c, b, xf, box2, fr, s0, 0x83e11c48ull);
            const F g = insd1(s0, s0), lo2 = ld(P(box2)), hi2 = ld(P(box2) + 16);
            v6 = add(g, amax(hi1, hi2));
            v5 = sub(amin(lo1, lo2), g);
        } else {      /* 0x83e11c80 */
            const F g = insd1(v16, v16);
            v6 = add(g, amax(add(v5, hi1), hi1));
            v5 = sub(amin(add(v5, lo1), lo1), g);
        }
    }
    /* 0x83e11ca4: the reach, the motion's 16-bit velocity, the keys */
    v2 = mul(v25, v25);
    v3 = faddp2(v2, v2);
    v2 = dup2(v2, 2);
    v7 = add2(v3, v2);
    v2 = rsqe2(c, v7);
    v3 = mul2(v2, v2);
    v3 = rsqs2(v7, v3);
    v2 = mul2(v2, v3);
    v3 = Z2(cle0(v7));
    v2 = mul2(v7, v2);
    v2 = mul2(v2, v12);
    v12 = bic(v2, v3);
    v3 = ld2(W + 1928);
    v2 = mul2(v12, v17);
    v4 = mul2(v16, v3);
    v2 = add2(v2, v16);
    v2 = mul2(v2, v3);
    const uint16_t r126 = sat_u16(_mm_cvtsi128_si32(to_i(v4))), r124 = sat_u16(_mm_cvtsi128_si32(to_i(v2)));
    uint32_t vel[4];
    _mm_storeu_ps((float *)vel, mul(v25, insd1(ld2(W + 1872), ld2(W + 1872))));
    const F off = ld(W + 1328), scale = ld(W + 1344), top = ld(W + 1472);
#define CELL(x) to_i(amin(top, amax(mul(add(x, off), scale), zero)))
    uint64_t k0 = bkey(CELL(v5), axis, 0), k1 = bkey(CELL(v6), axis, 1);
    const uint64_t o0 = R64(b + 80), o1 = R64(b + 88);
    const F extra = _mm_load_ss((const float *)(W + 1960));
    int change;
    if (!_mm_comigt_ss(extra, zero)) change = !(k0 == o0 && k1 == o1);
    else {
        F r = mul2(ld2(W + 1880), lane(extra, 0));
        r = mul2(r, r);
        F f = ld(m + 96);
        f = mul(f, f);
        f = add2(faddp2(f, f), dup2(f, 2));
        if (!_mm_comigt_ss(r, Z2(amax(f, v7)))) change = 1;
        else if (!(((o1 - k1) | (k0 - o0)) & B_OVER) && !(((B_BIG - k1) | (k0 + B_SMALL)) & B_OVER)) change = 0;
        else {
            const F x = lane(extra, 0);
            k0 = bkey(CELL(sub(v5, x)), axis, 0), k1 = bkey(CELL(add(v6, x)), axis, 1);
            change = 1;
        }
    }
    if (change) {   /* 0x83e12038: the guest's two calls; either one sends the body to the lifted code */
        const uint64_t r0 = bkey(CELL(lo1), axis, 0), r1 = bkey(CELL(hi1), axis, 1);
        if (((o1 - r1) | (r0 - o0)) & B_OVER) return D_1776;
        if (((k1 + B_SMALL) | (B_BIG - k0)) & B_OVER) return D_1504;
        h72 |= 0x10;
    }
#undef CELL
    /* 0x83e12238: the tail */
    F s0 = mul2(v11, dup2(bits1(w24), 0));
    s0 = add2(v12, s0);
    const uint16_t h174 = R16(b + 174);
    const F s1 = dup2(bits1((uint32_t)h174 << 16), 0);
    const uint8_t *T = P(e->t1824);
    F s3 = sub2(s0, s1);
    F s2 = mul2(s3, _mm_load1_ps((const float *)(T + 40)));
    s2 = add2(s1, s2);
    s0 = Z2(amax(s2, s0));
    const uint32_t s0b = (uint32_t)_mm_cvtsi128_si32(CI(s0));
    uint8_t b104 = b[104];
    const uint32_t bit = b104 & 1;
    const int gt = _mm_comigt_ss(s0, _mm_load_ss((const float *)(T + 28 + 4 * bit)));
    if (gt != (int)bit) h72 |= 0x40, b104 = (uint8_t)(gt ? b104 | 1 : b104 & 0xfe);
    /* every byte of this body, now */
    if (!rest) st(b, t0), st(b + 16, t1), st(b + 32, t2), st(b + 48, t3), MARK(body, 64);
    const uint64_t w72 = rest ? 0 : (uint64_t)h74 << 16 | (uint64_t)h76 << 32 | (uint64_t)h78 << 48;
    const uint16_t f72 = h72;
    memcpy(b + 72, &w72, 8), memcpy(b + 72, &f72, 2);
    if (change) memcpy(b + 80, &k0, 8), memcpy(b + 88, &k1, 8);
    MARK(body + 72, 24);
    b[104] = b104;
    memcpy(b + 124, &r124, 2), memcpy(b + 126, &r126, 2);
    const uint16_t n174 = (uint16_t)(s0b >> 16);
    memcpy(b + 174, &n174, 2);
    MARK(body + 104, 72);
    for (int i = 0; i < 3; i++) { const uint16_t h = (uint16_t)(vel[i] >> 16); memcpy(P(mo) + 48 + 2 * i, &h, 2); }
    MARK(mo + 48, 6);
    const uint64_t ent = R64(P(e->world) + 1216) + 32ull * (R32(b + 112) & 0xffffff);
    uint8_t *en = P(ent);
    memset(en, 0, 8), memset(en + 12, 0, 4), memset(en + 16, 0, 8);
    MARK(ent, 24);
    if (b2_dry) { ADD(b2_newkeys, (uint64_t)change); if (fast) ADD(b2_fast, 1); }
    return D_NONE;
}

/* the whole list; in check mode (b2_dry) a deferred body is skipped and marked in st[] */
static _Thread_local uint8_t *b2_st;
NK_KERNEL(b2_list) {
    const int32_t n = (int32_t)c->x[2];
    if (n < 1) return 1;
    const Ctx keep = *c;
    B2Env e;
    e.world = c->x[0], e.sp = c->x[31];
    const uint8_t *wd = P(e.world);
    e.W = R64(wd + 8), e.props = R64(wd + 16);
    const uint8_t *W = P(e.W);
    e.t1824 = R64(W + 1824), e.bodies = R64(W + 40), e.motions = R64(W + 384);
    const uint64_t ids = c->x[1];
    uint64_t rest = 0, moved = 0;
    for (int32_t i = 0; i < n; i++) {
        const uint32_t id = R32(P(ids) + 4ull * (uint32_t)i) & 0xffffff;
        const int d = b2_one(c, &e, id);
        if (d == D_NONE) {
            if (b2_dry) b2_st[i] = 0, (R16(P(e.bodies + 0xb0ull * id) + 72) & 0x400) ? moved++ : rest++;
            continue;
        }
        if (b2_dry) { ADD(b2_def[d], 1); b2_st[i] = (uint8_t)d; continue; }
        *c = keep;                                   /* this one body through the lifted code, then the next */
        c->x[1] = ids + 4ull * (uint32_t)i, c->x[2] = 1;
        b2_inside = 1;
        f_83e11420(c);
        b2_inside = 0;
    }
    *c = keep;
    if (b2_dry) ADD(b2_rest, rest), ADD(b2_moved, moved);
    return 1;
}

/* ---- count, check ---------------------------------------------------------------------------------------------- */
static __attribute__((noinline, cold)) int b2_count(Ctx *c) {
    const int32_t n = (int32_t)c->x[2];
    uint64_t t = __rdtsc();
    b2_inside = 1;
    f_83e11420(c);
    b2_inside = 0;
    t = __rdtsc() - t;
    ADD(b2_tl, t);
    b2_note_call(n > 0 ? (uint32_t)n : 0);
    b2_report();
    return 1;
}

enum { RG = 7 };   /* per body: +0 (64), +72 (24), +104 (1), +124 (4), +174 (2), motion +48 (6), the [world+1216] entry (24) */
static const uint32_t b2_len[RG] = {64, 24, 1, 4, 2, 6, 24}, b2_off[RG] = {0, 64, 88, 89, 93, 95, 101};
static const char *const b2_rname[RG] = {"transform +0", "flags/speeds/keys +72", "flag +104", "reach +124", "+174",
                                         "motion +48", "[world+1216] entry"};
static int b2_differ(const uint8_t *a, const uint8_t *b, uint32_t n) {   /* 0 equal, 1 NaN bits only, 2 different */
    if (!memcmp(a, b, n)) return 0;
    for (uint32_t i = 0; i < n; i += 4) {
        uint32_t x = 0, y = 0;
        memcpy(&x, a + i, n - i < 4 ? n - i : 4), memcpy(&y, b + i, n - i < 4 ? n - i : 4);
        if (x != y && !((x & 0x7fffffff) > 0x7f800000 && (y & 0x7fffffff) > 0x7f800000)) return 2;
    }
    return 1;
}
static __attribute__((noinline, cold)) int b2_check(Ctx *c) {
    const int32_t n = (int32_t)c->x[2];
    enum { MAXN = 4096, PER = 125 };
    static _Thread_local uint8_t *buf;
    static _Thread_local uint64_t *at;
    if (n < 1 || n > MAXN || (!buf && !(buf = malloc(2ull * MAXN * PER + MAXN))) || (!at && !(at = malloc(8ull * MAXN * RG)))) {
        if (n > MAXN) ADD(b2_big, 1);
        return b2_count(c);
    }
    const Ctx in = *c;
    const uint8_t *wd = P(c->x[0]), *W = P(R64(wd + 8));
    const uint64_t bodies = R64(W + 40), motions = R64(W + 384), ents = R64(wd + 1216);
    uint8_t *orig = buf, *nat = buf + (uint64_t)MAXN * PER;
    b2_st = buf + 2ull * MAXN * PER;
    for (int32_t i = 0; i < n; i++) {
        const uint64_t body = bodies + 0xb0ull * (R32(P(c->x[1]) + 4ull * (uint32_t)i) & 0xffffff);
        const uint8_t *b = P(body);
        uint64_t *a = at + (uint64_t)RG * i;
        a[0] = body, a[1] = body + 72, a[2] = body + 104, a[3] = body + 124, a[4] = body + 174;
        a[5] = motions + 128ull * R32(b + 64) + 48, a[6] = ents + 32ull * (R32(b + 112) & 0xffffff);
        for (int r = 0, o = 0; r < RG; o += b2_len[r++]) memcpy(orig + (uint64_t)PER * i + o, P(a[r]), b2_len[r]);
    }
    b2_dry = 1;
    uint64_t t = __rdtsc();
    const int ok = b2_list(c);
    t = __rdtsc() - t;
    b2_dry = 0;
    if (!ok) memset(b2_st, D_AXIS, (uint32_t)n);   /* (an FPCR the kernel does not take: nothing done, nothing compared) */
    ADD(b2_tn, t);
    for (int32_t i = 0; i < n; i++)
        for (int r = 0, o = 0; r < RG; o += b2_len[r++]) memcpy(nat + (uint64_t)PER * i + o, P(at[(uint64_t)RG * i + r]), b2_len[r]);
    for (int32_t i = n - 1; i >= 0; i--)
        for (int r = RG - 1; r >= 0; r--) memcpy(P(at[(uint64_t)RG * i + r]), orig + (uint64_t)PER * i + b2_off[r], b2_len[r]);
    *c = in;
    b2_inside = 1;
    t = __rdtsc();
    f_83e11420(c);
    t = __rdtsc() - t;
    b2_inside = 0;
    ADD(b2_tl, t);
    int worst = 0;
    uint64_t cmp = 0;
    for (int32_t i = 0; i < n; i++) {
        if (b2_st[i]) continue;
        cmp++;
        for (int r = 0, o = 0; r < RG; o += b2_len[r++]) {
            const uint8_t *nv = nat + (uint64_t)PER * i + o, *lv = P(at[(uint64_t)RG * i + r]);
            const int d = b2_differ(nv, lv, b2_len[r]);
            if (d == 2 && __atomic_load_n(&b2_bad, __ATOMIC_RELAXED) < 8)
                for (uint32_t k = 0, q = 0; k < b2_len[r] && q < 4; k++)
                    if (nv[k] != lv[k]) {
                        q++;
                        hos_log("native kernels: 83e11420 body %d of %d, %s +%u: native %02x lifted %02x (x0 %#llx x1 %#llx lr %#llx)",
                                i, n, b2_rname[r], k, nv[k], lv[k], (unsigned long long)in.x[0],
                                (unsigned long long)in.x[1], (unsigned long long)in.x[30]);
                    }
            worst = d > worst ? d : worst;
        }
    }
    ADD(b2_cmp, cmp);
    if (worst == 1) ADD(b2_nan, 1);
    if (worst == 2 && ADD(b2_bad, 1) < 8) hos_log("native kernels: 83e11420 DIFFERENT (x0 %#llx x1 %#llx x2 %#llx lr %#llx)",
                                                   (unsigned long long)in.x[0], (unsigned long long)in.x[1],
                                                   (unsigned long long)in.x[2], (unsigned long long)in.x[30]);
    b2_note_call((uint32_t)n);
    b2_report();
    return 1;
}

ENTRY_HOOK(0x83e11420) {
    uint8_t m = __atomic_load_n(&b2_mode, __ATOMIC_RELAXED);
    if (LIKELY(m == B2_OFF) || b2_inside) return 0;
    if (LIKELY(m == B2_ON)) return b2_list(c);
    if (m == B2_UNSET) { b2_parse(); return entry_0x83e11420(c); }
    return m == B2_CHECK ? b2_check(c) : b2_count(c);
}
#if defined(__clang__)
#pragma clang attribute pop
#endif
