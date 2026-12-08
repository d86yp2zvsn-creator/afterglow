/* HOS_RTSET_TRACE=1 (off by default; lift with AG_LIFT_HOOKS=default;<repo>/scripts/hooks/rtset_trace.txt): "rtset:" lines
   around the render-target set [ctx+0xc9c0] whose +0x138 was 0 in 0x8443a97c (run 20261205_150045Z). Read only. */
#include "hos.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int s_on = -1;

static int on(void) {
    int v = __atomic_load_n(&s_on, __ATOMIC_RELAXED);
    if (__builtin_expect(v < 0, 0)) {
        const char *e = getenv("HOS_RTSET_TRACE");
        int want = e && strcmp(e, "1") == 0, was = -1;
        if (__atomic_compare_exchange_n(&s_on, &was, want, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED) && want)
            hos_log("rtset: trace on (HOS_RTSET_TRACE=1): Resize 0x84439b60, Release 0x8443a320, ctx release "
                    "0x84510d80, Init 0x8450b1c0, the creates, texture inits and allocations under Resize, the "
                    "upscaler state, a draw with +0x138 = 0; always: GPU pool heap allocs / frees / failures, pool "
                    "picks and creates, the deferred-delete queue and its drain");
        v = want;
    }
    return v;
}

/* (rate cap: the first 64 lines of a kind, then every 1024th; n is in the line) */
enum { K_RESIZE, K_RELEASE, K_CTXREL, K_INIT, K_CREATE, K_DRAW, K_TEX, K_ALLOC, K_UPS, K_HALLOC, K_HFREE, K_HFAIL,
       K_HSUM, K_POOL, K_PCREATE, K_DEFER, K_DRAIN, K_DRAIN0, K_N };
static unsigned s_count[K_N];
static unsigned take(int k) {
    unsigned n = __atomic_add_fetch(&s_count[k], 1, __ATOMIC_RELAXED);
    return n <= 64 || (n & 1023) == 0 ? n : 0;
}

static uint64_t rd64(uint64_t a) { return a >= 0x10000 ? G64(a) : 0; }
static uint32_t rd32(uint64_t a) { return a >= 0x10000 ? G32(a) : 0; }
static uint8_t rd8(uint64_t a) { return a >= 0x10000 ? G8(a) : 0; }
#define H(p) ((unsigned long long)(p))

/* the render system [[GOT 0x859e1d50]]: +0x14900 = Update's full / half size choice (+0xac) and this+0x9c (+0x90),
   +0x14910 = the upscaler block (scales, +0x54, +0x60) */
static uint64_t rsys(unsigned off) {
    uint64_t rs = rd64(rd64(0x859e1d50));
    return rs >= 0x10000 ? rd64(rs + off) : 0;
}
static uint8_t ups8(unsigned off) { uint64_t s = rsys(0x14900); return s >= 0x10000 ? rd8(s + off) : 0; }
static double f32(uint32_t v) { float f; memcpy(&f, &v, 4); return f; }

/* one line when the block (+0x38..+0x8f of [rs+0x14910], +0xac / +0x90 of [rs+0x14900]) differs from the last one logged */
static uint32_t s_ups[24];
static int s_ups_have;
static void ups_block(unsigned resize_n) {
    uint64_t u = rsys(0x14910);
    uint32_t w[24] = {0};
    for (int i = 0; i < 22 && u >= 0x10000; i++) w[i] = rd32(u + 0x38 + 4 * i);
    w[22] = ups8(0xac), w[23] = ups8(0x90);
    unsigned n;
    if ((s_ups_have && !memcmp(w, s_ups, sizeof w)) || (memcpy(s_ups, w, sizeof w), s_ups_have = 1, !(n = take(K_UPS))))
        return;
    char hex[22 * 9 + 1];
    for (int i = 0; i < 22; i++) snprintf(hex + 9 * i, 10, " %08x", w[i]);
    hos_log("rtset: upscaler block #%u (changed; at Resize #%u): [rs+0x14900] +0xac %u +0x90 %u; [rs+0x14910] %#llx +0x3c %g"
            " +0x44 %g +0x48 %g +0x4c %g +0x68 %g +0x6c %g +0x54 %u +0x60 %u; +0x38..+0x8f:%s", n, resize_n, w[22], w[23],
            H(u), f32(w[1]), f32(w[3]), f32(w[4]), f32(w[5]), f32(w[12]), f32(w[13]), w[7] & 0xff, w[10] & 0xff, hex);
}

/* one Resize per thread at a time (it does not recurse); the creates under it log only while it runs */
static _Thread_local struct { int in; uint64_t self, size, w2, w3, lr, stored; } t;
static _Thread_local struct { uint64_t holder, fmt, lr; int slot; } t_cr[4];   /* (creates nest: 0x8443cb40 calls one) */
static _Thread_local int t_depth;

int hos_rtset_resize_before(Ctx *A64_NOESC c) {
    if (!on()) return 0;
    t.in = 1, t.self = c->x[0], t.size = c->x[1], t.w2 = (uint32_t)c->x[2], t.w3 = (uint32_t)c->x[3], t.lr = c->x[30];
    t.stored = rd64(t.self + 0x120);
    return 0;
}

void hos_rtset_resize_after(Ctx *A64_NOESC c) {
    if (!on() || !t.in) return;
    t.in = 0;
    unsigned n = take(K_RESIZE);
    ups_block(__atomic_load_n(&s_count[K_RESIZE], __ATOMIC_RELAXED));
    if (!n) return;
    uint64_t s = t.self, h138 = rd64(s + 0x138), h150 = rd64(s + 0x150);
    hos_log("rtset: Resize #%u this %#llx size %ux%u (stored %ux%u) w2 %u w3 %u lr %#llx -> %u; +0x138 %#llx (+0x40 %#llx)"
            " +0x150 %#llx (+0x40 %#llx); +0x170 %#llx +0x190 %#llx +0x198 %#llx +0x1b0 %#llx +0x1b8 %#llx; c %u 1c %u 68 %u"
            " a3 %u 179 %u; ups +0xac %u +0x90 %u", n, H(s), (unsigned)t.size, (unsigned)(t.size >> 32), (unsigned)t.stored,
            (unsigned)(t.stored >> 32), (unsigned)t.w2, (unsigned)t.w3, H(t.lr), (unsigned)(c->x[0] & 1), H(h138),
            H(rd64(h138 + 0x40)), H(h150), H(rd64(h150 + 0x40)), H(rd64(s + 0x170)), H(rd64(s + 0x190)),
            H(rd64(s + 0x198)), H(rd64(s + 0x1b0)), H(rd64(s + 0x1b8)), rd8(s + 0xc), rd8(s + 0x1c), rd8(s + 0x68),
            rd8(s + 0xa3), rd8(s + 0x179), ups8(0xac), ups8(0x90));
}

int hos_rtset_release(Ctx *A64_NOESC c) {
    unsigned n;
    if (!on() || !(n = take(K_RELEASE))) return 0;
    uint64_t s = c->x[0];
    hos_log("rtset: Release #%u this %#llx lr %#llx; +0x138 %#llx c %u 1c %u 18 %u", n, H(s), H(c->x[30]),
            H(rd64(s + 0x138)), rd8(s + 0xc), rd8(s + 0x1c), rd32(s + 0x18));
    return 0;
}

int hos_rtset_ctx_release(Ctx *A64_NOESC c) {
    unsigned n;
    if (!on() || !(n = take(K_CTXREL))) return 0;
    uint64_t ctx = c->x[0], s = rd64(ctx + 0xc9c0);
    hos_log("rtset: ctx release #%u ctx %#llx w1 %u lr %#llx; this %#llx +0x138 %#llx", n, H(ctx), (unsigned)c->x[1],
            H(c->x[30]), H(s), H(rd64(s + 0x138)));
    return 0;
}

static _Thread_local uint64_t t_init_ctx, t_init_lr;

int hos_rtset_init_before(Ctx *A64_NOESC c) {
    if (on()) t_init_ctx = c->x[0], t_init_lr = c->x[30];
    return 0;
}

void hos_rtset_init_after(Ctx *A64_NOESC c) {
    unsigned n;
    if (!on() || !t_init_ctx || !(n = take(K_INIT))) return;
    uint64_t ctx = t_init_ctx, s = rd64(ctx + 0xc9c0);
    t_init_ctx = 0;
    hos_log("rtset: Init #%u ctx %#llx lr %#llx; flags ctx+0x48 %#llx (bit 11 = Resize here) on %u; this %#llx +0x138 %#llx",
            n, H(ctx), H(t_init_lr), H(rd64(ctx + 0x48)), rd8(ctx + 0xcb9a), H(s), H(rd64(s + 0x138)));
    (void)c;
}

/* the creates Resize makes: 0x8415eec0 (the +0x138 holder: format 0x2d, then 0x14), 0x841639c0 (+0x150, 0x36) and
   0x8443cb40 (+0x170 / +0x190 / +0x198 / +0x1b0 / +0x1b8). The first two take (holder, desc: w, h, format at +8). */
static int create_before(Ctx *c, int part) {   /* part: 0x8443cb40 (x0 = &this->field, format in w2) */
    if (!on()) return 0;
    int d = t_depth++;
    if (t.in && d < 4)
        t_cr[d].holder = c->x[0], t_cr[d].fmt = part ? (uint32_t)c->x[2] : rd32(c->x[1] + 8), t_cr[d].lr = c->x[30],
        t_cr[d].slot = part;
    return 0;
}
static void create_after(Ctx *c, const char *what) {
    if (!on()) return;
    int d = --t_depth;
    unsigned n;
    if (d < 0) t_depth = 0;
    if (!t.in || d < 0 || d >= 4 || !(n = take(K_CREATE))) return;
    uint64_t h = t_cr[d].slot ? rd64(t_cr[d].holder) : t_cr[d].holder;
    hos_log("rtset: create #%u %s holder %#llx format %#llx lr %#llx -> %u; holder+0x40 %#llx", n, what, H(h),
            H(t_cr[d].fmt), H(t_cr[d].lr), (unsigned)(c->x[0] & 0xff), H(rd64(h + 0x40)));
}
int hos_rtset_tex_before(Ctx *A64_NOESC c) { return create_before(c, 0); }
void hos_rtset_tex_after(Ctx *A64_NOESC c) { create_after(c, "0x8415eec0"); }
int hos_rtset_tex2_before(Ctx *A64_NOESC c) { return create_before(c, 0); }
void hos_rtset_tex2_after(Ctx *A64_NOESC c) { create_after(c, "0x841639c0"); }
int hos_rtset_part_before(Ctx *A64_NOESC c) { return create_before(c, 1); }
void hos_rtset_part_after(Ctx *A64_NOESC c) { create_after(c, "0x8443cb40"); }

/* the draw that faulted: logs when +0x138 is 0 at its entry (the fault follows at 0x8443aa60) */
int hos_rtset_draw(Ctx *A64_NOESC c) {
    if (!on()) return 0;
    uint64_t s = c->x[0];
    unsigned n;
    if (s >= 0x10000 && rd64(s + 0x138) == 0 && (n = take(K_DRAW)))
        hos_log("rtset: draw #%u this %#llx lr %#llx with +0x138 = 0; c %u 1c %u 9c %u a3 %u stored %ux%u; ups +0xac %u +0x90 %u",
                n, H(s), H(c->x[30]), rd8(s + 0xc), rd8(s + 0x1c), rd8(s + 0x9c), rd8(s + 0xa3), rd32(s + 0x120),
                rd32(s + 0x124), ups8(0xac), ups8(0x90));
    return 0;
}

/* the texture inits under Resize: 0x848fc2cc (desc x1; 8 = a bad desc) -> 0x848fc400 (desc x6) -> 0x84920420 -> the pool
   allocator 0x846f86a0 (null there gives 9) or a new pool 0x8490807c (null gives 5); x0 after = the code */
static _Thread_local struct { uint64_t desc, lr; } t_tx[2];
static void tex_before(Ctx *c, int k, uint64_t desc) {
    if (on() && t.in) t_tx[k].desc = desc, t_tx[k].lr = c->x[30];
}
static void tex_after(Ctx *c, int k, const char *what) {
    uint64_t d = t_tx[k].desc;
    unsigned n;
    t_tx[k].desc = 0;
    if (!d || !t.in || !(n = take(K_TEX))) return;
    hos_log("rtset: tex init #%u %s lr %#llx -> %u; desc %ux%u depth %u levels %u format %#x samples %u target %u flags %#x %#x",
            n, what, H(t_tx[k].lr), (unsigned)(c->x[0] & 0xff), rd32(d), rd32(d + 4), rd32(d + 8), rd32(d + 0xc),
            rd32(d + 0x10), rd32(d + 0x14), rd8(d + 0x1c), rd8(d + 0x1e) | rd8(d + 0x1f) << 8, rd32(d + 0x24));
}
int hos_rtset_tinit_before(Ctx *A64_NOESC c) { tex_before(c, 0, c->x[1]); return 0; }
void hos_rtset_tinit_after(Ctx *A64_NOESC c) { tex_after(c, 0, "0x848fc2cc"); }
int hos_rtset_tinit2_before(Ctx *A64_NOESC c) { tex_before(c, 1, c->x[6]); return 0; }
void hos_rtset_tinit2_after(Ctx *A64_NOESC c) { tex_after(c, 1, "0x848fc400"); }

/* GPU pool heaps (DLSegregatedBiHeap at pool+0x58): allocator 0x846f86a0 (x0 heap, x1 size, x2 alignment), front free
   0x846f8da0 (x0 heap, x1 ptr). A heap the graphics library (lr 0x848f0000..0x84930000) allocates from is tracked from then
   on, for every caller. Heap +0xa0 / +0xa8 address range, +0xb0 blocks, +0xb8 free bytes (an alloc subtracts), free list
   from +0x88 (node +0 start, +0x10 next block in memory, +0x20 next free) back to the sentinel +0x68. */
#define GFX_LO 0x848f0000ull
#define GFX_HI 0x84930000ull
static uint64_t gfx(void) { return rd64(0x86b18da0); }   /* +0xea0 frame, +0xeb0 completed frame, +0x658 delete queue */
static uint64_t frame_now(void) { uint64_t g = gfx(); return g >= 0x10000 ? rd64(g + 0xea0) : 0; }
static uint64_t frame_done(void) { uint64_t g = gfx(); return g >= 0x10000 ? rd64(g + 0xeb0) : 0; }

enum { NHEAP = 16, NOWN = 1024, MAPB = 17 };
struct hst { uint64_t heap, allocs, frees, fails, live, peak, unseen; };
struct own { uint64_t heap, o[3], n, freed, live; };
struct ent { uint64_t ptr, size; uint32_t own; };
static struct hst s_hs[NHEAP];
static struct own s_own[NOWN];
static struct ent s_map[1u << MAPB];   /* live allocations of tracked heaps: ptr -> requested size, owner */
static uint64_t s_map_full;
static int s_lk;
static void lk(void) {
    while (__atomic_exchange_n(&s_lk, 1, __ATOMIC_ACQUIRE))
        while (__atomic_load_n(&s_lk, __ATOMIC_RELAXED)) {}
}
static void ulk(void) { __atomic_store_n(&s_lk, 0, __ATOMIC_RELEASE); }

/* heaps are only added, so a reader without the lock sees a heap once its slot is published */
static int heap_known(uint64_t h) {
    for (int i = 0; i < NHEAP; i++) {
        uint64_t v = __atomic_load_n(&s_hs[i].heap, __ATOMIC_ACQUIRE);
        if (v == h) return 1;
        if (!v) return 0;
    }
    return 0;
}
static struct hst *heap_of(uint64_t h, int add) {   /* (lock held) */
    for (int i = 0; i < NHEAP; i++) {
        if (s_hs[i].heap == h) return &s_hs[i];
        if (!s_hs[i].heap) {
            if (!add) return 0;
            __atomic_store_n(&s_hs[i].heap, h, __ATOMIC_RELEASE);
            return &s_hs[i];
        }
    }
    return 0;
}
static int own_of(uint64_t h, const uint64_t o[3]) {   /* (lock held) -1 when the table is full */
    unsigned i = (unsigned)((h ^ o[0] * 0x9E3779B97F4A7C15ull ^ o[1] * 0xC2B2AE3D27D4EB4Full ^ o[2]) >> 7) & (NOWN - 1);
    for (int k = 0; k < NOWN; k++, i = (i + 1) & (NOWN - 1)) {
        struct own *e = &s_own[i];
        if (e->heap == h && e->o[0] == o[0] && e->o[1] == o[1] && e->o[2] == o[2]) return (int)i;
        if (!e->heap) { e->heap = h, e->o[0] = o[0], e->o[1] = o[1], e->o[2] = o[2]; return (int)i; }
    }
    return -1;
}
static unsigned mh(uint64_t p) { return (unsigned)((p * 0x9E3779B97F4A7C15ull) >> (64 - MAPB)); }
static void map_put(uint64_t p, uint64_t size, int own) {   /* (lock held) */
    unsigned m = (1u << MAPB) - 1, i = mh(p);
    for (unsigned k = 0; k <= m; k++, i = (i + 1) & m)
        if (!s_map[i].ptr || s_map[i].ptr == p) { s_map[i].ptr = p, s_map[i].size = size, s_map[i].own = (uint32_t)own; return; }
    s_map_full++;
}
static int map_take(uint64_t p, struct ent *out) {   /* (lock held) removes with a backward shift, no tombstones */
    unsigned m = (1u << MAPB) - 1, i = mh(p), k;
    for (k = 0; k <= m && s_map[i].ptr && s_map[i].ptr != p; k++) i = (i + 1) & m;
    if (k > m || !s_map[i].ptr) return 0;
    *out = s_map[i];
    for (unsigned j = i;;) {
        s_map[i].ptr = 0;
        for (;;) {
            j = (j + 1) & m;
            if (!s_map[j].ptr) return 1;
            unsigned hj = mh(s_map[j].ptr);
            if (i <= j ? (hj <= i || hj > j) : (hj <= i && hj > j)) break;   /* j may move into the hole at i */
        }
        s_map[i] = s_map[j], i = j;
    }
}

/* who asked: the first three return addresses outside the graphics library on the guest frame chain */
static void owners(const Ctx *c, uint64_t o[3]) {
    uint64_t sp = c->x[31], fp = c->x[29];
    int n = 0;
    o[0] = o[1] = o[2] = 0;
    for (int k = 0; k < 16 && n < 3; k++) {
        if (!fp || (fp & 15) || fp < sp || fp - sp >= 0x100000) break;
        uint64_t ra = G64(fp + 8), nx = G64(fp);
        if (ra && (ra < GFX_LO || ra >= GFX_HI)) o[n++] = ra;
        if (nx <= fp) break;
        fp = nx;
    }
}

/* heap state and its top owners by live bytes; only from the allocator's AFTER hook, while the caller holds the heap's lock */
static void heap_summary(uint64_t h, const char *why, unsigned n) {
    uint64_t sent = h + 0x68, nd = rd64(h + 0x88), nfree = 0, big = 0, tot = 0;
    for (int k = 0; k < 200000 && nd >= 0x10000 && nd != sent; k++, nfree++) {
        uint64_t nx = rd64(nd + 0x10);
        if (nx >= 0x10000) {
            uint64_t sz = rd64(nx) - rd64(nd);
            tot += sz, big = sz > big ? sz : big;
        }
        nd = rd64(nd + 0x20);
    }
    uint64_t lo = rd64(h + 0xa0), hi = rd64(h + 0xa8);
    struct hst s = {0};
    struct own top[10];
    int nt = 0;
    lk();
    struct hst *p = heap_of(h, 0);
    if (p) s = *p;
    for (int i = 0; i < NOWN; i++) {   /* insertion into a sorted top 10 */
        if (s_own[i].heap != h || !s_own[i].live || (nt == 10 && top[9].live >= s_own[i].live)) continue;
        int j = nt < 10 ? nt++ : 9;
        top[j] = s_own[i];
        for (; j > 0 && top[j].live > top[j - 1].live; j--) { struct own x = top[j]; top[j] = top[j - 1], top[j - 1] = x; }
    }
    uint64_t full = s_map_full;
    ulk();
    hos_log("rtset: heap state #%u (%s) heap %#llx range %#llx..%#llx (%#llx bytes) +0xb8 free %#llx blocks %llu; free list %llu"
            " blocks, %#llx bytes, largest %#llx; seen allocs %llu frees %llu fails %llu live %#llx peak %#llx, frees of unseen"
            " %llu, map full %llu; frame %llu done %llu", n, why, H(h), H(lo), H(hi), H(hi - lo), H(rd64(h + 0xb8)),
            H(rd64(h + 0xb0)), H(nfree), H(tot), H(big), H(s.allocs), H(s.frees), H(s.fails), H(s.live), H(s.peak),
            H(s.unseen), H(full), H(frame_now()), H(frame_done()));
    for (int i = 0; i < nt; i++)
        hos_log("rtset: heap owner %d heap %#llx live %#llx in %llu (allocs %llu frees %llu) owner %#llx %#llx %#llx", i + 1,
                H(h), H(top[i].live), H(top[i].n - top[i].freed), H(top[i].n), H(top[i].freed), H(top[i].o[0]),
                H(top[i].o[1]), H(top[i].o[2]));
}

/* the allocator may nest (its node allocator can call a heap): one entry per depth */
static _Thread_local struct { uint64_t heap, size, align, lr, o[3]; int resize, track; } t_as[8];
static _Thread_local int t_ad;
int hos_rtset_alloc_before(Ctx *A64_NOESC c) {
    if (!on()) return 0;
    int d = t_ad++;
    if (d < 0 || d >= 8) return 0;
    uint64_t lr = c->x[30];
    t_as[d].heap = c->x[0], t_as[d].size = c->x[1], t_as[d].align = c->x[2], t_as[d].lr = lr, t_as[d].resize = t.in;
    t_as[d].track = (lr >= GFX_LO && lr < GFX_HI) || heap_known(c->x[0]);
    if (t_as[d].track) owners(c, t_as[d].o);
    return 0;
}
void hos_rtset_alloc_after(Ctx *A64_NOESC c) {
    if (!on()) return;
    int d = --t_ad;
    if (d < 0) { t_ad = 0; return; }
    if (d >= 8) return;
    unsigned n;
    uint64_t h = t_as[d].heap, p = c->x[0], sz = t_as[d].size;
    if (t_as[d].resize && (n = take(K_ALLOC)))
        hos_log("rtset: alloc #%u 0x846f86a0 heap %#llx size %#llx align %#llx lr %#llx -> %#llx%s", n, H(h), H(sz),
                H(t_as[d].align), H(t_as[d].lr), H(p), p ? "" : " (null)");
    if (!t_as[d].track) return;
    int first = 0;
    uint64_t allocs = 0;
    lk();
    struct hst *s = heap_of(h, 1);
    if (s) {
        first = !s->allocs && !s->fails;
        if (p) {
            int o = own_of(h, t_as[d].o);
            s->allocs++, s->live += sz, s->peak = s->live > s->peak ? s->live : s->peak, allocs = s->allocs;
            if (o >= 0) s_own[o].n++, s_own[o].live += sz;
            map_put(p, sz, o);
        } else
            s->fails++;
    }
    ulk();
    if (!s) return;
    if (first && (n = take(K_HSUM)))
        hos_log("rtset: heap tracked #%u heap %#llx (pool %#llx) range %#llx..%#llx (%#llx bytes) +0xb8 free %#llx; first lr %#llx",
                n, H(h), H(h - 0x58), H(rd64(h + 0xa0)), H(rd64(h + 0xa8)), H(rd64(h + 0xa8) - rd64(h + 0xa0)),
                H(rd64(h + 0xb8)), H(t_as[d].lr));
    if (!p) {
        if ((n = take(K_HFAIL))) {
            hos_log("rtset: heap alloc FAILED #%u heap %#llx size %#llx align %#llx lr %#llx owner %#llx %#llx %#llx", n, H(h),
                    H(sz), H(t_as[d].align), H(t_as[d].lr), H(t_as[d].o[0]), H(t_as[d].o[1]), H(t_as[d].o[2]));
            heap_summary(h, "alloc failed", n);
        }
        return;
    }
    if ((n = take(K_HALLOC)))
        hos_log("rtset: heap alloc #%u heap %#llx size %#llx align %#llx lr %#llx -> %#llx; owner %#llx %#llx %#llx; +0xb8 free"
                " %#llx blocks %llu; frame %llu", n, H(h), H(sz), H(t_as[d].align), H(t_as[d].lr), H(p), H(t_as[d].o[0]),
                H(t_as[d].o[1]), H(t_as[d].o[2]), H(rd64(h + 0xb8)), H(rd64(h + 0xb0)), H(frame_now()));
    if (!(allocs & 2047) && (n = take(K_HSUM))) heap_summary(h, "every 2048 allocs", n);
}

int hos_rtset_free(Ctx *A64_NOESC c) {
    if (!on()) return 0;
    uint64_t h = c->x[0], p = c->x[1];
    if (!p || !heap_known(h)) return 0;
    struct ent e = {0};
    struct own o = {0};
    int got;
    uint64_t live = 0;
    lk();
    struct hst *s = heap_of(h, 0);
    if ((got = map_take(p, &e))) {
        if (s) s->frees++, s->live -= e.size, live = s->live;
        if (e.own < NOWN) s_own[e.own].freed++, s_own[e.own].live -= e.size, o = s_own[e.own];
    } else if (s)
        s->unseen++;
    ulk();
    unsigned n;
    if (!(n = take(K_HFREE))) return 0;
    if (got)
        hos_log("rtset: heap free #%u heap %#llx ptr %#llx size %#llx lr %#llx; allocated by %#llx %#llx %#llx; +0xb8 free %#llx"
                " blocks %llu; live %#llx; frame %llu done %llu", n, H(h), H(p), H(e.size), H(c->x[30]), H(o.o[0]), H(o.o[1]),
                H(o.o[2]), H(rd64(h + 0xb8)), H(rd64(h + 0xb0)), H(live), H(frame_now()), H(frame_done()));
    else
        hos_log("rtset: heap free #%u heap %#llx ptr %#llx (allocation not seen) lr %#llx; +0xb8 free %#llx blocks %llu; frame"
                " %llu done %llu", n, H(h), H(p), H(c->x[30]), H(rd64(h + 0xb8)), H(rd64(h + 0xb0)), H(frame_now()),
                H(frame_done()));
    return 0;
}

/* pool pick 0x8490807c (x0 manager, x1 texture builder): storage class == [0x86b2f800] (a plain 256x256 RGBA8 texture's)
   -> pool A [0x86b2f810]; class 0x100 -> pool B [0x86b2f808]; any other class -> a new pool of the texture's own size */
static _Thread_local struct { int in, resize; uint64_t heap, lr, o[3]; } t_pc;
int hos_rtset_pool_before(Ctx *A64_NOESC c) {
    if (on()) t_pc.in = 1, t_pc.resize = t.in, t_pc.heap = c->x[0], t_pc.lr = c->x[30], owners(c, t_pc.o);
    return 0;
}
void hos_rtset_pool_after(Ctx *A64_NOESC c) {
    unsigned n;
    if (!t_pc.in) return;
    t_pc.in = 0;
    uint64_t p = c->x[0];
    if (t_pc.resize && (n = take(K_ALLOC)))
        hos_log("rtset: alloc #%u new pool 0x8490807c manager %#llx lr %#llx -> %#llx%s", n, H(t_pc.heap), H(t_pc.lr), H(p),
                p ? "" : " (null)");
    if (!(n = take(K_POOL))) return;
    uint64_t a = rd64(0x86b2f810), b = rd64(0x86b2f808);
    hos_log("rtset: pool pick #%u lr %#llx -> %#llx (%s); reference class %#x; owner %#llx %#llx %#llx", n, H(t_pc.lr), H(p),
            !p ? "null" : p == a ? "pool A: class = the reference" : p == b ? "pool B: class 0x100" : "its own pool",
            rd32(0x86b2f800), H(t_pc.o[0]), H(t_pc.o[1]), H(t_pc.o[2]));
}

/* pool create 0x849111e0 (x0 pool, x1 device, x2 size, x3 alignment, w4 w5 w6, w7 storage class; returns 0 when made) */
static _Thread_local struct { int in; uint64_t pool, size, align, lr; uint32_t w4, w5, w6, cls; } t_pk;
int hos_rtset_pcreate_before(Ctx *A64_NOESC c) {
    if (on())
        t_pk.in = 1, t_pk.pool = c->x[0], t_pk.size = c->x[2], t_pk.align = c->x[3], t_pk.lr = c->x[30],
        t_pk.w4 = (uint32_t)c->x[4], t_pk.w5 = (uint32_t)c->x[5], t_pk.w6 = (uint32_t)c->x[6], t_pk.cls = (uint32_t)c->x[7];
    return 0;
}
void hos_rtset_pcreate_after(Ctx *A64_NOESC c) {
    unsigned n;
    if (!t_pk.in || (t_pk.in = 0, !(n = take(K_PCREATE)))) return;
    uint64_t pl = t_pk.pool, h = pl + 0x58;
    hos_log("rtset: pool create #%u 0x849111e0 pool %#llx size %#llx align %#llx w4 %u w5 %u w6 %u class %#x lr %#llx -> %u;"
            " base %#llx nvn pool %#llx heap %#llx range %#llx..%#llx +0xb8 free %#llx", n, H(pl), H(t_pk.size), H(t_pk.align),
            t_pk.w4, t_pk.w5, t_pk.w6, t_pk.cls, H(t_pk.lr), (unsigned)(c->x[0] & 0xff), H(rd64(pl + 0x10)), H(rd64(pl + 0x20)),
            H(h), H(rd64(h + 0xa0)), H(rd64(h + 0xa8)), H(rd64(h + 0xb8)));
}

/* the deferred-delete queue (manager [gfx+0x658]): Release 0x8443a320 queues holders with f_84148a60 (x0 manager, x1
   object, x2 deleter; key = frame + [mgr+0x4c8]); the drain f_841487a0 destroys keys <= the completed frame within a
   per-call budget [mgr+0x4ec], counts them in [mgr+0x4d4] and leaves the rest's count in [mgr+0x4d0] */
int hos_rtset_defer(Ctx *A64_NOESC c) {
    unsigned n;
    if (!on() || !(n = take(K_DEFER))) return 0;
    uint64_t q = c->x[0];
    hos_log("rtset: defer #%u manager %#llx object %#llx deleter %#llx lr %#llx; key = frame %llu + %llu; done %llu", n, H(q),
            H(c->x[1]), H(c->x[2]), H(c->x[30]), H(frame_now()), H(rd64(q + 0x4c8)), H(frame_done()));
    return 0;
}
static _Thread_local struct { int in; uint64_t mgr, w1, now, done, lr; } t_dr;
int hos_rtset_drain_before(Ctx *A64_NOESC c) {
    if (on()) t_dr.in = 1, t_dr.mgr = c->x[0], t_dr.w1 = (uint32_t)c->x[1], t_dr.now = frame_now(), t_dr.done = frame_done(),
              t_dr.lr = c->x[30];
    return 0;
}
void hos_rtset_drain_after(Ctx *A64_NOESC c) {
    if (!t_dr.in) return;
    t_dr.in = 0;
    uint64_t m = t_dr.mgr;
    uint32_t got = rd32(m + 0x4d4);
    unsigned n = take(got ? K_DRAIN : K_DRAIN0);   /* (drains that destroyed nothing are capped apart) */
    if (n)
        hos_log("rtset: drain%s #%u manager %#llx w1 %llu (bit 0 = all) lr %#llx; at entry frame %llu done %llu; destroyed"
                " [mgr+0x4d4] %u, still queued [mgr+0x4d0] %u, budget [mgr+0x4ec] %u", got ? "" : " (none)", n, H(m),
                H(t_dr.w1), H(t_dr.lr), H(t_dr.now), H(t_dr.done), got, rd32(m + 0x4d0), rd32(m + 0x4ec));
    (void)c;
}

/* the allocator-object calls vt+0x58: 0x848fc5b8 (0x70, 8; null -> 9) and 0x84920648 (0x20, 8; null -> 0 with no
   memory object); AT the instruction after the call, x0 = the result */
static int vcall_alloc(Ctx *c, const char *site, unsigned size, uint64_t obj) {
    unsigned n;
    if (!on() || !t.in || !(n = take(K_ALLOC))) return 0;
    uint64_t vt = rd64(obj);
    hos_log("rtset: alloc #%u %s vt+0x58 size %#x align 8 allocator %#llx (vt %#llx fn %#llx) -> %#llx%s", n, site, size,
            H(obj), H(vt), H(vt >= 0x10000 ? rd64(vt + 0x58) : 0), H(c->x[0]), c->x[0] ? "" : " (null)");
    return 0;
}
int hos_rtset_valloc1(Ctx *A64_NOESC c) { return vcall_alloc(c, "0x848fc5b8", 0x70, c->x[22]); }
int hos_rtset_valloc2(Ctx *A64_NOESC c) { return vcall_alloc(c, "0x84920648", 0x20, c->x[24]); }
