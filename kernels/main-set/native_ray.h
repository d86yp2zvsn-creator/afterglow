/* ==== batch 4: ray casts through the physics' box trees ===========================================================
   The walk and the box tests are native; filters, shapes and collectors are the game's, called in the same order with
   the same arguments, stack addresses and stack contents. Included by native_math.c. */
#pragma once
/* a guest call from a kernel, with the host's plain control register as lifted code expects it (a macro: one call cache a site) */
#define GUEST(lr_, call) do { \
        c->x[30] = (lr_); \
        const unsigned m_ = UNLIKELY(c->fpcr & 1u << 24) ? _mm_getcsr() : 0; \
        if (UNLIKELY(m_)) _mm_setcsr(m_ & ~0x8040u); \
        call; \
        if (UNLIKELY(m_)) _mm_setcsr(m_); \
    } while (0)
NK void put64(uint8_t *p, uint64_t v) { memcpy(p, &v, 8); }
NK void put32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
NK void st2(uint8_t *p, F v) { _mm_storel_epi64((__m128i *)p, _mm_castps_si128(v)); }
NK F lds(const uint8_t *p) { return _mm_load_ss((const float *)p); }
NK int tame(F v, float top) { return (_mm_movemask_ps(_mm_cmple_ps(fabs_(v), set1(top))) & 7) == 7; }   /* xyz: no NaN, not above top */
NK uint64_t vcall(uint64_t o, uint32_t at) { return R64(P(R64(P(o)) + at)); }

#define RAY_NONE 0x7fffffffu                       /* no second child: a leaf; no root: an empty tree */
typedef struct { uint32_t *p, n, cap, in[256]; } RayStack;
static __attribute__((noinline, cold)) void ray_more(RayStack *s) {
    uint32_t *p = malloc(8ull * s->cap);
    if (!p) abort();
    memcpy(p, s->p, 4ull * s->n);
    if (s->p != s->in) free(s->p);
    s->p = p, s->cap *= 2;
}
NK void ray_push(RayStack *s, uint32_t v) {
    if (UNLIKELY(s->n == s->cap)) ray_more(s);
    s->p[s->n++] = v;
}
typedef struct { __m256 o, inv, e; } Ray8;         /* the ray twice; -e and +e: how much the boxes grow */
NK Ray8 ray8(F o, F inv, F e) { return (Ray8){_mm256_set_m128(o, o), _mm256_set_m128(inv, inv), _mm256_set_m128(e, fneg_(e))}; }
/* eight 16-bit numbers, the box's low corner and its high corner (+ 1): where the ray crosses their planes */
NK __m256 ray_planes(__m128i b, __m256i one, __m256 o, __m256 inv, __m256 e, int grow) {
    __m256 v = _mm256_cvtepi32_ps(_mm256_add_epi32(_mm256_cvtepu16_epi32(b), one));
    if (grow) v = _mm256_add_ps(v, e);
    return _mm256_mul_ps(_mm256_sub_ps(v, o), inv);
}
#define RAY_ONE _mm256_setr_epi32(0, 0, 0, 0, 1, 1, 1, 1)
/* down from a node to the first leaf the ray reaches, the nearer child first; the other one waits on the stack */
NK int ray_leaf(const uint8_t *nodes, uint32_t *at, RayStack *s, const Ray8 *r, F far_, int grow, int64_t *leaf) {
    const __m256i one = RAY_ONE;
    const F lim = lane(far_, 0), zero = _mm_setzero_ps();
    uint32_t n = *at;
    for (;;) {
        const uint8_t *p = nodes + 32 * (int64_t)(int32_t)n;
        const uint32_t b = R32(p + 20), a = R32(p + 16);
        if (b == RAY_NONE) { *leaf = (int32_t)a; return 1; }
        const __m256 ta = ray_planes(_mm_loadu_si128((const __m128i *)(nodes + 32 * (int64_t)(int32_t)a)), one, r->o, r->inv, r->e, grow);
        const __m256 tb = ray_planes(_mm_loadu_si128((const __m128i *)(nodes + 32 * (int64_t)(int32_t)b)), one, r->o, r->inv, r->e, grow);
        const F a0 = _mm256_castps256_ps128(ta), a1 = _mm256_extractf128_ps(ta, 1), b0 = _mm256_castps256_ps128(tb), b1 = _mm256_extractf128_ps(tb, 1);
        const F na = _mm_min_ps(a0, a1), fa = _mm_max_ps(a0, a1), nb = _mm_min_ps(b0, b1), fb = _mm_max_ps(b0, b1);
        const F nl = _mm_unpacklo_ps(na, nb), nh = _mm_unpackhi_ps(na, nb), fl = _mm_unpacklo_ps(fa, fb), fh = _mm_unpackhi_ps(fa, fb);
        const F near_ = _mm_max_ps(_mm_max_ps(_mm_max_ps(nl, _mm_movehl_ps(nl, nl)), nh), zero);
        const F far2 = _mm_min_ps(_mm_min_ps(_mm_min_ps(fl, _mm_movehl_ps(fl, fl)), fh), lim);   /* (a NaN limit: no hit) */
        const int hit = _mm_movemask_ps(_mm_cmpge_ps(far2, near_)) & 3;
        if (hit == 3) {
            const int a_first = _mm_comilt_ss(near_, _mm_movehdup_ps(near_));
            ray_push(s, a_first ? b : a), n = a_first ? a : b;
        } else if (hit) n = hit & 1 ? a : b;
        else if (s->n) n = s->p[--s->n];
        else return 0;
    }
}
/* four entries of a leaf: where the ray enters and leaves their boxes */
NK void ray_four(__m128i a, __m128i b, __m128i d, __m128i e, const Ray8 *r, int grow, F *near_, F *far_) {
    const __m256i one = RAY_ONE;
    const __m128i l0 = _mm_unpacklo_epi16(a, b), l1 = _mm_unpacklo_epi16(d, e), h0 = _mm_unpackhi_epi16(a, b), h1 = _mm_unpackhi_epi16(d, e);
    const __m128i lxy = _mm_unpacklo_epi32(l0, l1), lz = _mm_unpackhi_epi32(l0, l1), hxy = _mm_unpacklo_epi32(h0, h1), hz = _mm_unpackhi_epi32(h0, h1);
#define AX(v, i) _mm256_permute_ps(v, 0x55 * (i))
    const __m256 x = ray_planes(_mm_unpacklo_epi64(lxy, hxy), one, AX(r->o, 0), AX(r->inv, 0), AX(r->e, 0), grow);
    const __m256 y = ray_planes(_mm_unpackhi_epi64(lxy, hxy), one, AX(r->o, 1), AX(r->inv, 1), AX(r->e, 1), grow);
    const __m256 z = ray_planes(_mm_unpacklo_epi64(lz, hz), one, AX(r->o, 2), AX(r->inv, 2), AX(r->e, 2), grow);
#undef AX
    const F x0 = _mm256_castps256_ps128(x), x1 = _mm256_extractf128_ps(x, 1), y0 = _mm256_castps256_ps128(y), y1 = _mm256_extractf128_ps(y, 1);
    const F z0 = _mm256_castps256_ps128(z), z1 = _mm256_extractf128_ps(z, 1);
    *near_ = _mm_max_ps(_mm_max_ps(_mm_min_ps(x0, x1), _mm_min_ps(y0, y1)), _mm_max_ps(_mm_min_ps(z0, z1), _mm_setzero_ps()));
    *far_ = _mm_min_ps(_mm_min_ps(_mm_max_ps(x0, x1), _mm_max_ps(y0, y1)), _mm_max_ps(z0, z1));
}
/* 1/d with a huge number for 0; d's zeros become +0 */
NK F ray_inverse(Ctx *c, F *d) {
    const F z = _mm_cmpeq_ps(*d, _mm_setzero_ps());
    *d = _mm_andnot_ps(z, *d);
    return _mm_blendv_ps(recip4(c, _mm_blendv_ps(*d, set1(1.0f), z)), bits1(0x7f7fffeeu), z);
}
/* the ray in a body's space: origin, direction (its length limit in lane 3), inverse; the direction is returned */
NK F ray_local(Ctx *c, const uint8_t *body, F o, F d, F lim, uint8_t *out) {
    const F m0 = ld(body), m1 = ld(body + 16), m2 = ld(body + 32), lo = _mm_unpacklo_ps(m0, m1), hi = _mm_unpackhi_ps(m0, m1);
    const F X = _mm_movelh_ps(lo, m2), Y = _mm_shuffle_ps(lo, m2, _MM_SHUFFLE(3, 1, 3, 2)), Z = _mm_shuffle_ps(hi, m2, _MM_SHUFFLE(3, 2, 1, 0));
    const F r = sub(o, ld(body + 48));
    F D = ins3(add(mul(Z, lane(d, 2)), add(mul(X, lane(d, 0)), mul(Y, lane(d, 1)))), lim);
    const F inv = ray_inverse(c, &D);
    st(out, add(mul(Z, lane(r, 2)), add(mul(X, lane(r, 0)), mul(Y, lane(r, 1)))));
    st(out + 16, D), st(out + 32, inv);
    return D;
}
/* the result the shape's test fills in, 16 bytes of the body before it: fresh for each leaf */
NK void ray_result(uint8_t *k) {
    const __m128i z = _mm_setzero_si128();
    const uint16_t none = 0xffff;
    memcpy(k, &none, 2), put32(k + 4, 0), put64(k + 8, 0);
    uint8_t *r = k + 16;
    _mm_storeu_si128((__m128i *)r, z), put64(r + 0x10, 0), put32(r + 0x18, ~0u);
    _mm_storeu_si128((__m128i *)(r + 0x1c), z), put64(r + 0x29, 0), put64(r + 0x34, 0);
    st(r + 0x40, set1(1.0f)), _mm_storeu_si128((__m128i *)(r + 0x50), z);
}
NK void ray_body(uint8_t *k, uint64_t body, const uint8_t *b) {
    memcpy(k, b + 0x6a, 2), memcpy(k + 4, b + 0x6c, 4), memcpy(k + 8, b + 0xa0, 8);
    put64(k + 0x10, body), memcpy(k + 0x18, b + 0x60, 8), put64(k + 0x30, body);
}
NK uint32_t ray_id(const uint8_t *e) { return R16(e + 6) | (uint32_t)e[14] << 16; }

/* the check mode runs a cast twice: only for collectors that keep one closest hit in themselves (others append to a list) */
NK int ray_twice(uint64_t col) {
    const uint64_t v = R64(P(col));
    return v == 0x85964f70ull || v == 0x856ff098ull || v == 0x857231d0ull;
}

/* f_83d915a0(tree, root, ray in the tree's space, query, dir (its limit in lane 3), limit): a ray against one tree */
NK_KERNEL(k_83d915a0) {
    const uint8_t *t = P(c->x[0]);
    const uint64_t q = c->x[3], sp = c->x[31], fp = c->x[29], lr = c->x[30];
    uint8_t *qp = P(q);
    const int empty = R32(t + 32) == RAY_NONE;
    if (UNLIKELY(rag_dry) && !ray_twice(R64(qp + 0xb0))) return 0;
    const uint8_t *ray = P(c->x[2]), *ray4 = P(R64(qp + 0xa0));
    if (!empty && UNLIKELY(!tame(ld(ray), 1e30f) || !tame(ld(ray + 32), 3.4028235e38f) || !tame(ld(ray4), 1e30f) || !tame(ld(ray4 + 32), 3.4028235e38f))) return 0;
    st2(qp + 0x20, fmin_(lane(ld((const uint8_t *)c->vreg[0]), 3), ld((const uint8_t *)c->vreg[1])));
    if (empty) return 1;
    const uint64_t frame = sp - 0x60, k = frame - 0xa0;
    const Ray8 r = ray8(ld(ray), ld(ray + 32), _mm_setzero_ps());
    const uint8_t *nodes = P(R64(t)), *leaves = P(R64(t + 0x30));
    uint32_t at = (uint32_t)c->x[1];
    int64_t leaf;
    RayStack s;
    s.p = s.in, s.n = 0, s.cap = sizeof s.in / 4;
    c->x[29] = frame, c->x[31] = sp - 0x370;
    while (ray_leaf(nodes, &at, &s, &r, lds(qp + 0x20), 0, &leaf)) {
        const uint8_t *L = leaves + 512 * leaf;
        const int64_t n = (int32_t)R32(L);
        int fresh = 0;
        /* (the last four entries first, then from the first on) */
        for (int64_t i = 0, g = n > 4 ? n - 4 : 0; i < n; g = i, i += 4) {
            const uint8_t *e = L + 16 + 16 * g;
            const F d2 = ld2(qp + 0x20), lim = _mm_movelh_ps(d2, d2);
            const Ray8 r4 = ray8(ld(ray4), ld(ray4 + 32), _mm_setzero_ps());
            F near_, far_;
#define E(j) _mm_loadu_si128((const __m128i *)(e + 16 * (j)))
            ray_four(E(0), E(1), E(2), E(3), &r4, 0, &near_, &far_);
#undef E
            uint32_t hit = (uint32_t)_mm_movemask_ps(_mm_cmpge_ps(_mm_min_ps(far_, lim), near_));
            if (n - i < 4) hit &= (1u << (n - i)) - 1;
            for (; hit; hit &= hit - 1) {
                const uint64_t body = R64(qp + 0xa8) + 0xb0ull * ray_id(e + 16 * __builtin_ctz(hit));
                const uint8_t *b = P(body);
                if (R32(b + 0x78) == ~0u) continue;
                const uint64_t filter = R64(qp + 0x38);
                if (filter) {
                    c->x[0] = filter, c->x[1] = 1, c->x[2] = q + 0x40, c->x[3] = body;
                    GUEST(0x83d91a40ull, A64_ICALL(c, vcall(filter, 0x30)));
                    if (!(c->x[0] & 1)) continue;
                }
                const uint64_t col = R64(qp + 0xb0), shape = R64(b + 0x60);
                const F D = ray_local(c, b, ld(qp), ld(qp + 16), lds(qp + 0x20), qp + 0x60);
                if (!fresh) ray_result(P(k)), fresh = 1;
                ray_body(P(k), body, b);
                st2(P(col + 16), fmin_(ld2(P(col + 16)), lane(D, 3)));
                const uint64_t mod = R64(qp + 0x30), flags = R64(qp + 0x28);
                uint64_t info = k;
                if (mod && P(mod + 0x14)[0] & 1) {
                    info = frame - 0x28;
                    memcpy(P(info), P(k), 16);
                    c->x[0] = mod, c->x[1] = 1, c->x[2] = body, c->x[3] = shape, c->x[4] = info;
                    GUEST(0x83d91b50ull, A64_ICALL(c, vcall(mod, 0x20)));
                }
                c->x[0] = shape, c->x[1] = flags, c->x[2] = q + 0x30, c->x[3] = info, c->x[4] = k + 16, c->x[5] = col;
                GUEST(0x83d919c8ull, A64_ICALL(c, vcall(shape, 0xc0)));
                const uint8_t *cp = P(R64(qp + 0xb0));
                memcpy(qp + 0x20, cp + 16, 8);
                if (cp[0x18]) goto out;
            }
        }
        if (!s.n) break;
        at = s.p[--s.n];
    }
out:
    if (UNLIKELY(s.p != s.in)) free(s.p);
    c->x[29] = fp, c->x[30] = lr, c->x[31] = sp;
    return 1;
}

void f_83def394(Ctx *A64_NOESC), f_83943e20(Ctx *A64_NOESC), f_83dfd1d0(Ctx *A64_NOESC);
/* f_83d91c80(world, query, place and way, x3, collector, x5, two temporary objects or 0): a shape swept through the layers' trees */
NK_KERNEL(k_83d91c80) {
    uint64_t in[9];
    memcpy(in, c->x, sizeof in);
    const F v0 = ld((const uint8_t *)c->vreg[0]), v1 = ld((const uint8_t *)c->vreg[1]);
    const uint64_t sp0 = c->x[31], fp = c->x[29], lr = c->x[30], frame = sp0 - 0x60, sp = sp0 - 0x7a0, Q = sp + 0x90, k = frame - 0x90;
    const uint64_t query = in[1], col = in[4], pair = in[6];
    const uint8_t *w = P(in[0]), *u = P(query), *way = P(in[2]);
    uint8_t *S = P(sp), *cp = P(col);
    if (UNLIKELY(rag_dry) && !ray_twice(col)) return 0;
    c->x[29] = frame, c->x[31] = sp;
    uint64_t tmp0, tmp1;
    if (pair) tmp0 = R64(P(pair + 8)), tmp1 = R64(P(pair + 16));
    else {
        tmp0 = sp + 0x3a0, tmp1 = sp + 0x2a0;
        c->vreg[0][0] = c->vreg[0][1] = 0, c->x[0] = tmp0, c->x[30] = 0x83d91cdcull, f_83def394(c);
        c->vreg[0][0] = c->vreg[0][1] = 0, c->x[0] = tmp1, c->x[30] = 0x83d91cecull, f_83def394(c);
    }
    const uint64_t shape0 = R64(u + 0x28);
    memcpy(S + 0x260, way, 48), memcpy(S + 0x290, u + 0x30, 16);
    memcpy(c->vreg[0], S + 0x280, 16), memcpy(c->vreg[1], S + 0x290, 16);
    c->x[0] = shape0, c->x[1] = sp + 0x260, c->x[2] = sp + 0x240;
    GUEST(0x83d91d20ull, A64_ICALL(c, vcall(shape0, 0x28)));

    const F from = ld(u + 0x30), dir = ld(u + 0x40), off = ld(w + 0xd0), scale = ld(w + 0xe0);
    const F rad = lane(_mm_max_ss(lds(u + 0x9c), lds(u + 0x68)), 0);
    const F hi = add(ld(S + 0x250), rad), lo = sub(ld(S + 0x240), rad), half = set1(0.5f);
    const F l = mul(add(off, lo), scale), h = mul(add(off, hi), scale);
    const F mid = mul(add(l, h), half), ext = mul(sub(h, l), half);
    F d = ins3(mul(scale, dir), _mm_setzero_ps());
    const F inv = ray_inverse(c, &d);
    const int32_t layers = (int32_t)R32(w + 0x88);
    if (layers >= 1 && UNLIKELY(!tame(mid, 1e30f) || !tame(ext, 1e30f) || !tame(inv, 3.4028235e38f))) {   /* (nothing but this frame was written) */
        memcpy(c->x, in, sizeof in), c->x[29] = fp, c->x[30] = lr, c->x[31] = sp0;
        st((uint8_t *)c->vreg[0], v0), st((uint8_t *)c->vreg[1], v1);
        return 0;
    }
    const uint64_t own = R64(u + 0x70), filter = R64(u + 8), filter_arg = R64(u + 0x18), bodies = R64(w + 0x10);
    st(S + 0x90, from), st(S + 0xa0, dir), st(S + 0xb0, ext);
    st2(S + 0xc0, fmin_(lane(dir, 3), ld2(cp + 16)));
    put64(S + 0xc8, in[3]), put64(S + 0xd0, tmp0), put64(S + 0xd8, tmp1), put64(S + 0xe0, 0x100000000ull);
    memcpy(S + 0xf0, u, 48);                       /* (0, 8, 10, 18, 20, 28) */
    st(S + 0x120, from), st(S + 0x130, dir), st(S + 0x140, ld(u + 0x50));
    memcpy(S + 0x150, u + 0x60, 64);
    put64(S + 0x190, sp + 0x210), put64(S + 0x198, bodies), put64(S + 0x1a0, col), put64(S + 0x1a8, in[5]);
    put64(S + 0x1b0, own), put64(S + 0x1b8, shape0), put64(S + 0x1c0, 0), put32(S + 0x1c8, ~0u);
    memset(S + 0x1cc, 0, 0x15), put64(S + 0x1d0, sp + 0x260), put64(S + 0x1e4, 0);
    st(S + 0x1f0, set1(1.0f)), put64(S + 0x200, 0), put64(S + 0x208, 0);
    st(S + 0x210, mid), st(S + 0x220, d), st(S + 0x230, inv), st(S + 0x240, lo), st(S + 0x250, hi);
    if (layers < 1) goto out;

    const Ray8 r = ray8(mid, inv, ext);
    const uint8_t mask = u[0x24];
    RayStack s;
    s.p = s.in, s.cap = sizeof s.in / 4;
    for (uint32_t layer = 0; (int32_t)R32(w + 0x88) > (int32_t)(layer & 255); layer++) {
        if (cp[0x18]) break;
        if (!(w[0x60 + (layer & 255)] & mask)) continue;
        if (filter) {
            c->x[0] = filter, c->x[1] = 2, c->x[2] = layer, c->x[3] = filter_arg;
            GUEST(0x83d91f80ull, A64_ICALL(c, vcall(filter, 0x28)));
            if (!(c->x[0] & 1)) continue;
        }
        const uint8_t *t = P(R64(w + 0x20 + 8 * (layer & 255)));
        uint32_t at = R32(t + 32);
        if (at == RAY_NONE) continue;
        const uint8_t *nodes = P(R64(t)), *leaves = P(R64(t + 0x30));
        int64_t leaf;
        s.n = 0;
        while (ray_leaf(nodes, &at, &s, &r, lds(S + 0xc0), 1, &leaf)) {
            const uint8_t *L = leaves + 512 * leaf;
            const int64_t n = (int32_t)R32(L);
            int fresh = 0;
            for (int64_t i = 0; i < n; i += 4) {
                const uint8_t *e = L + 16 + 16 * i;
                const int64_t m = n - i;           /* (missing ones repeat the last) */
                F near_, far_;
                float from4[4];
#define E(j) _mm_loadu_si128((const __m128i *)(e + 16 * (m > (j) ? (j) : m - 1)))
                ray_four(E(0), E(1), E(2), E(3), &r, 1, &near_, &far_);
#undef E
                uint32_t hit = (uint32_t)_mm_movemask_ps(_mm_cmpge_ps(far_, near_));
                if (m < 4) hit &= (1u << m) - 1;
                if (!hit) continue;
                _mm_storeu_ps(from4, near_);
                for (; hit; hit &= hit - 1) {
                    const int j = __builtin_ctz(hit);
                    if (!_mm_comige_ss(lds(cp + 16), _mm_load_ss(&from4[j]))) continue;   /* (the limit shrinks with each hit) */
                    const uint64_t body = bodies + 0xb0ull * ray_id(e + 16 * j);
                    const uint8_t *b = P(body);
                    if (own) {
                        const uint32_t g0 = R32(P(own + 0x70)), g1 = R32(b + 0x70);
                        if (g0 == g1) continue;
                        if (filter) {
                            c->x[0] = filter, c->x[1] = 2, c->x[2] = g0, c->x[3] = g1;
                            GUEST(0x83d923a8ull, A64_ICALL(c, vcall(filter, 0x38)));
                            if (!(c->x[0] & 1)) continue;
                        }
                    }
                    if (filter) {
                        c->x[0] = filter, c->x[1] = 2, c->x[2] = Q + 0x70, c->x[3] = body;
                        GUEST(0x83d923e0ull, A64_ICALL(c, vcall(filter, 0x30)));
                        if (!(c->x[0] & 1)) continue;
                    }
                    ray_local(c, b, ld(S + 0x90), ld(S + 0xa0), lds(S + 0xc0), S + 0x120);
                    if (!fresh) ray_result(P(k)), fresh = 1;
                    ray_body(P(k), body, b);
                    c->x[0] = Q + 0x38, c->x[1] = Q + 0x60, c->x[2] = Q + 0x120, c->x[3] = R64(b + 0x60);
                    c->x[4] = k, c->x[5] = k + 16, c->x[6] = col, c->x[7] = in[5];
                    GUEST(0x83d922acull, f_83dfd1d0(c));
                    memcpy(S + 0xc0, cp + 16, 8);
                    if (cp[0x18]) goto done;       /* (the next layer's check ends the search too) */
                }
            }
            if (!s.n) break;
            at = s.p[--s.n];
        }
    }
done:
    if (UNLIKELY(s.p != s.in)) free(s.p);
    if (!R32(S + 0xe4)) {
        c->x[0] = R64(S + 0xd0), c->x[30] = 0x83d924a8ull, f_83943e20(c);
        c->x[0] = R64(S + 0xd8), c->x[30] = 0x83d924b0ull, f_83943e20(c);
    }
out:
    c->x[29] = fp, c->x[30] = lr, c->x[31] = sp0;
    return 1;
}
