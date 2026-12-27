/* f_843e1ea0(planes, box, exact): does a box touch the volume between six planes (group "slice"; worker threads, under
   f_843d65a0). With f_84726f80 (the eight corners, twelve triangles) and f_84728924 (triangle against box) inside. Pure: it
   only returns 0 or 1, so any odd value can still go to the lifted body at any point. Included by native_math.c. */
#pragma once
#define XYZ _mm_castsi128_ps(_mm_setr_epi32(-1, -1, -1, 0))
#define NEG_Y _mm_castsi128_ps(_mm_setr_epi32(0, (int)0x80000000u, 0, 0))
NK F dot3s(F a, F b) {                             /* (x + y) + z, lane 0 */
    const F p = mul(a, b);
    return _mm_add_ss(_mm_add_ss(p, _mm_movehdup_ps(p)), _mm_movehl_ps(p, p));
}
NK F xzyw(F a, F b) {                              /* (x + z) + (y + w), lane 0 */
    const F p = mul(a, b), h = add(p, _mm_movehl_ps(p, p));
    return _mm_add_ss(h, _mm_movehdup_ps(h));
}
/* the guest's cross product: lane 1 is taken the other way round and then negated */
NK F crossn(F a, F b) {
    const F r = sub(mul(SW(a, 1, 0, 0, 1), SW(b, 2, 2, 1, 0)), mul(SW(b, 1, 0, 0, 1), SW(a, 2, 2, 1, 0)));
    return _mm_and_ps(_mm_xor_ps(r, NEG_Y), XYZ);
}
NK int wild(F v) { return _mm_movemask_ps(_mm_cmpnlt_ps(fabs_(v), set1(536870912.0f))) != 0; }   /* 2^29 or more, or a NaN */
/* one box axis each lane: with unit axes and tame numbers the guest's nine cross products come to edge x point */
NK int apart(F e, F p, F q, F h) {
    const F e1 = SW(e, 1, 2, 0, 3), e2 = SW(e, 2, 0, 1, 3);
    const F s = sub(mul(e1, SW(p, 2, 0, 1, 3)), mul(e2, SW(p, 1, 2, 0, 3)));
    const F t = sub(mul(e1, SW(q, 2, 0, 1, 3)), mul(e2, SW(q, 1, 2, 0, 3)));
    const F r = add(mul(SW(h, 1, 2, 0, 3), fabs_(e2)), mul(SW(h, 2, 0, 1, 3), fabs_(e1)));
    const F m = _mm_or_ps(_mm_cmpgt_ps(_mm_min_ps(s, t), r), _mm_cmpgt_ps(fneg_(r), _mm_max_ps(s, t)));
    return (_mm_movemask_ps(m) & 7) != 0;
}
NK int touches(Ctx *c, F lo, F hi, F ctr, F h, F a, F b, F d) {   /* a triangle: a corner and two edges */
    const F ab = add(a, b), ac = add(a, d), one = set1(1.0f);
    const F mx = _mm_max_ps(_mm_max_ps(a, ab), ac), mn = _mm_min_ps(_mm_min_ps(a, ab), ac);
    if (_mm_movemask_ps(_mm_or_ps(_mm_cmpgt_ps(lo, mx), _mm_cmpgt_ps(mn, hi))) & 7) return 0;
    const F pa = sub(a, ctr), pb = sub(ab, ctr), pc = sub(ac, ctr);
    const F eb = sub(pb, pa), ecb = sub(pc, pb), ec = sub(pa, pc);
    F n = crossn(sub(ab, a), sub(ac, a));
    const F s = dot3s(n, n);
    if (UNLIKELY(_mm_comieq_ss(s, _mm_setzero_ps()))) n = _mm_setzero_ps();
    else {
        const F x = SW(s, 0, 0, 0, 0), r0 = rsqrte1(c, x), r1 = mul(r0, rsqrts(mul(r0, x), r0));
        n = mul(mul(r1, rsqrts(mul(x, r1), r1)), n);
    }
    const F ge = _mm_cmpge_ps(n, _mm_setzero_ps()), pl = ins3(n, _mm_sub_ss(_mm_setzero_ps(), dot3s(a, n)));
    if (_mm_comigt_ss(xzyw(pl, ins3(_mm_blendv_ps(hi, lo, ge), one)), _mm_setzero_ps())) return 0;
    if (_mm_comilt_ss(xzyw(pl, ins3(_mm_blendv_ps(lo, hi, ge), one)), _mm_setzero_ps())) return 0;
    return !(apart(eb, pa, pc, h) || apart(ecb, pa, pb, h) || apart(ec, pa, pb, h));
}
NK_KERNEL(slice_test) {
    const uint8_t *pl = P(c->x[0]), *bx = P(c->x[1]);
    const F raw0 = ld(bx), raw1 = ld(bx + 16), one = set1(1.0f), z = _mm_setzero_ps();
    const F lo = ins3(raw0, one), hi = ins3(raw1, one);
    int cut = 0;
    for (int i = 0; i < 6; i++) {
        const F p = ld(pl + 16 * i), ge = _mm_cmpge_ps(_mm_and_ps(p, XYZ), z);
        if (_mm_comigt_ss(xzyw(p, _mm_blendv_ps(hi, lo, ge)), z)) { c->x[0] = 0; return 1; }
        cut |= _mm_comigt_ss(xzyw(p, _mm_blendv_ps(lo, hi, ge)), z);
    }
    if (!(cut & c->x[2])) { c->x[0] = 1; return 1; }
    static const uint32_t unit[12] = {ONE, 0, 0, 0, 0, ONE, 0, 0, 0, 0, ONE, 0};    /* (the game fills these at its start) */
    if (UNLIKELY(memcmp(P(R64(P(0x859dff70ull))), unit, 12) || memcmp(P(0x86b23940ull), unit + 4, 12) || memcmp(P(0x86b23950ull), unit + 8, 12))) return 0;
    /* the corners: planes 4 or 5, 3 or 2, 0 or 1 */
    F k[8];
    int bad = wild(_mm_and_ps(raw0, XYZ)) | wild(_mm_and_ps(raw1, XYZ));
    for (int n = 0; n < 8; n++) {
        F X = ld(pl + 16 * (n & 1)), Y = ld(pl + 16 * (n & 2 ? 2 : 3)), Z = ld(pl + 16 * (n & 4 ? 5 : 4)), W = one;
        _MM_TRANSPOSE4_PS(X, Y, Z, W);
        const F q = crossn(Y, Z), r = crossn(X, W), det = SW(dot3s(X, q), 0, 0, 0, 0);
        if (_mm_comigt_ss(_mm_castsi128_ps(_mm_set1_epi32(0x34000000)), fabs_(det))) return 0;   /* (the guest leaves this corner as it was) */
        const F inv = _mm_div_ps(one, det);
        const F v = _mm_unpacklo_ps(_mm_unpacklo_ps(dot3s(W, q), dot3s(Y, r)), dot3s(Z, r));
        k[n] = _mm_blend_ps(sub(z, mul(inv, v)), mul(inv, v), 4);
        bad |= wild(_mm_and_ps(k[n], XYZ));
    }
    if (UNLIKELY(bad)) return 0;
    static const uint8_t tri[12][3] = {{0, 2, 1}, {1, 2, 3}, {5, 1, 3}, {5, 3, 7}, {5, 7, 6}, {5, 6, 4}, {4, 6, 2}, {4, 2, 0}, {4, 0, 1}, {4, 1, 5}, {2, 6, 7}, {2, 7, 3}};
    const F ctr = mul(add(raw0, raw1), set1(0.5f)), h = mul(sub(raw1, raw0), set1(0.5f));
    int t = 0;
    for (int i = 0; i < 12 && !t; i++) {
        const F o = k[tri[i][0]];
        t = touches(c, raw0, raw1, ctr, h, _mm_and_ps(o, XYZ), _mm_and_ps(sub(k[tri[i][1]], o), XYZ), _mm_and_ps(sub(k[tri[i][2]], o), XYZ));
    }
    c->x[0] = (uint64_t)t;
    return 1;
}
static int k_843e1ea0(Ctx *c) { return slice_test(c); }
