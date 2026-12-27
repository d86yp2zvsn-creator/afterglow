/* native_math.c's knob, count and check modes (included once, at its end).
   HOS_NATIVE_KERNELS=cull,math,color,scan,ragdoll (= batch1),frame,physics,pose (= batch2),
   curve,bend,euler,links,look,blend,stats (= batch3), lights,bind,emit,slice,box,ray (= batch4) | all      the native bodies run
   ... plus ",check"  native then lifted on the same input: result and written memory compared, the lifted one is kept
   ... plus ",check,stain"  group ray only: the native run starts with 0xa5 below the stack pointer, so whatever the game
                      copies from unset stack shows up as a5a5a5a5 (the lifted run gets the real old bytes; a test, not for play)
   HOS_NATIVE_KERNELS=all,count                               the lifted bodies run, calls and time a frame are counted */
#pragma once
enum { K_844e50a0, K_844e4ec0, K_83932384, K_83932a60, K_839338cc, K_83932c40, K_837af000, K_837af634, K_837af248,
       K_837bff34, K_80a6eb8c, K_8425b4c0, K_83e9c01c,
       K_80f2ab2c, K_8472ba80, K_83e0fe40, K_83e18040, K_81bc43e0, K_837c1ca0, K_83af0fe0, K_80d5cabc,
       K_83636d60, K_83f9cd4c, K_83a5f8a0, K_819e2320, K_842dcc18, K_840f6660, K_84911e60, K_843e1ea0, K_83e10c14, K_83d915a0, K_83d91c80, K_N };
enum { NK_OFF, NK_ON, NK_COUNT, NK_CHECK, NK_UNSET };
enum { R_NONE, R_X0, R_W0 };
typedef int (*NkFn)(Ctx *);
#define NK_DECL(a) void f_##a(Ctx *A64_NOESC);
NK_DECL(844e50a0) NK_DECL(844e4ec0) NK_DECL(83932384) NK_DECL(83932a60) NK_DECL(839338cc) NK_DECL(83932c40)
NK_DECL(837af000) NK_DECL(837af634) NK_DECL(837af248) NK_DECL(837bff34) NK_DECL(80a6eb8c) NK_DECL(8425b4c0)
NK_DECL(83e9c01c) NK_DECL(80f2ab2c) NK_DECL(8472ba80) NK_DECL(83e0fe40) NK_DECL(83e18040) NK_DECL(81bc43e0)
NK_DECL(837c1ca0) NK_DECL(83af0fe0) NK_DECL(80d5cabc) NK_DECL(83636d60) NK_DECL(83f9cd4c) NK_DECL(83a5f8a0) NK_DECL(819e2320) NK_DECL(842dcc18) NK_DECL(840f6660) NK_DECL(84911e60) NK_DECL(843e1ea0) NK_DECL(83e10c14) NK_DECL(83d915a0) NK_DECL(83d91c80)
static const struct { const char *name, *group; void (*lifted)(Ctx *A64_NOESC); int ret; } nk_k[K_N] = {
    {"844e50a0", "cull", f_844e50a0, R_W0}, {"844e4ec0", "cull", f_844e4ec0, R_W0},
    {"83932384", "math", f_83932384, R_W0}, {"83932a60", "math", f_83932a60, R_NONE},
    {"839338cc", "math", f_839338cc, R_NONE}, {"83932c40", "math", f_83932c40, R_NONE},
    {"837af000", "math", f_837af000, R_X0}, {"837af634", "math", f_837af634, R_NONE},
    {"837af248", "math", f_837af248, R_NONE}, {"837bff34", "math", f_837bff34, R_NONE},
    {"80a6eb8c", "color", f_80a6eb8c, R_W0}, {"8425b4c0", "scan", f_8425b4c0, R_NONE},
    {"83e9c01c", "ragdoll", f_83e9c01c, R_NONE},
    {"80f2ab2c", "frame", f_80f2ab2c, R_NONE}, {"8472ba80", "frame", f_8472ba80, R_W0},
    {"83e0fe40", "physics", f_83e0fe40, R_NONE}, {"83e18040", "physics", f_83e18040, R_NONE},
    {"81bc43e0", "pose", f_81bc43e0, R_X0},
    {"837c1ca0", "curve", f_837c1ca0, R_NONE}, {"83af0fe0", "bend", f_83af0fe0, R_NONE}, {"80d5cabc", "euler", f_80d5cabc, R_NONE},
    {"83636d60", "links", f_83636d60, R_NONE}, {"83f9cd4c", "look", f_83f9cd4c, R_W0}, {"83a5f8a0", "blend", f_83a5f8a0, R_NONE},
    {"819e2320", "stats", f_819e2320, R_NONE},
    {"842dcc18", "lights", f_842dcc18, R_NONE}, {"840f6660", "bind", f_840f6660, R_NONE}, {"84911e60", "emit", f_84911e60, R_NONE},
    {"843e1ea0", "slice", f_843e1ea0, R_W0}, {"83e10c14", "box", f_83e10c14, R_NONE},
    {"83d915a0", "ray", f_83d915a0, R_NONE}, {"83d91c80", "ray", f_83d91c80, R_NONE}};
static uint8_t nk_mode[K_N] = {[0 ... K_N - 1] = NK_UNSET};
static uint64_t nk_calls[K_N], nk_left[K_N], nk_bad[K_N], nk_nan[K_N], nk_tn[K_N], nk_tl[K_N], nk_t0, nk_f0;
static uint64_t nk_bare[K_N], nk_gaps[K_N], nk_full[K_N], nk_deep[K_N];   /* the casts' check: see nk_below */
static int nk_stain;
static _Thread_local int nk_lifted, nk_rag_wait;   /* inside a lifted body of these modes: every hook lets it run */

static __attribute__((noinline, cold)) void nk_parse(void) {
    const char *e = getenv("HOS_NATIVE_KERNELS");
    char s[128] = ",";
    if (e) snprintf(s, sizeof s, ",%s,", e);
    const int m = strstr(s, ",check,") ? NK_CHECK : strstr(s, ",count,") ? NK_COUNT : NK_ON, all = !!strstr(s, ",all,");
    const int b1 = !!strstr(s, ",batch1,"), b2 = !!strstr(s, ",batch2,"), b3 = !!strstr(s, ",batch3,"), b4 = !!strstr(s, ",batch4,");
    nk_stain = m == NK_CHECK && strstr(s, ",stain,");
    char on[512] = "";
    for (int i = 0; i < K_N; i++) {
        char g[16];
        snprintf(g, sizeof g, ",%s,", nk_k[i].group);
        const int use = all || (i < K_80f2ab2c ? b1 : i < K_837c1ca0 ? b2 : i < K_842dcc18 ? b3 : b4) || strstr(s, g);
        if (use) snprintf(on + strlen(on), sizeof on - strlen(on), " %s", nk_k[i].name);
        __atomic_store_n(&nk_mode[i], use ? m : NK_OFF, __ATOMIC_RELAXED);
    }
    if (on[0]) hos_log("native kernels: %s:%s", m == NK_CHECK ? "check" : m == NK_COUNT ? "count" : "on", on);
}

/* every 600 frames: calls and ms a frame (inclusive: 844e4ec0 holds its 844e50a0), differences */
static void nk_report(void) {
    const uint64_t f = (uint64_t)hos_vi_presents(), t = __rdtsc();
    uint64_t f0 = __atomic_load_n(&nk_f0, __ATOMIC_RELAXED);
    if (f - f0 < 600 || !__atomic_compare_exchange_n(&nk_f0, &f0, f, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) return;
    const uint64_t t0 = nk_t0;
    static uint64_t q0;
    const uint64_t q = (uint64_t)hos_now_ns();
    const double ghz = t0 && q > q0 ? (double)(t - t0) / (double)(q - q0) : 0;
    nk_t0 = t, q0 = q;
    for (int i = 0; i < K_N; i++) {
        const uint64_t n = __atomic_exchange_n(&nk_calls[i], 0, __ATOMIC_RELAXED);
        const uint64_t tl = __atomic_exchange_n(&nk_tl[i], 0, __ATOMIC_RELAXED), tn = __atomic_exchange_n(&nk_tn[i], 0, __ATOMIC_RELAXED);
        if (!n || ghz == 0) continue;              /* (the first report only sets the clock) */
        const double per = (double)(f - f0);
        hos_log("native kernels: %s %.1f calls a frame, lifted %.4f ms (%.0f ns a call), native %.4f ms, left to the "
                "lifted body %llu, NaN bits only %llu, DIFFERENT %llu", nk_k[i].name, n / per, tl / ghz / 1e6 / per,
                tl / ghz / n, tn / ghz / 1e6 / per, (unsigned long long)nk_left[i], (unsigned long long)nk_nan[i],
                (unsigned long long)nk_bad[i]);
        if (nk_deep[i] || nk_bare[i])
            hos_log("native kernels: %s stack%s: put back before the lifted run, at most %llu bytes of it used, %llu calls used all that was kept, "
                    "%llu calls without it; of the differences %llu only in bytes a hit record leaves unset", nk_k[i].name, nk_stain ? " (stained)" : "",
                    (unsigned long long)nk_deep[i], (unsigned long long)nk_full[i], (unsigned long long)nk_bare[i], (unsigned long long)nk_gaps[i]);
    }
}

typedef struct { uint64_t a; uint32_t n; } NkReg;
static int nk_regions(int k, const Ctx *c, NkReg *r) {   /* what the function may write */
    int n = 0;
#define REG(p, l) (r[n].a = (p), r[n].n = (uint32_t)(l), n++)
    switch (k) {
    case K_83932a60: REG(c->x[0], 48 * (uint32_t)c->x[2]); break;
    case K_839338cc: REG(c->x[0], 16); break;
    case K_83932c40: REG(c->x[1], 0xe3); break;
    case K_837bff34: REG(c->x[3], 16); break;
    case K_8425b4c0: REG(c->x[1], 4); REG(c->x[2], 4); break;
    case K_80d5cabc: case K_80f2ab2c: REG(c->x[8], 64); break;
    case K_837c1ca0: REG(c->x[3], 16), REG(c->x[0], 8); break;
    case K_83af0fe0: {                             /* the pose: its bones, their weights */
        const uint64_t h = R64(P(c->x[2]));
        const uint8_t *q = P(h);
        const int32_t b = (int16_t)R16(q + 0x52);
        if ((int32_t)R32(q + 4) >= 3 && !(q[0x60] & 1) && b > 0) REG(h + (uint64_t)(int64_t)(int32_t)R32(q + 0x54), 48 * b + 4 * ((b & ~3) + 4));
        break;
    }
    case K_83e0fe40: if ((int32_t)c->x[3] > 0) REG(c->x[4], 32 * (uint32_t)c->x[3]), REG(c->x[5], 32 * (uint32_t)c->x[3]); break;
    case K_83e18040: if ((int32_t)c->x[4] > 0) REG(c->x[2], 32 * (uint32_t)c->x[4]), REG(c->x[3], 32 * (uint32_t)c->x[4]); break;
    case K_81bc43e0: {                             /* the matrices, and the pose f_837af4a8 brings up to date */
        const uint8_t *o = P(c->x[0]);
        const uint64_t h = R64(o + 0x80), q = h ? R64(P(h)) : 0;
        if (!q) break;
        const uint32_t m = R32(P(R64(o + 0x98))), f = (uint32_t)c->x[3], w = (uint32_t)c->x[2], l = m > f ? m - f : 0;
        const uint8_t *s = P(q + 0x58);
        const uint32_t b = R32(P(R64(s)) + 0x38);
        REG(c->x[1], 48 * (w < l ? w : l)), REG(R64(s + 0x28), 4 * b), REG(R64(s + 0x18), 48 * b), REG(q + 0x90, 1);
        break;
    }
    case K_83e10c14: REG(c->x[0] + 72, 24), REG(c->x[0] + 124, 4), REG(c->x[1] + 48, 6); break;
    case K_83d915a0: REG(c->x[3] + 0x20, 0x70), REG(R64(P(c->x[3] + 0xb0)), 0x90); break;   /* the query, the collector */
    case K_83d91c80: REG(c->x[4], 0x90); break;
    case K_83636d60: {                             /* the particles between the first and the last one the links name */
        const uint8_t *s = P(c->x[0]), *l = P(R64(s + 0x28));
        uint32_t lo = 65535, hi = 0;
        for (int32_t i = 0; i < (int32_t)R32(s + 0x30); i++) for (int j = 0; j < 4; j++) {
            const uint32_t v = R16(l + 0x20 * (int64_t)i + 0x18 + 2 * j);
            lo = v < lo ? v : lo, hi = v > hi ? v : hi;
        }
        if (lo <= hi) REG(R64(P(c->x[1] + 0x20)) + 16ull * lo, 16 * (hi - lo + 1));
        break;
    }
    case K_84911e60: {                             /* the flag, and the last stage's list on the stack */
        const uint64_t at = c->x[0] + 16ull * (uint32_t)c->x[1];
        REG(at + 0x40, 1);
        if (P(at + 0x40)[0] && R64(P(at + 0x38))) REG(EMIT_LIST(c->x[31]), 0xe0);
        break;
    }
    case K_842dcc18: {
        const uint8_t *s = P(c->x[0]);
        REG(c->x[0] + 0x10, 32), REG(c->x[0] + 0xec, 12);
        if (light_steady(s)) REG(c->x[0] + 0x29c, 4);
        break;
    }
    case K_819e2320: REG(c->x[1] + 0x3c, 0x48c); break;
    case K_83f9cd4c: REG(c->x[1], 4), REG(c->x[0] + 0xd0, 16); break;
    case K_83a5f8a0: {
        const int32_t by = (int16_t)R16(P(c->x[3] + 0x26)) > 0, b = by ? (int16_t)R16(P(c->x[7] + 0x24)) : (int32_t)c->x[4];
        if (b > 0) REG(c->x[6], 48 * (uint32_t)b);
        break;
    }
    case K_837af000: case K_837af634: case K_837af248: {
        const uint8_t *s = P(c->x[0]);
        const uint32_t b = R32(P(R64(s)) + 0x38);
        REG(R64(s + 0x28), 4 * b), REG(R64(s + 0x18), 48 * b), REG(c->x[0] + 0x38, 2);
        if (k == K_837af248) REG(R64(s + 8), 48 * b);
    } }
#undef REG
    return n;
}
/* 0 equal, 1 equal but for the bits of NaNs, 2 different */
static int nk_differ(const uint8_t *a, const uint8_t *b, uint32_t n) {
    if (!memcmp(a, b, n)) return 0;
    for (uint32_t i = 0; i < n; i += 4) {
        uint32_t x = 0, y = 0;
        memcpy(&x, a + i, n - i < 4 ? n - i : 4), memcpy(&y, b + i, n - i < 4 ? n - i : 4);
        if (x != y && !((x & 0x7fffffff) > 0x7f800000 && (y & 0x7fffffff) > 0x7f800000)) return 2;
    }
    return 1;
}
/* A cast's two runs must find the same old bytes below the stack pointer: the shapes' hit records have gaps the game never
   sets, and the closest-hit collectors copy them. What is kept ends at the thread's own stack; 0 = not on that stack. */
enum { STACK_KEPT = 1 << 15 };
static uint32_t nk_below(uint64_t sp, uint64_t *at) {
    HosThread *t = hos_self();
    uint64_t lo = 0, size = 0;
    if (t) hos_thread_stack(t, &lo, &size);
    if (!lo || !size || sp <= lo || sp - lo > size) return 0;
    const uint64_t room = sp - lo;
    const uint32_t n = room < STACK_KEPT ? (uint32_t)room : STACK_KEPT;
    *at = sp - n;
    return n;
}
/* how many of the n bytes below the stack pointer a run changed, from the deepest one up (was: their old bytes, 0 = the stain) */
static uint32_t nk_used(const uint8_t *now, const uint8_t *was, uint32_t n) {
    uint32_t i = 0;
    for (; i + 8 <= n; i += 8) {
        uint64_t a, b = 0xa5a5a5a5a5a5a5a5ull;
        memcpy(&a, now + i, 8);
        if (was) memcpy(&b, was + i, 8);
        if (a != b) break;
    }
    return n - i;
}
/* do two collectors (0x90 bytes) differ only where the copied hit record (+0x20) has its gaps: its +24, +2e, +3c, +4e, +5c? */
static int nk_only_gaps(const uint8_t *a, const uint8_t *b) {
    static const struct { uint8_t at, n; } gap[] = {{0x44, 4}, {0x4e, 2}, {0x5c, 4}, {0x6e, 2}, {0x7c, 4}};
    uint8_t x[0x90], y[0x90];
    memcpy(x, a, sizeof x), memcpy(y, b, sizeof y);
    for (unsigned i = 0; i < sizeof gap / sizeof *gap; i++) memset(x + gap[i].at, 0, gap[i].n), memset(y + gap[i].at, 0, gap[i].n);
    return nk_differ(x, y, sizeof x) != 2;
}
/* names the first places that differ: region, offset, native word, lifted word */
static void nk_where(int k, int region, const uint8_t *a, const uint8_t *b, uint32_t n) {
    for (uint32_t i = 0, q = 0; i + 4 <= n && q < 8; i += 4)
        if (nk_differ(a + i, b + i, 4) == 2) q++, hos_log("native kernels: %s region %d +%#x: native %08x lifted %08x", nk_k[k].name, region, i, R32(a + i), R32(b + i));
}
static void nk_verdict(int k, int d, const Ctx *in) {
    if (d == 1) __atomic_fetch_add(&nk_nan[k], 1, __ATOMIC_RELAXED);
    if (d == 2 && __atomic_fetch_add(&nk_bad[k], 1, __ATOMIC_RELAXED) < 8)
        hos_log("native kernels: %s DIFFERENT (x0 %#llx x1 %#llx x2 %#llx x3 %#llx lr %#llx)", nk_k[k].name,
                (unsigned long long)in->x[0], (unsigned long long)in->x[1], (unsigned long long)in->x[2],
                (unsigned long long)in->x[3], (unsigned long long)in->x[30]);
}

static __attribute__((noinline, cold)) int nk_slow(Ctx *c, int k, NkFn fn) {
    if (nk_mode[k] == NK_UNSET) nk_parse();
    if (nk_lifted || nk_mode[k] == NK_OFF) return 0;
    if (nk_mode[k] == NK_ON) return fn(c);
    const Ctx in = *c;
    enum { CAP = 1 << 18 };
    static _Thread_local uint8_t *buf, *below;
    const int cast = k == K_83d915a0 || k == K_83d91c80;
    uint64_t low = 0;
    uint32_t kept = 0;
    NkReg r[4];
    int nr = 0, handled = 0;
    uint32_t sum = 0;
    uint64_t t, res = 0;
    if (nk_mode[k] == NK_CHECK && (buf || (buf = malloc(2 * CAP)))) {
        nr = nk_regions(k, c, r);
        for (int i = 0; i < nr; i++) sum += r[i].n;
        if (sum <= CAP) {                          /* save, native, keep its output, put the input back */
            for (uint32_t i = 0, o = 0; i < (uint32_t)nr; o += r[i++].n) memcpy(buf + o, P(r[i].a), r[i].n);
            if (k == K_840f6660) {                 /* (its writes are kept one by one) */
                if (!jr) jr = malloc(sizeof *jr);
                if (!jr) goto lifted;
                jr->n = jr->bail = 0, jr->used = 0;
            }
            if (cast && (below || (below = malloc(STACK_KEPT))) && (kept = nk_below(in.x[31], &low))) {
                memcpy(below, P(low), kept);
                if (nk_stain) memset(P(low), 0xa5, kept);
            }
            rag_dry = 1, nk_lifted = cast;         /* (what a cast calls runs lifted, as in the lifted run: buf and below are in use) */
            t = __rdtsc();
            handled = fn(c);
            t = __rdtsc() - t;
            rag_dry = nk_lifted = 0;
            if (kept) {
                const uint64_t used = nk_used(P(low), nk_stain ? 0 : below, kept);
                uint64_t most = __atomic_load_n(&nk_deep[k], __ATOMIC_RELAXED);
                while (used > most && !__atomic_compare_exchange_n(&nk_deep[k], &most, used, 1, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {}
                if (used == kept) __atomic_fetch_add(&nk_full[k], 1, __ATOMIC_RELAXED);
                memcpy(P(low), below, kept);
            } else if (cast && handled) __atomic_fetch_add(&nk_bare[k], 1, __ATOMIC_RELAXED);
            res = c->x[0];
            if (k == K_840f6660) jr_undo(), handled = handled && !jr->bail;
            if (handled) __atomic_fetch_add(&nk_tn[k], t, __ATOMIC_RELAXED);
            else __atomic_fetch_add(&nk_left[k], 1, __ATOMIC_RELAXED);
            for (uint32_t i = 0, o = 0; i < (uint32_t)nr; o += r[i++].n)
                memcpy(buf + CAP + o, P(r[i].a), r[i].n), memcpy(P(r[i].a), buf + o, r[i].n);
            *c = in;
        }
    }
lifted:
    nk_lifted = 1;
    nk_rag_wait = handled && k == K_83e9c01c;
    t = __rdtsc();
    nk_k[k].lifted(c);
    t = __rdtsc() - t;
    nk_lifted = nk_rag_wait = 0;
    __atomic_fetch_add(&nk_tl[k], t, __ATOMIC_RELAXED);
    __atomic_fetch_add(&nk_calls[k], 1, __ATOMIC_RELAXED);
    if (handled) {
        int d = nk_k[k].ret == R_X0 ? 2 * (res != c->x[0]) : nk_k[k].ret == R_W0 ? 2 * ((uint32_t)res != (uint32_t)c->x[0]) : 0;
        int gaps = cast;
        for (int i = 0, o = 0; i < nr; o += (int)r[i++].n) {
            const int e = nk_differ(buf + CAP + o, P(r[i].a), r[i].n);
            if (e > d) d = e;
            if (e == 2 && nk_bad[k] < 8) nk_where(k, i, buf + CAP + o, P(r[i].a), r[i].n);
            if (cast && e == 2 && !(i == nr - 1 && nk_only_gaps(buf + CAP + o, P(r[i].a)))) gaps = 0;   /* (the collector is the last region) */
        }
        if (k == K_840f6660) {
            const uint64_t at = jr_differ();
            if (at && nk_bad[k] < 8) hos_log("native kernels: the bytes at %#llx differ", (unsigned long long)at);
            if (at) d = 2;
        }
        if (cast && d == 2) {
            if (gaps) __atomic_fetch_add(&nk_gaps[k], 1, __ATOMIC_RELAXED);
            if (nk_bad[k] < 8) hos_log("native kernels: %s collector %#llx of kind %#llx, %s, %u bytes of stack put back", nk_k[k].name, (unsigned long long)r[nr - 1].a,
                                       (unsigned long long)R64(P(r[nr - 1].a)), gaps ? "only in unset bytes of the hit record" : "IN SET BYTES", kept);
        }
        nk_verdict(k, d, &in);
    }
    nk_report();
    return 1;
}
NK int nk_go(Ctx *c, int k, NkFn fn) {
    const uint8_t m = __atomic_load_n(&nk_mode[k], __ATOMIC_RELAXED);
    return LIKELY(m == NK_ON) ? fn(c) : m == NK_OFF ? 0 : nk_slow(c, k, fn);
}
/* at f_83e9b81c (world, body, linear, angular, flag) */
NK int nk_rag_args(Ctx *c) {
    if (UNLIKELY(nk_rag_wait)) {
        const int a = nk_differ((const uint8_t *)&rag.lin, P(c->x[2]), 16), b = nk_differ((const uint8_t *)&rag.ang, P(c->x[3]), 16);
        nk_rag_wait = 0;
        nk_verdict(K_83e9c01c, a > b ? a : b, c);
    }
    return 0;
}
