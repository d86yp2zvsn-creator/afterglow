/* host/hos_speed.c's towlower fast path against the lifted sdk towlower (tests/win/towlower_fast.py copies it out of a lift
   into the work folder as f_lifted_towlower and maps the guest image read-only, as the game sees it).
   towlower_fast_test <image.bin> <image base> <table names> <probe names> on|off [full] */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include "hos.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void f_lifted_towlower(Ctx *A64_NOESC c);
int hos_towlower_ascii(Ctx *A64_NOESC c);
typedef void (*Lower)(Ctx *A64_NOESC c);

void hos_log(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    printf("log: ");
    vprintf(fmt, ap);
    printf("\n");
    va_end(ap);
}

/* the lift's wrapper for a BEFORE hook (lifter/addr_hooks.py wrap_emit), around the lifted body */
static void f_hooked(Ctx *A64_NOESC c) {
    if (hos_towlower_ascii(c)) return;
    f_lifted_towlower(c);
}

static Lower volatile old_fn = f_lifted_towlower, new_fn = f_hooked;
static Ctx ctx_old, ctx_new;
static int fails;

static void expect(const char *what, int ok, const char *detail) {
    printf("%-4s %s%s%s\n", ok ? "ok" : "FAIL", what, ok ? "" : ": ", ok ? "" : detail);
    if (!ok) fails++;
}

static uint64_t call(Lower f, Ctx *c, uint64_t x0) {
    c->x[0] = x0;
    f(c);
    return c->x[0];
}

static int map_image(const char *path, uint64_t base) {
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    _fseeki64(f, 0, SEEK_END);
    size_t size = (size_t)_ftelli64(f);
    _fseeki64(f, 0, SEEK_SET);
    uint8_t *want = (uint8_t *)A64_PTR(base);
    uint8_t *at = VirtualAlloc(want, size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    size_t got = at == want ? fread(at, 1, size, f) : 0;
    fclose(f);
    DWORD old;
    return got == size && VirtualProtect(at, size, PAGE_READONLY, &old);   /* (the test only reads the image) */
}

/* every step-th 32-bit input in [lo, hi) with ntops top halves: the same x0 from both; returns how many the hook answered */
static uint64_t sweep(uint64_t lo, uint64_t hi, uint64_t step, int ntops, uint64_t *bad_in, uint64_t *bad_old,
                      uint64_t *bad_new) {
    static const uint64_t tops[] = {0, 0xFFFFFFFF00000000ULL, 0xDEADBEEF00000000ULL};
    uint64_t handled = 0;
    for (uint64_t v = lo; v < hi; v += step)
        for (int t = 0; t < ntops; t++) {
            uint64_t in = tops[t] | v, a = call(old_fn, &ctx_old, in);
            ctx_new.x[0] = in;
            if (hos_towlower_ascii(&ctx_new)) handled++;
            uint64_t b = call(new_fn, &ctx_new, in);
            if (a != b && !*bad_in && !*bad_old) { *bad_in = in; *bad_old = a; *bad_new = b; }
        }
    return handled;
}

typedef struct { uint16_t *s; } Name;

static Name *read_names(const char *path, int *count) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    int cap = 1024, n = 0;
    Name *out = malloc(cap * sizeof *out);
    char line[4096];
    while (fgets(line, sizeof line, f)) {
        size_t len = strcspn(line, "\r\n");
        line[len] = 0;
        int w = MultiByteToWideChar(CP_UTF8, 0, line, -1, NULL, 0);
        if (w <= 0) continue;
        if (n == cap) out = realloc(out, (cap *= 2) * sizeof *out);
        out[n].s = malloc(w * sizeof(uint16_t));
        MultiByteToWideChar(CP_UTF8, 0, line, -1, (wchar_t *)out[n].s, w);
        n++;
    }
    fclose(f);
    *count = n;
    return out;
}

/* Wwise's name compare (main 0x418a1c0 / 0x4189fa0): lower a character of each, go on while equal and not
   the end; the names match when the last lowered pair is equal in its low 16 bits */
static int names_match(Lower f, Ctx *c, const uint16_t *a, const uint16_t *b) {
    for (;;) {
        uint32_t la = (uint32_t)call(f, c, *a++), lb = (uint32_t)call(f, c, *b++);
        if ((la & 0xFFFF) == 0 || (la & 0xFFFF) != (lb & 0xFFFF)) return ((la ^ lb) & 0xFFFF) == 0;
    }
}

/* the first table entry whose name matches, -1 for none (Wwise scans its 64-byte entries the same way) */
static int lookup(Lower f, Ctx *c, const Name *table, int n, const uint16_t *probe) {
    for (int i = 0; i < n; i++)
        if (names_match(f, c, table[i].s, probe)) return i;
    return -1;
}

static double now(void) {
    LARGE_INTEGER t, hz;
    QueryPerformanceCounter(&t);
    QueryPerformanceFrequency(&hz);
    return (double)t.QuadPart / (double)hz.QuadPart;
}

int main(int argc, char **argv) {
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
    if (argc < 6) {
        fprintf(stderr, "usage: towlower_fast_test <image.bin> <image base> <table names> <probe names> on|off [full]\n");
        return 2;
    }
    int on = strcmp(argv[5], "on") == 0, full = argc > 6 && strcmp(argv[6], "full") == 0;
    char msg[512];
    if (!map_image(argv[1], strtoull(argv[2], NULL, 0))) {
        fprintf(stderr, "cannot map %s at the guest base\n", argv[1]);
        return 2;
    }

    /* 1. every character: the hooked function returns what the lifted one does */
    uint64_t bad_in = 0, bad_old = 0, bad_new = 0, handled;
    handled = sweep(0, 0x40000, 1, 3, &bad_in, &bad_old, &bad_new);
    handled += full ? sweep(0x40000, 0x100000000ULL, 1, 1, &bad_in, &bad_old, &bad_new)
                    : sweep(0x40000, 0x100000000ULL, 65521, 3, &bad_in, &bad_old, &bad_new);
    snprintf(msg, sizeof msg, "x0 %#llx: lifted %#llx, hooked %#llx", (unsigned long long)bad_in,
             (unsigned long long)bad_old, (unsigned long long)bad_new);
    expect(full ? "inputs 0..0x3ffff x 3 top halves, then all the rest of 2^32, agree"
                : "inputs 0..0x3ffff, then every 65521st, x 3 top halves agree",
           bad_in == 0 && bad_old == 0, msg);
    snprintf(msg, sizeof msg, "the hook answered %llu (expected %d)", (unsigned long long)handled, on ? 384 : 0);
    expect(on ? "the hook answers exactly the 128 ASCII inputs" : "knob off: the hook answers nothing", handled == (on ? 384u : 0u),
           msg);

    /* 2. lookups over the owner's names, as Wwise looks them up */
    int nt = 0, np = 0;
    Name *table = read_names(argv[3], &nt), *probes = read_names(argv[4], &np);
    if (!table || !probes || !nt || !np) {
        fprintf(stderr, "no names\n");
        return 2;
    }
    int differ = 0, found = 0, first = -1;
    double t0 = now();
    int *old_hit = malloc(np * sizeof(int));
    for (int i = 0; i < np; i++) old_hit[i] = lookup(old_fn, &ctx_old, table, nt, probes[i].s);
    double t1 = now();
    for (int i = 0; i < np; i++) {
        int h = lookup(new_fn, &ctx_new, table, nt, probes[i].s);
        if (h != old_hit[i] && first < 0) first = i;
        differ += h != old_hit[i];
        found += h >= 0;
    }
    double t2 = now();
    snprintf(msg, sizeof msg, "%d of %d lookups differ (first: probe line %d)", differ, np, first + 1);
    char what[160];
    snprintf(what, sizeof what, "%d lookups over %d names: the same entry for each (%d found)", np, nt, found);
    expect(what, differ == 0, msg);
    printf("time  lookups: lifted %.3f s, hooked %.3f s (%.2fx)\n", t1 - t0, t2 - t1, (t1 - t0) / (t2 - t1));

    /* 3. one call, over the names' own characters */
    static uint16_t chars[1 << 16];
    int nc = 0;
    for (int i = 0; i < nt && nc < (int)(sizeof chars / 2); i++)
        for (const uint16_t *s = table[i].s; *s && nc < (int)(sizeof chars / 2); s++) chars[nc++] = *s;
    const int rounds = 400;
    uint64_t sum_old = 0, sum_new = 0;
    t0 = now();
    for (int r = 0; r < rounds; r++)
        for (int i = 0; i < nc; i++) sum_old += call(old_fn, &ctx_old, chars[i]);
    t1 = now();
    for (int r = 0; r < rounds; r++)
        for (int i = 0; i < nc; i++) sum_new += call(new_fn, &ctx_new, chars[i]);
    t2 = now();
    double calls = (double)rounds * nc;
    expect("the per-call loop sums agree", sum_old == sum_new, "different sums");
    printf("time  one call: lifted %.2f ns, hooked %.2f ns (%.2fx)\n", (t1 - t0) / calls * 1e9, (t2 - t1) / calls * 1e9,
           (t1 - t0) / (t2 - t1));
    printf("%s\n", fails ? "SOME FAILED" : "passed");
    return fails ? 1 : 0;
}
