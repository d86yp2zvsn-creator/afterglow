/* tests/test_reglocals_diff.py's runtime: runs the synthetic program's lifted functions on seeded states and prints the
   guest state at every boundary (a line per event: x0-x30, SP, NZCV, FPSR, a hash of V0-V31, a hash of the memory).
   Two programs built from two lifts of the same code print the same lines when the lifts agree.
   Linked with the lift's own runtime (gen/a64_rt.c, a64_suyu.c, a64_table.c, a64_hooks.c) and host/hos_setjmp.c. */
#include "hos.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <windows.h>
#else
#include "posix/windows.h"
#include <sys/mman.h>
#endif

typedef struct { uint64_t a; void (*f)(Ctx *); const char *name; } RdFn;
extern const RdFn rd_fns[];         /* (rd_prog.c, written by the test: the functions run, the data segment) */
extern const int rd_nfns;
extern const uint8_t rd_data[];
extern const uint64_t rd_data_at, rd_data_size;

#define POOL 0x10000000ull          /* x0 and x1 point into it */
#define POOL_SIZE 0x10000ull
#define STACK 0x3fff0000ull
#define STACK_SIZE 0x10000ull
#define RET 0xdead0000ull           /* x30 when a function is run */
#define BAIL 0xba110000ull          /* the slot a trap comes back to */
#define MAX_EVENTS 20000
#define MAX_ABI 256

int hos_trace, hos_plt_trace_on;
void hos_log(const char *fmt, ...) { (void)fmt; }
static char self_;
HosThread *hos_self(void) { return (HosThread *)&self_; }
const char *hos_thread_name(HosThread *t) { (void)t; return "test"; }
void hos_trace_plt(Ctx *c, unsigned int idx) { (void)c; (void)idx; }
void hos_setjmp_return(Ctx *c, uint64_t target);
#ifndef _WIN32
SIZE_T VirtualQuery(const void *a, MEMORY_BASIC_INFORMATION *m, SIZE_T n) { (void)a, (void)m, (void)n; return 0; }
#endif

static uint64_t seed_, events_, calls_;
static struct { uint64_t a; uint32_t touch; } abi_[MAX_ABI];   /* (--abi: gen/callabi.txt of the lift compared) */
static int nabi_;

static uint64_t mix(uint64_t x) {
    x += 0x9e3779b97f4a7c15ull;
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ull;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebull;
    return x ^ (x >> 31);
}
static uint64_t hash_words(uint64_t h, const void *p, size_t bytes) {
    const uint64_t *w = p;
    for (size_t i = 0; i < bytes / 8; i++) h = (h ^ w[i]) * 0x100000001b3ull + (h >> 29);
    return h;
}
static void map(uint64_t at, uint64_t size) {
#ifdef _WIN32
    if (VirtualAlloc(A64_MEM + at, size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE)) return;
#else
    if (mmap(A64_MEM + at, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) != MAP_FAILED) return;
#endif
    fprintf(stderr, "no guest memory at %#llx\n", (unsigned long long)at);
    exit(3);
}

/* A function with a call summary (AG_LIFT_CALLABI=sum) is entered with only the registers it may touch written back, so
   only those (and x30) are printed at its boundaries, in the program without the summaries too */
static uint32_t mask_of(uint64_t fn) {
    for (int i = 0; i < nabi_; i++)
        if (abi_[i].a == fn) return abi_[i].touch | 1u << 30;
    return ~0u;
}
static void event(Ctx *c, const char *kind, uint64_t id, uint32_t mask) {
    uint64_t m = 0xcbf29ce484222325ull;
    if (++events_ > MAX_EVENTS) { printf("X events\n"); hos_setjmp_return(c, BAIL); }
    printf("E %s %llx", kind, (unsigned long long)id);
    for (int i = 0; i < 32; i++)
        if (mask >> i & 1) printf(" %llx", (unsigned long long)c->x[i]);
        else printf(" -");
    m = hash_words(m, A64_MEM + POOL, POOL_SIZE);
    m = hash_words(m, A64_MEM + STACK, STACK_SIZE);
    m = hash_words(m, A64_MEM + rd_data_at, rd_data_size);
    printf(" %d%d%d%d %llx %016llx %016llx\n", c->n, c->z, c->c, c->v, (unsigned long long)c->fpsr,
           (unsigned long long)hash_words(0xcbf29ce484222325ull, c->vreg, sizeof c->vreg), (unsigned long long)m);
}
void rd_enter(Ctx *c, uint64_t fn) { event(c, "enter", fn, mask_of(fn)); }
void rd_leave(Ctx *c, uint64_t fn) { event(c, "leave", fn, mask_of(fn)); }

/* the HLE the program calls: every register is seen, x0-x18 come back changed (what a call may change) */
void imp_rd_probe(Ctx *c) {
    event(c, "hle", ++calls_, ~0u);
    for (int i = 0; i <= 18; i++) c->x[i] = mix(seed_ ^ (calls_ << 8 | (uint64_t)i));
}
/* build.py's ENTRY_HOOK splice (the test puts it into one function): takes the call on odd x2 (and reads x5, which the
   function's own code does not), else changes an argument */
int entry_0x80002400(Ctx *c) {
    event(c, "entryhook", c->x[2], ~0u);
    if (c->x[2] & 1) { c->x[0] = c->x[1] + c->x[5] + 77; return 1; }
    c->x[3] ^= 0x55;
    return 0;
}
void a64_svc(Ctx *c, uint32_t imm) {
    event(c, "svc", imm, ~0u);
    calls_++;
    for (int i = 0; i <= 7; i++) c->x[i] = mix(seed_ ^ imm ^ (calls_ << 8 | (uint64_t)i));
}
void a64_on_trap(Ctx *c, uint64_t pc, uint32_t insn, const char *why) {
    (void)why;
    event(c, "trap", pc ^ (uint64_t)insn << 32, ~0u);
    hos_setjmp_return(c, BAIL);
    fprintf(stderr, "trap with no slot to return to\n");
    exit(4);
}
int a64_call_miss(Ctx *c, uint64_t target) { (void)c; (void)target; return 0; }

static void run_state(const RdFn *fn, int s, uint64_t seed) {
    Ctx c;
    uint64_t *p;
    seed_ = mix(seed ^ fn->a ^ (uint64_t)s << 48);
    events_ = calls_ = 0;
    memset(&c, 0, sizeof c);
    for (int i = 0; i < 31; i++) c.x[i] = mix(seed_ ^ (0x100u + i));
    c.x[0] = POOL + 0x4000 + 8 * (mix(seed_ ^ 0x200) % 256);
    c.x[1] = POOL + 0x8000 + 8 * (mix(seed_ ^ 0x201) % 256);
    c.x[2] = (uint64_t)s % 10;                       /* (a small count, a switch index: every case in ten states) */
    c.x[31] = STACK + STACK_SIZE - 0x1000 - 16 * (mix(seed_ ^ 0x202) % 32);
    c.x[30] = RET;
    c.n = seed_ & 1; c.z = seed_ >> 1 & 1; c.c = seed_ >> 2 & 1; c.v = seed_ >> 3 & 1;
    for (int i = 0; i < 32; i++) c.vreg[i][0] = mix(seed_ ^ (0x400u + 2 * i)), c.vreg[i][1] = mix(seed_ ^ (0x401u + 2 * i));
    p = (uint64_t *)(A64_MEM + POOL);
    for (uint64_t i = 0; i < POOL_SIZE / 8; i++) p[i] = mix(seed_ ^ (0x10000 + i));
    p = (uint64_t *)(A64_MEM + STACK);
    for (uint64_t i = 0; i < STACK_SIZE / 8; i++) p[i] = mix(seed_ ^ (0x80000 + i));
    memcpy(A64_MEM + rd_data_at, rd_data, rd_data_size);
    printf("S %s %d\n", fn->name, s);
    void **slot = recomp_sj_push(&c, BAIL, 0, 0, 0);
    if (recomp_sj_setjmp(slot) == 0) fn->f(&c);
    else printf("X stopped\n");
    recomp_sj_pop(slot);
    event(&c, "final", (uint64_t)c.halted, ~0u);
    fflush(stdout);
}

/* rd [--abi <callabi.txt>] [-u] <function name | all> <states> <seed> */
int main(int argc, char **argv) {
    int a = 1;
#ifdef _WIN32
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
#endif
    for (; a < argc && argv[a][0] == '-'; a++) {
        if (!strcmp(argv[a], "-u")) setvbuf(stdout, NULL, _IONBF, 0);
        else if (!strcmp(argv[a], "--abi") && a + 1 < argc) {
            FILE *f = fopen(argv[++a], "r");
            char line[200];
            unsigned long long e;
            unsigned t, w;
            if (!f) { fprintf(stderr, "no %s\n", argv[a]); return 2; }
            while (fgets(line, sizeof line, f))
                if (sscanf(line, "%llx %x %x", &e, &t, &w) == 3 && nabi_ < MAX_ABI) abi_[nabi_].a = e, abi_[nabi_++].touch = t;
            fclose(f);
        }
    }
    if (argc - a < 3) { fprintf(stderr, "rd [--abi <file>] [-u] <function | all> <states> <seed>\n"); return 2; }
    const int n = atoi(argv[a + 1]);
    const uint64_t seed = strtoull(argv[a + 2], NULL, 0);
    map(POOL, POOL_SIZE);
    map(STACK, STACK_SIZE);
    map(rd_data_at, rd_data_size);
    for (int i = 0; i < rd_nfns; i++)
        if (!strcmp(argv[a], "all") || !strcmp(argv[a], rd_fns[i].name))
            for (int s = 0; s < n; s++) run_state(&rd_fns[i], s, seed);
    return 0;
}
