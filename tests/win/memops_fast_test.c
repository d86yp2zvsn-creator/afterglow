/* host/hos_speed.c's memcpy / memset fast paths against the lifted sdk __memcpy_aarch64 and memset (tests/win/memops_fast.py
   copies them out of a lift as f_lifted_memcpy / f_lifted_memset). Each case runs on the same guest bytes twice, lifted
   and hooked: x0, every byte of the arena near the range and every page mark must agree. Guard pages around each arena
   are reserved but not committed, so a read or write past a range ends the test.
   memops_fast_test on|off */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include "hos.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void f_lifted_memcpy(Ctx *A64_NOESC c);
void f_lifted_memset(Ctx *A64_NOESC c);
int hos_fast_memcpy(Ctx *A64_NOESC c);
int hos_fast_memset(Ctx *A64_NOESC c);
typedef void (*Fn)(Ctx *A64_NOESC c);

uint8_t a64_dirty[A64_DIRTY_PAGES];
#ifdef A64_DIRTY_SUM
uint8_t a64_dirty_sum[A64_DIRTY_PAGES >> 6];
#endif

void hos_log(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    printf("log: ");
    vprintf(fmt, ap);
    printf("\n");
    va_end(ap);
}

/* (a copy of hos_mem.c's: the test does not link the host's memory manager) */
void hos_mark_written(const void *p, size_t n) {
    const uintptr_t a = (uintptr_t)p - (uintptr_t)A64_MEM;
    if (!n || (uintptr_t)p < (uintptr_t)A64_MEM || a >= HOS_GUEST_SPACE) return;
    for (uintptr_t q = a >> 12; q <= (a + n - 1) >> 12 && q < A64_DIRTY_PAGES; q++)
        __atomic_store_n(&a64_dirty[q], 1, __ATOMIC_RELEASE);
}

/* the lift's wrappers for the BEFORE hooks (lifter/addr_hooks.py wrap_emit) */
static void f_hooked_memcpy(Ctx *A64_NOESC c) {
    if (hos_fast_memcpy(c)) return;
    f_lifted_memcpy(c);
}
static void f_hooked_memset(Ctx *A64_NOESC c) {
    if (hos_fast_memset(c)) return;
    f_lifted_memset(c);
}

typedef struct { uint64_t lo, size; uint8_t *pristine; } Arena;
static Arena arenas[3];
static int narenas, fails, cases;
static uint64_t rng = 0x9E3779B97F4A7C15ULL;

static uint64_t rnd(void) {
    rng ^= rng << 13, rng ^= rng >> 7, rng ^= rng << 17;
    return rng;
}

static void fail(const char *fmt, ...) {
    if (++fails > 20) return;
    va_list ap;
    va_start(ap, fmt);
    printf("FAIL ");
    vprintf(fmt, ap);
    printf("\n");
    va_end(ap);
}

/* guest [lo, lo + size) committed, 64 KB reserved and not committed on each side (none above the window's end) */
static int add_arena(uint64_t lo, uint64_t size) {
    const uint64_t guard = 0x10000, top = lo + size >= HOS_SPACE_END ? 0 : guard;
    if (!VirtualAlloc(GP(lo - guard), guard + size + top, MEM_RESERVE, PAGE_NOACCESS) ||
        !VirtualAlloc(GP(lo), size, MEM_COMMIT, PAGE_READWRITE))
        return 0;
    Arena *a = &arenas[narenas++];
    a->lo = lo, a->size = size, a->pristine = malloc(size);
    for (uint64_t i = 0; i < size; i += 8) {
        uint64_t v = rnd();
        memcpy(a->pristine + i, &v, 8);
    }
    memcpy(GP(lo), a->pristine, size);
    return 1;
}

static Arena *arena_of(uint64_t g) {
    g &= 0x00FFFFFFFFFFFFFFULL;
    for (int i = 0; i < narenas; i++)
        if (g >= arenas[i].lo && g < arenas[i].lo + arenas[i].size) return &arenas[i];
    return NULL;
}

/* [*lo, *hi): the arena bytes a case may touch, with 4 KB of slack each side */
static void span(Arena *a, uint64_t p, uint64_t n, uint64_t *lo, uint64_t *hi) {
    p &= 0x00FFFFFFFFFFFFFFULL;
    *lo = p - a->lo > 4096 ? p - 4096 : a->lo;
    *hi = p + n + 4096 < a->lo + a->size ? p + n + 4096 : a->lo + a->size;
}

static uint8_t *saved;
static uint8_t saved_marks[1 << 16];

/* one call of f on {x0, x1, x2}, lifted and hooked, from the same bytes; the arena is pristine again afterwards */
static void check(const char *what, Fn lifted, Fn hooked, uint64_t x0, uint64_t x1, uint64_t x2, uint64_t src, uint64_t ns) {
    Arena *a = arena_of(x0);
    if (!a) { fail("%s: dst %#llx is in no arena", what, (unsigned long long)x0); return; }
    uint64_t lo, hi, slo = 0, shi = 0;
    span(a, x0, x2, &lo, &hi);
    Arena *sa = ns ? arena_of(src) : NULL;
    if (sa) span(sa, src, ns, &slo, &shi);
    const uint64_t p0 = a->lo >> 12, np = a->size >> 12;
    Ctx c;
    uint64_t r[2];
    for (int k = 0; k < 2; k++) {
        memset(&a64_dirty[p0], 0, np);
        memset(&c, 0, sizeof c);
        c.x[0] = x0, c.x[1] = x1, c.x[2] = x2;
        (k ? hooked : lifted)(&c);
        r[k] = c.x[0];
        if (!k) {
            memcpy(saved, GP(lo), hi - lo);
            memcpy(saved_marks, &a64_dirty[p0], np);
        } else {
            if (memcmp(saved, GP(lo), hi - lo)) {
                uint64_t at = 0;
                while (saved[at] == ((uint8_t *)GP(lo))[at]) at++;
                fail("%s (x0 %#llx x1 %#llx x2 %#llx): byte %#llx is %02x lifted, %02x hooked", what,
                     (unsigned long long)x0, (unsigned long long)x1, (unsigned long long)x2,
                     (unsigned long long)(lo + at), saved[at], ((uint8_t *)GP(lo))[at]);
            }
            if (memcmp(saved_marks, &a64_dirty[p0], np))
                fail("%s (x0 %#llx x1 %#llx x2 %#llx): the page marks differ", what, (unsigned long long)x0,
                     (unsigned long long)x1, (unsigned long long)x2);
            if (r[0] != r[1])
                fail("%s (x0 %#llx x2 %#llx): x0 %#llx lifted, %#llx hooked", what, (unsigned long long)x0,
                     (unsigned long long)x2, (unsigned long long)r[0], (unsigned long long)r[1]);
        }
        memcpy(GP(lo), a->pristine + (lo - a->lo), hi - lo);   /* (the source is restored too: it may overlap) */
        if (sa) memcpy(GP(slo), sa->pristine + (slo - sa->lo), shi - slo);
    }
    memset(&a64_dirty[p0], 0, np);
    if ((++cases & 4095) == 0)
        for (int i = 0; i < narenas; i++)
            if (memcmp(GP(arenas[i].lo), arenas[i].pristine, arenas[i].size))
                fail("%s: arena %d changed outside the checked span", what, i);
}

static void copy(const char *what, uint64_t d, uint64_t s, uint64_t n) {
    check(what, f_lifted_memcpy, f_hooked_memcpy, d, s, n, s, n);
}

static void fill(const char *what, uint64_t d, uint64_t v, uint64_t n) {
    check(what, f_lifted_memset, f_hooked_memset, d, v, n, 0, 0);
}

static double now(void) {
    LARGE_INTEGER t, hz;
    QueryPerformanceCounter(&t);
    QueryPerformanceFrequency(&hz);
    return (double)t.QuadPart / (double)hz.QuadPart;
}

/* a range the hook must leave to the lifted body: it answers 0 and writes nothing */
static void refused(const char *what, int (*hook)(Ctx *A64_NOESC), uint64_t x0, uint64_t x1, uint64_t x2, int want) {
    Ctx c;
    memset(&c, 0, sizeof c);
    c.x[0] = x0, c.x[1] = x1, c.x[2] = x2;
    int got = hook(&c);
    if (got != want || c.x[0] != x0)
        fail("%s (x0 %#llx x1 %#llx x2 %#llx): the hook answered %d, expected %d", what, (unsigned long long)x0,
             (unsigned long long)x1, (unsigned long long)x2, got, want);
}

int main(int argc, char **argv) {
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
    if (argc < 2) {
        fprintf(stderr, "usage: memops_fast_test on|off\n");
        return 2;
    }
    const int on = strcmp(argv[1], "on") == 0;
    const uint64_t A = 0x30000000ULL, ASZ = 0x400000, TOP = HOS_SPACE_END - 0x20000, FLOOR = 0x100000;
    if (!add_arena(A, ASZ) || !add_arena(TOP, 0x20000) || !add_arena(FLOOR, 0x20000)) {
        fprintf(stderr, "cannot place the guest arenas (error %lu)\n", GetLastError());
        return 2;
    }
    saved = malloc(ASZ + 0x4000);
    const int f0 = fails;
    const uint64_t D = A + 0x10000, S = A + 0x200000;
    const uint64_t tag = 0x5AULL << 56, tag2 = 0xA5ULL << 56, step = on ? 1 : 7;   /* (knob off: the hooks answer nothing) */

    /* memcpy: apart, every size 0..4096 (all 16 x 16 alignments up to 256 bytes, 8 random ones above) */
    for (uint64_t n = 0; n <= 4096; n += step)
        for (int k = 0; k < (n <= 256 ? 256 : 8); k++) {
            uint64_t da = n <= 256 ? (uint64_t)(k & 15) : rnd() & 63, sa = n <= 256 ? (uint64_t)(k >> 4) : rnd() & 63;
            copy("memcpy apart", D + da, S + sa, n);
        }
    /* overlap: every distance within n + 16 for n <= 600, 50 random distances for larger n, then long runs */
    const uint64_t O = A + 0x100000;
    for (uint64_t n = 0; n <= 600; n += step) {
        uint64_t base = O + (rnd() & 63);
        for (int64_t k = -(int64_t)n - 16; k <= (int64_t)n + 16; k++) copy("memcpy overlap", base, base + k, n);
    }
    for (uint64_t n = 601; n <= 4096; n += 37)
        for (int i = 0; i < 50; i++) {
            int64_t k = (int64_t)(rnd() % (2 * n + 33)) - (int64_t)n - 16;
            uint64_t base = O + (rnd() & 63);
            copy("memcpy overlap", base, base + k, n);
        }
    static const uint64_t longs[] = {0x10000, 0x10001, 0x30d43, 0x80000};
    static const int64_t dist[] = {0, 1, -1, 15, -15, 16, -16, 64, -64, 127, -129, 4095, -4096, 0x8001, -0x7fff};
    for (int i = 0; i < 4; i++)
        for (int j = 0; j < (int)(sizeof dist / sizeof dist[0]); j++) {
            uint64_t base = A + 0x100000 + (rnd() & 63);
            copy("memcpy long overlap", base, base + dist[j], longs[i]);
            copy("memcpy long apart", D + (rnd() & 63), S + (rnd() & 63), longs[i]);
        }
    /* dst == src, tagged pointers, ranges flush with each arena's ends (guard pages beyond) */
    for (uint64_t n = 0; n <= 300; n++) copy("memcpy dst == src", D + (n & 15), D + (n & 15), n);
    copy("memcpy dst == src", D, D, 5000);
    for (uint64_t n = 1; n <= 4096; n += 7) {   /* (from 1: an empty range at an arena end lies in no arena) */
        copy("memcpy tagged", tag | (D + (n & 15)), tag2 | (S + (n & 31)), n);
        for (int i = 0; i < narenas; i++) {
            const uint64_t lo = arenas[i].lo, hi = lo + arenas[i].size, other = i ? A + 0x300000 : arenas[1].lo + 0x8000;
            copy("memcpy dst at the arena end", hi - n, other, n);
            copy("memcpy src at the arena end", other, hi - n, n);
            copy("memcpy dst at the arena start", lo, other + 5, n);
            copy("memcpy src at the arena start", other + 3, lo, n);
        }
    }
    if (fails == f0) printf("ok   memcpy: %d cases agree (bytes, page marks, x0)\n", cases);
    const int c0 = cases, f1 = fails;

    /* memset: every size 0..4096 x 16 alignments, values with other bits in x1, edges, long runs */
    for (uint64_t n = 0; n <= 4096; n += step)
        for (uint64_t da = 0; da < 16; da++) {
            uint64_t v = (n + da) % 3 == 0 ? 0 : (n + da) % 3 == 1 ? 0xff : rnd();
            fill("memset", D + da, v, n);
        }
    for (uint64_t n = 1; n <= 4096; n += 5) {
        fill("memset tagged", tag | (D + (n & 15)), rnd(), n);
        for (int i = 0; i < narenas; i++) {
            fill("memset at the arena end", arenas[i].lo + arenas[i].size - n, rnd(), n);
            fill("memset at the arena start", arenas[i].lo, rnd(), n);
        }
    }
    for (int i = 0; i < 4; i++) fill("memset long", D + (rnd() & 63), rnd(), longs[i]);
    if (fails == f1) printf("ok   memset: %d cases agree (bytes, page marks, x0)\n", cases - c0);

    /* ranges the hook leaves to the lifted body (not run: the lifted body would fault there) */
    const int f2 = fails, any = on;
    refused("memcpy dst below 1 MB", hos_fast_memcpy, FLOOR - 0x10, S, 0x20, 0);
    refused("memcpy src below 1 MB", hos_fast_memcpy, D, FLOOR - 1, 2, 0);
    refused("memcpy dst past the window", hos_fast_memcpy, HOS_SPACE_END - 0x10, S, 0x20, 0);
    refused("memcpy src at the window's end", hos_fast_memcpy, D, HOS_SPACE_END, 1, 0);
    refused("memcpy n = 2^63", hos_fast_memcpy, D, S, 1ULL << 63, 0);
    refused("memcpy the address mask wraps", hos_fast_memcpy, 0x00FFFFFFFFFFFFF0ULL, S, 0x20, 0);
    refused("memcpy n = 0 anywhere", hos_fast_memcpy, 0x10, 0x20, 0, any);
    refused("memcpy dst == src, n > 128, anywhere", hos_fast_memcpy, 0x10, 0x10, 0x1000, any);
    refused("memset below 1 MB", hos_fast_memset, 0x80, 0, 0x10, 0);
    refused("memset past the window", hos_fast_memset, HOS_SPACE_END - 1, 0, 2, 0);
    refused("memset n = 2^63", hos_fast_memset, D, 0, 1ULL << 63, 0);
    refused("memset n = 0 anywhere", hos_fast_memset, 0x10, 0, 0, any);
    refused("memcpy in range", hos_fast_memcpy, D, S, 64, on);
    refused("memset in range", hos_fast_memset, D, 7, 64, on);
    memcpy(GP(A), arenas[0].pristine, ASZ);
    if (fails == f2) printf("ok   out-of-window ranges go to the lifted body; in range the hook answers only with the knob on\n");

    /* time a call, lifted and hooked */
    static const uint64_t sizes[] = {3, 8, 16, 40, 64, 256, 1024, 4096, 65536};
    for (int i = 0; i < (int)(sizeof sizes / sizeof sizes[0]); i++) {
        const uint64_t n = sizes[i];
        const int reps = (int)(64ULL * 1024 * 1024 / (n + 64));
        double t[4];
        for (int k = 0; k < 4; k++) {
            Fn f = k == 0 ? f_lifted_memcpy : k == 1 ? f_hooked_memcpy : k == 2 ? f_lifted_memset : f_hooked_memset;
            Ctx c;
            memset(&c, 0, sizeof c);
            double t0 = now();
            for (int r = 0; r < reps; r++) {
                c.x[0] = D + (r & 7) * 8, c.x[1] = k < 2 ? S + (r & 7) * 8 : (uint64_t)r, c.x[2] = n;
                f(&c);
            }
            t[k] = (now() - t0) / reps * 1e9;
        }
        printf("time  %6llu bytes: memcpy lifted %8.1f ns, hooked %8.1f ns (%.2fx); memset lifted %8.1f ns, hooked %8.1f ns (%.2fx)\n",
               (unsigned long long)n, t[0], t[1], t[0] / t[1], t[2], t[3], t[2] / t[3]);
    }
    printf("%s (%d cases)\n", fails ? "SOME FAILED" : "passed", cases);
    return fails ? 1 : 0;
}
