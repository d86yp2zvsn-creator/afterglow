/* f_840f6660: binds what changed for one draw or dispatch (group "bind"). Included by native_math.c.
   Writes go through the W functions: with `dry` (check mode) they keep the old bytes so that the lifted body can follow. */
#pragma once
static inline uint32_t nk_clz32(uint32_t v) { return v ? (uint32_t)__builtin_clz(v) : 32u; }
#define GLOB_ALIGN 0x86b2f7c4ull                   /* the alignment of the scratch arrays */
#define GLOB_POOL_ADDRESS 0x86b2f858ull            /* nvnMemoryPoolGetBufferAddress */
#define GLOB_BUFFER_ADDRESS 0x86b2e670ull          /* nvnBufferGetAddress */
enum { JR_MAX = 4096, JR_BYTES = 1 << 18 };
typedef struct { int n, bail; uint32_t used; struct { uint64_t a; uint32_t len, off; } e[JR_MAX]; uint8_t was[JR_BYTES], got[JR_BYTES]; } Journal;
static _Thread_local Journal *jr;
static __attribute__((noinline, cold)) int jr_keep(uint64_t a, uint32_t n) {
    if (jr->bail || jr->n == JR_MAX || jr->used + n > JR_BYTES) { jr->bail = 1; return 0; }
    jr->e[jr->n].a = a, jr->e[jr->n].len = n, jr->e[jr->n].off = jr->used;
    memcpy(jr->was + jr->used, P(a), n), jr->used += n, jr->n++;
    return 1;
}
static void jr_undo(void) {                        /* take the native bytes, then put the old ones back, last first */
    for (int i = 0; i < jr->n; i++) memcpy(jr->got + jr->e[i].off, P(jr->e[i].a), jr->e[i].len);
    for (int i = jr->n; i--;) memcpy(P(jr->e[i].a), jr->was + jr->e[i].off, jr->e[i].len);
}
static uint64_t jr_differ(void) {                  /* the first address whose native bytes are not there now, else 0 */
    for (int i = 0; i < jr->n; i++) if (memcmp(jr->got + jr->e[i].off, P(jr->e[i].a), jr->e[i].len)) return jr->e[i].a;
    return 0;
}
NK void w64(const int dry, uint64_t a, uint64_t v) {
    if (dry && !jr_keep(a, 8)) return;
    memcpy(P(a), &v, 8), MARK(a, 8);
}
NK void w32(const int dry, uint64_t a, uint32_t v) {
    if (dry && !jr_keep(a, 4)) return;
    memcpy(P(a), &v, 4), MARK(a, 4);
}
NK void wcopy(const int dry, uint64_t a, const uint8_t *s, uint32_t n) {    /* s 0: zeros */
    if (!n || (dry && !jr_keep(a, n))) return;
    if (s) memcpy(P(a), s, n); else memset(P(a), 0, n);
    mark_run(a, n);
}

void f_849027a4(Ctx *A64_NOESC);   /* scratch memory */
void f_84915ca0(Ctx *A64_NOESC);   /* texture handles */
void f_84915e20(Ctx *A64_NOESC);   /* storage handles */

/* f_849027a4(allocator, bytes, alignment): free lists by size class; a new chunk (a lock) stays with the guest */
NK uint64_t scratch(Ctx *c, const int dry, uint64_t al_, uint32_t bytes, uint32_t align) {
    const uint8_t *s = P(al_);
    const uint64_t al = align > R64(s + 0x10) ? align : R64(s + 0x10);
    const uint32_t need = (bytes + 2 * (uint32_t)al - 2) & (uint32_t)-al;
    const uint32_t have = R32(s + 0x120), from = 1u << (-(uint32_t)nk_clz32(need - 1) & 31), fit = have & -from;
    if (UNLIKELY(!fit)) {
        if (dry) { jr->bail = 1; return 0; }
        c->x[0] = al_, c->x[1] = bytes, c->x[2] = align, c->x[30] = 0x849126a0ull;
        f_849027a4(c);
        return c->x[0];
    }
    const uint32_t b = (uint32_t)__builtin_ctz(fit);
    const uint64_t list = al_ + 0x18 + 8ull * b, node = R64(P(list));
    const uint8_t *n = P(node);
    const uint32_t used = R32(n + 4) + need, rest = R32(n) - used;
    const uint64_t at = R64(n + 8) + R32(n + 4);
    w32(dry, node + 4, used);
    const uint32_t nb = rest ? 31 - (uint32_t)__builtin_clz(rest) : 32;
    if (UNLIKELY(nb != b)) {                       /* full, or of a smaller class now */
        const uint64_t next = R64(n + 0x28), to = rest ? al_ + 0x18 + 8ull * nb : al_ + 0x118, head = R64(P(to));
        w64(dry, list, next), w64(dry, to, node), w64(dry, node + 0x28, head);
        w32(dry, al_ + 0x120, (have & ~((uint32_t)!next << b)) | (rest ? 1u << nb : 0));
    }
    return (at + al - 1) & -al;
}

typedef struct { uint64_t pool, addr; } PoolAt;    /* the last pool asked for its address in this call */
NK uint64_t ask(Ctx *c, uint64_t fnp, uint64_t obj, uint64_t lr) {
    c->x[0] = obj, c->x[30] = lr;
    A64_ICALL(c, R64(P(fnp)));
    return c->x[0];
}
NK uint64_t pool_at(Ctx *c, PoolAt *pa, uint64_t pool) {
    if (pa->pool != pool) pa->addr = ask(c, GLOB_POOL_ADDRESS, pool, 0x840f71b0ull), pa->pool = pool;
    return pa->addr;
}
/* the gpu address of scratch memory */
NK uint64_t gpu_of(Ctx *c, PoolAt *pa, uint64_t chunk, uint64_t a) {
    const uint8_t *k = P(chunk);
    return a - R64(k + 0x10) + pool_at(c, pa, R64(k + 0x20));
}

/* f_84912640(state, layout, 1): the stage's uniform block is shared, so it gets a copy of its own */
static __attribute__((noinline)) void own_block(Ctx *c, const int dry, uint64_t S, uint64_t q, uint32_t align, PoolAt *pa) {
    const uint8_t *s = P(S), *l = P(q);
    const uint64_t al = R64(s + 0x18), at = S + 8ull * R32(P(R64(s + 0x28))) + 0x58, old = R64(P(at));
    const uint32_t n = R32(l + 0x58);
    const uint64_t to = scratch(c, dry, al, n, align);
    if (!to) return;
    wcopy(dry, to, old ? P(old) : 0, n);
    w64(dry, at, to);
    for (uint64_t i = 0; i < R32(l + 0x50); i++) {
        const uint8_t *r = P(R64(l + 0x48) + 24 * i);
        if (!(r[1] & 1)) continue;
        const uint32_t m = R32(r + 4);
        const uint64_t off = R64(r + 8), sub = scratch(c, dry, al, m, align), chunk = R64(P(al));
        if (dry && jr->bail) return;
        w64(dry, to + off, gpu_of(c, pa, chunk, sub));
        if (old) wcopy(dry, sub, P(R64(P(chunk) + 0x10) + (R64(P(old + off)) - pool_at(c, pa, R64(P(chunk) + 0x20)))), m);
    }
}
/* the current stage's block is its own after this; returns where a slot lies in its layout */
NK const uint8_t *own_slot(Ctx *c, const int dry, uint64_t S, uint32_t slot, uint32_t align, PoolAt *pa) {
    const uint64_t e = S + 16ull * R32(P(R64(P(S + 0x28)))), q = R64(P(e + 0x38));
    if (UNLIKELY(!(P(e + 0x40)[0] & 1))) {
        own_block(c, dry, S, q, align, pa);
        if (dry && !jr_keep(e + 0x40, 1)) return P(R64(P(q + 0x48)) + 24ull * slot);
        P(e + 0x40)[0] |= 1, MARK(e + 0x40, 1);
    }
    return P(R64(P(q + 0x48)) + 24ull * slot);
}
/* where a handle array's address goes */
NK void put_array(Ctx *c, const int dry, uint64_t D, uint32_t slot, uint32_t align, PoolAt *pa, uint64_t h) {
    const uint64_t S = R64(P(D + 8));
    const uint64_t arr = S + (!R32(P(D + 0x10)) && !R32(P(R64(P(S + 0x28)))) ? 0x108 : 0x68);
    const uint8_t *r = own_slot(c, dry, S, slot, align, pa);
    if (dry && jr->bail) return;
    w64(dry, arr + 8ull * R32(r + 8), h);
}
/* a texture or buffer view with a counter or an offset of its own: f_84915ca0 and f_84915e20 allocate for it */
NK int own_handle(const uint8_t *e, const uint8_t *v) {
    if (v[0x40] & 1) return 1;
    if (!R32(v + 0x44)) return 0;
    const uint8_t *o = P(R64(e + 8));
    return !R32(v + 0x30) || (o[(int64_t)(int32_t)R32(o + 0x10) + 0x1c] >> 5 & 1);
}
/* the handles of a texture (kind 0) or storage (kind 1) array */
NK void put_handles(Ctx *c, const int dry, int kind, uint64_t h, const uint64_t *v, uint32_t n, uint64_t alloc) {
    uint32_t special = 0;
    for (uint32_t k = 0; k < n; k++) if (v[k]) {
        const uint8_t *e = P(v[k]), *o = e + (int64_t)(int32_t)R32(e + 0x10);
        const int one = o[0x34] == 1;
        if (UNLIKELY(one && own_handle(e, o))) { special = 1; break; }
        w64(dry, h + 8ull * k, R64(o + (kind ? 0x28 : one ? 0x18 : 0x10)));
    }
    if (UNLIKELY(special)) {
        if (dry) { jr->bail = 1; return; }
        const uint64_t sp = c->x[31], at = sp - 0x30 - 8ull * n, desc = sp - 0x20;
        uint8_t *d = P(desc);
        const uint32_t idx = (uint32_t)((h - R64(P(R64(P(alloc))) + 0x10)) >> 3);
        memcpy(P(at), v, 8ull * n), memcpy(d, &h, 8), memcpy(d + 8, &n, 4), memcpy(d + 12, &idx, 4), memcpy(d + 16, &alloc, 8);
        c->x[31] = (at - 0x40) & ~15ull, c->x[0] = desc, c->x[1] = 0, c->x[2] = n, c->x[3] = at;
        c->x[30] = kind ? 0x840f728cull : 0x840f754cull;
        if (kind) f_84915e20(c); else f_84915ca0(c);
        c->x[31] = sp;
    }
}

/* the tables by the index the guest's stage table gives (0x84bc7ce0) */
static const uint16_t bind_tab[8] = {0x470, 0x12b0, 0xf20, 0xb90, 0x800, 0x1d60, 0x1640, 0x19d0};
/* f_840f8760 and f_840f8a60: the last set entry plus one; stage 0 looks through five stages, the later ones win */
NK uint32_t gather(const uint8_t *gx, int compute, uint32_t stage, uint32_t start, uint32_t n, uint32_t off, uint32_t off2, uint64_t *a, uint64_t *a2) {
    uint32_t last = 0;
    for (uint32_t k = 0; k < n; k++) { a[k] = 0; if (a2) a2[k] = 0; }
    const int one = compute || stage;
    const uint32_t t0 = compute ? 5 : stage ? R32(P(0x84bc7ce0ull + 4 * stage)) : 0;
    for (uint32_t t = t0; t < (one ? t0 + 1 : 5); t++) {
        const uint8_t *p = gx + bind_tab[t & 7] + 8ull * start;
        for (uint32_t k = 0; k < n; k++) {
            const uint64_t v = R64(p + off + 8 * k);
            if (!v) continue;
            a[k] = v;
            if (a2) a2[k] = R64(p + off2 + 8 * k);
            if (k >= last) last = k + 1;
        }
    }
    return last;
}

NK int bind_body(Ctx *c, const int dry) {
    const uint64_t B = c->x[0], lr = c->x[30], sp = c->x[31];
    const int compute = c->x[1] & 1, all = c->x[2] & 1;
    const uint8_t *b = P(B);
    const uint64_t GX = R64(b), dev = R64(P(GX) + 0x10), D = dev - 8;
    const uint8_t *gx = P(GX);
    const int alt = !compute && gx[0x3150];
    const uint64_t L = R64(b + (compute ? 0x18 : alt ? 0x10 : 8)), da = B + (compute ? 0x30 : alt ? 0x28 : 0x20);
    const uint8_t *l = P(L);
    uint64_t dirty = R64(P(da));
    if (all) {                                     /* (the guest's own count: 32 bits, modulo 64) */
        const uint32_t n = (uint32_t)((R64(l + 0x10) - R64(l + 8)) >> 3) * 0xaaaaaaabu;
        dirty = ~(~0ull << (n & 63));
    }
    static const uint16_t set[8] = {0, 0x7f8, 0x1638, 0x12a8, 0xf18, 0xb88, 0x19c8, 0x1d58}, used[8] = {0, 0x128, 0x130, 0x138, 0x140, 0x148, 0x158, 0x160};
    uint64_t mask = R64(l + 0x1a0);
    uint32_t on = 1;
    if (compute) mask |= R64(l + 0x150);
    else for (int i = 1; i < 8; i++) if (R64(gx + set[i])) on |= 1u << i, mask |= R64(l + used[i]);
    mask &= dirty;
    const uint64_t slots = R64(l + 8) == R64(l + 0x10) ? 0 : R64(l + 8);
    if (UNLIKELY(!dev)) return 0;
    for (uint64_t m = mask; m; m &= m - 1) {       /* anything unusual: the lifted body, before the first write */
        const uint8_t *r = P(slots + 24ull * (uint32_t)__builtin_ctzll(m));
        if (UNLIKELY(r[0x11] > 7)) return 0;
        if (!(on >> r[0x11] & 1) || r[0x10]) continue;
        const uint8_t *p = P(R64(r));
        if (UNLIKELY(p[0] == 3 ? p[1] : !p[0] && !p[3] && p[1] && b[0x60])) return 0;
    }
    if (all) w64(dry, da, dirty);
    if (!dirty) return 1;
    const uint64_t G = R64(P(0x86b18da0ull));
    if (!dry) {                                    /* (a virtual call whose result the guest does not use) */
        const uint64_t o = R64(P(R64(P(G + 0x610)) + 0x40));
        c->x[0] = o, c->x[30] = 0x840f6784ull;
        A64_ICALL(c, R64(P(R64(P(o)) + 0x18)));
    }
    const uint32_t align = R32(P(GLOB_ALIGN));
    PoolAt pa = {0, 0};
    uint64_t done = 0;
    for (uint64_t m = mask; m; m &= m - 1) {
        const uint32_t i = (uint32_t)__builtin_ctzll(m);
        const uint8_t *r = P(slots + 24ull * i);
        const uint32_t stage = r[0x11];
        if (!(on >> stage & 1)) continue;
        done |= 1ull << i;
        uint64_t v[256], v2[256];
        if (r[0x10] == 2) {                        /* one uniform buffer */
            const uint32_t n = gather(gx, compute, stage, r[0], 1, 0x260, 0x2d0, v, v2);
            const uint64_t S = R64(P(D + 8));
            const uint8_t *q = own_slot(c, dry, S, i, align, &pa);
            if (dry && jr->bail) return 1;
            const uint64_t block = R64(P(S + 8ull * R32(P(R64(P(S + 0x28)))) + 0x58));
            const uint64_t e = n ? v[0] : R64(P(G + 0x638));
            uint64_t g;
            if (n && v2[0]) g = gpu_of(c, &pa, R64(P(R64(P(S + 0x18)))), v2[0]);
            else g = ask(c, GLOB_BUFFER_ADDRESS, R64(P(e + (uint64_t)(int64_t)(int32_t)R32(P(e + 0x10)) + 0x40)), n ? 0x840f70f0ull : 0x840f6924ull);
            w64(dry, block + R64(q + 8), g);
            if (n) w32(dry, B + 0x3c, R32(b + 0x3c) + 1), w32(dry, B + 0x40, R32(b + 0x40) + 1);
            continue;
        }
        if (r[0x10]) continue;
        const uint8_t *p = P(R64(r));
        const uint32_t type = p[0], n = p[1], start = p[2];
        if (p[3] || type > 2 || !n) continue;
        uint32_t got;
        if (type == 2) got = gather(gx, compute, stage, start, n, 0x260, 0x2d0, v, v2);
        else if (type == 1) got = gather(gx, compute, stage, start, n, compute ? 0x390 : 0x348, 0, v, 0);
        else {
            const uint8_t *t = gx + (compute ? 0x1d60 : stage ? bind_tab[R32(P(0x84bc7ce0ull + 4 * stage)) & 7] : 0x21d8) + 8ull * start;
            got = 0;
            for (uint32_t k = 0; k < n; k++) if ((v[k] = R64(t + 8 * k)) != 0) got = k + 1;
        }
        if (!got) continue;
        const uint64_t alloc = R64(P(D + 0x30)), h = scratch(c, dry, alloc, 8 * got, align);
        if (dry && jr->bail) return 1;
        if (type == 2) {
            for (uint32_t k = 0; k < got; k++) if (v[k]) {
                const uint64_t g = v2[k] ? gpu_of(c, &pa, R64(P(0x86b2e028ull)), v2[k])
                                         : ask(c, GLOB_BUFFER_ADDRESS, R64(P(v[k] + (uint64_t)(int64_t)(int32_t)R32(P(v[k] + 0x10)) + 0x40)), 0x840f71f8ull);
                w64(dry, h + 8ull * k, g);
            }
        } else put_handles(c, dry, (int)type, h, v, got, alloc);
        if (dry && jr->bail) return 1;
        put_array(c, dry, D, i, align, &pa, h);
        if (dry && jr->bail) return 1;
        w32(dry, B + 0x3c, R32(b + 0x3c) + got);
        if (type == 2) w32(dry, B + 0x40, R32(b + 0x40) + got);
        if (type == 0) w32(dry, B + 0x44, R32(b + 0x44) + got);
    }
    w64(dry, da, R64(P(da)) & ~done);
    c->x[30] = lr, c->x[31] = sp;
    return 1;
}
static __attribute__((noinline, cold)) int bind_dry(Ctx *c) { return bind_body(c, 1); }
static __attribute__((noinline)) int k_840f6660(Ctx *c) { return UNLIKELY(rag_dry) ? bind_dry(c) : bind_body(c, 0); }

/* f_84911e60(state, kind, arrays): hands a changed uniform block's entries to NVN, for each of the eight stages in use.
   The NVN calls, their order and their arguments are the guest's; in check mode they are left out and the lifted body makes
   them, so what is compared there is the list of the last stage, which stays on the guest's stack. */
#define EMIT_LIST(sp) ((sp) - 0x160 + 0x18)
NK int emit_body(Ctx *c, const int dry) {
    const uint64_t S = c->x[0], K = (uint32_t)c->x[1], arrays = c->x[2], sp = c->x[31], lr = c->x[30];
    const uint8_t *s = P(S);
    uint8_t *flag = P(S + 16 * K + 0x40);
    if (!*flag) return 1;
    const uint64_t Q = R64(s + 16 * K + 0x38), block = R64(s + 8 * K + 0x58);
    if (Q) {
        const uint8_t *q = P(Q);
        const uint32_t stages = R32(P(R64(s + 0x28)) + 0x10), n = R32(q + 0x50);
        uint8_t *list = P(EMIT_LIST(sp));
        PoolAt pa = {0, 0};
        for (uint32_t st_ = 0; st_ < 8; st_++) {
            if (!(stages >> st_ & 1)) continue;
            memset(list, 0, 0xe0);
            if (n) {
                const uint8_t *use = P(R64(q + 8 + 8 * st_)), *r = P(R64(q + 0x48));
                const uint64_t chunk = R64(P(R64(s + 0x18)));
                uint32_t m = 0;
                for (uint32_t i = 0; i < n; i++, r += 24) {
                    if (!use[i]) continue;
                    uint64_t a, v[2] = {0, 0};
                    if (r[0]) {
                        a = R64(P(arrays + 8ull * R32(r + 8)));
                        if (a) v[1] = R64(r + 0x10);
                    } else if (!block) a = 0;
                    else {                         /* an address kept in the block, or the block's own bytes */
                        a = block + R64(r + 8);
                        const uint64_t at = R64(P(a));
                        if (at) v[0] = at, v[1] = R32(P(0x86b2f7c8ull)), a = 0;
                        else v[1] = R64(r + 0x10);
                    }
                    if (a) v[0] = gpu_of(c, &pa, chunk, a);
                    memcpy(list + 16ull * m++, v, 16);
                }
                if (m && !dry) {
                    c->x[0] = R64(s + 8), c->x[1] = st_, c->x[2] = 0, c->x[3] = m, c->x[4] = EMIT_LIST(sp);
                    c->x[31] = sp - 0x160, c->x[30] = 0x8491202cull;
                    A64_ICALL(c, R64(P(R64(P(0x85a0b2a0ull)))));
                }
            }
            if (dry) continue;
            c->x[0] = R64(s + 8), c->x[1] = st_, c->x[2] = 0, c->x[3] = R64(s + 0x30), c->x[4] = 8;
            c->x[31] = sp - 0x160, c->x[30] = 0x84911ef0ull;
            A64_ICALL(c, R64(P(R64(P(0x85a0b2a8ull)))));
        }
        c->x[31] = sp, c->x[30] = lr;
    }
    *flag = 0, MARK(S + 16 * K + 0x40, 1);
    return 1;
}
static __attribute__((noinline)) int k_84911e60(Ctx *c) { return UNLIKELY(rag_dry) ? emit_body(c, 1) : emit_body(c, 0); }
