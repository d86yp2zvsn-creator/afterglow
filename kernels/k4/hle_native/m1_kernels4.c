/* m1_kernels4.c: HOS_NATIVE_KERNELS=...,k4[,count|,time|,check] -- the hottest lifted functions that are mostly vector
   arithmetic (Havok narrow phase and solver, poses, the draw recorder's matrices), built again from the lifted C by
   gen_k4.py on another model: registers in locals (the lifted code keeps the 32 vector registers in memory), every float
   operation one SSE/FMA instruction under the host's FTZ/DAZ (the lifted one tests each operand and result for the cases
   that need the exact soft-float body), the estimate and step instructions four lanes at a time. Control flow, loads,
   stores and calls are the lifted ones, one for one.
   Off unless "k4" is in the list. HOS_K4_ONLY=addr,... / HOS_K4_SKIP=addr,...: some of them.
   time:  every call runs native or lifted, by chance, and is timed: the same work for both, in the same run.
   check: both run, in step. From the entry, or from an outbound call's return, to the next outbound call or the end, the native
   one goes first, on a fiber with its own registers; its stores are noted and taken back; then the reference -- the same
   lifted text with the lifted helpers -- runs the stretch, and stays. Compared: every store (order, address, size, value), all
   registers and flags in use, the place of the stop and the call's target. The call itself is made once, for both.
   Loads are noted as well. When the same load, with everything stored so far equal, gives the two runs different values,
   another thread wrote there in between: that call is not followed further and counted as given up, not as equal. */
#include "k4_model.h"
#include "hos.h"
#include "k4_list.h"
#include "k4_entry.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <windows.h>
#endif

typedef struct { uint64_t a, lo, hi, was_lo, was_hi; uint32_t n; } Store;
typedef struct { uint64_t a, lo, hi; } Load;
enum { STORES = 1 << 19, LOADS = 1 << 19, DEPTH = 6 };
struct K4Seg {
    Ctx nat, *rc, in;
    void (*run)(Ctx *, K4Seg *);
    void *ref, *fib;
    Store *s;
    Load *l;
    uint32_t ln, lat, raced;                       /* the same for loads (the first LOADS of a stretch) */
    uint32_t n, at, id, idle, broken;              /* stores of the native stretch; how many the reference has made; its stop */
    uint64_t target;
    int k, worst;
};
typedef struct { uint64_t calls[2], tn[2], nn[2], tl[2], nl[2], cmp, left, nan, bad, stretch, raced; } Stat;   /* [1]: MainThread */

uint8_t k4_mode[K4_COUNT] = {[0 ... K4_COUNT - 1] = K4M_UNSET};
#define X(n) #n,
static const char *const k4_name[] = {K4_EACH(X)};
#undef X
#define X(n) k4_on_##n,
static int (*const k4_on[])(Ctx *) = {K4_EACH(X)};
#undef X
#define X(n) k4n_##n,
static void (*const k4_nat[])(Ctx *, K4Seg *) = {K4_EACH(X)};
#undef X
#define X(n) k4r_##n,
static void (*const k4_ref[])(Ctx *, K4Seg *) = {K4_EACH(X)};
#undef X
#define X(n) f_##n,
static void (*const k4_lifted[])(Ctx *A64_NOESC) = {K4_EACH(X)};
#undef X
static Stat k4_s[K4_COUNT];
static uint64_t k4_t0, k4_f0;
static _Thread_local int k4_pass, k4_depth;        /* k4_pass: 1 + the function whose next entry is the lifted body's */
static _Thread_local K4Seg *k4_seg[DEPTH];
static _Thread_local uint32_t k4_rnd, k4_main_at;
static _Thread_local int k4_main;
#define ADD(v, x) __atomic_fetch_add(&(v), (x), __ATOMIC_RELAXED)
static void add2(uint64_t *v, uint64_t x, int m) { ADD(v[0], x); if (m) ADD(v[1], x); }

static __attribute__((noinline, cold)) void k4_parse(void) {
    const char *e = getenv("HOS_NATIVE_KERNELS"), *only = getenv("HOS_K4_ONLY"), *skip = getenv("HOS_K4_SKIP");
    char s[160] = ",";
    if (e) snprintf(s, sizeof s, ",%s,", e);
    const int m = !strstr(s, ",k4,") ? K4M_OFF : strstr(s, ",check,") ? K4M_CHECK : strstr(s, ",time,") ? K4M_TIME : strstr(s, ",count,") ? K4M_COUNT : K4M_ON;
    int n = 0;
    for (int i = 0; i < K4_COUNT; i++) {
        const int use = m != K4M_OFF && (!only || !*only || strstr(only, k4_name[i])) && !(skip && strstr(skip, k4_name[i]));
        n += use;
        __atomic_store_n(&k4_mode[i], (uint8_t)(use ? m : K4M_OFF), __ATOMIC_RELAXED);
    }
    if (n) hos_log("native kernels: k4 %d of %d functions, %s", n, K4_COUNT, m == K4M_CHECK ? "check" : m == K4M_TIME ? "time" : m == K4M_COUNT ? "count" : "on");
}

/* every 600 frames, in the other kernels' form; ms = the mean of the timed calls times the calls */
static void k4_report(void) {
    const uint64_t f = (uint64_t)hos_vi_presents(), t = __rdtsc();
    uint64_t f0 = __atomic_load_n(&k4_f0, __ATOMIC_RELAXED);
    if (f - f0 < 600 || !__atomic_compare_exchange_n(&k4_f0, &f0, f, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) return;
    static uint64_t q0;
    const uint64_t q = (uint64_t)hos_now_ns(), t0 = k4_t0;
    const double ghz = t0 && q > q0 ? (double)(t - t0) / (double)(q - q0) : 0, per = (double)(f - f0);
    k4_t0 = t, q0 = q;
#define TAKE(v) (double)__atomic_exchange_n(&(v), 0, __ATOMIC_RELAXED)
#define SEEN(v) (unsigned long long)__atomic_load_n(&(v), __ATOMIC_RELAXED)
    for (int i = 0; i < K4_COUNT; i++) {
        double n[2], l[2], a[2];
        for (int m = 0; m < 2; m++) {
            const double cl = TAKE(k4_s[i].calls[m]), tl = TAKE(k4_s[i].tl[m]), nl = TAKE(k4_s[i].nl[m]), ta = TAKE(k4_s[i].tn[m]), na = TAKE(k4_s[i].nn[m]);
            n[m] = cl / per, l[m] = nl && ghz ? tl / nl * cl / ghz / 1e6 / per : 0, a[m] = na && ghz ? ta / na * cl / ghz / 1e6 / per : 0;
        }
        if (n[0] == 0 || ghz == 0) continue;       /* (the first report only sets the clock) */
        hos_log("native kernels: %s %.1f calls a frame, lifted %.4f ms (%.0f ns a call), native %.4f ms, left to the "
                "lifted body %llu, NaN bits only %llu, DIFFERENT %llu", k4_name[i], n[0], l[0], l[0] * 1e6 / n[0], a[0],
                SEEN(k4_s[i].left), SEEN(k4_s[i].nan), SEEN(k4_s[i].bad));
        hos_log("native kernels: k4 %s MainThread %.1f calls a frame, lifted %.4f ms, native %.4f ms; since the start: compared %llu in %llu stretches, %llu given up",
                k4_name[i], n[1], l[1], a[1], SEEN(k4_s[i].cmp), SEEN(k4_s[i].stretch), SEEN(k4_s[i].raced));
    }
#undef TAKE
#undef SEEN
}
static int k4_on_main(void) {
    if (!(k4_main_at++ & 255)) { const char *tn = hos_thread_name(hos_self()); k4_main = tn && strstr(tn, "Main") != 0; }
    return k4_main;
}

/* ==== check: the two runs in step ================================================================================ */

static int lanes(uint64_t x, uint64_t y) {         /* 0 equal, 1 NaN bits only, 2 different */
    if (x == y) return 0;
    for (int i = 0; i < 2; i++, x >>= 32, y >>= 32) {
        const uint32_t p = (uint32_t)x, q = (uint32_t)y;
        if (p != q && !((p & 0x7fffffff) > 0x7f800000 && (q & 0x7fffffff) > 0x7f800000)) return 2;
    }
    return 1;
}
static void tell(K4Seg *g, int d, const char *what, uint32_t i, uint64_t nat, uint64_t ref) {
    if (d > g->worst) g->worst = d;
    if (ADD(k4_s[g->k].stretch, 0) && d && ADD(k4_s[g->k].bad, 0) < 8)
        hos_log("native kernels: k4 %s %s %s %u: native %016llx lifted %016llx (stop %u)", k4_name[g->k], d == 1 ? "NaN" : "differs:", what, i,
                (unsigned long long)nat, (unsigned long long)ref, g->id);
}
static uint8_t *host(uint64_t a) { return (uint8_t *)A64_PTR(a); }
void k4n_store(K4Seg *g, uint64_t a, uint32_t n, uint64_t lo, uint64_t hi) {
    if (UNLIKELY(g->n >= STORES)) { g->broken = 1; k4n_stop(g, 0xffffffffu, 0); }   /* (never comes back) */
    Store *s = &g->s[g->n++];
    const uint64_t v[2] = {n < 8 ? lo & ((1ull << 8 * n) - 1) : lo, n == 16 ? hi : 0};
    uint64_t w[2] = {0, 0};
    memcpy(w, host(a), n);
    s->a = a, s->n = n, s->lo = v[0], s->hi = v[1], s->was_lo = w[0], s->was_hi = w[1];
    memcpy(host(a), v, n);
    A64_MARK(a, n);
}
void k4r_store(K4Seg *g, uint64_t a, uint32_t n, uint64_t lo, uint64_t hi) {
    const uint64_t v[2] = {n < 8 ? lo & ((1ull << 8 * n) - 1) : lo, n == 16 ? hi : 0};
    memcpy(host(a), v, n);
    A64_MARK(a, n);
    const uint32_t i = g->at++;
    if (g->broken) return;
    if (i >= g->n) { if (i == g->n) tell(g, 2, "a store the native body does not make, number", i, 0, a); return; }
    const Store *s = &g->s[i];
    if (s->a != a || s->n != n) { tell(g, 2, "address of store", i, s->a, a); return; }
    if (s->lo != v[0]) tell(g, lanes(s->lo, v[0]), "store", i, s->lo, v[0]);
    if (s->hi != v[1]) tell(g, lanes(s->hi, v[1]), "store, high half,", i, s->hi, v[1]);
}
static void load_note(K4Seg *g, uint64_t a, uint64_t lo, uint64_t hi) {
    if (g->ln < LOADS) { Load *l = &g->l[g->ln]; l->a = a, l->lo = lo, l->hi = hi; }
    g->ln++;
}
static void load_same(K4Seg *g, uint64_t a, uint64_t lo, uint64_t hi) {
    const uint32_t i = g->lat++;
    if (g->broken || g->worst == 2 || i >= g->ln || i >= LOADS) return;   /* (one more than the native: its stop or stores tell) */
    const Load *l = &g->l[i];
    if (l->a != a) { tell(g, 2, "address of load", i, l->a, a); return; }
    if (lanes(l->lo, lo) == 2 || lanes(l->hi, hi) == 2) g->raced = g->broken = 1;
}
uint64_t k4n_load(K4Seg *g, uint64_t a, uint32_t n) { uint64_t v = 0; memcpy(&v, host(a), n); load_note(g, a, v, 0); return v; }
uint64_t k4r_load(K4Seg *g, uint64_t a, uint32_t n) { uint64_t v = 0; memcpy(&v, host(a), n); load_same(g, a, v, 0); return v; }
void k4n_loadq(K4Seg *g, uint64_t a, uint64_t *q) { memcpy(q, host(a), 16); load_note(g, a, q[0], q[1]); }
void k4r_loadq(K4Seg *g, uint64_t a, uint64_t *q) { memcpy(q, host(a), 16); load_same(g, a, q[0], q[1]); }
void k4n_stop(K4Seg *g, uint32_t id, uint64_t target) {
    g->id = id, g->target = target;
#ifdef _WIN32
    const unsigned m = _mm_getcsr();
    SwitchToFiber(g->ref);
    _mm_setcsr(m);
#endif
}
static void native_turn(K4Seg *g) {
    g->n = g->at = g->ln = g->lat = 0;
#ifdef _WIN32
    const unsigned m = _mm_getcsr();
    SwitchToFiber(g->fib);
    _mm_setcsr(m);
#endif
    for (uint32_t i = g->n; i-- > 0;) { const uint64_t w[2] = {g->s[i].was_lo, g->s[i].was_hi}; memcpy(host(g->s[i].a), w, g->s[i].n); }
}
void k4r_begin(K4Seg *g) {
    if (g->broken) return;
    g->nat = *g->rc;
    native_turn(g);
}
void k4r_end(K4Seg *g, uint32_t id, uint64_t target) {
    ADD(k4_s[g->k].stretch, 1);
    if (g->raced) return;
    if (g->broken) { if (g->worst < 2) tell(g, 2, "the native run was given up, stop", id, g->id, id); return; }
    if (g->id != id || g->target != target) { tell(g, 2, "stop", id, (uint64_t)g->id << 32 | (uint32_t)g->target, (uint64_t)id << 32 | (uint32_t)target); g->broken = 1; return; }
    if (g->at != g->n) tell(g, 2, "stores", g->at, g->n, g->at);
    const Ctx *a = &g->nat, *b = g->rc;
    for (uint32_t i = 0; i < 32; i++) {
        if (a->x[i] != b->x[i]) tell(g, lanes(a->x[i], b->x[i]), "x", i, a->x[i], b->x[i]);
        if (a->vreg[i][0] != b->vreg[i][0]) tell(g, lanes(a->vreg[i][0], b->vreg[i][0]), "v", i, a->vreg[i][0], b->vreg[i][0]);
        if (a->vreg[i][1] != b->vreg[i][1]) tell(g, lanes(a->vreg[i][1], b->vreg[i][1]), "v high half", i, a->vreg[i][1], b->vreg[i][1]);
    }
    if (a->n != b->n || a->z != b->z || a->c != b->c || a->v != b->v) tell(g, 2, "flags", 0, a->n | a->z << 8 | a->c << 16 | a->v << 24, b->n | b->z << 8 | b->c << 16 | b->v << 24);
    if (g->worst == 2) g->broken = 1;              /* (its registers are wrong from here on: not followed further) */
}
#ifdef _WIN32
static void CALLBACK native_fiber(void *p) {
    K4Seg *g = p;
    for (;;) {
        if (g->nat.fpcr & K4_FZ) _mm_setcsr(_mm_getcsr() | 0x8040u);
        g->run(&g->nat, g);                        /* (its last stop is inside) */
        _mm_setcsr(0x1f80);
        g->idle = 1;                               /* asked to go on after its end: the next call */
    }
}
static int k4_check(Ctx *c, int k) {
    if (k4_depth >= DEPTH) return 0;
    K4Seg *g = k4_seg[k4_depth];
    if (!g) {
        g = calloc(1, sizeof *g);
        if (!g || !(g->s = malloc(STORES * sizeof *g->s)) || !(g->l = malloc(LOADS * sizeof *g->l))) { if (g) free(g->s); free(g); return 0; }
        k4_seg[k4_depth] = g;
    }
    if (!IsThreadAFiber()) ConvertThreadToFiberEx(0, FIBER_FLAG_FLOAT_SWITCH);
    g->ref = GetCurrentFiber();
    if (g->broken && g->fib) { DeleteFiber(g->fib); g->fib = 0; }
    if (!g->fib && !(g->fib = CreateFiberEx(65536, 1 << 20, FIBER_FLAG_FLOAT_SWITCH, native_fiber, g))) return 0;
    g->broken = g->raced = 0, g->worst = 0, g->k = k, g->rc = c, g->in = *c, g->run = k4_nat[k];
    k4_depth++;
    k4r_begin(g);
    k4_ref[k](c, g);
    k4_depth--;
    if (g->raced) ADD(k4_s[k].raced, 1); else ADD(k4_s[k].cmp, 1);
    if (g->worst == 1) ADD(k4_s[k].nan, 1);
    if (g->worst == 2 && ADD(k4_s[k].bad, 1) < 8)
        hos_log("native kernels: %s DIFFERENT (x0 %#llx x1 %#llx x2 %#llx x3 %#llx lr %#llx)", k4_name[k], (unsigned long long)g->in.x[0],
                (unsigned long long)g->in.x[1], (unsigned long long)g->in.x[2], (unsigned long long)g->in.x[3], (unsigned long long)g->in.x[30]);
    return 1;
}
#else
static int k4_check(Ctx *c, int k) { (void)c; (void)k; return 0; }
#endif

__attribute__((noinline)) int k4_slow(Ctx *c, int k) {
    if (k4_mode[k] == K4M_UNSET) k4_parse();
    const int m = k4_mode[k];
    if (m == K4M_OFF) return 0;
    if (m == K4M_ON) return k4_on[k](c);
    if (k4_pass == k + 1) { k4_pass = 0; return 0; }
    const int main = k4_on_main();
    add2(k4_s[k].calls, 1, main);
    int native = 0;
    if (m == K4M_CHECK) {
        if (!(c->fpcr & K4_OTHER) && k4_check(c, k)) { k4_report(); return 1; }
        ADD(k4_s[k].left, 1);
        return 0;
    }
    if (m == K4M_TIME) {
        if (!k4_rnd) k4_rnd = (uint32_t)__rdtsc() | 1;
        k4_rnd ^= k4_rnd << 13, k4_rnd ^= k4_rnd >> 17, k4_rnd ^= k4_rnd << 5;
        native = k4_rnd >> 16 & 1;
    }
    uint64_t t = __rdtsc();
    if (native) {
        if (k4_on[k](c)) { t = __rdtsc() - t; add2(k4_s[k].tn, t, main), add2(k4_s[k].nn, 1, main); }
        else { ADD(k4_s[k].left, 1); return 0; }
    } else {
        k4_pass = k + 1;
        k4_lifted[k](c);
        t = __rdtsc() - t, add2(k4_s[k].tl, t, main), add2(k4_s[k].nl, 1, main);
    }
    k4_report();
    return 1;
}
