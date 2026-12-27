/* m1_kernels2.c: HOS_NATIVE_KERNELS=...,k2[,count|,check] -- three more native bodies of closed guest functions:
     842da8d8  the point light's step (fade, flicker, its place through the inverse of its 4x4): the light job of the
               render step on MainThread (f_842c3660), the sibling of native_math.c's 842dcc18
     80fde788  a model's oriented box (half sizes, three axes, centre) out of its local box and its matrix: the job
               f_80efb4a0 on MainThread and the FD4 workers
     83e33dc0  the hull vertex nearest to a point: Havok workers and MainThread
   Its own group and its own knob parsing: off unless "k2" is in the list, so HOS_NATIVE_KERNELS=all and =all,box2 are
   unchanged (all,box2,k2 turns it on). A separate file on purpose: only the chunks of these three functions get a new
   hook key, and it drops into any build that has nk_simd.h. Nothing is written before a kernel knows it can finish the
   call; what it does not take (return 0) runs in the lifted body as before.
   check: native first on saved memory, its output kept and the input put back, then the lifted body; result and every
   written byte compared, the lifted one stays. */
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
#define ONE_BITS 0x3f800000u

void f_842da8d8(Ctx *A64_NOESC);
void f_80fde788(Ctx *A64_NOESC);
void f_83e33dc0(Ctx *A64_NOESC);
void f_842db700(Ctx *A64_NOESC);   /* flicker: 1 without one, else a draw from its random numbers */

static _Thread_local int k2_inside, k2_dry;   /* in a lifted body of these modes; in the native pass of a check */

/* ==== f_842da8d8(light; v0 = dt) ================================================================================= */

enum { L_FLICKER = 0x1f0 };                        /* the flicker's record in the light (+20, +24 its range, +44 its value) */
NK int light_steady(const uint8_t *s) { return !((R32(s + L_FLICKER + 20) | R32(s + L_FLICKER + 24)) & 0x7fffffffu); }
NK __m256 pair(F lo, F hi) { return _mm256_insertf128_ps(_mm256_castps128_ps256(lo), hi, 1); }
NK F pick(__m256 v, int a, int b, int d) {
    return _mm256_castps256_ps128(_mm256_permutevar8x32_ps(v, _mm256_setr_epi32(a, b, d, 7, 7, 7, 7, 7)));
}
NK_KERNEL(k2_light) {
    uint8_t *s = P(c->x[0]);
    const F zero = _mm_setzero_ps(), one = set1(1.0f), span = _mm_load_ss((const float *)(s + 0xec));
#define PUT(at, v) _mm_store_ss((float *)(s + (at)), v)
    if (!_mm_comieq_ss(span, zero)) {              /* the fade: up over span, or down */
        const F t = _mm_add_ss(_mm_load_ss((const float *)(s + 0xf0)), _mm_load_ss((const float *)&c->vreg[0][0]));
        F v = _mm_div_ss(t, span);
        PUT(0xf0, t), MARK(c->x[0] + 0xec, 12);
        if (_mm_comigt_ss(span, zero)) {
            PUT(0xf4, v);
            if (_mm_comige_ss(v, one)) PUT(0xf4, one), PUT(0xec, zero);
        } else {
            v = _mm_add_ss(v, one), PUT(0xf4, v);
            if (_mm_comile_ss(v, zero)) PUT(0xf4, zero), PUT(0xec, zero);
        }
    }
#undef PUT
    if (LIKELY(light_steady(s))) memcpy(s + L_FLICKER + 44, &(uint32_t){ONE_BITS}, 4), MARK(c->x[0] + L_FLICKER + 44, 4);
    else if (!k2_dry) {                            /* (a check leaves it to the lifted body: it draws random numbers) */
        const uint64_t x0 = c->x[0], lr = c->x[30];
        c->x[0] = x0 + L_FLICKER, c->x[30] = 0x842da964ull;
        f_842db700(c);
        c->x[0] = x0, c->x[30] = lr;
    }
    F cx = ld(s + 0x180), cy = ld(s + 0x190), cz = ld(s + 0x1a0), cw = ld(s + 0x1b0);
    _MM_TRANSPOSE4_PS(cx, cy, cz, cw);
    const __m256 x = pair(cx, zero), y = pair(cy, zero), z = pair(cz, zero), w = pair(cw, zero);
    /* 2x2 minors of rows 02 03 12 13 01 23 (lanes 0 to 5), lane 7 = 0: columns z w, columns x y */
#define PERM(v, a, b, d, e, f, g) _mm256_permutevar8x32_ps(v, _mm256_setr_epi32(a, b, d, e, f, g, 7, 7))
#define MINORS(p, q) _mm256_fnmadd_ps(PERM(q, 0, 0, 1, 1, 0, 2), PERM(p, 2, 3, 2, 3, 1, 3), _mm256_mul_ps(PERM(p, 0, 0, 1, 1, 0, 2), PERM(q, 2, 3, 2, 3, 1, 3)))
    const __m256 m = MINORS(z, w), n = MINORS(x, y), neg = _mm256_set1_ps(-0.0f);
    const __m256 nn = _mm256_xor_ps(n, neg), mn = _mm256_xor_ps(m, neg);
#undef MINORS
#define COF(p, a0, a1, a2, u, b0, b1, b2, v, d0, d1, d2, e0, e1, e2, k, g0, g1, g2) \
    fma_(fms_(mul(pick(p, a0, a1, a2), pick(u, b0, b1, b2)), pick(v, d0, d1, d2), pick(p, e0, e1, e2)), k, pick(p, g0, g1, g2))
#define MIX(v, a, u, b, t, d) _mm_blend_ps(_mm_blend_ps(pick(v, a, a, a), pick(u, b, b, b), 2), pick(t, d, d, d), 4)
    const F a = COF(y, 1, 0, 2, m, 5, 3, 1, m, 3, 1, 0, 2, 1, 3, MIX(m, 2, m, 4, mn, 5), 3, 3, 0);
    const F b = COF(x, 2, 1, 0, m, 3, 1, 5, m, 2, 4, 1, 3, 3, 2, MIX(mn, 5, mn, 3, m, 0), 1, 0, 3);
    const F d = COF(w, 1, 0, 2, n, 5, 3, 1, n, 3, 1, 0, 2, 1, 3, MIX(n, 2, n, 4, nn, 5), 3, 3, 0);
    const F e = COF(z, 2, 1, 0, n, 3, 1, 5, n, 2, 4, 1, 3, 3, 2, MIX(nn, 5, nn, 3, n, 0), 1, 0, 3);
#undef COF
#undef MIX
#undef PERM
    const F m1 = _mm256_castps256_ps128(m), m2 = _mm256_extractf128_ps(m, 1);
    F t41 = _mm_mul_ss(lane(cy, 1), m1);           /* the fourth cofactor of the determinant */
    t41 = _mm_fnmadd_ss(m2, lane(cy, 2), t41), t41 = _mm_fnmadd_ss(lane(m1, 2), cy, t41);
    const F p0 = mul(_mm_movelh_ps(a, t41), SW(cx, 0, 2, 3, 3)), p1 = _mm_mul_ss(lane(a, 2), lane(cx, 1));   /* x0*a0 x2*a1 x3*t41 . */
    const F det = _mm_add_ss(_mm_add_ss(p0, lane(p0, 1)), _mm_add_ss(p1, lane(p0, 2))), inv = lane(_mm_div_ss(one, det), 0);
    const uint8_t *eye = P(R64(P(R64(P(0x859e1d50ull)))) + 0xdd00);
    const F wv = _mm_load1_ps((const float *)(P(R64(P(0x859dff78ull))) + 0xc));
    const F g = _mm_movelh_ps(_mm_castsi128_ps(_mm_loadl_epi64((const __m128i *)eye)), _mm_load_ss((const float *)(eye + 8)));
    const F q = add(ld(s + 0x1d0), g);             /* the light's place, the eye's offset added */
    const F r = fma_(fma_(fma_(mul(mul(inv, a), lane(q, 0)), mul(inv, b), lane(q, 1)), mul(inv, d), lane(q, 2)), mul(inv, e), wv);
    _mm256_storeu_ps((float *)(s + 0x10), pair(ins3(r, wv), zero));
    MARK(c->x[0] + 0x10, 32);
    return 1;
}

/* ==== f_80fde788(model, out) -> 1 with the box in out (80 bytes), 0 without one ================================== */

NK F w1(F v) { return _mm_blend_ps(v, set1(1.0f), 8); }
NK int box_ok(F lo, F hi) { return (_mm_movemask_ps(_mm_cmpge_ps(hi, lo)) & 7) == 7; }   /* (the guest's mask always passes w) */
NK_KERNEL(k2_box) {
    const uint8_t *o = P(c->x[0]);
    uint8_t *out = P(c->x[1]);
    const uint8_t *def = P(R64(o + 16));
    const uint64_t kind = R64(def + 32), body = R64(o + 64);
    const F one = set1(1.0f), half = set1(0.5f);
    F lo, hi;
    if (kind && P(kind)[13] != 1 && R64(o + 960) && body) {   /* a box of its own, already in the world's axes */
        const uint8_t *b = P(R64(P(body) + 16));
        const uint64_t own = R64(b + 328), at = own ? own + 96 : R64(b + 320) + 160;
        lo = w1(ld(P(at))), hi = w1(ld(P(at) + 16));
        if (box_ok(lo, hi)) {
            const F ax = ld(P(R64(P(0x859dff70ull)))), ay = ld(P(R64(P(0x859dff90ull)))), az = ld(P(R64(P(0x859dff68ull))));
            st(out, mul(sub(hi, lo), half)), st(out + 16, ax), st(out + 32, ay), st(out + 48, az);
            st(out + 64, w1(mul(add(lo, hi), half)));
            MARK(c->x[1], 80);
            c->x[0] = 1;
            return 1;
        }
    }
    uint64_t r = R64(P(R64(o + 56)) + 168);
    if (r && P(r)[128] == 4) {                     /* the loaded model's box */
        const int32_t lod = (int32_t)((uint32_t)R16(o + 295) << 21) >> 29;   /* (3 bits, signed) */
        r = lod < 0 ? 0 : R64(P(r) + 136);
        if (r) r = R64(P(r) + 8ull * (uint32_t)lod + 144);
        if (r) r = R64(P(r) + 112);
    } else r = 0;
    if (UNLIKELY(!r)) {                            /* none: the table's box by the model's number */
        const uint64_t tab = R64(P(R64(P(0x859dff40ull))));
        if (!tab) return 0;
        const uint32_t id = R32(def + 24), million = id / 1000000u, sort = id / 10000000u % 10u;
        uint64_t list = 0;
        if (id != 0xffffffffu && million % 10u == 0) list = sort == 2 ? R64(P(tab) + 160) : sort == 1 ? R64(P(tab) + 152) : 0;
        if (list && R64(P(list) + 136)) return 0;  /* (its look-up allocates: the lifted body) */
        c->x[0] = 0;
        return 1;
    }
    const uint8_t *b = P(R64(P(r) + 16));
    lo = w1(ld(b + 896)), hi = w1(ld(b + 912));
    if (!box_ok(lo, hi)) { c->x[0] = 0; return 1; }
    const F m0 = ld(o + 224), m1 = ld(o + 240), m2 = ld(o + 256), m3 = ld(o + 272);
    F xx = mul(m0, m0), yy = mul(m1, m1), zz = mul(m2, m2), ww = _mm_setzero_ps();
    _MM_TRANSPOSE4_PS(xx, yy, zz, ww);             /* the rows' three squared lengths side by side (lane 3: 1) */
    const F s = w1(add(zz, add(xx, yy)));
    F e = rsqrte4(c, s);
    e = mul(e, rsqrts(mul(s, e), e)), e = mul(e, rsqrts(mul(s, e), e));
    const F len = _mm_andnot_ps(_mm_cmpeq_ps(s, _mm_setzero_ps()), mul(s, e)), inv = _mm_div_ps(one, len);
    const F mid = mul(add(hi, lo), half), at = w1(mid);
    const F pos = fma_(fma_(fma_(mul(m0, lane(at, 0)), m1, lane(at, 1)), m2, lane(at, 2)), m3, one);
    st(out, mul(sub(hi, mid), SW(len, 0, 1, 2, 2)));
    st(out + 16, mul(m0, lane(inv, 0))), st(out + 32, mul(m1, lane(inv, 1))), st(out + 48, mul(m2, lane(inv, 2)));
    st(out + 64, pos);
    MARK(c->x[1], 80);
    c->x[0] = 1;
    return 1;
}

/* ==== f_83e33dc0(hull, point) -> the number of the nearest vertex ================================================ */

NK F fmin_nan(F a, F b) { return _mm_or_ps(_mm_min_ps(a, b), _mm_min_ps(b, a)); }   /* FMIN: a NaN stays */
NK __m256 sq2(const uint8_t *v, F p) {             /* the vertices at v and v + 64, less p, squared */
    const __m256 d = _mm256_sub_ps(pair(ld(v), ld(v + 64)), pair(p, p));
    return _mm256_mul_ps(d, d);
}
NK __m256 dist8(const uint8_t *v, F p) {           /* (x + y) + z of eight vertices, four a half */
    const __m256 a = sq2(v, p), b = sq2(v + 16, p), d = sq2(v + 32, p), e = sq2(v + 48, p);
    const __m256 t = _mm256_unpacklo_ps(a, b), u = _mm256_unpacklo_ps(d, e);
    const __m256 z = _mm256_shuffle_ps(_mm256_unpackhi_ps(a, b), _mm256_unpackhi_ps(d, e), _MM_SHUFFLE(1, 0, 1, 0));
    const __m256 x = _mm256_shuffle_ps(t, u, _MM_SHUFFLE(1, 0, 1, 0)), y = _mm256_shuffle_ps(t, u, _MM_SHUFFLE(3, 2, 3, 2));
    return _mm256_add_ps(_mm256_add_ps(x, y), z);
}
NK F dist4(const uint8_t *v, F p) {
    F a = sub(ld(v), p), b = sub(ld(v + 16), p), d = sub(ld(v + 32), p), e = sub(ld(v + 48), p);
    a = mul(a, a), b = mul(b, b), d = mul(d, d), e = mul(e, e);
    _MM_TRANSPOSE4_PS(a, b, d, e);
    return add(add(a, b), d);
}
NK_KERNEL(k2_near) {
    const uint8_t *h = P(c->x[0]), *v = h + 176;
    const F p = ld(P(c->x[1]));
    const int32_t n = (int32_t)R32(h + 28);
    const uint32_t groups = n < 5 ? 1 : ((uint32_t)n + 3) / 4;   /* (always whole groups of four) */
    __m128i at = _mm_setr_epi32(0, 1, 2, 3), now = at;
    const __m128i four = _mm_set1_epi32(4);
    F best;
    uint32_t i;
    /* a later vertex wins a tie, lane by lane, as the guest's */
#define NEXT(d_) do { const F d = (d_), far_ = _mm_cmpgt_ps(d, best); now = _mm_add_epi32(now, four); \
        best = fmin_nan(best, d), at = _mm_blendv_epi8(now, at, _mm_castps_si128(far_)); } while (0)
    if (groups > 1) {
        const __m256 d8 = dist8(v, p);
        best = _mm256_castps256_ps128(d8), i = 2;
        NEXT(_mm256_extractf128_ps(d8, 1));
    } else best = dist4(v, p), i = 1;
    for (; i + 2 <= groups; i += 2) {
        const __m256 d8 = dist8(v + 64ull * i, p);
        NEXT(_mm256_castps256_ps128(d8));
        NEXT(_mm256_extractf128_ps(d8, 1));
    }
    if (i < groups) NEXT(dist4(v + 64ull * i, p));
#undef NEXT
    const F a = fneg_(best), b = SW(a, 1, 0, 3, 2);
    const __m128i w = _mm_blendv_epi8(_mm_shuffle_epi32(at, _MM_SHUFFLE(2, 3, 0, 1)), at, _mm_castps_si128(_mm_cmpge_ps(a, b)));
    /* FMAX of the two: a NaN stays */
    const F t = _mm_blendv_ps(_mm_and_ps(_mm_max_ps(a, b), _mm_max_ps(b, a)), add(a, b), _mm_cmpunord_ps(a, b));
    c->x[0] = (uint32_t)(_mm_comige_ss(t, _mm_movehl_ps(t, t)) ? _mm_cvtsi128_si32(w) : _mm_extract_epi32(w, 2));
    return 1;
}

/* ==== the knob, the hooks, count and check ======================================================================= */

enum { K2_LIGHT, K2_BOX, K2_NEAR, K2_N };
enum { M_OFF, M_ON, M_COUNT, M_CHECK, M_UNSET };
static const struct { const char *name; void (*lifted)(Ctx *A64_NOESC); int (*native)(Ctx *); int ret; } k2_k[K2_N] = {
    {"842da8d8", f_842da8d8, k2_light, 0}, {"80fde788", f_80fde788, k2_box, 1}, {"83e33dc0", f_83e33dc0, k2_near, 1}};
static uint8_t k2_mode = M_UNSET;
static struct { uint64_t calls, main, left, tl, tn, tl_main, tn_main, nan, bad, cmp, skip; } k2_s[K2_N];
static uint64_t k2_t0, k2_f0;
#define ADD(v, n) __atomic_fetch_add(&(v), (n), __ATOMIC_RELAXED)

static __attribute__((noinline, cold)) void k2_parse(void) {
    const char *e = getenv("HOS_NATIVE_KERNELS");
    char s[160] = ",";
    if (e) snprintf(s, sizeof s, ",%s,", e);
    const int m = !strstr(s, ",k2,") ? M_OFF : strstr(s, ",check,") ? M_CHECK : strstr(s, ",count,") ? M_COUNT : M_ON;
    __atomic_store_n(&k2_mode, (uint8_t)m, __ATOMIC_RELAXED);
    if (m != M_OFF) hos_log("native kernels: k2 842da8d8 80fde788 83e33dc0 %s", m == M_CHECK ? "check" : m == M_COUNT ? "count" : "on");
}

/* every 600 frames: calls and ms a frame, MainThread's share, differences since the start */
static void k2_report(void) {
    const uint64_t f = (uint64_t)hos_vi_presents(), t = __rdtsc();
    uint64_t f0 = __atomic_load_n(&k2_f0, __ATOMIC_RELAXED);
    if (f - f0 < 600 || !__atomic_compare_exchange_n(&k2_f0, &f0, f, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) return;
    static uint64_t q0;
    const uint64_t q = (uint64_t)hos_now_ns(), t0 = k2_t0;
    const double ghz = t0 && q > q0 ? (double)(t - t0) / (double)(q - q0) : 0, per = (double)(f - f0);
    k2_t0 = t, q0 = q;
#define TAKE(v) __atomic_exchange_n(&(v), 0, __ATOMIC_RELAXED)
#define SEEN(v) (unsigned long long)__atomic_load_n(&(v), __ATOMIC_RELAXED)
    for (int i = 0; i < K2_N; i++) {
        const uint64_t n = TAKE(k2_s[i].calls), mn = TAKE(k2_s[i].main), tl = TAKE(k2_s[i].tl), tn = TAKE(k2_s[i].tn);
        const uint64_t tlm = TAKE(k2_s[i].tl_main), tnm = TAKE(k2_s[i].tn_main);
        if (!n || ghz == 0) continue;              /* (the first report only sets the clock) */
        hos_log("native kernels: %s %.1f calls a frame, lifted %.4f ms (%.0f ns a call), native %.4f ms, left to the "
                "lifted body %llu, NaN bits only %llu, DIFFERENT %llu", k2_k[i].name, n / per, tl / ghz / 1e6 / per,
                tl / ghz / n, tn / ghz / 1e6 / per, SEEN(k2_s[i].left), SEEN(k2_s[i].nan), SEEN(k2_s[i].bad));
        hos_log("native kernels: k2 %s MainThread %.1f calls a frame, lifted %.4f ms, native %.4f ms; since the start: compared "
                "%llu, flicker left out %llu", k2_k[i].name, mn / per, tlm / ghz / 1e6 / per, tnm / ghz / 1e6 / per,
                SEEN(k2_s[i].cmp), SEEN(k2_s[i].skip));
    }
#undef TAKE
#undef SEEN
}

typedef struct { uint64_t a; uint32_t n; } K2Reg;
static int k2_regions(int k, const Ctx *c, K2Reg *r) {   /* what the function may write */
    int n = 0;
#define REG(p, l) (r[n].a = (p), r[n].n = (uint32_t)(l), n++)
    if (k == K2_LIGHT) {
        REG(c->x[0] + 0x10, 32), REG(c->x[0] + 0xec, 12);
        if (light_steady(P(c->x[0]))) REG(c->x[0] + L_FLICKER + 44, 4);
    } else if (k == K2_BOX) REG(c->x[1], 80);
#undef REG
    return n;
}
static int k2_differ(const uint8_t *a, const uint8_t *b, uint32_t n) {   /* 0 equal, 1 NaN bits only, 2 different */
    if (!memcmp(a, b, n)) return 0;
    for (uint32_t i = 0; i < n; i += 4) {
        const uint32_t x = R32(a + i), y = R32(b + i);
        if (x != y && !((x & 0x7fffffff) > 0x7f800000 && (y & 0x7fffffff) > 0x7f800000)) return 2;
    }
    return 1;
}

static __attribute__((noinline, cold)) int k2_slow(Ctx *c, int k) {
    if (k2_mode == M_UNSET) k2_parse();
    if (k2_mode == M_OFF) return 0;
    if (k2_mode == M_ON) return k2_k[k].native(c);
    const Ctx in = *c;
    const char *tn = hos_thread_name(hos_self());
    const int on_main = tn && strstr(tn, "Main");
    uint8_t was[128], nat[128];
    K2Reg r[4];
    int nr = 0, done = 0;
    uint64_t t, res = 0;
    if (k2_mode == M_CHECK) {                      /* save, native, keep its output, put the input back */
        nr = k2_regions(k, c, r);
        for (int i = 0, o = 0; i < nr; o += r[i++].n) memcpy(was + o, P(r[i].a), r[i].n);
        if (k == K2_LIGHT && nr == 2) ADD(k2_s[k].skip, 1);
        k2_dry = 1;
        t = __rdtsc();
        done = k2_k[k].native(c);
        t = __rdtsc() - t;
        k2_dry = 0;
        res = c->x[0];
        if (done) { ADD(k2_s[k].tn, t); if (on_main) ADD(k2_s[k].tn_main, t); }
        else ADD(k2_s[k].left, 1);
        for (int i = 0, o = 0; i < nr; o += r[i++].n) memcpy(nat + o, P(r[i].a), r[i].n), memcpy(P(r[i].a), was + o, r[i].n);
        *c = in;
    }
    k2_inside = 1;
    t = __rdtsc();
    k2_k[k].lifted(c);
    t = __rdtsc() - t;
    k2_inside = 0;
    ADD(k2_s[k].tl, t), ADD(k2_s[k].calls, 1);
    if (on_main) ADD(k2_s[k].tl_main, t), ADD(k2_s[k].main, 1);
    if (done) {
        int d = k2_k[k].ret && (uint32_t)res != (uint32_t)c->x[0] ? 2 : 0;
        const int told = __atomic_load_n(&k2_s[k].bad, __ATOMIC_RELAXED) >= 8;
        if (d && !told) hos_log("native kernels: %s result: native %#x lifted %#x", k2_k[k].name, (uint32_t)res, (uint32_t)c->x[0]);
        for (int i = 0, o = 0; i < nr; o += r[i++].n) {
            const int e = k2_differ(nat + o, P(r[i].a), r[i].n);
            if (e > d) d = e;
            if (e && !told) for (uint32_t j = 0; j < r[i].n; j += 4) if (R32(nat + o + j) != R32(P(r[i].a) + j))
                hos_log("native kernels: %s region %d +%#x: native %08x lifted %08x", k2_k[k].name, i, j, R32(nat + o + j), R32(P(r[i].a) + j));
        }
        ADD(k2_s[k].cmp, 1);
        if (d == 1) ADD(k2_s[k].nan, 1);
        if (d == 2 && ADD(k2_s[k].bad, 1) < 8)
            hos_log("native kernels: %s DIFFERENT (x0 %#llx x1 %#llx lr %#llx)", k2_k[k].name, (unsigned long long)in.x[0],
                    (unsigned long long)in.x[1], (unsigned long long)in.x[30]);
    }
    k2_report();
    return 1;
}
#define K2_GO(k, fn) do { \
    const uint8_t m = __atomic_load_n(&k2_mode, __ATOMIC_RELAXED); \
    if (LIKELY(m == M_ON)) return fn(c); \
    return m == M_OFF || k2_inside ? 0 : k2_slow(c, k); } while (0)

ENTRY_HOOK(0x842da8d8) { K2_GO(K2_LIGHT, k2_light); }
ENTRY_HOOK(0x80fde788) { K2_GO(K2_BOX, k2_box); }
ENTRY_HOOK(0x83e33dc0) { K2_GO(K2_NEAR, k2_near); }
#if defined(__clang__)
#pragma clang attribute pop
#endif
