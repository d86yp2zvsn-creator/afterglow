/* HOS_NATIVE_KERNELS=<groups>: native bodies of small closed guest functions (game-specific: outside the repo, built in
   through AFTERGLOW_EXTRA_HOST_DIR). Off by default. Groups: cull math color scan ragdoll (batch1), frame
   physics pose (batch2), curve bend euler (batch3), or all. With "check" the
   lifted body runs too, memory and result are compared, both are timed and the lifted result is kept; "count" counts
   calls. This file compiles for AVX2 and FMA whatever the host flags are, as the game's chunks do. */
#if defined(__clang__)
#pragma clang attribute push(__attribute__((target("avx2,fma"))), apply_to = function)
#endif
#include "nk_simd.h"
#include "hos.h"
#include <stdio.h>
#include <stdlib.h>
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
/* the write marks of a run of guest memory, page by page (A64_MARK marks the first and the last page of its range) */
NK void mark_run(uint64_t a, uint64_t n) {
    for (; n > 4096; a += 4096, n -= 4096) MARK(a, 4096);
    if (n) MARK(a, n);
}
#define ROW(e0, e1, e2, e3) _mm_movelh_ps(_mm_unpacklo_ps(e0, e1), _mm_unpacklo_ps(e2, e3))

/* ==== math ====================================================================================================== */

/* f_83932384(m): 1 when the 3x3 rows are an orthonormal right-handed basis to 1e-5 */
NK_KERNEL(k_83932384) {
    const uint8_t *m = P(c->x[0]);
    const F x = ld(m), y = ld(m + 16), z = ld(m + 32), one = set1(1.0f), eps = bits1(0x3727c5acu);
    F a = mul(x, x), b = mul(y, y), d = mul(z, z), w = _mm_setzero_ps();
    _MM_TRANSPOSE4_PS(a, b, d, w);                 /* (the three squared lengths side by side, each (x + y) + z) */
    const F len = mul(fabs_(sub(add(add(a, b), d), one)), set1(0.5f));
    const F e1 = fabs_(sub(cross_(x, y), z)), e2 = fabs_(sub(cross_(y, z), x));
    /* (the guest compares the largest of the nine; a NaN fails either way, and then its inf / NaN test cannot fail) */
    const F ok = _mm_and_ps(_mm_cmplt_ps(len, eps), _mm_and_ps(_mm_cmplt_ps(e1, eps), _mm_cmplt_ps(e2, eps)));
    c->x[0] = (_mm_movemask_ps(ok) & 7) == 7;
    return 1;
}

/* f_83932a60(mats, scales, n): rows 0 and 2 of each 48-byte transform over its scale, its quaternion normalized */
NK_KERNEL(k_83932a60) {
    const uint32_t n = (uint32_t)c->x[2];
    if (!n) return 1;
    uint8_t *m = P(c->x[0]);
    const uint8_t *s = P(c->x[1]);
    uint32_t i = 0;
    for (; i + 4 <= n; i += 4) {
        const F r = recip4(c, ld(s + 4 * i));
        uint8_t *q = m + 48ull * i;
        const F r0 = lane(r, 0), r1 = lane(r, 1), r2 = lane(r, 2), r3 = lane(r, 3);
        st(q, mul(ld(q), r0)), st(q + 32, mul(r0, ld(q + 32)));
        st(q + 48, mul(ld(q + 48), r1)), st(q + 80, mul(r1, ld(q + 80)));
        st(q + 96, mul(ld(q + 96), r2)), st(q + 128, mul(r2, ld(q + 128)));
        st(q + 144, mul(ld(q + 144), r3)), st(q + 176, mul(r3, ld(q + 176)));
        const F a = ld(q + 16), b = ld(q + 64), d = ld(q + 112), e = ld(q + 160);
        F ta = mul(a, a), tb = mul(b, b), td = mul(d, d), te = mul(e, e);
        _MM_TRANSPOSE4_PS(ta, tb, td, te);
        const F len = add(add(ta, tb), add(td, te)), k = pos_only(rsqrt4(c, len), len);
        st(q + 16, mul(a, lane(k, 0))), st(q + 64, mul(b, lane(k, 1)));
        st(q + 112, mul(d, lane(k, 2))), st(q + 160, mul(e, lane(k, 3)));
    }
    for (; i < n; i++) {                           /* (the guest's last one to three: no test for a zero length) */
        uint8_t *q = m + 48ull * i;
        const F r = recip1(c, _mm_load1_ps((const float *)(s + 4 * i))), a = ld(q + 16);
        st(q, mul(ld(q), r)), st(q + 32, mul(r, ld(q + 32)));
        st(q + 16, mul(a, rsqrt1(c, dot4(mul(a, a)))));
    }
    mark_run(c->x[0], 48ull * n);
    return 1;
}

/* f_839338cc(out, m): the quaternion of a 3x3 matrix (rows 16 bytes apart) */
NK F quat_of(const float *m) {
    const F half = _mm_set_ss(0.5f), one = _mm_set_ss(1.0f);
    const F m00 = _mm_load_ss(m), m11 = _mm_load_ss(m + 5), m22 = _mm_load_ss(m + 10);
    const F tr = _mm_add_ss(_mm_add_ss(m00, m11), m22);
    if (LIKELY(_mm_comigt_ss(tr, _mm_setzero_ps()))) {
        const F s = _mm_sqrt_ss(_mm_add_ss(tr, one)), inv = _mm_div_ss(half, s);
        const F a = _mm_setr_ps(m[6], m[8], m[1], 0.0f), b = _mm_setr_ps(m[9], m[2], m[4], 0.0f);
        return ins3(mul(SW(inv, 0, 0, 0, 0), sub(a, b)), _mm_mul_ss(s, half));
    }
    static const uint8_t nxt[3] = {1, 2, 0};
    unsigned i = (unsigned)_mm_comigt_ss(m11, m00);
    if (_mm_comigt_ss(m22, _mm_load_ss(m + 5 * i))) i = 2;
    const unsigned j = nxt[i], k = nxt[j];
    const F d = _mm_sub_ss(_mm_load_ss(m + 5 * i), _mm_add_ss(_mm_load_ss(m + 5 * j), _mm_load_ss(m + 5 * k)));
    const F s = _mm_sqrt_ss(_mm_add_ss(d, one)), inv = _mm_div_ss(half, s);
    float o[4];
    _mm_store_ss(o + i, _mm_mul_ss(s, half));
    _mm_store_ss(o + 3, _mm_mul_ss(inv, _mm_sub_ss(_mm_load_ss(m + 4 * j + k), _mm_load_ss(m + 4 * k + j))));
    _mm_store_ss(o + j, _mm_mul_ss(inv, _mm_add_ss(_mm_load_ss(m + 4 * i + j), _mm_load_ss(m + 4 * j + i))));
    _mm_store_ss(o + k, _mm_mul_ss(inv, _mm_add_ss(_mm_load_ss(m + 4 * i + k), _mm_load_ss(m + 4 * k + i))));
    return _mm_setr_ps(o[0], o[1], o[2], o[3]);
}
NK_KERNEL(k_839338cc) {
    st(P(c->x[0]), quat_of((const float *)P(c->x[1])));
    MARK(c->x[0], 16);
    return 1;
}

/* f_83932c40(m, out): polar decomposition of a 4x4 (up to 30 averaging steps): quaternion, scale and the products */
NK_KERNEL(k_83932c40) {
    const uint8_t *in = P(c->x[0]);
    uint8_t *o = P(c->x[1]);
    const F m0 = ld(in), m1 = ld(in + 16), m2 = ld(in + 32), m3 = ld(in + 48);
    const F one = set1(1.0f), half = set1(0.5f), eps = bits1(0x34000000u), zero = _mm_setzero_ps();
    const F t = ins3(m3, one);
    F a = zero3(m0), b = zero3(m1), d = zero3(m2), r0, r1, r2;
    for (int n = 30;;) {
        const F ya = yzx(a), yb = yzx(b), yd = yzx(d);
        const F cbd = fms_(mul(b, yd), d, yb);                                    /* b x d, one lane round */
        const F det = dot3(mul(a, yzxy(cbd)));
        F pa = fabs_(a), pb = fabs_(b), pd = fabs_(d), pw = zero;
        _MM_TRANSPOSE4_PS(pa, pb, pd, pw);
        const F sums = add(pd, add(pa, pb));                                      /* z + (x + y) of |a|, |b|, |d| */
        const F lim = _mm_mul_ss(_mm_mul_ss(eps, sums), _mm_mul_ss(_mm_movehdup_ps(sums), _mm_movehl_ps(sums, sums)));
        F ix = zero, iy = zero, iz = zero;                                        /* (the guest's v19, v21, v20) */
        if (LIKELY(_mm_comigt_ss(fabs_(det), lim))) {
            const F r = recip1(c, det);
            const F cab = fms_(mul(a, yb), b, ya), cda = fms_(mul(d, ya), a, yd);
            const F lo = _mm_unpacklo_ps(cbd, cda), hi = _mm_unpackhi_ps(cbd, cda);   /* b0 d0 b1 d1 | b2 d2 . . */
            iy = mul(_mm_movelh_ps(lo, cab), r);                                  /* b0 d0 a0 a1 */
            ix = mul(_mm_shuffle_ps(lo, cab, _MM_SHUFFLE(2, 1, 3, 2)), r);        /* b1 d1 a1 a2 */
            iz = mul(_mm_shuffle_ps(hi, cab, _MM_SHUFFLE(1, 2, 1, 0)), r);        /* b2 d2 a2 a1 */
        }
        const F lo = _mm_unpacklo_ps(ix, iz), hi = _mm_unpackhi_ps(ix, iz);       /* x0 z0 x1 z1 | x2 z2 . . */
        r0 = mul(add(a, _mm_movelh_ps(lo, iy)), half);                            /* x0 z0 y0 y1 */
        r1 = mul(add(b, _mm_shuffle_ps(lo, iy, _MM_SHUFFLE(3, 1, 3, 2))), half);  /* x1 z1 y1 y3 */
        r2 = mul(add(d, _mm_shuffle_ps(hi, iy, _MM_SHUFFLE(3, 2, 1, 0))), half);  /* x2 z2 y2 y3 */
        if (--n == 0) break;
        const F ok = _mm_and_ps(_mm_cmple_ps(fabs_(sub(a, r0)), eps),
                                _mm_and_ps(_mm_cmple_ps(fabs_(sub(b, r1)), eps), _mm_cmple_ps(fabs_(sub(d, r2)), eps)));
        a = r0, b = r1, d = r2;
        if ((_mm_movemask_ps(ok) & 7) == 7) break;
    }
    F l0 = mul(r0, r0), l1 = mul(r1, r1), l2 = mul(r2, r2), l3 = one;
    _MM_TRANSPOSE4_PS(l0, l1, l2, l3);
    const F len = ins3(add(l2, add(l0, l1)), one), k = pos_only(rsqrt4(c, len), len);
    const F n1 = mul(r1, lane(k, 1)), n2 = mul(r2, lane(k, 2));
    F n0 = mul(r0, lane(k, 0));
    const F neg = _mm_cmplt_ps(dot3(mul(n0, cross_(n1, n2))), zero);
    n0 = _mm_xor_ps(_mm_and_ps(neg, bits1(0x80000000u)), n0);
    float rows[12];
    _mm_storeu_ps(rows, n0), _mm_storeu_ps(rows + 4, n1), _mm_storeu_ps(rows + 8, n2);
    F q = quat_of(rows);
    q = mul(q, rsqrt1(c, dot4(mul(q, q))));
    /* the inverse rotation's rows */
    const F q2 = add(q, q), qx = mul(q2, lane(q, 0)), qy = mul(q2, lane(q, 1)), qw = mul(q2, lane(q, 3));
    const F xx = lane(qx, 0), xy = lane(qx, 1), xz = lane(qx, 2), yy = lane(qy, 1), yz = lane(qy, 2);
    const F zz = lane(mul(q, q2), 2), wx = lane(qw, 0), wy = lane(qw, 1), wz = lane(qw, 2);
    const F i0w = ROW(sub(one, add(yy, zz)), sub(xy, wz), add(xz, wy), sub(yz, wx));
    const F i1 = ROW(add(xy, wz), sub(one, add(xx, zz)), sub(yz, wx), zero);
    const F i2 = ROW(sub(xz, wy), add(yz, wx), sub(one, add(xx, yy)), zero);
    const F nt = fneg_(t), i0 = zero3(i0w);        /* (lane 3 of i0w only reaches a lane that is set to 1) */
    const F it = ins3(add(mul(i2, lane(nt, 2)), add(mul(i0w, lane(nt, 0)), mul(i1, lane(nt, 1)))), one);
#define BY_INV(m) fma_(fma_(mul(i0, lane(m, 0)), i1, lane(m, 1)), i2, lane(m, 2))
    const F s0 = fma_(BY_INV(m0), zero, it), s1 = fma_(BY_INV(m1), zero, it), s2 = fma_(BY_INV(m2), zero, it);
    const F s3 = add(it, BY_INV(m3));
#undef BY_INV
    const F X = _mm_setr_ps(1, 0, 0, 0), Y = _mm_setr_ps(0, 1, 0, 0), Z = _mm_setr_ps(0, 0, 1, 0), W = _mm_setr_ps(0, 0, 0, 1);
    const F diag = ins3(fma_(fma_(fma_(mul(s0, X), Y, s1), Z, s2), W, s3), one), tol = bits1(0x3a83126fu);
    const int unit = _mm_movemask_ps(_mm_cmple_ps(fabs_(sub(diag, one)), tol)) == 15;
    const F rs = ins3(recip4(c, diag), one);
    const F cx = mul(rs, X), cy = mul(rs, Y), cz = mul(rs, Z), cw = mul(rs, W);
#define TIMES(s) fma_(fma_(fma_(mul(cx, lane(s, 0)), cy, lane(s, 1)), cz, lane(s, 2)), cw, lane(s, 3))
    const F p0 = TIMES(s0), p1 = TIMES(s1), p2 = TIMES(s2), p3 = TIMES(s3);
#undef TIMES
    const F id = _mm_and_ps(
        _mm_and_ps(_mm_cmple_ps(fabs_(sub(p0, X)), tol), _mm_cmple_ps(fabs_(sub(p1, Y)), tol)),
        _mm_and_ps(_mm_cmple_ps(fabs_(sub(p2, Z)), tol), _mm_cmple_ps(fabs_(sub(p3, W)), tol)));
    st(o, t), st(o + 16, q), st(o + 32, diag);
    st(o + 48, s0), st(o + 64, s1), st(o + 80, s2), st(o + 96, s3);
    st(o + 112, p0), st(o + 128, p1), st(o + 144, p2), st(o + 160, p3);
    st(o + 176, r0), st(o + 192, r1), st(o + 208, r2);
    o[0xe0] = !unit;
    o[0xe1] = _mm_movemask_ps(id) != 15;
    o[0xe2] = (_mm_movemask_ps(neg) & 3) != 0;
    MARK(c->x[1], 0xe3);
    return 1;
}

/* ---- the pose object of f_837af248 / f_837af634 / f_837af000: [0] skeleton ([+0x20] parents, int16; [+0x38] count),
   [8] local transforms, [0x18] model transforms, [0x28] flags a bone (1 local stale, 2 model stale, 8 on the path),
   [0x38] / [0x39] all model / all local transforms are current */
NK void bone_model(uint8_t *out, const uint8_t *par, const uint8_t *loc) {   /* out = parent * local */
    const F pt = ld(par), pr = ld(par + 16), ps = ld(par + 32), lr = ld(loc + 16), ls = ld(loc + 32);
    const F h = qrot_half(pr, ld(loc));
    st(out, add(pt, add(h, h)));
    st(out + 16, qmul(pr, lr));
    st(out + 32, mul(ps, ls));
}
NK void copy48(uint8_t *d, const uint8_t *s) {
    const F a = ld(s), b = ld(s + 16), e = ld(s + 32);
    st(d, a), st(d + 16, b), st(d + 32, e);
}

/* f_837af000(pose, bone): the bone's model transform, its stale ancestors first; returns its address */
NK uint64_t bone_resolve(uint64_t self, int32_t b) {
    uint8_t *s = P(self);
    const uint64_t flags_a = R64(s + 0x28), model_a = R64(s + 0x18);
    uint32_t *fl = (uint32_t *)P(flags_a);
    if (fl[b] & 2) {
        const int16_t *par = (const int16_t *)P(R64(P(R64(s)) + 0x20));
        const uint8_t *loc = P(R64(s + 8));
        uint8_t *mod = P(model_a);
        int64_t i = b;
        for (;;) {
            const uint32_t f = fl[i];
            if (!(f & 2)) break;                   /* (an ancestor that is current) */
            const int16_t p = par[i];
            if (p == -1) {                         /* a stale root: its local transform is its model transform */
                copy48(mod + 48 * i, loc + 48 * i);
                MARK(model_a + 48 * (uint64_t)i, 48);
                fl[i] = f & ~2u;
                break;
            }
            fl[i] = f | 8;
            i = p;
        }
        MARK(flags_a + 4 * (uint64_t)i, 4 * (uint64_t)(b - i + 1));
        for (int64_t k = i + 1; k <= b; k++)
            if (fl[k] & 8) {
                bone_model(mod + 48 * k, mod + 48 * (int64_t)par[k], loc + 48 * k);
                MARK(model_a + 48 * (uint64_t)k, 48);
                fl[k] &= ~10u;
            }
    }
    return model_a + (uint64_t)(48 * (int64_t)b);
}
NK_KERNEL(k_837af000) {
    c->x[0] = bone_resolve(c->x[0], (int32_t)c->x[1]);
    return 1;
}

/* f_837af634(pose): every stale model transform */
NK_KERNEL(k_837af634) {
    uint8_t *s = P(c->x[0]);
    if (s[0x38]) return 1;
    const uint8_t *skel = P(R64(s));
    const int32_t n = (int32_t)R32(skel + 0x38);
    if (n >= 1) {
        const int16_t *par = (const int16_t *)P(R64(skel + 0x20));
        const uint8_t *loc = P(R64(s + 8));
        const uint64_t model_a = R64(s + 0x18), flags_a = R64(s + 0x28);
        uint8_t *mod = P(model_a);
        uint32_t *fl = (uint32_t *)P(flags_a);
        int any = 0;
        for (int64_t i = 0; i < n; i++) {
            if (!(fl[i] & 2)) continue;
            const int16_t p = par[i];
            if (UNLIKELY(p == -1)) copy48(mod + 48 * i, loc + 48 * i);
            else bone_model(mod + 48 * i, mod + 48 * (int64_t)p, loc + 48 * i);
            fl[i] &= ~2u;
            any = 1;
        }
        if (any) mark_run(model_a, 48ull * (uint32_t)n), mark_run(flags_a, 4ull * (uint32_t)n);
    }
    __atomic_signal_fence(__ATOMIC_SEQ_CST);       /* (the "current" byte stays the last store, as in the guest) */
    s[0x38] = 1;
    MARK(c->x[0] + 0x38, 1);
    return 1;
}

/* f_837af248(pose): every stale local transform, out of the model ones */
NK_KERNEL(k_837af248) {
    const uint64_t self = c->x[0];
    uint8_t *s = P(self);
    if (s[0x39]) return 1;
    const uint8_t *skel = P(R64(s));
    const int32_t n = (int32_t)R32(skel + 0x38);
    if (n >= 1) {
        const int16_t *par = (const int16_t *)P(R64(skel + 0x20));
        const uint64_t local_a = R64(s + 8), flags_a = R64(s + 0x28);
        uint8_t *loc = P(local_a), *mod = P(R64(s + 0x18));
        uint32_t *fl = (uint32_t *)P(flags_a);
        int any = 0;
        for (int64_t i = 0; i < n; i++) {
            if (!(fl[i] & 1)) continue;
            const int16_t p = par[i];
            uint8_t *o = loc + 48 * i;
            const uint8_t *m = mod + 48 * i;
            if (UNLIKELY(p == -1)) copy48(o, m);
            else {
                const uint8_t *pm = LIKELY(!(fl[p] & 2)) ? mod + 48 * (int64_t)p : P(bone_resolve(self, p));
                const F pt = ld(pm), pq = ld(pm + 16), mt = ld(m), mq = ld(m + 16), ms = ld(m + 32);
                const F w2 = SW(sub(mul(pq, pq), set1(0.5f)), 3, 3, 3, 3), iq = ins3(fneg_(pq), SW(pq, 3, 3, 3, 3));
                /* both positions turned by the inverse rotation, then the difference */
                const F a = fma_(fma_(mul(pt, w2), pq, dot3(mul(pq, pt))), cross_(pt, pq), lane(pq, 3));
                const F b = fma_(fma_(mul(w2, mt), iq, dot3(mul(iq, mt))), cross_(iq, mt), lane(pq, 3));
                /* (lane 3 of the scale's reciprocal is thrown away: 1 there keeps the estimate off its slow path) */
                const F rs = zero3(recip4(c, ins3(ld(pm + 32), set1(1.0f))));
                st(o, sub(add(b, b), add(a, a)));
                st(o + 16, qmul(iq, mq));
                st(o + 32, mul(rs, ms));
            }
            fl[i] &= ~1u;
            any = 1;
        }
        if (any) mark_run(local_a, 48ull * (uint32_t)n), mark_run(flags_a, 4ull * (uint32_t)n);
    }
    __atomic_signal_fence(__ATOMIC_SEQ_CST);
    s[0x39] = 1;
    MARK(self + 0x39, 1);
    return 1;
}

/* f_837bff34(t; knots[6], points[4], out): a point of a cubic B-spline */
NK_KERNEL(k_837bff34) {
    const uint8_t *kn = P(c->x[1]), *pt = P(c->x[2]);
    const F t = _mm_load1_ps((const float *)&c->vreg[0][0]), k = ld(kn);
    const F a = sub(lane(k, 3), t), b = sub(t, lane(k, 2)), q = sub(t, lane(k, 1)), d = sub(t, lane(k, 0));
    const F e = sub(_mm_load1_ps((const float *)(kn + 16)), t), f = sub(_mm_load1_ps((const float *)(kn + 20)), t);
    const F r = recip4(c, add(ROW(a, a, b, a), ROW(b, q, e, d)));                 /* a+b a+q b+e a+d */
    const F r2 = recip4(c, add(ROW(q, b, q, b), ROW(e, f, e, f)));                /* q+e b+f */
    const F rab = lane(r, 0), raq = lane(r, 1), rbe = lane(r, 2), rad = lane(r, 3), rqe = lane(r2, 0), rbf = lane(r2, 1);
    const F u = mul(mul(a, rab), raq), v = mul(mul(rab, b), rbe);
    const F x = mul(mul(a, u), rad), y = mul(add(mul(q, u), mul(v, e)), rqe), z = mul(mul(v, b), rbf);
    const F w0 = mul(a, x), w1 = add(mul(x, d), mul(y, e)), w2 = add(mul(q, y), mul(f, z)), w3 = mul(z, b);
    F o = mul(w0, ld(pt));
    o = fma_(fma_(fma_(o, ld(pt + 16), w1), ld(pt + 32), w2), ld(pt + 48), w3);
    st(P(c->x[3]), o);
    MARK(c->x[3], 16);
    return 1;
}

/* ==== color: f_80a6eb8c(r, g, b, a): four floats to RGBA8, clamped, NaN is 0 ==================================== */
static __attribute__((noinline)) int k_80a6eb8c(Ctx *c) {
    if (UNLIKELY(c->fpcr & 0x06C8FF07u)) return 0;
    const F v = ROW(_mm_load_ss((float *)&c->vreg[0][0]), _mm_load_ss((float *)&c->vreg[1][0]),
                    _mm_load_ss((float *)&c->vreg[2][0]), _mm_load_ss((float *)&c->vreg[3][0]));
    const F num = _mm_cmpord_ps(v, v);
    const F x = _mm_max_ps(_mm_min_ps(_mm_and_ps(v, num), set1(1.0f)), _mm_setzero_ps());
    const __m128i i = _mm_cvttps_epi32(fma_(_mm_and_ps(set1(0.5f), num), x, set1(255.0f)));
    const __m128i s = _mm_packs_epi32(i, i);
    c->x[0] = (uint32_t)_mm_cvtsi128_si32(_mm_packus_epi16(s, s));
    return 1;
}

/* ==== cull: f_844e50a0 (a box through a matrix against a frustum) and f_844e4ec0 (an axis-aligned box, its caller) ==
   frustum: planes at 0x10 (12 at most), its own box at 0xd0 / 0xe0, plane count at 0xf0.
   Result 0 outside, 1 crossing, 2 inside. A value that is not finite on the way: the lifted body runs. */
NK int planes_run(const uint8_t *f, int n, F ctr, const F *A, const F *B, const F *K, int diag) {
    const F cx = lane(ctr, 0), cy = lane(ctr, 1), cz = lane(ctr, 2), cw = lane(ctr, 3), zero = _mm_setzero_ps();
    F any = zero, out = zero, bad = zero;
    for (int i = 0; i < n; i += 4) {               /* four planes side by side */
        const uint8_t *p = f + 16 + 16 * i;
        F x = ld(p), y = ld(p + 16), z = ld(p + 32), w = ld(p + 48);
        _MM_TRANSPOSE4_PS(x, y, z, w);
        const F live = _mm_castsi128_ps(_mm_cmpgt_epi32(_mm_set1_epi32(n - i), _mm_setr_epi32(0, 1, 2, 3)));
        const F a = diag ? mul(A[0], x) : fma_(fma_(mul(A[0], x), A[1], y), A[2], z);
        const F b = diag ? mul(B[1], y) : fma_(fma_(mul(B[0], x), B[1], y), B[2], z);
        const F k = diag ? mul(K[2], z) : fma_(fma_(mul(K[0], x), K[1], y), K[2], z);
        const F s = add(add(fabs_(a), fabs_(b)), fabs_(k));
        const F t = add(add(mul(cx, x), mul(cz, z)), add(mul(cy, y), mul(cw, w)));
        out = _mm_or_ps(out, _mm_and_ps(live, _mm_cmpgt_ps(t, s)));
        any = _mm_or_ps(any, _mm_and_ps(live, _mm_cmpgt_ps(t, fneg_(s))));
        bad = _mm_or_ps(bad, _mm_and_ps(live, _mm_cmpunord_ps(sub(s, s), sub(t, t))));
    }
    if (UNLIKELY(_mm_movemask_ps(bad))) return -1;
    return _mm_movemask_ps(out) ? 0 : _mm_movemask_ps(any) ? 1 : 2;
}
NK int finite3(F a, F b) {
    return !(_mm_movemask_ps(_mm_cmpunord_ps(sub(a, a), sub(b, b))) & 7);
}

static F cull_k1, cull_k2;                         /* (f_844e4ec0 scales by an estimate of 1, then by its inverse) */
static int cull_ready;
static __attribute__((noinline, cold)) int cull_init(void) {
    static const struct { uint32_t ptr, at, v[4]; } k[] = {   /* what the native bodies have built in */
        {1, 0x859df088u, {0, 0, 0, ~0u}}, {1, 0x859df0b8u, {0, ~0u, ~0u, ~0u}}, {1, 0x859df098u, {0, 0, ~0u, ~0u}},
        {1, 0x859df150u, {0, 0, 0, 0}}, {0, 0x84af5fc0u, {0x3f800000u, 0, 0, 0}}, {0, 0x84af77f0u, {0, 0x3f800000u, 0, 0}},
        {0, 0x84af66e0u, {0, 0, 0x3f800000u, 0}}, {0, 0x84af5fd0u, {0, 0, 0, 0x3f800000u}},
        {0, 0x84bcabf0u, {0x3f800000u, 0, 0, 0x3f800000u}}};
    Ctx t;
    memset(&t, 0, sizeof t);
    F e = rsqrte1(&t, set1(1.0f));
    e = mul(e, rsqrts(e, e));
    e = mul(e, rsqrts(e, e));
    cull_k1 = e, cull_k2 = _mm_div_ps(set1(1.0f), e);
    int ok = R64(P(0x84bcaec8ull)) == 0x0b03ffffffffffffull;
    for (unsigned i = 0; i < sizeof k / sizeof *k; i++)
        ok &= !memcmp(P(k[i].ptr ? R64(P((uint64_t)k[i].at)) : (uint64_t)k[i].at), k[i].v, 16);
    if (!ok) hos_log("native kernels: cull / scan: the image's constants are not the known ones, the lifted bodies run");
    __atomic_store_n(&cull_ready, ok ? 1 : 2, __ATOMIC_RELEASE);
    return ok;
}
NK int cull_ok(void) {
    const int r = __atomic_load_n(&cull_ready, __ATOMIC_ACQUIRE);
    return LIKELY(r == 1) || (r == 0 && cull_init());
}

/* The eight corners: the largest fl(fl(fl(C+-A)+-B)+-K) over the signs is fl(fl(fl(C+|A|)+|B|)+|K|), because rounding
   is monotone, so three additions each way give the guest's box to the bit. */
NK_KERNEL(k_844e50a0) {
    const uint8_t *f = P(c->x[0]), *m = P(c->x[1]);
    const F e = ld(m), ctr = ld(m + 64);
    const F A = mul(ld(m + 16), lane(e, 0)), B = mul(ld(m + 32), lane(e, 1)), K = mul(ld(m + 48), lane(e, 2));
    const int32_t n = (int32_t)R32(f + 0xf0);
    const F aa = fabs_(A), ab = fabs_(B), ak = fabs_(K);
    const F mx = add(add(add(ctr, aa), ab), ak), mn = sub(sub(sub(ctr, aa), ab), ak);
    /* (lane 3 of the axes times a plane's w is 0 in the guest's sums: not so, or anything not finite, is left to it) */
    const int w3 = _mm_movemask_ps(_mm_cmpneq_ps(_mm_or_ps(_mm_or_ps(aa, ab), ak), _mm_setzero_ps())) & 8;
    if (UNLIKELY(n > 12 || w3 || !finite3(mx, mn) || !cull_ok())) return 0;
    if (_mm_movemask_ps(_mm_or_ps(_mm_cmpgt_ps(mn, ld(f + 0xe0)), _mm_cmpgt_ps(ld(f + 0xd0), mx))) & 7) { c->x[0] = 0; return 1; }
    if (n < 1) { c->x[0] = 2; return 1; }
    const F a[3] = {lane(A, 0), lane(B, 0), lane(K, 0)}, b[3] = {lane(A, 1), lane(B, 1), lane(K, 1)};
    const F k[3] = {lane(A, 2), lane(B, 2), lane(K, 2)};
    (void)b; (void)k;
    /* (the guest's rows: dot(A, plane), dot(B, plane), dot(K, plane)) */
    const F ra[3] = {a[0], b[0], k[0]}, rb[3] = {a[1], b[1], k[1]}, rk[3] = {a[2], b[2], k[2]};
    const int r = planes_run(f, n, ctr, ra, rb, rk, 0);
    if (UNLIKELY(r < 0)) return 0;
    c->x[0] = (uint64_t)r;
    return 1;
}
NK_KERNEL(k_844e4ec0) {
    if (UNLIKELY(!cull_ok())) return 0;
    const uint8_t *f = P(c->x[0]), *b = P(c->x[1]);
    const F lo = ld(b), hi = ld(b + 16), flo = ld(f + 0xd0), fhi = ld(f + 0xe0);
    if (_mm_movemask_ps(_mm_or_ps(_mm_cmpgt_ps(flo, hi), _mm_cmpgt_ps(lo, fhi))) & 7) { c->x[0] = 0; return 1; }
    const int32_t n = (int32_t)R32(f + 0xf0);
    const F mid = mul(add(hi, lo), set1(0.5f)), ctr = ins3(mid, set1(1.0f));
    const F h = mul(cull_k2, mul(sub(hi, mid), cull_k1)), ah = fabs_(h);      /* the matrix is diagonal: h */
    const F mx = add(ctr, ah), mn = sub(ctr, ah);
    if (UNLIKELY(n > 12 || !finite3(mx, mn))) return 0;
    if (_mm_movemask_ps(_mm_or_ps(_mm_cmpgt_ps(mn, fhi), _mm_cmpgt_ps(flo, mx))) & 7) { c->x[0] = 0; return 1; }
    if (n < 1) { c->x[0] = 2; return 1; }
    const F hh[3] = {lane(h, 0), lane(h, 1), lane(h, 2)};
    const int r = planes_run(f, n, ctr, hh, hh, hh, 1);
    if (UNLIKELY(r < 0)) return 0;
    c->x[0] = (uint64_t)r;
    return 1;
}

/* ==== scan: f_8425b4c0(volumes, out a, out b, level a, level b, order, masks; v0 = point): from the end of a priority
   list of boxes, the first that holds the point and has what a (and what b) needs ================================= */
NK_KERNEL(k_8425b4c0) {
    const uint8_t *o = P(c->x[0]);
    uint64_t it = R64(o + 0x20);
    if (it == R64(o + 0x18)) return 1;
    if (UNLIKELY(!cull_ok())) return 0;            /* (the same lane masks) */
    uint32_t *out_a = (uint32_t *)P(c->x[1]), *out_b = (uint32_t *)P(c->x[2]);
    const uint32_t la = (uint32_t)c->x[3], lb = (uint32_t)c->x[4], order = (uint32_t)c->x[5];
    const uint32_t *want = (const uint32_t *)P(c->x[6]);
    const F pt = ld((const uint8_t *)c->vreg[0]);
    *out_a = R32(o + 0x80), *out_b = R32(o + 0x80);
    MARK(c->x[1], 4), MARK(c->x[2], 4);
    int past_a = order == 2, past_b = past_a, have_a = 0, have_b = 0;
    for (;;) {
        if (it == R64(o + 0x18)) return 1;
        it -= 4;
        const uint8_t *ent = P(it), *tab = P(R64(o + 0x40)), *v = P(R64(tab + 0x70ull * R16(ent)));
        if (v[0x144]) continue;                    /* disabled */
        const uint32_t l = R32(v + 0x114);
        if (order == 1) {
            past_a |= l <= la, past_b |= l <= lb;
            if (past_a && past_b) return 1;
        } else if (order == 2) {
            past_a &= l >= la, past_b &= l >= lb;
            while (past_a && past_b) {             /* on to the first below a level */
                if (it == R64(o + 0x18)) return 1;
                it -= 4;
                ent = P(it), tab = P(R64(o + 0x40)), v = P(R64(tab + 0x70ull * R16(ent)));
                if (v[0x144]) break;
                const uint32_t l2 = R32(v + 0x114);
                past_a = l2 >= la, past_b = l2 >= lb;
            }
            if (past_a && past_b) continue;        /* (a disabled one: the bits stay set) */
        }
        const F d = sub(pt, ld(v + 0x50));
        F px = mul(ld(v + 0x20), d), py = mul(d, ld(v + 0x30)), pz = mul(d, ld(v + 0x40)), pw = _mm_setzero_ps();
        _MM_TRANSPOSE4_PS(px, py, pz, pw);
        const F in_box = zero3(add(add(px, py), pz)), ext = ld(v + 0x10);
        const int in = _mm_movemask_ps(_mm_and_ps(_mm_cmpge_ps(ext, in_box), _mm_cmpge_ps(in_box, fneg_(ext)))) == 15;
        int hit = 0;
        const uint32_t id = in ? R32(ent) : 0;
        if (in) {
            const uint64_t ix = id & 0xffff;
            const uint8_t *e = tab + 0x70ull * ix;
            const int live = id != ~0u && R32(o + 0x78) >= ix && R16(e + 0x10) == id >> 16 && R64(e);
            if (UNLIKELY(!live)) e = P(R64(o + 0x40) + 0xffffffffull * 0x70);   /* (the guest reads entry -1) */
            hit = (want[0] & R32(e + 8)) && (want[1] & R32(e + 12));
        }
        if (hit) {
            const uint64_t ra = R64(v + 0x130);
            if (!past_a && v[0x142] && !have_a && ra) {
                const uint8_t *r = P(ra);
                if (!R64(r + 0x18) || r[0x92]) {
                    const uint8_t *s = r + (r[0x90] ? 0x40 : 0x20);
                    have_a = R64(s) && R64(s + 8) && R64(s + 16) && R64(s + 24);
                    if (have_a) *out_a = id;
                }
            }
            if (!past_b && v[0x141] && !have_b && ra && R64(P(ra) + 0x10)) {
                *out_b = R32(ent);
                if (have_a) return 1;
                have_b = 1;
                continue;
            }
        }
        if (have_a && have_b) return 1;
    }
}

/* ==== ragdoll: f_83e9c01c(dt; world, body, pos, rot, flag): the velocities that take a body to a pose in dt ======== */
void f_849277a0(Ctx *A64_NOESC);   /* acosf */
void f_83e9b81c(Ctx *A64_NOESC);   /* sets the two velocities */
typedef struct { F rdt, dq, lin, ang; float aw, ac; } Rag;
static _Thread_local Rag rag;
static _Thread_local int rag_dry;                  /* (check mode: stop before the call that has effects) */
NK_KERNEL(rag_a) {                                 /* up to the acosf */
    const uint8_t *w = P(c->x[0]), *b = P(R64(w + 0x28) + 0xb0ull * (c->x[1] & 0xffffff)), *rot = P(c->x[3]);
    const uint8_t *mo = P(R64(w + 0x180) + (uint64_t)((int64_t)(int32_t)R32(b + 0x40) * 128));
    const F b0 = ld(b), b1 = ld(b + 16), b2 = ld(b + 32), q = ld(rot);
    const F t = ROW(lane(b0, 3), lane(b1, 3), lane(b2, 3), lane(b2, 3)), h = qrot_half(q, t);
    const F rdt = recip1(c, _mm_load1_ps((const float *)&c->vreg[0][0]));
    rag.rdt = rdt;
    rag.lin = zero3(mul(rdt, sub(add(ld(P(c->x[2])), add(h, h)), ld(mo))));
    const F qb = quat_of((const float *)b);
    F dq = fma_(fms_(cross_(qb, q), qb, lane(q, 3)), q, lane(qb, 3));       /* pose * conjugate(body) */
    dq = ins3(dq, dot4(mul(q, qb)));
    rag.dq = dq = mul(dq, rsqrt1(c, dot4(mul(dq, dq))));
    rag.aw = _mm_cvtss_f32(fabs_(lane(dq, 3)));
    return 1;
}
NK_KERNEL(rag_b) {                                 /* from the angle */
    const F dq = rag.dq, zero = _mm_setzero_ps(), d = dot3(mul(dq, dq));
    const F ang = _mm_add_ss(_mm_set_ss(rag.ac), _mm_set_ss(rag.ac));
    const F sgn = _mm_and_ps(_mm_cmplt_ps(lane(dq, 3), zero), bits1(0x80000000u));
    const F d4 = mul(d, set1(4.0f));
    F s;
    if (LIKELY(_mm_comigt_ss(ang, bits1(0x3bf5c28fu)))) s = SW(ang, 0, 0, 0, 0);
    else if (_mm_comigt_ss(d4, bits1(0x2f800000u))) s = pos_only(mul(d4, rsqrt1(c, d4)), d4);
    else { rag.ang = zero; return 1; }
    rag.ang = mul(mul(rag.rdt, s), _mm_xor_ps(sgn, mul(dq, pos_only(rsqrt1(c, d), d))));
    return 1;
}
static __attribute__((noinline)) int k_83e9c01c(Ctx *c) {
    const uint64_t x0 = c->x[0], x1 = c->x[1], x4 = c->x[4], sp = c->x[31], lr = c->x[30];
    if (!rag_a(c)) return 0;
    if (rag.aw >= 1.0f) rag.ac = 0.0f;
    else {
        uint32_t u;
        const Rag keep = rag;                      /* (the acosf is guest code) */
        memcpy(&u, &rag.aw, 4);
        c->x[31] = sp - 0x80, c->x[30] = 0x83e9c1d0ull;
        c->vreg[0][0] = u, c->vreg[0][1] = 0;
        f_849277a0(c);
        rag = keep;
        memcpy(&rag.ac, &c->vreg[0][0], 4);
    }
    rag_b(c);
    if (LIKELY(!rag_dry)) {
        st(P(sp - 0x40), rag.lin), st(P(sp - 0x50), rag.ang);
        c->x[0] = x0, c->x[1] = (uint32_t)x1, c->x[2] = sp - 0x40, c->x[3] = sp - 0x50, c->x[4] = (uint32_t)x4;
        c->x[31] = sp - 0x80, c->x[30] = 0x83e9c33cull;
        f_83e9b81c(c);
    }
    c->x[31] = sp, c->x[30] = lr;
    return 1;
}

/* ==== batch 2: frame, physics, pose ============================================================================== */

/* f_80f2ab2c(src; x8 = out): a 4x4 from the object at src+8 (or src+0): its three axes normalized and its position; an axis
   of infinite length becomes the fallback row, of zero length 0. Else the 3x4 at src+0x10, transposed. Else identity. */
NK_KERNEL(k_80f2ab2c) {
#define GPTR(at) P(R64(P(0x859df000ull + (at))))
    const uint8_t *s = P(c->x[0]), *id = GPTR(0xe48);
    uint8_t *o = P(c->x[8]);
    const uint64_t in = R64(s + 8) ? R64(s + 8) : R64(s), alt = R64(s + 16);
    const F i2 = ld(id + 32), i3 = ld(id + 48), i0 = ld(id), i1 = ld(id + 16);
    st(o + 32, i2), st(o + 48, i3), st(o, i0), st(o + 16, i1);
    MARK(c->x[8], 64);
    if (LIKELY(in)) {
        const uint8_t *m = P(in);
        const F a = ld(m + 0xe0), b = ld(m + 0xf0), d = ld(m + 0x100), pos = ld(m + 0x110);
        const F lim = _mm_castpd_ps(_mm_loaddup_pd((const double *)GPTR(0x190))), fall = ld(GPTR(0x198)), clr = ld(GPTR(0x88));
        F x = mul(a, a), y = mul(b, b), z = mul(d, d), w = z;
        _MM_TRANSPOSE4_PS(x, y, z, w);
        const F len = add(add(x, y), z);           /* |a|^2 |b|^2 |d|^2 |d|^2 */
        F e = rsqrte4(c, len);
        e = mul(e, rsqrts(mul(e, len), e));
        e = mul(e, rsqrts(mul(len, e), e));
        const F z0 = _mm_cmpeq_ps(len, _mm_setzero_ps());
#define AXIS(v, i) _mm_andnot_ps(clr, zero3(_mm_or_ps(_mm_andnot_ps(_mm_or_ps(lane(z0, i), _mm_cmpeq_ps(lane(len, i), lim)), mul(v, lane(e, i))), \
                                                      _mm_and_ps(fall, _mm_cmpeq_ps(lane(len, i), lim)))))
        st(o, AXIS(a, 0)), st(o + 16, AXIS(b, 1)), st(o + 32, AXIS(d, 2)), st(o + 48, pos);
#undef AXIS
    } else if (alt) {
        const uint8_t *m = P(alt);
        F a = ld(m + 0x200), b = ld(m + 0x210), d = ld(m + 0x220), e = ld(GPTR(0xf78));
        _MM_TRANSPOSE4_PS(a, b, d, e);
        st(o, a), st(o + 16, b), st(o + 32, d), st(o + 48, e);
    }
    return 1;
#undef GPTR
}

/* f_8472ba80(planes[6], {extents, rows[4]}): 0 a box is outside a plane, 1 it crosses one, 2 it is inside all */
NK_KERNEL(k_8472ba80) {
    if (UNLIKELY(!cull_ok())) return 0;            /* (the same constants) */
    const uint8_t *p = P(c->x[0]), *b = P(c->x[1]);
    const F a0 = ld(p), a1 = ld(p + 16), a2 = ld(p + 32), a3 = ld(p + 48), a4 = ld(p + 64), a5 = ld(p + 80);
    const F l0 = _mm_unpacklo_ps(a0, a1), h0 = _mm_unpackhi_ps(a0, a1), l1 = _mm_unpacklo_ps(a2, a3), h1 = _mm_unpackhi_ps(a2, a3);
    const F l2 = _mm_unpacklo_ps(a4, a5), h2 = _mm_unpackhi_ps(a4, a5);
#define Y(lo, hi) _mm256_insertf128_ps(_mm256_castps128_ps256(lo), hi, 1)
    const __m256 X = Y(_mm_movelh_ps(l0, l1), _mm_movelh_ps(l2, l2)), Yy = Y(_mm_movehl_ps(l1, l0), _mm_movehl_ps(l2, l2));
    const __m256 Z = Y(_mm_movelh_ps(h0, h1), _mm_movelh_ps(h2, h2)), W = Y(_mm_movehl_ps(h1, h0), _mm_movehl_ps(h2, h2));
#undef Y
    const float *m = (const float *)(b + 16);
#define B(i) _mm256_broadcast_ss(m + (i))
#define DOT(r) _mm256_fmadd_ps(W, B(4 * (r) + 3), _mm256_fmadd_ps(Z, B(4 * (r) + 2), _mm256_fmadd_ps(Yy, B(4 * (r) + 1), _mm256_mul_ps(X, B(4 * (r))))))
    const __m256 q[3] = {DOT(0), DOT(1), DOT(2)}, d = DOT(3), zero = _mm256_setzero_ps();
#undef DOT
#undef B
    __m256 n[3], f[3];                             /* the box's two extreme corners along each plane */
    for (int i = 0; i < 3; i++) {
        const __m256 e = _mm256_broadcast_ss((const float *)b + i), ge = _mm256_cmp_ps(q[i], zero, _CMP_GE_OQ);
        const __m256 ne = _mm256_sub_ps(zero, e);
        n[i] = _mm256_mul_ps(q[i], _mm256_blendv_ps(e, ne, ge)), f[i] = _mm256_mul_ps(q[i], _mm256_blendv_ps(ne, e, ge));
    }
#define OUT(v) (_mm256_movemask_ps(_mm256_cmp_ps(_mm256_add_ps(_mm256_add_ps(v[0], v[2]), _mm256_add_ps(v[1], d)), zero, _CMP_GT_OQ)) != 0)
    c->x[0] = OUT(n) ? 0 : OUT(f) ? 1 : 2;
#undef OUT
    _mm256_zeroupper();
    return 1;
}

/* f_83e0fe40(solver, info, bodies, n, velocities, extra) and f_83e18040(solver, .., velocities, motions, n, info, properties):
   the physics step's gather and integrate loops. A body with a modifier makes the guest call it: then the lifted body runs. */
NK F fmin_(F a, F b) { return _mm_or_ps(_mm_min_ps(a, b), _mm_min_ps(b, a)); }   /* FMIN: a NaN stays, -0 below +0 */
NK uint32_t modifiers(const uint8_t *solver) { return R32(P(R64(solver + 0x38)) + 0xa50); }
NK_KERNEL(k_83e0fe40) {
    const int32_t n = (int32_t)c->x[3];
    if (n < 1) return 1;
    const uint8_t *s = P(c->x[0]), *info = P(c->x[1]), *list = P(c->x[2]), *prop = P(R64(s + 0x30));
    const uint64_t bodies = R64(info + 0x180);
#define BODY(i) P(bodies + (uint64_t)((int64_t)(int32_t)R32(list + 4 * (int64_t)(i)) * 128))
    const uint32_t mod = modifiers(s);
    if (UNLIKELY(mod)) for (int32_t i = 0; i < n; i++) if (R32(prop + 0x70ull * R16(BODY(i) + 0x38) + 4) & mod) return 0;
    uint8_t *v = P(c->x[4]), *o = P(c->x[5]);
    const F g = ld(info + 0x7d0), dt = _mm_load_ss((const float *)(info + 0x758));
    for (int32_t i = 0; i < n; i++, v += 32, o += 32) {
        if (i < n - 4) { const char *q = (const char *)BODY(i + 4); _mm_prefetch(q, _MM_HINT_T0), _mm_prefetch(q + 64, _MM_HINT_T0); }
        const uint8_t *b = BODY(i);
        const uint32_t k = R16(b + 0x38);
        const uint64_t rot = R64(b + 0x20);
        F a = mul(g, _mm_load1_ps((const float *)(prop + 0x70ull * k + 8)));
        if (!(rot >> 48 & 0x7fff)) a = _mm_setzero_ps();   /* (a fixed body) */
        const F lin = add(ld(b + 0x40), a), ang = ld(b + 0x50);
        const uint32_t h = (uint32_t)_mm_cvtsi128_si32(_mm_castps_si128(_mm_mul_ss(dt, _mm_castsi128_ps(_mm_cvtsi32_si128((int)((uint32_t)R16(b + 0x3c) << 16))))));
        st(v, ins3(lin, ang));
        st(v + 16, _mm_castsi128_ps(_mm_set_epi64x((int64_t)rot, _mm_cvtsi128_si64(_mm_srli_si128(_mm_castps_si128(ang), 4)))));
        st(o, _mm_setzero_ps());
        st(o + 16, _mm_castsi128_ps(_mm_set_epi64x((int64_t)((uint64_t)(h & 0xffff0000u) << 32 | (uint64_t)k << 32 | R32(list + 4 * (int64_t)i)), 0)));
    }
#undef BODY
    mark_run(c->x[4], 32ull * (uint32_t)n), mark_run(c->x[5], 32ull * (uint32_t)n);
    return 1;
}
/* v, shortened to length lim when it is longer; len2 = the squared length the guest asks first */
NK F clamp_len(Ctx *c, F v, F lim, F len2) {
    const F lim2 = mul(lim, lim);
    if (LIKELY(_mm_comige_ss(lim2, len2))) return v;
    const F u = _mm_and_ps(v, _mm_cmpord_ps(v, v)), l = dot3(mul(u, u));
    const F k = mul(pos_only(rsqrt1(c, l), l), lim), gt = _mm_cmpgt_ps(l, lim2);
    return mul(u, _mm_blendv_ps(set1(1.0f), k, gt));
}
NK_KERNEL(k_83e18040) {
    const int32_t n = (int32_t)c->x[4];
    if (n < 1) return 1;
    const uint8_t *info = P(c->x[5]), *props = P(c->x[6]);
    uint8_t *v = P(c->x[2]), *m = P(c->x[3]);
    const uint32_t mod = modifiers(P(c->x[0]));
    if (UNLIKELY(mod)) for (int32_t i = 0; i < n; i++) if (R32(props + 0x70ull * R16(m + 32 * (int64_t)i + 0x1c) + 4) & mod) return 0;
    const F d0 = _mm_castpd_ps(_mm_loaddup_pd((const double *)(info + 0x38)));
    for (int32_t i = 0; i < n; i++, v += 32, m += 32) {
        const F m0 = ld(m), m1 = ld(m + 16), v0 = ld(v), v1 = ld(v + 16);
        const uint8_t *p = props + 0x70ull * R16(m + 0x1c);
        const F dl = sub(v0, m0), l2 = dot3(mul(dl, dl));
        F e = rsqrte1(c, l2);
        e = pos_only(mul(e, rsqrts(l2, mul(e, e))), l2);
        const F len = mul(l2, e), cut = fmin_(mul(d0, _mm_load1_ps((const float *)(p + 0x24))), len);
        const F slow = mul(mul(dl, e), sub(len, cut));
        const F lin = clamp_len(c, _mm_blendv_ps(slow, dl, _mm_cmpgt_ps(len, _mm_load1_ps((const float *)(p + 0x20)))), _mm_load1_ps((const float *)(p + 0x10)), l2);
#define UP(a, b) _mm_castsi128_ps(_mm_alignr_epi8(_mm_castps_si128(b), _mm_castps_si128(a), 12))   /* a.w b.x b.y b.z */
        const F w0 = UP(m0, m1), wl = bits1((uint32_t)R16(m + 0x1e) << 16);
        const F da = sub(UP(v0, v1), w0), ang = clamp_len(c, da, fmin_(_mm_load1_ps((const float *)(p + 0x14)), wl), dot3(mul(da, da)));
        const F k = ld(info + 0xb0), nl = fma_(m0, lin, k), na = fma_(w0, ang, k);
        F g = mul(ld(info + 0x90), _mm_load1_ps((const float *)(p + 8)));
        if (!(R16(v + 0x1e) & 0x7fff)) g = _mm_setzero_ps();   /* (a fixed body) */
        const F ol = add(add(lin, nl), g), oa = add(ang, na);
        st(m, ins3(nl, na)), _mm_storel_epi64((__m128i *)(m + 16), _mm_srli_si128(_mm_castps_si128(na), 4));
        st(v, ins3(ol, oa)), _mm_storel_epi64((__m128i *)(v + 16), _mm_srli_si128(_mm_castps_si128(oa), 4));
#undef UP
    }
    mark_run(c->x[2], 32ull * (uint32_t)n), mark_run(c->x[3], 32ull * (uint32_t)n);
    return 1;
}

void f_81bc47a0(Ctx *A64_NOESC);
/* a bone without a map entry: the reference pose (f_81bc47a0), else the object's own answer or the unit matrix, scaled */
static __attribute__((noinline)) void bone_unmapped(Ctx *c, uint64_t o, uint64_t owner, uint32_t bone, uint64_t pose, uint64_t out) {
    const uint64_t sp = c->x[31], lr = c->x[30], tmp = sp - 176;
    c->x[31] = sp - 320;
    c->x[0] = o, c->x[1] = tmp, c->x[2] = bone, c->x[3] = pose + 0x70, c->x[30] = 0x81bc46dcull;
    f_81bc47a0(c);
    if (c->x[0] & 1) memcpy(P(out), P(tmp), 48);
    else {
        uint32_t own = 0;
        if (owner) {
            c->x[0] = owner, c->x[1] = out, c->x[2] = bone, c->x[30] = 0x81bc46fcull;
            A64_ICALL(c, R64(P(R64(P(owner)) + 56)));
            own = (uint32_t)c->x[0];
        }
        uint8_t *q = P(out);
        if (!own) memmove(q, P(R64(P(0x81bc4000ull + 65122304 + 3648))), 48);
        const uint64_t sc = R64(P(o) + 168);
        if (sc) {
            const F k = _mm_load_ss((const float *)P(sc)), z = _mm_setzero_ps(), m0 = ld(q), m1 = ld(q + 16), m2 = ld(q + 32);
            st(q, fma_(fma_(fma_(z, m0, lane(k, 0)), m1, z), m2, z));
            st(q + 16, fma_(fma_(fma_(z, m0, z), m1, lane(k, 0)), m2, z));
            st(q + 32, fma_(fma_(fma_(z, m0, z), m1, z), m2, lane(k, 0)));
        }
    }
    c->x[31] = sp, c->x[30] = lr;
}
/* f_81bc43e0(instances, out, n, first): 3x4 matrices of the bones' transforms */
NK_KERNEL(k_81bc43e0) {
    const uint8_t *o = P(c->x[0]);
    const uint64_t h = R64(o + 0x80), pose = h ? R64(P(h)) : 0;
    const uint32_t want = (uint32_t)c->x[2], first = (uint32_t)c->x[3];
    if (!pose || !want) { c->x[0] = 0; return 1; }
    const uint8_t *map = P(R64(o + 0x98));
    if (R32(map) <= first) { c->x[0] = 0; return 1; }
    const uint32_t have = R32(map) - first, n = want < have ? want : have;
    const uint8_t *ix = P(R64(map + 8)) + 2ull * first;
    if (UNLIKELY(!cull_ok())) return 0;            /* (the unit vectors of the scale) */
    const uint64_t x0 = c->x[0], out = c->x[1], ow = R64(o + 0x60), owner = ow ? R64(P(ow)) : 0;
    if (!P(pose + 0x58)[0x38]) {                   /* (f_837af4a8 is f_837af634 with a result) */
        c->x[0] = pose + 0x58;
        const int done = k_837af634(c);
        c->x[0] = x0;
        if (UNLIKELY(!done)) return 0;
    }
    const uint8_t *x = P(R64(P(pose + 0x58 + 0x18)));
    uint8_t *q = P(out);
    const F one = set1(1.0f), zero = _mm_setzero_ps();
    for (uint32_t i = 0; i < n; i++, q += 48) {
        if (R16(ix + 2 * i) & 0x8000) {
            bone_unmapped(c, x0, owner, first + i, pose, out + 48ull * i);
            x = P(R64(P(pose + 0x58 + 0x18)));
            continue;
        }
        const uint8_t *t = x + 48ull * R16(ix + 2 * i);
        const F r = ld(t + 16), s = ld(t + 32), tr = ld(t), r2 = add(r, r);
        const F xx = mul(r2, lane(r, 0)), yy = mul(r2, lane(r, 1)), ww = mul(r2, lane(r, 3)), zz = mul(lane(r2, 2), lane(r, 2));
        const F dg = sub(one, add(ROW(lane(yy, 1), lane(xx, 0), lane(xx, 0), zero), ROW(zz, zz, lane(yy, 1), zero)));   /* the diagonal */
        const F pa = ROW(lane(xx, 1), lane(xx, 2), lane(yy, 2), zero), pw = ROW(lane(ww, 2), lane(ww, 1), lane(ww, 0), zero);
        const F up = add(pa, pw), dn = sub(pa, pw);                         /* xy+zw xz+yw yz+xw | xy-zw xz-yw yz-xw */
        const F c0 = ROW(dg, up, lane(dn, 1), zero), c1 = ROW(dn, lane(dg, 1), lane(up, 2), zero);
        const F c2 = ROW(lane(up, 1), lane(dn, 2), lane(dg, 2), zero);
        const F ux = _mm_setr_ps(1, 0, 0, 0), uy = _mm_setr_ps(0, 1, 0, 0), uz = _mm_setr_ps(0, 0, 1, 0);
        const F sx = mul(s, ux), sy = mul(s, uy), sz = mul(s, uz);
#define COL(k) add(add(mul(c0, lane(k, 0)), mul(c1, lane(k, 1))), mul(c2, lane(k, 2)))
        F X = COL(sx), Yy = COL(sy), Z = COL(sz), T = tr;
#undef COL
        _MM_TRANSPOSE4_PS(X, Yy, Z, T);
        st(q, X), st(q + 16, Yy), st(q + 32, Z);
    }
    mark_run(out, 48ull * n);
    c->x[0] = n;
    return 1;
}

/* ==== batch 3: curve, bend, euler ================================================================================ */

/* 40-bit packed unit quaternions: three 12-bit parts, the place and the sign of the fourth (byte 4, bits 4-5 and 6) */
NK void unpack_quats(Ctx *c, const uint8_t *p, int n, F *o) {
    int32_t v[3][4];
    for (int i = 0; i < 4; i++) {                  /* (unused lanes repeat the last one) */
        const uint8_t *q = p + 5 * (i < n ? i : n - 1);
        v[0][i] = R16(q) & 0xfff, v[1][i] = R16(q + 1) >> 4, v[2][i] = R16(q + 3) & 0xfff;
    }
    F x[3];
    for (int k = 0; k < 3; k++) x[k] = mul(add(_mm_cvtepi32_ps(_mm_loadu_si128((const __m128i *)v[k])), bits1(0xc4ffe000u)), bits1(0x39b51b97u));
    const F d = sub(set1(1.0f), add(add(mul(x[0], x[0]), mul(x[1], x[1])), mul(x[2], x[2])));
    F e = rsqrte4(c, d);
    F w = pos_only(mul(d, mul(e, rsqrts(d, mul(e, e)))), d);
    F a = x[0], b = x[1], g = x[2];
    _MM_TRANSPOSE4_PS(a, b, g, w);
    const F r[4] = {a, b, g, w};                   /* (the three parts, then the fourth without its sign) */
    for (int i = 0; i < n; i++) {
        const uint32_t k = p[5 * i + 4];
        const F s = _mm_xor_ps(r[i], _mm_castsi128_ps(_mm_setr_epi32(0, 0, 0, (int)((k & 0x40) << 25))));
        switch (k >> 4 & 3) {
        case 0: o[i] = SW(s, 3, 0, 1, 2); break;
        case 1: o[i] = SW(s, 0, 3, 1, 2); break;
        case 2: o[i] = SW(s, 0, 1, 3, 2); break;
        default: o[i] = s;
        }
    }
}
NK F spline1(Ctx *c, F t, const float *k, const F *p) {
    const F a = sub(t, set1(k[0])), r = recip1(c, add(a, sub(set1(k[1]), t)));
    return fma_(p[0], sub(p[1], p[0]), mul(r, a));
}
NK F spline2(Ctx *c, F t, const float *k, const F *p) {
    const F k2 = sub(set1(k[2]), t), t1 = sub(t, set1(k[1])), t0 = sub(t, set1(k[0])), k3 = sub(set1(k[3]), t);
    const F r = recip1(c, add(k2, t1)), u = mul(r, k2), v = mul(t1, r);
    const F x = mul(u, recip1(c, add(k2, t0))), y = mul(v, recip1(c, add(k3, t1)));
    return fma_(fma_(mul(mul(x, k2), p[0]), p[1], add(mul(x, t0), mul(k3, y))), p[2], mul(t1, y));
}
NK F spline3(Ctx *c, F t, const float *kn, const F *pt) {          /* (f_837bff34) */
    const F k = _mm_loadu_ps(kn);
    const F a = sub(lane(k, 3), t), b = sub(t, lane(k, 2)), q = sub(t, lane(k, 1)), d = sub(t, lane(k, 0));
    const F e = sub(set1(kn[4]), t), f = sub(set1(kn[5]), t);
    const F r = recip4(c, add(ROW(a, a, b, a), ROW(b, q, e, d))), r2 = recip4(c, add(ROW(q, b, q, b), ROW(e, f, e, f)));
    const F rab = lane(r, 0), raq = lane(r, 1), rbe = lane(r, 2), rad = lane(r, 3), rqe = lane(r2, 0), rbf = lane(r2, 1);
    const F u = mul(mul(a, rab), raq), v = mul(mul(rab, b), rbe);
    const F x = mul(mul(a, u), rad), y = mul(add(mul(q, u), mul(v, e)), rqe), z = mul(mul(v, b), rbf);
    const F w1 = add(mul(x, d), mul(y, e)), w2 = add(mul(q, y), mul(f, z));
    return fma_(fma_(fma_(mul(mul(a, x), pt[0]), pt[1], w1), pt[2], w2), pt[3], mul(z, b));
}
/* f_837c1ca0(&stream, frame, kind, out; v0 = knot scale, v1 = time): a rotation of a compressed animation track */
NK_KERNEL(k_837c1ca0) {
    const uint32_t kind = (uint8_t)c->x[2];
    uint8_t *ps = P(c->x[0]), *out = P(c->x[3]);
    if (!kind) {
        st(out, _mm_setr_ps(0, 0, 0, 1));
        MARK(c->x[3], 16);
        return 1;
    }
    const uint64_t s = R64(ps);
    F q[4], r;
    uint64_t end;
    if (kind < 16) unpack_quats(c, P(s), 1, q), r = q[0], end = s + 5;
    else {
        const uint8_t *p = P(s), *k = p + 3;
        const uint32_t n = R16(p), d = p[2], t = (uint8_t)c->x[1];
        if (UNLIKELY(d - 1 > 2)) return 0;
        uint32_t at = n;
        if (k[n + 1] > t) {
            at = d;
            if (k[0] < t) {                        /* (the guest's own halving: it decides for equal knots) */
                uint32_t lo = d, hi = n + 1;
                for (;;) {
                    at = (lo + hi) >> 1;
                    if (k[at] > t) hi = at;
                    else if (k[at + 1] > t) break;
                    else lo = at;
                }
            }
        }
        float kn[8];
        const F scale = _mm_load1_ps((const float *)&c->vreg[0][0]), tm = _mm_load1_ps((const float *)&c->vreg[1][0]);
        uint64_t raw;
        memcpy(&raw, k + (int64_t)(int32_t)(at - d) + 1, 8);       /* (2d of them are used) */
        _mm256_storeu_ps(kn, _mm256_mul_ps(_mm256_cvtepi32_ps(_mm256_cvtepu8_epi32(_mm_cvtsi64_si128((int64_t)raw))), _mm256_set_m128(scale, scale)));
        const uint8_t *pt = k + n + d + 2;
        unpack_quats(c, pt + 5 * (int64_t)(int32_t)(at - d), (int)d + 1, q);
        r = d == 3 ? spline3(c, tm, kn, q) : d == 2 ? spline2(c, tm, kn, q) : spline1(c, tm, kn, q);
        end = s + 3 + n + d + 2 + 5ull * n + 5;
    }
    st(out, r);
    memcpy(ps, &end, 8);
    MARK(c->x[3], 16), MARK(c->x[0], 8);
    return 1;
}

/* f_83af0fe0(modifier, context, &pose): bends a chain of bones by an angle spread over them */
void f_83a61088(Ctx *A64_NOESC);   /* may this bone be used */
void f_83a5f3a0(Ctx *A64_NOESC);   /* fills the pose's missing bones */
void f_849278a0(Ctx *A64_NOESC);   /* sinf */
void f_849277c0(Ctx *A64_NOESC);   /* cosf */
enum { BEND_MAX = 32 };
typedef struct { uint64_t mod, base, bits; float half[BEND_MAX]; uint32_t sn[BEND_MAX], cs[BEND_MAX]; int n; } Bend;
static _Thread_local Bend bend;
NK uint32_t bone_at(const uint8_t *bits, int32_t w) {  /* the place of bone w among those the pose holds */
    if (!w || (int16_t)R16(bits + 0x26) < 1) return (uint32_t)w;
    if (w < 1) return 0;
    uint32_t n = 0, k = (uint32_t)w >> 5;
    for (uint32_t i = 0; i < k; i++) n += (uint32_t)__builtin_popcount(R32(bits + 4 * i));
    if (w & 31) n += (uint32_t)__builtin_popcount(R32(bits + 4 * k) & ((1u << (w & 31)) - 1));
    return n;
}
NK_KERNEL(bend_a) {                                /* the half angles */
    const uint8_t *s = P(bend.mod);
    const F n = _mm_set_ss((float)bend.n);
    F a = _mm_div_ss(_mm_mul_ss(_mm_load_ss((const float *)(s + 0x80)), bits1(0x3c8efa35u)), n);
    const int fade = s[0x88] == 1;
    if (fade) a = _mm_mul_ss(_mm_div_ss(_mm_set_ss(2.0f), n), a);
    for (int i = 0; i < bend.n; i++) {
        if (fade) a = _mm_div_ss(a, _mm_add_ss(_mm_set_ss((float)i), _mm_set_ss(0.5f)));
        _mm_store_ss(&bend.half[i], _mm_mul_ss(a, _mm_set_ss(0.5f)));
    }
    (void)c;
    return 1;
}
NK_KERNEL(bend_b) {
    const uint8_t *s = P(bend.mod), *bits = P(bend.bits), *list = P(R64(s + 0x90));
    uint8_t *x = P(bend.base);
    const uint32_t space = s[0x89], keep = s[0x8a];
    const F axis0 = ld(s + 0x70);
    F acc = _mm_setr_ps(0, 0, 0, 1);
    if (!space) {
        const int32_t m = (int32_t)R32(s + 0xa8);
        const uint8_t *up = m > 0 ? P(R64(s + 0xa0)) : 0;
        for (int32_t i = 0; i < m; i++) acc = qmul(ld(x + 48 * (int64_t)(int16_t)bone_at(bits, (int16_t)R16(up + 2 * (int64_t)i)) + 16), acc);
    }
    for (int i = 0; i < bend.n; i++) {
        F ax = axis0;
        if (!space) ax = qrot_half(_mm_xor_ps(acc, _mm_castsi128_ps(_mm_setr_epi32((int)0x80000000u, (int)0x80000000u, (int)0x80000000u, 0))), axis0), ax = add(ax, ax);
        const int64_t at = 48 * (int64_t)(int16_t)bone_at(bits, (int16_t)R16(list + 2 * i)) + 16;
        const F l = dot3(mul(ax, ax)), old = ld(x + at);
        F q = ins3(mul(mul(ax, pos_only(rsqrt1(c, l), l)), bits1(bend.sn[i])), bits1(bend.cs[i]));
        if (keep) q = space < 2 ? qmul(q, old) : space == 2 ? qmul(old, q) : old;
        st(x + at, q);
        MARK(bend.base + (uint64_t)at, 16);
        if (!space) acc = qmul(acc, q);
    }
    return 1;
}
static __attribute__((noinline)) int k_83af0fe0(Ctx *c) {
    const uint64_t s = c->x[0], cx = c->x[1], pp = c->x[2], sp = c->x[31], lr = c->x[30];
    const uint8_t *m = P(s), *h = P(R64(P(pp)));
    const int32_t a = (int16_t)R16(m + 0x84), b = (int16_t)R16(m + 0x86), hi = a > b ? a : b, lo = a > b ? b : a;
    const int32_t n = (int32_t)R32(m + 0x98);
    if ((int32_t)R32(h + 4) < 3 || (h[0x60] & 1) || (hi | lo) < 0 || !R16(h + 0x52) || n < 1) return 1;
    if (UNLIKELY(n > BEND_MAX || (c->fpcr & 0x06C8FF07u))) return 0;
    c->x[31] = sp - 0xb0, c->x[30] = 0x83af106cull;
    c->x[0] = pp, c->x[2] = (uint32_t)hi, c->x[3] = (uint32_t)lo;
    f_83a61088(c);
    int ok = c->x[0] & 1;
    if (ok && !m[0x89]) {
        c->x[0] = pp, c->x[1] = cx, c->x[2] = (uint32_t)lo, c->x[3] = 0, c->x[30] = 0x83af108cull;
        f_83a61088(c);
        ok = c->x[0] & 1;
    }
    if (ok) {
        c->x[0] = pp, c->x[1] = R64(P(cx) + 0x40), c->x[30] = 0x83af109cull;
        f_83a5f3a0(c);
        const uint64_t ha = R64(P(pp));
        h = P(ha);
        const int64_t nb = (int16_t)R16(h + 0x52), pad = (int32_t)R32(h + 4) >= 3 && !(h[0x60] & 1) ? (nb & ~3ll) + 4 : 0;
        bend.mod = s, bend.n = n, bend.base = ha + (uint64_t)(int64_t)(int32_t)R32(h + 0x54);
        bend.bits = bend.base + (uint64_t)(48 * nb + 4 * pad);
        bend_a(c);
        for (int i = 0; i < n; i++) {
            uint32_t u;
            memcpy(&u, &bend.half[i], 4);
            c->vreg[0][0] = u, c->vreg[0][1] = 0, c->x[30] = 0x83af1228ull;
            f_849278a0(c);
            bend.sn[i] = (uint32_t)c->vreg[0][0];
            c->vreg[0][0] = u, c->vreg[0][1] = 0, c->x[30] = 0x83af1234ull;
            f_849277c0(c);
            bend.cs[i] = (uint32_t)c->vreg[0][0];
        }
        bend_b(c);
    }
    c->x[31] = sp, c->x[30] = lr;
    return 1;
}

/* f_80d5cabc(v0, v1, v2 = angles; x8 = out): the 4x4 of three Euler angles */
NK_KERNEL(k_80d5cabc) {
    const F x = ROW(_mm_load_ss((const float *)&c->vreg[0][0]), _mm_load_ss((const float *)&c->vreg[1][0]),
                    _mm_load_ss((const float *)&c->vreg[2][0]), _mm_setzero_ps());
    const F t = mul(x, bits1(0x3e22f983u));
    if (UNLIKELY(_mm_movemask_ps(_mm_cmplt_ps(fabs_(t), set1(1e9f))) != 15)) return 0;      /* (the guest's conversion saturates) */
    const F one = set1(1.0f), neg = _mm_cmplt_ps(x, _mm_setzero_ps()), pi = bits1(0x40490fdbu), h = bits1(0x3fc90fdbu);
    const F turns = _mm_cvtepi32_ps(_mm_cvttps_epi32(add(t, _mm_blendv_ps(set1(0.5f), set1(-0.5f), neg))));
    F r = fma_(x, turns, bits1(0xc0c90fdbu));
    const F up = _mm_cmpgt_ps(r, h), dn = _mm_cmplt_ps(r, fneg_(h));
    const F sg = _mm_blendv_ps(one, set1(-1.0f), _mm_or_ps(up, dn));
    r = _mm_blendv_ps(_mm_blendv_ps(r, sub(fneg_(pi), r), dn), sub(pi, r), up);
    const F z = mul(r, r);
#define H(p, k) fma_(bits1(k), p, z)
    const F co = mul(sg, fma_(one, fma_(set1(-0.5f), H(H(H(bits1(0xb48bdd11u), 0x37cfb4c2u), 0xbab609aau), 0x3d2aaaa3u), z), z));
    const F si = mul(r, fma_(one, H(H(H(H(bits1(0xb2cd365bu), 0x3638b88eu), 0xb9500bf1u), 0x3c088886u), 0xbe2aaaabu), z));
#undef H
    const F zero = _mm_setzero_ps(), ns = fneg_(si), c0 = lane(co, 0), s0 = lane(si, 0);
    const F k0 = ld(P(0x84c45a10ull)), k4 = ld(P(R64(P(0x859df110ull)))), k22 = ld(P(0x84c45a00ull)), ky = ld(P(0x84c459f0ull));
    const F a = ROW(lane(co, 2), lane(si, 2), zero, zero), b = ROW(lane(ns, 2), lane(co, 2), zero, zero);
    const F d = ROW(lane(co, 1), zero, lane(ns, 1), zero), e = ROW(lane(si, 1), zero, lane(co, 1), zero), az = mul(a, zero);
    const F m3 = add(fma_(mul(a, lane(k0, 0)), k22, lane(k0, 2)), fma_(mul(b, lane(k0, 1)), k0, lane(k0, 3)));
    const F m0 = add(fma_(mul(a, lane(k4, 0)), k22, lane(k4, 2)), fma_(mul(b, lane(k4, 1)), k0, lane(k4, 3)));
    const F m1 = add(fma_(az, k22, s0), fma_(mul(b, c0), zero, k0)), m2 = add(fma_(az, k22, c0), fma_(mul(b, fneg_(s0)), zero, k0));
    uint8_t *o = P(c->x[8]);
#define M(v) add(fma_(mul(ky, lane(v, 1)), k0, lane(v, 3)), fma_(mul(d, lane(v, 0)), e, lane(v, 2)))
    st(o, M(m0)), st(o + 16, M(m1)), st(o + 32, M(m2)), st(o + 48, M(m3));
#undef M
    MARK(c->x[8], 64);
    return 1;
}

/* f_83636d60(links, step; v0 = factor): the cloth's bend links. Four particles a link; each is moved along a common
   direction by its weight and inverse mass, optionally towards a rest curvature, optionally not beyond a largest one */
void imp__ZN2nn2os11GetTlsValueENS0_7TlsSlotE(Ctx *A64_NOESC);
NK F rsqrt_1(Ctx *c, F x) { const F e = rsqrte1(c, x); return pos_only(mul(e, rsqrts(x, mul(e, e))), x); }   /* one Newton step */
NK_KERNEL(bend_links) {
    const uint8_t *s = P(c->x[0]), *st_ = P(c->x[1]), *mass = P(R64(P(R64(st_ + 0x18)) + 0x40)), *l = P(R64(s + 0x28));
    const uint64_t pa = R64(st_ + 0x20);
    uint8_t *p = P(pa);
    const int32_t n = (int32_t)R32(s + 0x30);
    const F f = _mm_load1_ps((const float *)&c->vreg[0][0]), lim = _mm_load1_ps((const float *)(s + 0x38));
    const int curved = s[0x3d], cut = s[0x3c];
    for (int32_t i = 0; i < n; i++, l += 0x20) {
        const uint32_t a = 16u * R16(l + 0x18), b = 16u * R16(l + 0x1a), k = 16u * R16(l + 0x1c), d = 16u * R16(l + 0x1e);
        const F x0 = ld(p + a), x1 = ld(p + b), x2 = ld(p + k), x3 = ld(p + d), w = ld(l);
        F t = fma_(fma_(fma_(mul(x0, lane(w, 0)), x1, lane(w, 1)), x2, lane(w, 2)), x3, lane(w, 3));
        F g = mul(_mm_load1_ps((const float *)(l + 0x10)), f);
        if (curved) {
            const F rest = _mm_load1_ps((const float *)(l + 0x14)), e0 = sub(x0, x2), e1 = sub(x3, x2), e2 = sub(x1, x2);
            const F n0 = cross_(e1, e0), n1 = cross_(e2, e1), l0 = dot3(mul(n0, n0)), l1 = dot3(mul(n1, n1)), le = dot3(mul(e1, e1));
            const F i0 = rsqrt_1(c, l0), i1 = rsqrt_1(c, l1), ss = add(mul(n0, i0), mul(n1, i1));
            const F q = mul(_mm_andnot_ps(_mm_cmpeq_ps(le, _mm_setzero_ps()), recip1(c, le)), mul(mul(l0, i0), mul(l1, i1)));
            const F dir = mul(q, mul(ss, rsqrt_1(c, dot3(mul(ss, ss)))));
            t = fma_(t, dir, rest);
            if (cut) { const F z = mul(rest, q); g = _mm_andnot_ps(_mm_cmpgt_ps(mul(z, z), lim), g); }
        }
        const F m = _mm_movelh_ps(_mm_unpacklo_ps(_mm_load_ss((const float *)(mass + a + 4)), _mm_load_ss((const float *)(mass + b + 4))),
                                  _mm_unpacklo_ps(_mm_load_ss((const float *)(mass + k + 4)), _mm_load_ss((const float *)(mass + d + 4))));
        const F h = mul(mul(w, g), m);
        st(p + a, fma_(x0, t, lane(h, 0)));        /* (one after the other: a link may name a particle twice) */
        st(p + b, fma_(ld(p + b), t, lane(h, 1)));
        st(p + k, fma_(ld(p + k), t, lane(h, 2)));
        st(p + d, fma_(ld(p + d), t, lane(h, 3)));
        MARK(pa + a, 16), MARK(pa + b, 16), MARK(pa + k, 16), MARK(pa + d, 16);
    }
    return 1;
}
static __attribute__((noinline)) int k_83636d60(Ctx *c) {
    const uint32_t f = (uint32_t)c->vreg[0][0];
    if ((c->fpcr & 0x06C8FF07u)) return 0;
    if ((f & 0x7fffffffu) <= 0x7f800000u && (f >> 31 || !f || (f < 0x00800000u && c->fpcr))) return 1;   /* (not above 0; a NaN goes on) */
    const uint64_t x0 = c->x[0], x1 = c->x[1], lr = c->x[30], v0 = c->vreg[0][0], v01 = c->vreg[0][1];
    c->x[0] = R32(P(0x86adca5cull)), c->x[30] = 0x83636dacull;
    imp__ZN2nn2os11GetTlsValueENS0_7TlsSlotE(c);   /* the thread's profiler streams: with room in this one, the lifted body records */
    const uint64_t t = c->x[0], r = t ? R64(P(t + 8ull * R16(P(0x86add444ull)))) : 0;
    c->x[0] = x0, c->x[1] = x1, c->x[30] = lr, c->vreg[0][0] = v0, c->vreg[0][1] = v01;
    if (r && R64(P(r + 0x10)) >= ((R64(P(r + 8)) + 0x17) & ~7ull)) return 0;
    return bend_links(c);
}

/* f_83f9cd4c(look, out, target, axis): the angle between two directions in degrees, all or about one axis, 0 outside
   the limits */
void f_849277a0(Ctx *A64_NOESC);   /* acosf */
void f_84927770(Ctx *A64_NOESC);   /* atan2f */
typedef struct { F a, b, arg[4], r[2]; int ask; } Look;
static _Thread_local Look look;
NK_KERNEL(look_a) {                                /* up to the arc functions: ask = how many (2 atan2f, 1 acosf) */
    uint8_t *s = P(c->x[0]);
    const uint8_t *t = P(c->x[2]);
    const uint32_t axis = (uint32_t)c->x[3];
    const F reach = _mm_load_ss((const float *)(t + 0x80)), zero = _mm_setzero_ps();
    F at = ld(t + 0x20);
    int keep = 0;
    if (_mm_comigt_ss(reach, zero) && t[0x30] && t[0x32]) {
        const F old = ld(s + 0xd0), d = sub(at, old);
        if (_mm_comilt_ss(dot3(mul(d, d)), _mm_mul_ss(reach, reach))) at = old, keep = 1;
    }
    if (!keep) st(s + 0xd0, at), MARK(c->x[0] + 0xd0, 16);
    F m0 = ld(t + 0x40), m1 = ld(t + 0x50), m2 = ld(t + 0x60), m3 = ld(t + 0x70);
    _MM_TRANSPOSE4_PS(m0, m1, m2, m3);             /* m1 = the second column, m2 = the third, m3 = the place */
    const F d = sub(at, m3);
    F a = mul(d, rsqrt_1(c, dot3(mul(d, d)))), b = mul(m2, rsqrt_1(c, dot3(mul(m2, m2))));
    look.ask = 0;
    if (!axis) {
        const F bb = mul(b, b), aa = mul(a, a);
        look.arg[0] = lane(b, 1), look.arg[1] = _mm_sqrt_ss(_mm_fmadd_ss(b, b, lane(bb, 2)));
        look.arg[2] = lane(a, 1), look.arg[3] = _mm_sqrt_ss(_mm_fmadd_ss(a, a, lane(aa, 2)));
        look.ask = 2;
        return 1;
    }
    look.r[0] = zero;
    if (axis != 1) return 1;
    a = _mm_insert_ps(a, a, 0x02);                 /* (y = 0) */
    const F la = dot3(mul(a, a)), eps = bits1(0x3a83126fu);
    if (_mm_comilt_ss(la, eps)) return 1;
    b = _mm_insert_ps(b, b, 0x02);
    if (_mm_comigt_ss(eps, dot3(mul(b, b)))) b = mul(m1, rsqrt_1(c, dot3(mul(m1, m1)))), b = _mm_insert_ps(b, b, 0x02);
    const F lb = dot3(mul(b, b));
    b = mul(b, pos_only(rsqrt1(c, lb), lb)), a = mul(a, pos_only(rsqrt1(c, la), la));
    F q = dot3(mul(a, b));
    const F one = set1(1.0f);
    q = _mm_comilt_ss(q, fneg_(one)) ? fneg_(one) : _mm_comigt_ss(q, one) ? one : q;
    look.a = a, look.b = b, look.arg[0] = q;
    if (_mm_comige_ss(fabs_(q), one)) look.r[0] = _mm_comigt_ss(q, zero) ? zero : bits1(0x40490fdbu), look.ask = 3;
    else look.ask = 1;
    return 1;
}
NK_KERNEL(look_b) {
    const uint8_t *s = P(c->x[0]), *t = P(c->x[2]);
    const uint32_t axis = (uint32_t)c->x[3];
    const F zero = _mm_setzero_ps(), deg = bits1(0x42652ee0u), most = _mm_set_ss((float)(int16_t)R16(s + 0xa0));
    uint32_t ok = t[0x30] && t[0x32];
    F r = look.r[0], mag;
    if (!axis) {
        const F b = _mm_mul_ss(look.r[0], deg), a = _mm_mul_ss(look.r[1], deg);
        r = _mm_sub_ss(a, b);
    } else if (look.ask) {
        const F z = _mm_fnmadd_ss(lane(look.a, 2), look.b, _mm_mul_ss(lane(look.b, 2), look.a));
        if (_mm_comilt_ss(z, zero)) r = fneg_(r);
        r = _mm_mul_ss(r, deg);
    }
    mag = fabs_(r);
    if (_mm_comigt_ss(mag, most)) ok = 0;
    else {
        const uint8_t *u = t + (axis ? 0x18 : 0x10), *v = s + (axis ? 0x98 : 0x90);
        F hi = _mm_load_ss((const float *)u), lo = _mm_load_ss((const float *)(u + 4));
        if (_mm_comilt_ss(hi, zero)) hi = _mm_load_ss((const float *)v);
        if (_mm_comilt_ss(lo, zero)) lo = _mm_load_ss((const float *)(v + 4));
        if (_mm_comigt_ss(r, fneg_(lo)) && _mm_comigt_ss(hi, r)) ok = 0;
    }
    _mm_store_ss((float *)P(c->x[1]), r);
    MARK(c->x[1], 4);
    c->x[0] = ok;
    return 1;
}
static __attribute__((noinline)) int k_83f9cd4c(Ctx *c) {
    const uint64_t x0 = c->x[0], x1 = c->x[1], x2 = c->x[2], x3 = c->x[3], sp = c->x[31], lr = c->x[30];
    if (!look_a(c)) return 0;
#define ASK(f, i, at) (c->x[30] = (at), c->vreg[0][1] = c->vreg[1][1] = 0, f(c), look.r[i] = bits1((uint32_t)c->vreg[0][0]))
#define ARG0(v) (c->vreg[0][0] = (uint32_t)_mm_cvtsi128_si32(_mm_castps_si128(v)))
#define ARG1(v) (c->vreg[1][0] = (uint32_t)_mm_cvtsi128_si32(_mm_castps_si128(v)))
    c->x[31] = sp - 0x60;
    if (look.ask == 2) {
        ARG0(look.arg[0]), ARG1(look.arg[1]), ASK(f_84927770, 0, 0x83f9cff0ull);
        ARG0(look.arg[2]), ARG1(look.arg[3]), ASK(f_84927770, 1, 0x83f9d020ull);
    } else if (look.ask == 1) ARG0(look.arg[0]), ASK(f_849277a0, 0, 0x83f9cfccull);
#undef ASK
#undef ARG0
#undef ARG1
    c->x[0] = x0, c->x[1] = x1, c->x[2] = x2, c->x[3] = x3, c->x[31] = sp, c->x[30] = lr;
    return look_b(c);
}

/* f_83a5f8a0(binding, source, weights, source's bones, n, flags, pose, pose's bones; v0 = weight): blends a layer of bone
   transforms into a pose, plainly counted or by both bone sets */
typedef struct { F t, q, s; } Xf;
NK void blend_bone(Ctx *c, int mode, uint8_t *d, const uint8_t *s, F a, F k7, F k16) {
    const F dt = ld(d), dq = ld(d + 16), ds = ld(d + 32), st0 = ld(s), sq = ld(s + 16);
    F t, q;
    if (mode == 1) t = qrot_half(sq, dt), t = add(st0, add(t, t)), q = qmul(sq, dq);
    else if (mode == 2) t = qrot_half(dq, st0), t = add(dt, add(t, t)), q = qmul(dq, sq);
    else {                                         /* (the pose's inverse, as the guest's constants make it) */
        const F p = mul(dq, k7);
        F r = fma_(add(dq, yzxy(fma_(mul(yzx(dq), k7), k16, dq))), k7, lane(dq, 3)), u;
        r = ins3(r, _mm_sub_ss(lane(p, 3), dot3(p)));
        t = add(fma_(mul(dt, set1(0.5f)), k7, dot3(mul(dt, k7))), yzxy(fma_(mul(yzx(dt), k7), k16, dt)));
        u = qrot_half(r, _mm_setzero_ps());
        t = add(add(st0, add(t, t)), add(u, u)), q = qmul(r, sq);
    }
    const F sc = mul(ds, ld(s + 32));
    const F sg = _mm_and_ps(_mm_cmplt_ps(dot4(mul(dq, q)), _mm_setzero_ps()), bits1(0x80000000u));
    const F m = fma_(mul(q, _mm_xor_ps(sg, a)), dq, sub(set1(1.0f), a));
    st(d, fma_(dt, sub(t, dt), a));
    st(d + 16, mul(m, rsqrt1(c, dot4(mul(m, m)))));
    st(d + 32, fma_(ds, sub(sc, ds), a));
}
NK_KERNEL(k_83a5f8a0) {
    const uint32_t f = (uint32_t)c->x[5];
    const int mode = f & 2 ? 1 : f & 4 ? 2 : f & 8 ? 3 : 0;
    const uint8_t *src = P(c->x[1]), *w = P(c->x[2]), *sb = P(c->x[3]), *pb = P(c->x[7]);
    uint8_t *d = P(c->x[6]);
    const F a = _mm_load1_ps((const float *)&c->vreg[0][0]), k7 = ld(P(0x84af5fd0ull)), k16 = ld(P(0x84af6490ull));
    if ((int16_t)R16(sb + 0x26) <= 0) {
        const int32_t n = (int32_t)c->x[4];
        if (n < 1) return 1;
        if (!mode) return 0;                       /* (the guest uses what is left in its registers) */
        for (int32_t i = 0; i < n; i++) blend_bone(c, mode, d + 48 * (int64_t)i, src + 48 * (int64_t)i, mul(_mm_load1_ps((const float *)(w + 4 * (int64_t)i)), a), k7, k16);
        mark_run(c->x[6], 48ull * (uint32_t)n);
        return 1;
    }
    const int32_t np = (int16_t)R16(pb + 0x26), last = (int16_t)R16(pb + 0x24) - 1;
    if (np < 1) return 1;
    if (!mode) return 0;
    const uint8_t *part = P(R64(P(c->x[0]) + 0x80));
    int32_t di = 0, si = 0;
    for (int32_t i = 0; i < np; i++) {
        if (!(R32(pb + 0x20 + 4 * (i >> 5)) >> (i & 31) & 1)) continue;
        const int32_t n = (int16_t)R16(part + 16 * (int64_t)i + 10);
        if (R32(sb + 0x20 + 4 * (i >> 5)) >> (i & 31) & 1) {
            const int32_t stop = (di > last ? di : last) - di;
            for (int32_t j = 0; j < n; j++) {
                blend_bone(c, mode, d + 48 * (int64_t)(di + j), src + 48 * (int64_t)(si + j), mul(_mm_load1_ps((const float *)(w + 4 * (int64_t)(si + j))), a), k7, k16);
                MARK(c->x[6] + 48ull * (uint32_t)(di + j), 48);
                if (j == stop) return 1;
            }
            si += n;
        }
        di += n;
    }
    return 1;
}

/* f_819e2320(effects, query): sums the active effects that match a query into three blocks of 91 numbers: 17 sums, 17
   products, 17 groups (sum, product, product), 5 whole numbers, 7 left at their start. An effect's record holds neighbours
   in other places than the blocks do: summed in record order, put in place at the end. The first and the third block
   always hold the same; effect 0x178 counts in the second one only */
void f_81d1de60(Ctx *A64_NOESC);   /* finds a row of the level factors */
void f_819f1628(Ctx *A64_NOESC);   /* does this effect answer this kind of query */
enum { ONE = 0x3f800000 };
static const uint32_t FX_REST[7] = {0, ONE, ONE, ONE, ONE, ONE, ONE};   /* not summed here: their start */
typedef struct { __m256 add[2], mul[2], gs[2], ga[2], gb[2]; __m128i n; F add2, mul2, gs2, ga2, gb2; uint32_t n4; } Sum;
static const _Alignas(32) uint32_t fx_none[0x100] = {   /* an effect without a record: factors 1, all else 0 */
    [0x38 / 4 ... 0x54 / 4] = ONE, [0x144 / 4] = 0x100, [0x1d0 / 4] = ONE, [0x1d4 / 4] = ONE, [0x200 / 4 ... 0x21c / 4] = ONE,
    [0x328 / 4 ... 0x34c / 4] = ONE, [0x3b8 / 4 ... 0x3cc / 4] = ONE};
static const uint8_t fx_at[16] = {0, 13, 14, 15, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12};   /* record order -> slot */
NK __m256 pair(F lo, F hi) { return _mm256_insertf128_ps(_mm256_castps128_ps256(lo), hi, 1); }
NK F ld1of(const uint8_t *p, int at4, int at1) {       /* lane 0 from one place, lanes 1 to 3 from another */
    return _mm_move_ss(ld(p + at4), _mm_load_ss((const float *)(p + at1)));
}
NK __m256 fx_sum(__m256 acc, __m128i lo, __m128i hi, __m256 t, __m256 k) {
    const __m256i n = _mm256_inserti128_si256(_mm256_castsi128_si256(lo), hi, 1);
    const __m256 f = _mm256_cvtepi32_ps(n), m = _mm256_castsi256_ps(_mm256_cmpgt_epi32(n, _mm256_setzero_si256()));
    return _mm256_fmadd_ps(k, _mm256_blendv_ps(f, _mm256_mul_ps(t, f), m), acc);
}
NK __m256 fx_mul(__m256 acc, __m256 v, __m256 k) {
    return _mm256_mul_ps(acc, _mm256_fmadd_ps(_mm256_add_ps(v, _mm256_set1_ps(-1.0f)), k, _mm256_set1_ps(1.0f)));
}
NK void fx_group(__m256 *s, __m256 *a, __m256 *b, __m256 v, uint32_t kind, __m256 k) {
    const __m256 one = _mm256_set1_ps(1.0f), zero = _mm256_setzero_ps(), lt = _mm256_cmp_ps(v, one, _CMP_NGE_UQ);
    const __m256 up = kind == 1 ? _mm256_andnot_ps(lt, _mm256_add_ps(v, _mm256_set1_ps(-1.0f))) : zero;
    *s = _mm256_add_ps(up, *s);
    if (kind == 1) *a = _mm256_mul_ps(_mm256_blendv_ps(one, v, lt), *a);
    *b = _mm256_mul_ps(k, kind == 0 ? _mm256_mul_ps(v, *b) : *b);
}
NK __m128i fx_int(__m128i n) {                         /* through a float and back, as the guest does */
    const F f = _mm_cvtepi32_ps(n);
    return _mm_xor_si128(_mm_cvttps_epi32(f), _mm_castps_si128(_mm_cmpge_ps(f, set1(2147483648.0f))));
}
NK void fx_add(Sum *z, const uint8_t *e, const uint8_t *p, F f0, F f1, F f2) {
    const __m256 k0 = pair(f0, f0), k1 = pair(f1, f1), k2 = pair(f2, f2);
    const uint32_t kind = p[0x145];
#define E1(at) _mm_load1_ps((const float *)(e + (at)))
#define I4(at) _mm_loadu_si128((const __m128i *)(p + (at)))
    const F t1 = mul(mul(mul(E1(0x18), E1(0x1c)), E1(0x10)), E1(0x14));
    const __m256 t = pair(t1, t1);
    z->add[0] = fx_sum(z->add[0], I4(0x58), I4(0x220), t, k1);
    z->add[1] = fx_sum(z->add[1], I4(0x350), _mm_castps_si128(ld1of(p, 0x3cc, 0x360)), t, k1);
    const __m128i n = _mm_cvtsi32_si128((int)R32(p + 0x1d8));
    const F f = _mm_cvtepi32_ps(n);
    z->add2 = _mm_fmadd_ss(f1, (int32_t)R32(p + 0x1d8) > 0 ? _mm_mul_ss(t1, f) : f, z->add2);
    z->mul[0] = fx_mul(z->mul[0], pair(ld(p + 0x48), ld(p + 0x210)), k0);
    z->mul[1] = fx_mul(z->mul[1], pair(ld(p + 0x33c), ld1of(p, 0x3c0, 0x34c)), k0);
    __m256 v = pair(_mm_load_ss((const float *)(p + 0x1d4)), _mm_setzero_ps()), w = _mm256_castps128_ps256(z->mul2);
    z->mul2 = _mm256_castps256_ps128(fx_mul(w, v, k0));
    fx_group(&z->gs[0], &z->ga[0], &z->gb[0], pair(ld(p + 0x38), ld(p + 0x200)), kind, k2);
    fx_group(&z->gs[1], &z->ga[1], &z->gb[1], pair(ld(p + 0x328), ld1of(p, 0x3b4, 0x338)), kind, k2);
    __m256 a = _mm256_castps128_ps256(z->gs2), b = _mm256_castps128_ps256(z->ga2), d = _mm256_castps128_ps256(z->gb2);
    fx_group(&a, &b, &d, pair(_mm_load_ss((const float *)(p + 0x1d0)), _mm_setzero_ps()), kind, k2);
    z->gs2 = _mm256_castps256_ps128(a), z->ga2 = _mm256_castps256_ps128(b), z->gb2 = _mm256_castps256_ps128(d);
    z->n = _mm_add_epi32(z->n, fx_int(I4(0x230)));
    z->n4 += (uint32_t)_mm_cvtsi128_si32(fx_int(_mm_cvtsi32_si128((int)R32(p + 0x240))));
#undef E1
#undef I4
}
NK void fx_put(uint8_t *o, const Sum *z) {
    const float *s = (const float *)z->add, *m = (const float *)z->mul, *g = (const float *)z->gs, *a = (const float *)z->ga, *b = (const float *)z->gb;
    float *q = (float *)o;
    for (int i = 0; i < 16; i++) {
        const int k = fx_at[i];
        q[k] = s[i], q[17 + k] = m[i];
        q[34 + 3 * k] = k == 6 ? 0.0f : g[i], q[35 + 3 * k] = k == 6 ? 1.0f : a[i], q[36 + 3 * k] = k == 6 ? 1.0f : b[i];   /* (the guest leaves group 6 out) */
    }
    _mm_store_ss(q + 16, z->add2), _mm_store_ss(q + 33, z->mul2);
    _mm_store_ss(q + 82, z->gs2), _mm_store_ss(q + 83, z->ga2), _mm_store_ss(q + 84, z->gb2);
    _mm_storeu_si128((__m128i *)(q + 85), z->n), memcpy(q + 89, &z->n4, 4);
    memcpy(q + 90, FX_REST, sizeof FX_REST);
}
/* is this effect's record one the query wants (f_819f1628's answer aside) */
NK int fx_wants(const uint8_t *p, uint32_t kind, uint32_t bits, uint32_t a, uint32_t b) {
    const uint32_t f = R32(p + 0x14e), id = R16(p + 0x146);
    if (((f >> 29 & 1) && !a) || ((f >> 28 & 1) && !b)) return 0;
    if (kind != 5 && id - 0x7b >= 4 && id != 0xba) return 1;
    return (id - 0x7b < 2 && (bits & 4)) || ((bits & 0xb4) && id == 0x7d) || ((bits & 0x4c) && id == 0x7e) || ((bits & 0x48) && id == 0xba);
}
NK_KERNEL(fx_run) {                                    /* x19 = effects, x20 = query, x21 = the level factors' row or 0 */
    const uint8_t *s = P(c->x[19]), *u = P(c->x[20]);
    const uint32_t kind = u[0x20], bits = R32(u + 0x24), wa = u[0x4ec], wb = u[0x4ed];
    const uint64_t world = R64(s + 0x2c0);
    const F one = set1(1.0f);
    F f0 = _mm_setzero_ps(), f1 = f0, f2 = f0;
    if (c->x[21]) {
        const uint8_t *w = P(c->x[21]);
        const F h = set1(0.01f);
#define H(at) mul(_mm_cvtepi32_ps(_mm_set1_epi32(R16(w + (at)))), h)
        f1 = H(0x1dc), f0 = H(0x1de), f2 = H(0x1e0);
#undef H
    }
    Sum z, y;
    memset(&z, 0, sizeof z);
    for (int i = 0; i < 2; i++) z.mul[i] = z.ga[i] = z.gb[i] = _mm256_set1_ps(1.0f);
    z.mul2 = z.ga2 = z.gb2 = one;
    int split = 0;
    for (uint64_t node = c->x[19] + 8; node; node = R64(P(node + 0x18)))
        for (uint64_t ea = R64(P(node)); ea; ea = R64(P(ea + 0x88))) {
            const uint8_t *e = P(ea), *p = (const uint8_t *)fx_none;
            const uint64_t pa = R64(e + 0x80);
            uint32_t id = 0;
            if (pa) {
                p = P(pa), id = R16(p + 0x146);
                const uint32_t d = id - 0x1da;
                if ((d <= 0x2b && (0x80000002001ull >> d & 1)) || id - 0x13d < 2 || id == 0xc5) continue;
            }
            if (R32(e + 0x20) & 0x800c0003u) continue;
            if (pa ? !fx_wants(p, kind, bits, wa, wb) : kind == 5) continue;
            c->x[0] = ea, c->x[1] = kind, c->x[2] = world, c->x[30] = 0x819e2948ull;
            f_819f1628(c);
            if (!(c->x[0] & 1)) continue;
            const int own = p[0x255] & 4;
            const F k0 = own ? f0 : one, k1 = own ? f1 : one, k2 = own ? f2 : one;
            if (UNLIKELY(id == 0x178)) {
                if (!split) y = z, split = 1;
                fx_add(&y, e, p, k0, k1, k2);
                continue;
            }
            fx_add(&z, e, p, k0, k1, k2);
            if (UNLIKELY(split)) fx_add(&y, e, p, k0, k1, k2);
        }
    const uint64_t o = c->x[20] + 0x3c;
    uint32_t g0 = 0, g1 = 0;                       /* three filler bytes a block: the guest copies what its stack held */
    memcpy(&g0, P(c->x[31] + 481), 3), memcpy(&g1, P(c->x[31] + 20), 3);
    fx_put(P(o), &z), fx_put(P(o + 0x184), split ? &y : &z), fx_put(P(o + 0x308), &z);
    memcpy(P(o + 361), &g0, 3), memcpy(P(o + 0x184 + 361), &g1, 3), memcpy(P(o + 0x308 + 361), &g1, 3);
    mark_run(o, 0x48c);
    return 1;
}
static __attribute__((noinline)) int k_819e2320(Ctx *c) {
    if (c->fpcr & 0x06C8FF07u) return 0;
    const uint64_t x0 = c->x[0], x1 = c->x[1], sp = c->x[31], lr = c->x[30], s19 = c->x[19], s20 = c->x[20], s21 = c->x[21];
    const uint64_t row = sp - 0x90 - 0x510 + 0x30;     /* the guest's own frame */
    uint8_t *l = P(row);
    const uint64_t key = R64(P(x1 + 0x10)), q[4] = {0xffffffffull, key >> 32, 0, 0};
    memcpy(l, q, sizeof q);
    c->x[31] = row - 0x30, c->x[0] = row, c->x[1] = key >> 32, c->x[2] = (uint32_t)key, c->x[30] = 0x819e2838ull;
    f_81d1de60(c);
    c->x[19] = x0, c->x[20] = x1, c->x[21] = R64(l + 0x10);
    const int r = fx_run(c);
    c->x[0] = x1 + 0x3c, c->x[19] = s19, c->x[20] = s20, c->x[21] = s21, c->x[31] = sp, c->x[30] = lr;
    return r;
}

/* ==== batch 4: lights ============================================================================================ */
/* f_842dcc18(light; v0 = dt): a dynamic light's step: fade, flicker, its place and target out of the inverse of its
   4x4. The light job of the render thread (f_842c3660) calls it once a light */
void f_842db700(Ctx *A64_NOESC);   /* flicker: 1 without one, else a draw from its random numbers */
NK F pick(__m256 v, int a, int b, int d) { return _mm256_castps256_ps128(_mm256_permutevar8x32_ps(v, _mm256_setr_epi32(a, b, d, 7, 7, 7, 7, 7))); }
NK_KERNEL(light_step) {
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
    const F r0 = ld(s + 0x180), r1 = ld(s + 0x190), r2 = ld(s + 0x1a0), r3 = ld(s + 0x1b0);
    F cx = r0, cy = r1, cz = r2, cw = r3;
    _MM_TRANSPOSE4_PS(cx, cy, cz, cw);
    const __m256 x = pair(cx, zero), y = pair(cy, zero), z = pair(cz, zero), w = pair(cw, zero);
    /* 2x2 minors of rows 02 03 12 13 01 23 (lanes 0 to 5), lane 7 = 0: columns z w, columns x y */
#define PERM(v, a, b, d, e, f, g) _mm256_permutevar8x32_ps(v, _mm256_setr_epi32(a, b, d, e, f, g, 7, 7))
#define MINORS(p, q) _mm256_fnmadd_ps(PERM(q, 0, 0, 1, 1, 0, 2), PERM(p, 2, 3, 2, 3, 1, 3), _mm256_mul_ps(PERM(p, 0, 0, 1, 1, 0, 2), PERM(q, 2, 3, 2, 3, 1, 3)))
    const __m256 m = MINORS(z, w), n = MINORS(x, y), nn = _mm256_xor_ps(n, _mm256_set1_ps(-0.0f)), mn = _mm256_xor_ps(m, _mm256_set1_ps(-0.0f));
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
    const F ka = mul(inv, a), kb = mul(inv, b), kd = mul(inv, d), ke = mul(inv, e);
    const uint8_t *eye = P(R64(P(R64(P(0x859e1d50ull)))) + 0xdd00);
    const F wv = _mm_load1_ps((const float *)(P(R64(P(0x859dff78ull))) + 0xc));
    const F g = _mm_movelh_ps(_mm_castsi128_ps(_mm_loadl_epi64((const __m128i *)eye)), _mm_load_ss((const float *)(eye + 8)));
    const F pos = ld(s + 0x200), far_ = add(pos, mul(ld(s + 0x1f0), set1(10.0f)));
    const F q0 = add(pos, g), q1 = add(far_, g);
#define THROUGH(q) fma_(fma_(fma_(mul(ka, lane(q, 0)), kb, lane(q, 1)), kd, lane(q, 2)), ke, wv)
    st(s + 0x10, ins3(THROUGH(q0), wv)), st(s + 0x20, ins3(THROUGH(q1), wv));
#undef THROUGH
    MARK(c->x[0] + 0x10, 32);
    return 1;
}
NK int light_steady(const uint8_t *s) { return !((R32(s + 0x284) | R32(s + 0x288)) & 0x7fffffffu); }   /* no flicker */
static __attribute__((noinline)) int k_842dcc18(Ctx *c) {
    uint8_t *s = P(c->x[0]);
    if (UNLIKELY(s[0x370])) {                      /* (a light that still looks for its table: reference counts, virtual calls) */
        const uint64_t t = R64(s + 0x3a8);
        if (!t || t == R64(P(R64(P(R64(P(R64(P(0x859e1398ull)))) + 0x610))))) return 0;
    }
    if (!light_step(c)) return 0;
    if (LIKELY(light_steady(s))) memcpy(s + 0x29c, &(uint32_t){ONE}, 4), MARK(c->x[0] + 0x29c, 4);
    else if (!rag_dry) {
        const uint64_t lr = c->x[30];
        c->x[0] += 0x270, c->x[30] = 0x842dcd80ull;
        f_842db700(c);
        c->x[30] = lr;
    }
    return 1;
}

/* ==== batch 4: the physics bodies' boxes ========================================================================= */

NK F fmax_(F a, F b) {                             /* FMAX: a NaN stays, +0 above -0 */
    return _mm_blendv_ps(_mm_and_ps(_mm_max_ps(a, b), _mm_max_ps(b, a)), add(a, b), _mm_cmpunord_ps(a, b));
}
NK __m128i to_int(F v) {                           /* FCVTZS: saturates, a NaN gives 0 */
    const __m128i r = _mm_xor_si128(_mm_cvttps_epi32(v), _mm_castps_si128(_mm_cmpge_ps(v, set1(2147483648.0f))));
    return _mm_and_si128(r, _mm_castps_si128(_mm_cmpord_ps(v, v)));
}
NK F ld2(const uint8_t *p) { return _mm_castsi128_ps(_mm_loadl_epi64((const __m128i *)p)); }
NK F some(F x) { return _mm_blendv_ps(x, set1(1.0f), _mm_cmple_ps(x, _mm_setzero_ps())); }   /* (its result is masked: keeps 0 out of the slow estimate) */
NK F length1(Ctx *c, F x2) {                       /* sqrt by one step, times 1.0001 */
    const F x = some(x2), e = rsqrte1(c, x);
    return pos_only(mul(mul(x, mul(e, rsqrts(x, mul(e, e)))), bits1(0x3f800347u)), x2);
}
/* one corner of the box as the broad phase keeps it: three numbers of 24 bits and a bit, the sort axis's next two last */
NK uint64_t box_key(__m128i v, uint32_t axis, int high) {   /* (the guest shifts the high corner with its sign) */
    uint32_t a[4];
    _mm_storeu_si128((__m128i *)a, v);
    const uint32_t p = a[axis + 1], q = a[2 - axis];
    return (uint64_t)((high ? (uint32_t)((int32_t)p >> 8) : p >> 8) | a[0] << 8) << 32 | (q | p << 24);
}
/* f_83e10c14(body, motion, properties, step, space, always): the body's swept box, kept while it still fits the old one.
   A fast-turning body (the box of both ends) and an unknown axis: the lifted body. */
NK_KERNEL(k_83e10c14) {
    const uint64_t body = c->x[0], mo = c->x[1], sp = c->x[31], lr = c->x[30];
    uint8_t *b = P(body), *m = P(mo);
    const uint8_t *step = P(c->x[3]), *q = P(c->x[4]);
    const uint32_t prop = R32(P(c->x[2]) + 28), axis = R32(q + 128), always = (uint32_t)c->x[5] & 1;
    if (UNLIKELY(axis > 2)) return 0;
    const F lin = ld(m + 64), ang = ld(m + 80), lin2 = dot3(mul(lin, lin)), ang2 = dot3(mul(ang, ang));
    const int corner = (prop & 0x380) == 128;
    if (!corner && prop >> 17 & 1) {
        const F t = ld2(step + 24);
        if (UNLIKELY(_mm_comigt_ss(ang2, _mm_mul_ss(bits1(0x3c33abb1u), _mm_mul_ss(t, t))))) return 0;
    }
    const uint64_t sh = R64(P(R64(b + 152) + 8 * (b[147] & 7))), box = sp - 256 + 48;
    c->x[31] = sp - 256, c->x[0] = sh, c->x[1] = body, c->x[2] = box, c->x[30] = 0x83e10c70ull;
    A64_ICALL(c, R64(P(R64(P(sh)) + 40)));
    c->x[31] = sp, c->x[30] = lr;
    const F zero = _mm_setzero_ps(), b0 = ld(P(box)), b1 = ld(P(box) + 16), half = mul(ld2(step + 88), set1(0.5f));
    const F dt = ld2(step + 48);
    F grow = fmax_(sub(bits1(R32(b + 60)), half), half);
    if (_mm_comigt_ss(ang2, zero)) {
        const F r = sub(bits1((uint32_t)R16(b + 172) << 16), bits1(R32(P(R64(b + 96)) + 28)));
        grow = add(grow, mul(fmax_(r, zero), fmin_(mul(dt, length1(c, ang2)), set1(1.0f))));
    }
    const F path = mul(dt, length1(c, lin2)), way = mul(lin, _mm_movelh_ps(dt, dt)), g4 = _mm_movelh_ps(grow, grow);
    F lo, hi;
    if (corner) {                                  /* a ball round the middle of the way */
        const F w2 = dot3(mul(way, way)), x = some(w2), mid = mul(way, set1(0.5f));
        const F h = pos_only(mul(mul(x, rsqrt1(c, x)), set1(0.5f)), w2);
        hi = add(b1, add(g4, add(mid, h))), lo = add(b0, sub(sub(mid, h), g4));
    } else lo = sub(fmin_(add(way, b0), b0), g4), hi = add(g4, fmax_(add(way, b1), b1));
    const F toint = ld2(step + 72);
    const __m128i reach = _mm_packus_epi32(to_int(mul(add(path, grow), toint)), to_int(mul(grow, toint)));
    const uint16_t r0 = (uint16_t)_mm_extract_epi16(reach, 0), r1 = (uint16_t)_mm_extract_epi16(reach, 4);
    memcpy(b + 124, &r0, 2), memcpy(b + 126, &r1, 2);
    const F inv = ld2(step + 16);
    uint32_t v[4];
    _mm_storeu_ps((float *)v, mul(lin, _mm_movelh_ps(inv, inv)));
    for (int i = 0; i < 3; i++) { const uint16_t h = (uint16_t)(v[i] >> 16); memcpy(m + 48 + 2 * i, &h, 2); }
    MARK(body + 124, 4), MARK(mo + 48, 6);
    const F off = ld(q + 80), scale = ld(q + 96), top = ld(q + 224);
#define CELL(x) to_int(fmin_(top, fmax_(mul(add(x, off), scale), zero)))
    uint64_t k0 = box_key(CELL(lo), axis, 0), k1 = box_key(CELL(hi), axis, 1);
    const uint64_t o0 = R64(b + 80), o1 = R64(b + 88);
    const F extra = bits1(R32(step + 104));
    int fresh = 1;
    if (!_mm_comigt_ss(extra, zero)) {
        if (k0 == o0 && k1 == o1) return 1;
    } else {
        const F f = mul(ld(m + 96), ld(m + 96)), r = mul(ld2(step + 24), extra);
        if (_mm_comigt_ss(mul(r, r), fmax_(dot3(f), lin2))) {
            const uint64_t over = 0x8000008000800000ull, big = 0x7ffef07ffe7ffef0ull, small_ = 0xfffffefffeffffffull;
            if (!(((o1 - k1) | (k0 - o0)) & over) && !(((big - k1) | (k0 + small_)) & over) && !always) return 1;
            k0 = box_key(CELL(sub(lo, extra)), axis, 0), k1 = box_key(CELL(add(hi, extra)), axis, 1);
            fresh = !(((k1 + small_) | (big - k0)) & over);
        }
    }
#undef CELL
    if (fresh) { const uint16_t w = R16(b + 72) | 0x10; memcpy(b + 72, &w, 2); MARK(body + 72, 2); }
    memcpy(b + 80, &k0, 8), memcpy(b + 88, &k1, 8);
    MARK(body + 80, 16);
    return 1;
}

#include "native_bind.h"
#include "native_slice.h"
#include "native_ray.h"
#include "native_ahead.h"

/* ==== the knob, the hooks and the check mode ===================================================================== */
#if !defined(NK_NO_HOOKS)
#include "nk_check.h"
ENTRY_HOOK(0x844e50a0) { return nk_go(c, K_844e50a0, k_844e50a0); }
ENTRY_HOOK(0x844e4ec0) { return nk_go(c, K_844e4ec0, k_844e4ec0); }
ENTRY_HOOK(0x83932384) { return nk_go(c, K_83932384, k_83932384); }
ENTRY_HOOK(0x83932a60) { return nk_go(c, K_83932a60, k_83932a60); }
ENTRY_HOOK(0x839338cc) { return nk_go(c, K_839338cc, k_839338cc); }
ENTRY_HOOK(0x83932c40) { return nk_go(c, K_83932c40, k_83932c40); }
ENTRY_HOOK(0x837af000) { return nk_go(c, K_837af000, k_837af000); }
ENTRY_HOOK(0x837af634) { return nk_go(c, K_837af634, k_837af634); }
ENTRY_HOOK(0x837af248) { return nk_go(c, K_837af248, k_837af248); }
ENTRY_HOOK(0x837bff34) { return nk_go(c, K_837bff34, k_837bff34); }
ENTRY_HOOK(0x80a6eb8c) { return nk_go(c, K_80a6eb8c, k_80a6eb8c); }
ENTRY_HOOK(0x8425b4c0) { return nk_go(c, K_8425b4c0, k_8425b4c0); }
ENTRY_HOOK(0x83e9c01c) { return nk_go(c, K_83e9c01c, k_83e9c01c); }
ENTRY_HOOK(0x80f2ab2c) { return nk_go(c, K_80f2ab2c, k_80f2ab2c); }
ENTRY_HOOK(0x8472ba80) { return nk_go(c, K_8472ba80, k_8472ba80); }
ENTRY_HOOK(0x83e0fe40) { return nk_go(c, K_83e0fe40, k_83e0fe40); }
ENTRY_HOOK(0x83e18040) { return nk_go(c, K_83e18040, k_83e18040); }
ENTRY_HOOK(0x81bc43e0) { return nk_go(c, K_81bc43e0, k_81bc43e0); }
ENTRY_HOOK(0x837c1ca0) { return nk_go(c, K_837c1ca0, k_837c1ca0); }
ENTRY_HOOK(0x83af0fe0) { return nk_go(c, K_83af0fe0, k_83af0fe0); }
ENTRY_HOOK(0x80d5cabc) { return nk_go(c, K_80d5cabc, k_80d5cabc); }
ENTRY_HOOK(0x83636d60) { return nk_go(c, K_83636d60, k_83636d60); }
ENTRY_HOOK(0x83f9cd4c) { return nk_go(c, K_83f9cd4c, k_83f9cd4c); }
ENTRY_HOOK(0x83a5f8a0) { return nk_go(c, K_83a5f8a0, k_83a5f8a0); }
ENTRY_HOOK(0x819e2320) { return nk_go(c, K_819e2320, k_819e2320); }
ENTRY_HOOK(0x842dcc18) { return nk_go(c, K_842dcc18, k_842dcc18); }
ENTRY_HOOK(0x840f6660) { return nk_go(c, K_840f6660, k_840f6660); }
ENTRY_HOOK(0x84911e60) { return nk_go(c, K_84911e60, k_84911e60); }
ENTRY_HOOK(0x843e1ea0) { return nk_go(c, K_843e1ea0, k_843e1ea0); }
ENTRY_HOOK(0x83e10c14) { return nk_go(c, K_83e10c14, k_83e10c14); }
ENTRY_HOOK(0x83d915a0) { return nk_go(c, K_83d915a0, k_83d915a0); }
ENTRY_HOOK(0x83d91c80) { return nk_go(c, K_83d91c80, k_83d91c80); }
ENTRY_HOOK(0x84507f60) { if (ra_on(RA_ITEMS)) ra_run_items(c); return 0; }
ENTRY_HOOK(0x844fd4e0) { if (ra_on(RA_RECORD)) ra_list(c); return 0; }
ENTRY_HOOK(0x84324110) { if (ra_on(RA_RECORD)) ra_draw(c->x[1]); return 0; }
ENTRY_HOOK(0x8430b250) { if (ra_on(RA_RECORD)) ra_draw(c->x[2]); return 0; }
ENTRY_HOOK(0x83e9b81c) { return nk_rag_args(c); }   /* (check mode only: the lifted f_83e9c01c's two velocities) */
#endif
#if defined(__clang__)
#pragma clang attribute pop
#endif
