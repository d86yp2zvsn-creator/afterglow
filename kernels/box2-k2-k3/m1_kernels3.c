/* m1_kernels3.c: HOS_NATIVE_KERNELS=...,k3[,count|,check] -- the skeleton's bone matrices, the hottest arithmetic left on
   MainThread after box2 and k2 (the location update, phase 52, which MainThread shares with the FD4 workers):
     81bc2a80  a second pose laid over a model's bones: the mapped bones are replaced, their children follow by new * old^-1
     841b2540  the bone holder takes a new pose: current, previous and skinning matrices
     81bc5fa0  the model's bounds out of its bones' boxes: the loop after its call of 841b2540. Its glue (allocations, virtual
               calls) stays lifted: bones 1 and up are merged here, at that call, and x21 -- the loop's count, kept across the
               call -- is set to 1, so the lifted loop adds bone 0 and ends. Minimum and maximum do not depend on the order
               without a NaN; with one nothing is changed and the lifted loop runs in full.
   Its own group and knob parsing: off unless "k3" is in the list. Needs nk_simd.h, and the two calls in hos_patches.c
   (hos_patches_k3.patch), which has the entry hooks of 841b2540 and 81bc5fa0 for the draw thread's gates: those run first.
   check: native first on saved memory, its output kept and the input put back, then the lifted body; result and every
   written byte compared, the lifted one stays. 81bc5fa0: every second call is cut short as with k3 on, and compared too. */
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
NK void mark_run(uint64_t a, uint64_t n) {
    for (; n > 4096; a += 4096, n -= 4096) MARK(a, 4096);
    if (n) MARK(a, n);
}

void f_81bc2a80(Ctx *A64_NOESC);
void f_841b2540(Ctx *A64_NOESC);
void f_81bc5fa0(Ctx *A64_NOESC);
extern int (*hos_k3_bones)(Ctx *), (*hos_k3_location)(Ctx *);   /* (hos_patches.c) */

enum { FPCR_FZ = 0x01000000, FPCR_OTHER = 0x06C8FF07, BONES_MAX = 1024 };
static _Thread_local int k3_inside;                /* bit k: in a lifted or check pass of kernel k */

/* ==== 3x4 matrices (three rows, 48 bytes; the fourth row is the guest's constant) ================================ */

typedef __m256 G;                                  /* two bones, or two rows, side by side */
NK G pair(F lo, F hi) { return _mm256_insertf128_ps(_mm256_castps128_ps256(lo), hi, 1); }
NK G both(F v) { return _mm256_broadcast_ps(&v); }
#define LANES(v, a, b, d, e) _mm256_permute_ps(v, _MM_SHUFFLE(e, d, b, a))
#define ODD(a, b) _mm256_blend_ps(a, b, 0xAA)      /* lanes 0 and 2 of a, 1 and 3 of b */

/* out = a * k : every row of a through k's three rows, its w added to the last lane */
NK void mul34(uint8_t *out, const uint8_t *a, const uint8_t *k) {
    const G r = _mm256_loadu_ps((const float *)a);
    const F r2 = ld(a + 32), k0 = ld(k), k1 = ld(k + 16), k2 = ld(k + 32), z = _mm_setzero_ps();
    G o = _mm256_fmadd_ps(both(k0), LANES(r, 0, 0, 0, 0), _mm256_blend_ps(_mm256_setzero_ps(), r, 0x88));
    o = _mm256_fmadd_ps(both(k1), LANES(r, 1, 1, 1, 1), o), o = _mm256_fmadd_ps(both(k2), LANES(r, 2, 2, 2, 2), o);
    const F o2 = fma_(fma_(fma_(_mm_blend_ps(z, r2, 8), k0, lane(r2, 0)), k1, lane(r2, 1)), k2, lane(r2, 2));
    _mm256_storeu_ps((float *)out, o), st(out + 32, o2);
}

typedef struct { G e, in[3], out[3], in3, out3; } Inv;   /* the fourth row and the cofactors' signs, out of the guest's memory */
NK void inv_init(Inv *v) {
    const F a = ld(P(R64(P(0x859e18b0ull)))), b = ld(P(R64(P(0x859e18b8ull)))), d = ld(P(R64(P(0x859e18c8ull))));
    const F m = ld(P(0x86b23b00ull));
    v->e = both(ld(P(R64(P(0x859dff78ull)))));
#define SIGN(x, y, i) ODD(both(lane(x, i)), both(lane(y, i)))
    v->in[0] = SIGN(a, b, 1), v->in[1] = SIGN(a, b, 2), v->in[2] = SIGN(a, b, 3), v->in3 = both(lane(a, 0));
    v->out[0] = SIGN(m, d, 1), v->out[1] = SIGN(m, d, 2), v->out[2] = SIGN(m, d, 3), v->out3 = both(lane(m, 0));
#undef SIGN
}
/* t * r^-1 for two bones at a time: cofactors of the 4x4 over its determinant, products and fused steps in the guest's order.
   Lane j of X Y Z W: the row its cofactor leaves out of the minors (r1 r0 e r2); the minors: of r2 and e, of r0 and r1 */
NK void div34x2(const Inv *v, const G r0, const G r1, const G r2, const G t0, const G t1, const G t2, G *o0, G *o1, G *o2) {
    const G a = _mm256_unpacklo_ps(r1, r0), b = _mm256_unpacklo_ps(v->e, r2), d = _mm256_unpackhi_ps(r1, r0), f = _mm256_unpackhi_ps(v->e, r2);
    const G X = _mm256_shuffle_ps(a, b, 0x44), Y = _mm256_shuffle_ps(a, b, 0xEE), Z = _mm256_shuffle_ps(d, f, 0x44), W = _mm256_shuffle_ps(d, f, 0xEE);
#define U_(q) LANES(q, 3, 3, 1, 1)
#define W_(q) LANES(q, 2, 2, 0, 0)
    const G xu = U_(X), yu = U_(Y), zu = U_(Z), wu = U_(W), xw_ = W_(X), yw_ = W_(Y), zw_ = W_(Z), ww_ = W_(W);
#undef U_
#undef W_
#define MINOR(pu, pw, qu, qw) _mm256_fnmadd_ps(qu, pw, _mm256_mul_ps(pu, qw))
    const G xy = MINOR(xu, xw_, yu, yw_), xz = MINOR(xu, xw_, zu, zw_), xw = MINOR(xu, xw_, wu, ww_);
    const G yz = MINOR(yu, yw_, zu, zw_), yw = MINOR(yu, yw_, wu, ww_), zw = MINOR(zu, zw_, wu, ww_);
#undef MINOR
#define COF(m1, v1, m2, v2, m3, v3, in_, out_) \
    _mm256_xor_ps(out_, _mm256_fmadd_ps(m3, _mm256_xor_ps(in_, v3), _mm256_fnmadd_ps(m2, v2, _mm256_mul_ps(m1, v1))))
    G c0 = COF(ODD(zw, yw), ODD(Y, Z), ODD(yw, yz), ODD(Z, W), ODD(yz, zw), ODD(W, Y), v->in[0], v->out[0]);
    G c1 = COF(ODD(xw, zw), ODD(Z, X), ODD(xz, xw), ODD(W, Z), ODD(zw, xz), ODD(X, W), v->in[1], v->out[1]);
    G c2 = COF(ODD(yw, xy), ODD(X, W), xw, Y, ODD(xy, yw), ODD(W, X), v->in[2], v->out[2]);
    const G c3 = COF(xy, Z, xz, Y, yz, X, v->in3, v->out3);          /* (lane 0: the determinant's fourth) */
#undef COF
    const G q = _mm256_mul_ps(_mm256_shuffle_ps(_mm256_unpacklo_ps(c0, c2), _mm256_unpacklo_ps(c1, c3), 0x44), LANES(r0, 0, 2, 1, 3));
    const G h = _mm256_hadd_ps(q, q), det = _mm256_add_ps(LANES(h, 0, 0, 0, 0), LANES(h, 1, 1, 1, 1));
    const G inv = _mm256_div_ps(_mm256_set1_ps(1.0f), det);
    c0 = _mm256_mul_ps(inv, c0), c1 = _mm256_mul_ps(inv, c1), c2 = _mm256_mul_ps(inv, c2);
#define ROW(t) _mm256_fmadd_ps(c2, LANES(t, 2, 2, 2, 2), _mm256_fmadd_ps(c1, LANES(t, 1, 1, 1, 1), \
                   _mm256_fmadd_ps(c0, LANES(t, 0, 0, 0, 0), _mm256_blend_ps(_mm256_setzero_ps(), t, 0x88))))
    *o0 = ROW(t0), *o1 = ROW(t1), *o2 = ROW(t2);
#undef ROW
}
NK void div34_two(const Inv *v, uint8_t *o, const uint8_t *t, const uint8_t *r) {   /* bones i and i + 1 */
    G a, b, d;
#define AT2(p, at) pair(ld((p) + (at)), ld((p) + 48 + (at)))
    div34x2(v, AT2(r, 0), AT2(r, 16), AT2(r, 32), AT2(t, 0), AT2(t, 16), AT2(t, 32), &a, &b, &d);
#undef AT2
    st(o, _mm256_castps256_ps128(a)), st(o + 16, _mm256_castps256_ps128(b)), st(o + 32, _mm256_castps256_ps128(d));
    st(o + 48, _mm256_extractf128_ps(a, 1)), st(o + 64, _mm256_extractf128_ps(b, 1)), st(o + 80, _mm256_extractf128_ps(d, 1));
}
NK void div34_one(const Inv *v, uint8_t *o, const uint8_t *t, const uint8_t *r) {
    G a, b, d;
    div34x2(v, both(ld(r)), both(ld(r + 16)), both(ld(r + 32)), both(ld(t)), both(ld(t + 16)), both(ld(t + 32)), &a, &b, &d);
    st(o, _mm256_castps256_ps128(a)), st(o + 16, _mm256_castps256_ps128(b)), st(o + 32, _mm256_castps256_ps128(d));
}

/* ==== f_81bc2a80(pose, bones, count, first) -> count, or 0 ======================================================= */

/* one bone's arithmetic, out of line so that flush-to-zero can be set round it and not round the guest's own calls */
static __attribute__((noinline)) void over_mapped(const Inv *v, uint8_t *delta, const uint8_t *now, const uint8_t *was) { div34_one(v, delta, now, was); }
static __attribute__((noinline)) void over_child(uint8_t *bone, const uint8_t *delta) {
    uint8_t t[48];
    mul34(t, delta, bone), memcpy(bone, t, 48);
}
#define FZ_ROUND(call) do { \
    if (fz) { const unsigned m_ = _mm_getcsr(); _mm_setcsr(m_ | 0x8040u); __asm__ volatile("" ::: "memory"); \
              call; __asm__ volatile("" ::: "memory"); _mm_setcsr(m_); } else { call; } } while (0)

static uint64_t k3_target[2][4];                   /* (check mode: who the two virtual calls reach) */
static int k3_over(Ctx *c) {
    if (c->fpcr & FPCR_OTHER) return 0;
    const int fz = (c->fpcr & FPCR_FZ) != 0;
    const uint64_t self = c->x[0], bones = c->x[1], sp = c->x[31], lr = c->x[30];
    const uint32_t want = (uint32_t)c->x[2], first = (uint32_t)c->x[3];
    const uint64_t pb = __atomic_load_n((const uint64_t *)P(self + 128), __ATOMIC_ACQUIRE), src = pb ? R64(P(pb)) : 0;
    const uint64_t pa = __atomic_load_n((const uint64_t *)P(self + 96), __ATOMIC_ACQUIRE);
    const uint64_t base = pa && src ? R64(P(pa)) : 0;
    if (!base || !want) { c->x[0] = 0; return 1; }
    const uint32_t n = R32(P(R64(P(self + 152))));
    if (n <= first) { c->x[0] = 0; return 1; }
    const uint32_t count = want < n - first ? want : n - first;
    if (n > BONES_MAX) return 0;
    uint64_t set[BONES_MAX / 64] = {0};            /* bones with a delta; the guest allocates this and the deltas */
    _Alignas(32) uint8_t delta[48ull * n];
    const uint64_t frame = sp - 624, tmp = frame + 400;   /* the guest's own frame: the fetched bone is written into it */
    c->x[31] = frame;
    uint64_t fn = R64(P(R64(P(base)) + 72));
    if (UNLIKELY(k3_inside)) k3_target[0][0] = fn;
    c->x[0] = base, c->x[1] = bones, c->x[2] = count, c->x[3] = first, c->x[30] = 0x81bc2ce4ull;
    A64_ICALL(c, fn);                              /* the pose under it, into bones */
    Inv v;
    inv_init(&v);
    for (uint32_t k = 0; k < count; k++) {
        const uint32_t i = first + k;
        const uint64_t map = R64(P(self + 152)), at = bones + 48ull * k;
        int32_t to = -1;
        if (R32(P(map)) > i) to = (int16_t)R16(P(R64(P(map + 8)) + 2ull * i));
        if (to >= 0) {                             /* a bone of the pose over it */
            set[i >> 6] |= 1ull << (i & 63);
            fn = R64(P(R64(P(src)) + 56));
            if (UNLIKELY(k3_inside)) k3_target[1][0] = fn;
            c->x[0] = src, c->x[1] = tmp, c->x[2] = (uint32_t)to, c->x[30] = 0x81bc2e34ull;
            A64_ICALL(c, fn);
            FZ_ROUND(over_mapped(&v, delta + 48ull * i, P(tmp), P(bones + 48ull * i)));
            memcpy(P(at), P(tmp), 48), MARK(at, 48);
        } else {                                   /* else its parent's change, if that had one */
            const int32_t up = (int16_t)R16(P(R64(P(R64(P(self + 160)) + 8)) + 64ull * i + 44));
            if (up < 0 || (uint32_t)up >= n || !(set[up >> 6] >> (up & 63) & 1)) continue;
            set[i >> 6] |= 1ull << (i & 63);
            memcpy(delta + 48ull * i, delta + 48ull * (uint32_t)up, 48);
            FZ_ROUND(over_child(P(at), delta + 48ull * i));
            MARK(at, 48);
        }
    }
    c->x[31] = sp, c->x[30] = lr, c->x[0] = count;
    return 1;
}

/* ==== f_841b2540(holder, pose, previous pose or 0) =============================================================== */
/* holder: +0x00 current, +0x10 previous, +0x20 its skinning, two slots each; +0x30 slot, +0x34 slots; +0x3d, +0x3e flags; +0x50 the skeleton */

NK int apart(uint64_t a, uint64_t b, uint64_t n) { return a + n <= b || b + n <= a; }
typedef struct { uint64_t to, prev, prev_skin, sk; int32_t n; uint32_t slot; int bind; } Holder;
NK int holder_plan(const Ctx *c, Holder *h) {      /* what the call will write; 0: not handled */
    const uint8_t *o = P(c->x[0]);
    uint32_t slot = R32(o + 48) + 1;
    const int32_t over = (int32_t)(slot - R32(o + 52));
    if ((int64_t)(int32_t)slot - (int32_t)R32(o + 52) != over) return 0;
    if (over >= 0) slot = (uint32_t)over;
    if (slot > 1) return 0;                        /* (two slots at most) */
    h->slot = slot;
    h->sk = R64(P(R64(o + 80)) + 16);
    h->n = (int32_t)R32(P(h->sk) + 28), h->bind = P(h->sk)[248] != 0;
    if (h->n < 1 || h->n > 8 * BONES_MAX) return 0;
    h->to = R64(o + 8 * slot);
    const int keep = R64(o + 32) != 0;
    h->prev = keep ? R64(o + 16 + 8 * slot) : 0, h->prev_skin = keep ? R64(o + 32 + 8 * slot) : 0;
    const uint64_t in = c->x[1], was = c->x[2], len = 48ull * (uint32_t)h->n, bind = h->bind ? R64(P(h->sk) + 872) : 0;
    const uint64_t w[3] = {h->to, h->prev, h->prev_skin}, r[3] = {in, h->bind ? was : 0, bind};
    if (!h->to || !in || (h->bind && !bind) || (keep && !h->prev_skin) || (keep && h->bind && !h->prev)) return 0;
    for (int i = 0; i < 3; i++) if (w[i]) {
        for (int j = 0; j < 3; j++) if (r[j] && !apart(w[i], r[j], len)) return 0;
        for (int j = 0; j < i; j++) if (w[j] && !apart(w[i], w[j], len)) return 0;
        if (!apart(w[i] & ~63ull, c->x[0] & ~63ull, len + 128)) return 0;
    }
    return 1;
}
NK_KERNEL(k3_holder) {
    Holder h;
    if (!holder_plan(c, &h)) return 0;
    const uint64_t H = c->x[0], in_ = c->x[1], was_ = c->x[2], len = 48ull * (uint32_t)h.n;
    uint8_t *o = P(H), *to = P(h.to);
    const uint8_t *in = P(in_), *bind = h.bind ? P(R64(P(h.sk) + 872)) : 0;
    memcpy(o + 48, &h.slot, 4), o[61] = 0;
    if (h.prev_skin) {
        uint8_t *skin = P(h.prev_skin);
        if (bind && was_) {                        /* the last pose's place: this pose through the inverse of the last */
            uint8_t *prev = P(h.prev);
            const uint8_t *was = P(was_);
            Inv v;
            inv_init(&v);
            uint64_t i = 0;
            for (; i + 96 <= len; i += 96) div34_two(&v, prev + i, in + i, was + i);
            if (i < len) div34_one(&v, prev + i, in + i, was + i);
            for (i = 0; i < len; i += 48) mul34(skin + i, was + i, bind + i);
            o[61] = 1;
        } else {
            if (bind) for (uint64_t i = 0; i < len; i += 48) mul34(P(h.prev) + i, in + i, bind + i);
            else if (h.prev) memcpy(P(h.prev), in, len);
            const uint8_t *one = P(R64(P(0x859dfe40ull)));
            const G lo = _mm256_loadu_ps((const float *)one);
            const F hi = ld(one + 32);
            for (uint64_t i = 0; i < len; i += 48) _mm256_storeu_ps((float *)(skin + i), lo), st(skin + i + 32, hi);
        }
        if (h.prev) mark_run(h.prev, len);
        mark_run(h.prev_skin, len);
    }
    if (bind) for (uint64_t i = 0; i < len; i += 48) mul34(to + i, in + i, bind + i);
    else memcpy(to, in, len);
    mark_run(h.to, len);
    if (o[62]) o[62]--;
    MARK(H + 48, 16);
    return 1;
}

/* ==== f_81bc5fa0: the bounds [model + 0xa0] out of the bones' boxes ============================================== */

typedef struct { int32_t n; const uint8_t *box, *bone; } Boxes;
NK G ordered(G v) { return _mm256_cmp_ps(v, v, _CMP_ORD_Q); }
NK G fmin2(G a, G b) { return _mm256_or_ps(_mm256_min_ps(a, b), _mm256_min_ps(b, a)); }    /* (-0 below +0; no NaN here) */
NK G fmax2(G a, G b) { return _mm256_and_ps(_mm256_max_ps(a, b), _mm256_max_ps(b, a)); }
NK G one_w(G v) { return _mm256_blend_ps(v, _mm256_set1_ps(1.0f), 0x88); }
/* bones i and j merged into lo, hi; lanes that are not a number are gathered in bad */
NK void box_two(const Boxes *b, uint32_t i, uint32_t j, const G e, G *lo, G *hi, G *bad) {
    const G zero = _mm256_setzero_ps();
    const uint8_t *p = b->box + 64ull * i, *q = b->box + 64ull * j, *s = b->bone + 48ull * i, *t = b->bone + 48ull * j;
    const G l = pair(ld(p), ld(q)), h = pair(ld(p + 16), ld(q + 16));
    G ok = _mm256_or_ps(_mm256_cmp_ps(h, l, _CMP_GE_OQ), _mm256_castsi256_ps(_mm256_setr_epi32(0, 0, 0, -1, 0, 0, 0, -1)));
    ok = _mm256_and_ps(ok, LANES(ok, 1, 0, 3, 2)), ok = _mm256_and_ps(ok, LANES(ok, 2, 3, 0, 1));   /* all three sides, or no box */
    const G d = _mm256_sub_ps(h, l);
    const G r0 = pair(ld(s), ld(t)), r1 = pair(ld(s + 16), ld(t + 16)), r2 = pair(ld(s + 32), ld(t + 32));
    const G a0 = _mm256_unpacklo_ps(r0, r2), a1 = _mm256_unpackhi_ps(r0, r2), a2 = _mm256_unpacklo_ps(r1, e), a3 = _mm256_unpackhi_ps(r1, e);
    const G c0 = _mm256_unpacklo_ps(a0, a2), c1 = _mm256_unpackhi_ps(a0, a2), c2 = _mm256_unpacklo_ps(a1, a3), c3 = _mm256_unpackhi_ps(a1, a3);
    G at = _mm256_mul_ps(c0, LANES(l, 0, 0, 0, 0));
    at = _mm256_fmadd_ps(c1, LANES(l, 1, 1, 1, 1), at), at = _mm256_fmadd_ps(c2, LANES(l, 2, 2, 2, 2), at);
    at = _mm256_fmadd_ps(c3, _mm256_set1_ps(1.0f), at);
    const G x = _mm256_mul_ps(c0, LANES(d, 0, 0, 0, 0)), y = _mm256_mul_ps(c1, LANES(d, 1, 1, 1, 1)), z = _mm256_mul_ps(c2, LANES(d, 2, 2, 2, 2));
#define NEG(v) _mm256_min_ps(zero, v)              /* FMINNM with 0: -0 stays */
#define POS(v) _mm256_andnot_ps(_mm256_cmp_ps(v, zero, _CMP_LT_OQ), v)
    const G neg = _mm256_add_ps(NEG(z), _mm256_add_ps(NEG(x), NEG(y))), pos = _mm256_add_ps(POS(z), _mm256_add_ps(POS(x), POS(y)));
#undef NEG
#undef POS
    const G a = _mm256_add_ps(at, neg), f = _mm256_add_ps(at, pos), w = one_w(at);
    /* x, y, z, at: any NaN shows in a or f */
    *bad = _mm256_or_ps(*bad, _mm256_and_ps(ok, _mm256_or_ps(_mm256_cmp_ps(a, f, _CMP_UNORD_Q), _mm256_cmp_ps(at, at, _CMP_UNORD_Q))));
    const G n0 = one_w(fmin2(w, a)), n1 = one_w(fmax2(w, f));
    *lo = _mm256_blendv_ps(*lo, one_w(fmin2(*lo, n0)), ok), *hi = _mm256_blendv_ps(*hi, one_w(fmax2(*hi, n1)), ok);
}
/* bones 1 to n - 1 (and 0 too, with all) merged into box (32 bytes); 0 and nothing written if any is not a number */
static __attribute__((noinline)) int box_merge_body(const Boxes *b, const uint8_t *from, uint8_t *to, int all) {
    const G e = both(ld(P(R64(P(0x859dff78ull)))));
    G lo = both(ld(from)), hi = both(ld(from + 16)), bad = _mm256_or_ps(_mm256_cmp_ps(lo, hi, _CMP_UNORD_Q), _mm256_setzero_ps());
    uint32_t i = 1;
    const uint32_t n = (uint32_t)b->n;
    for (; i + 2 <= n; i += 2) box_two(b, i, i + 1, e, &lo, &hi, &bad);
    if (i < n) box_two(b, i, i, e, &lo, &hi, &bad);
    if (all) box_two(b, 0, 0, e, &lo, &hi, &bad);
    if (_mm256_movemask_ps(bad) & 0x77) return 0;
    st(to, _mm256_castps256_ps128(_mm256_blend_ps(fmin2(lo, _mm256_permute2f128_ps(lo, lo, 1)), lo, 0x88)));
    st(to + 16, _mm256_castps256_ps128(_mm256_blend_ps(fmax2(hi, _mm256_permute2f128_ps(hi, hi, 1)), hi, 0x88)));
    return 1;
}
static int box_merge(const Ctx *c, const Boxes *b, const uint8_t *from, uint8_t *to, int all) {
    const int fz = (c->fpcr & FPCR_FZ) != 0;
    int r;
    if (c->fpcr & FPCR_OTHER) return 0;
    FZ_ROUND(r = box_merge_body(b, from, to, all));
    return r;
}
/* at f_841b2540's entry, when f_81bc5fa0 calls it: the loop that follows, if its count is where it should be */
NK int box_args(const Ctx *c, Boxes *b) {
    if (c->x[30] != 0x81bc61d8ull && c->x[30] != 0x81bc6274ull) return 0;
    const uint8_t *def = P(R64(P(c->x[0] - 0xc0 + 288)));
    b->n = (int16_t)R16(def), b->box = P(R64(def + 8)), b->bone = P(c->x[1]);
    return b->n >= 2 && c->x[21] == (uint64_t)b->n && R32(P(0x84c458dcull)) == 0xffffffffu;
}
NK int box_cut(Ctx *c, const Boxes *b) {
    const uint64_t at = c->x[0] - 0xc0 + 0xa0;
    if (!box_merge(c, b, P(at), P(at), 0)) return 0;
    MARK(at, 32);
    c->x[21] = 1;
    return 1;
}

/* ==== the knob, the hooks, count and check ======================================================================= */

enum { K3_OVER, K3_HOLDER, K3_BOX, K3_N };
enum { M_OFF, M_ON, M_COUNT, M_CHECK, M_UNSET };
static const char *const k3_name[K3_N] = {"81bc2a80", "841b2540", "81bc5fa0"};
static void (*const k3_lifted[2])(Ctx *A64_NOESC) = {f_81bc2a80, f_841b2540};
static int (*const k3_native[2])(Ctx *) = {k3_over, k3_holder};
static uint8_t k3_mode = M_UNSET;
/* (two counters each: all threads, MainThread) */
static struct { uint64_t calls[2], tl[2], nl[2], tn[2], nn[2], left, nan, bad, cmp, cut, bones; } k3_s[K3_N];
static uint64_t k3_t0, k3_f0;
static _Thread_local struct { int on, cut, have; uint64_t t; uint8_t box[32]; } k3_b;   /* the location update this thread is in (check) */
#define ADD(v, n) __atomic_fetch_add(&(v), (n), __ATOMIC_RELAXED)
NK void add2(uint64_t *v, uint64_t n, int on_main) { ADD(v[0], n); if (on_main) ADD(v[1], n); }

static __attribute__((noinline, cold)) void k3_parse(void) {
    const char *e = getenv("HOS_NATIVE_KERNELS");
    char s[160] = ",";
    if (e) snprintf(s, sizeof s, ",%s,", e);
    const int m = !strstr(s, ",k3,") ? M_OFF : strstr(s, ",check,") ? M_CHECK : strstr(s, ",count,") ? M_COUNT : M_ON;
    __atomic_store_n(&k3_mode, (uint8_t)m, __ATOMIC_RELAXED);
    if (m != M_OFF) hos_log("native kernels: k3 81bc2a80 841b2540 81bc5fa0 %s", m == M_CHECK ? "check" : m == M_COUNT ? "count" : "on");
}

/* every 600 frames: calls and ms a frame, MainThread's share, differences since the start. ms = the mean of the timed calls times
   the calls (81bc5fa0: lifted = from the bone writer's return to the function's end on full calls; native = the same stretch on the
   cut calls and the native loop) */
static void k3_report(void) {
    const uint64_t f = (uint64_t)hos_vi_presents(), t = __rdtsc();
    uint64_t f0 = __atomic_load_n(&k3_f0, __ATOMIC_RELAXED);
    if (f - f0 < 600 || !__atomic_compare_exchange_n(&k3_f0, &f0, f, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) return;
    static uint64_t q0;
    const uint64_t q = (uint64_t)hos_now_ns(), t0 = k3_t0;
    const double ghz = t0 && q > q0 ? (double)(t - t0) / (double)(q - q0) : 0, per = (double)(f - f0);
    k3_t0 = t, q0 = q;
#define TAKE(v) __atomic_exchange_n(&(v), 0, __ATOMIC_RELAXED)
#define SEEN(v) (unsigned long long)__atomic_load_n(&(v), __ATOMIC_RELAXED)
    for (int i = 0; i < K3_N; i++) {
        double n[2], l[2], a[2];
        for (int m = 0; m < 2; m++) {
            const double cl = (double)TAKE(k3_s[i].calls[m]), tl = (double)TAKE(k3_s[i].tl[m]), nl = (double)TAKE(k3_s[i].nl[m]);
            const double ta = (double)TAKE(k3_s[i].tn[m]), na = (double)TAKE(k3_s[i].nn[m]);
            n[m] = cl / per, l[m] = nl ? tl / nl * cl / ghz / 1e6 / per : 0, a[m] = na ? ta / na * cl / ghz / 1e6 / per : 0;
        }
        const double bones = (double)TAKE(k3_s[i].bones);
        if (n[0] == 0 || ghz == 0) continue;       /* (the first report only sets the clock) */
        hos_log("native kernels: %s %.1f calls a frame, lifted %.4f ms (%.0f ns a call), native %.4f ms, left to the "
                "lifted body %llu, NaN bits only %llu, DIFFERENT %llu", k3_name[i], n[0], l[0], l[0] * 1e6 / n[0], a[0],
                SEEN(k3_s[i].left), SEEN(k3_s[i].nan), SEEN(k3_s[i].bad));
        hos_log("native kernels: k3 %s MainThread %.1f calls a frame, lifted %.4f ms, native %.4f ms; %.1f bones a frame; since the "
                "start: compared %llu, of them cut short %llu", k3_name[i], n[1], l[1], a[1], bones / per, SEEN(k3_s[i].cmp), SEEN(k3_s[i].cut));
    }
    if (k3_target[0][0]) hos_log("native kernels: k3 81bc2a80's calls reach %#llx and %#llx", (unsigned long long)k3_target[0][0], (unsigned long long)k3_target[1][0]);
#undef TAKE
#undef SEEN
}

static int k3_main(void) {
    const char *tn = hos_thread_name(hos_self());
    return tn && strstr(tn, "Main") != 0;
}
static int k3_differ(const uint8_t *a, const uint8_t *b, uint64_t n) {   /* 0 equal, 1 NaN bits only, 2 different */
    if (!memcmp(a, b, n)) return 0;
    for (uint64_t i = 0; i < n; i += 4) {
        const uint32_t x = R32(a + i), y = R32(b + i);
        if (x != y && !((x & 0x7fffffff) > 0x7f800000 && (y & 0x7fffffff) > 0x7f800000)) return 2;
    }
    return 1;
}
static int k3_tell(int k, int region, const uint8_t *nat, const uint8_t *now, uint64_t n) {
    const int d = k3_differ(nat, now, n);
    if (!d || __atomic_load_n(&k3_s[k].bad, __ATOMIC_RELAXED) >= 8) return d;
    int told = 0;
    for (uint64_t j = 0; j < n && told < 8; j += 4) if (R32(nat + j) != R32(now + j))
        told++, hos_log("native kernels: %s region %d +%#llx: native %08x lifted %08x", k3_name[k], region, (unsigned long long)j, R32(nat + j), R32(now + j));
    return d;
}
static void k3_count(int k, int d, const Ctx *in) {
    ADD(k3_s[k].cmp, 1);
    if (d == 1) ADD(k3_s[k].nan, 1);
    if (d == 2 && ADD(k3_s[k].bad, 1) < 8)
        hos_log("native kernels: %s DIFFERENT (x0 %#llx x1 %#llx x2 %#llx x3 %#llx lr %#llx)", k3_name[k], (unsigned long long)in->x[0],
                (unsigned long long)in->x[1], (unsigned long long)in->x[2], (unsigned long long)in->x[3], (unsigned long long)in->x[30]);
}

typedef struct { uint64_t a, n; } K3Reg;
static int k3_regions(int k, const Ctx *c, K3Reg *r) {   /* what the function may write */
    int n = 0;
#define REG(p, l) (r[n].a = (p), r[n].n = (l), n++)
    if (k == K3_OVER) {                            /* (no more than the model's bones) */
        const uint32_t all = R32(P(R64(P(c->x[0] + 152)))), want = (uint32_t)c->x[2];
        if (all <= BONES_MAX) REG(c->x[1], 48ull * (want < all ? want : all)), ADD(k3_s[k].bones, all);
    } else {
        Holder h;
        if (holder_plan(c, &h)) {
            const uint64_t len = 48ull * (uint32_t)h.n;
            REG(c->x[0] + 48, 16), REG(h.to, len);
            if (h.prev) REG(h.prev, len);
            if (h.prev_skin) REG(h.prev_skin, len);
            ADD(k3_s[k].bones, (uint64_t)h.n);
        }
    }
#undef REG
    return n;
}

static __attribute__((noinline, cold)) int k3_slow(Ctx *c, int k) {   /* 81bc2a80 and 841b2540, count and check */
    const Ctx in = *c;
    const int on_main = k3_main();
    K3Reg r[4];
    uint64_t total = 0, t, res = 0;
    int nr = 0, done = 0;
    uint8_t *was = 0, *nat = 0;
    if (k3_mode == M_CHECK) {                      /* save, native, keep its output, put the input back */
        nr = k3_regions(k, c, r);
        for (int i = 0; i < nr; i++) total += r[i].n;
        was = malloc(2 * total + 1), nat = was + total;
        if (!nr || !was) ADD(k3_s[k].left, 1);
        else {
            for (uint64_t i = 0, o = 0; i < (uint64_t)nr; o += r[i++].n) memcpy(was + o, P(r[i].a), r[i].n);
            k3_inside |= 1 << k;
            t = __rdtsc();
            done = k3_native[k](c);
            t = __rdtsc() - t;
            k3_inside &= ~(1 << k);
            res = c->x[0];
            if (done) add2(k3_s[k].tn, t, on_main), add2(k3_s[k].nn, 1, on_main); else ADD(k3_s[k].left, 1);
            for (uint64_t i = 0, o = 0; i < (uint64_t)nr; o += r[i++].n) memcpy(nat + o, P(r[i].a), r[i].n), memcpy(P(r[i].a), was + o, r[i].n);
            *c = in;
        }
    }
    k3_inside |= 1 << k;
    t = __rdtsc();
    k3_lifted[k](c);
    t = __rdtsc() - t;
    k3_inside &= ~(1 << k);
    add2(k3_s[k].tl, t, on_main), add2(k3_s[k].nl, 1, on_main), add2(k3_s[k].calls, 1, on_main);
    if (done) {
        int d = k == K3_OVER && (uint32_t)res != (uint32_t)c->x[0] ? 2 : 0;
        for (uint64_t i = 0, o = 0; i < (uint64_t)nr; o += r[i++].n) { const int e = k3_tell(k, (int)i, nat + o, P(r[i].a), r[i].n); if (e > d) d = e; }
        k3_count(k, d, &in);
    }
    free(was);
    k3_report();
    return 1;
}

ENTRY_HOOK(0x81bc2a80) {
    if (UNLIKELY(k3_mode == M_UNSET)) k3_parse();
    if (LIKELY(k3_mode == M_ON)) return k3_over(c);
    return k3_mode == M_OFF || k3_inside & 1 << K3_OVER ? 0 : k3_slow(c, K3_OVER);
}
/* f_841b2540, after the draw thread's gate */
static int k3_bones(Ctx *c) {
    Boxes b;
    if (UNLIKELY(k3_mode == M_UNSET)) k3_parse();
    if (LIKELY(k3_mode == M_ON)) {
        if (box_args(c, &b)) box_cut(c, &b);
        return k3_holder(c);
    }
    if (k3_mode == M_OFF || k3_inside & 1 << K3_HOLDER) return 0;
    if (k3_b.on == 1 && box_args(c, &b)) {         /* (check: the loop's result ahead of it; count: the clock only) */
        k3_b.on = 2;
        if (k3_mode == M_CHECK) {
            const uint64_t t = __rdtsc();
            k3_b.have = box_merge(c, &b, P(c->x[0] - 0xc0 + 0xa0), k3_b.box, 1);
            k3_b.t = __rdtsc() - t;
            if (!k3_b.have) ADD(k3_s[K3_BOX].left, 1);
        }
        ADD(k3_s[K3_BOX].bones, (uint64_t)b.n);
        const int cut = k3_b.have && k3_b.cut && box_cut(c, &b);
        const int r = k3_slow(c, K3_HOLDER);       /* (it copies the registers: x21 as it is now) */
        k3_b.cut = cut;
        k3_b.t = cut ? __rdtsc() - k3_b.t : __rdtsc();   /* (cut: the native loop's time goes to the stretch) */
        return r;
    }
    return k3_slow(c, K3_HOLDER);
}
/* f_81bc5fa0, after the draw thread's gate: only count and check stand round it */
static int k3_location(Ctx *c) {
    if (UNLIKELY(k3_mode == M_UNSET)) k3_parse();
    if (LIKELY(k3_mode <= M_ON) || k3_inside & 1 << K3_BOX) return 0;
    static _Thread_local uint32_t turn;
    const Ctx in = *c;
    const int on_main = k3_main();
    k3_b.on = 1, k3_b.have = 0, k3_b.cut = turn++ & 1;
    k3_inside |= 1 << K3_BOX;
    f_81bc5fa0(c);
    const uint64_t t = __rdtsc() - k3_b.t;
    k3_inside &= ~(1 << K3_BOX);
    if (k3_b.on == 2) {
        add2(k3_s[K3_BOX].calls, 1, on_main);
        if (k3_b.cut) add2(k3_s[K3_BOX].tn, t, on_main), add2(k3_s[K3_BOX].nn, 1, on_main), ADD(k3_s[K3_BOX].cut, 1);
        else add2(k3_s[K3_BOX].tl, t, on_main), add2(k3_s[K3_BOX].nl, 1, on_main);
        if (k3_b.have) k3_count(K3_BOX, k3_tell(K3_BOX, k3_b.cut, k3_b.box, P(in.x[0] + 0xa0), 32), &in);
    }
    k3_b.on = 0;
    k3_report();
    return 1;
}
__attribute__((constructor)) static void k3_join(void) { hos_k3_bones = k3_bones, hos_k3_location = k3_location; }
#if defined(__clang__)
#pragma clang attribute pop
#endif
