/* tests/test_vmove.py's runtime: the same random states through every instruction of the generated words.h, one line
   "<word> <hash>" each (registers, flags, memory around two page boundaries, write marks); "order": two threads */
#include "a64.h"
#include <stdio.h>
#include <stdlib.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <pthread.h>
#include <sys/mman.h>
#endif

uint8_t a64_dirty[A64_DIRTY_PAGES];
#ifdef A64_DIRTY_SUM
uint8_t a64_dirty_sum[A64_DIRTY_PAGES >> 6];
#endif
void a64_trap(Ctx *c, uint64_t pc, uint32_t insn) { (void)pc; (void)insn; c->halted = 9; }
void recomp_unhandled(GuestContext *c, uint32_t i, uint64_t pc) { (void)i; (void)pc; c->halted = 7; }

#define LO 0x10000000ull
#define SIZE 0x40000
#define BASE (LO + 0x20000)

static uint64_t seed = 0x9E3779B97F4A7C15ull;
static uint64_t rnd(void) { seed ^= seed << 13; seed ^= seed >> 7; seed ^= seed << 17; return seed * 0x2545F4914F6CDD1Dull; }

#include "words.h"   /* (T[]: {word, base register or 32, index register or 32, offset, function}) */

static void map(void) {
#ifdef _WIN32
    if (VirtualAlloc(A64_MEM + LO, SIZE, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE) != A64_MEM + LO) exit(3);
#else
    if (mmap(A64_MEM + LO, SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == MAP_FAILED) exit(3);
#endif
}

static uint64_t fnv(uint64_t h, const void *p, size_t n) {
    for (size_t i = 0; i + 8 <= n; i += 8) { uint64_t v; memcpy(&v, (const char *)p + i, 8); h = (h ^ v) * 0x100000001B3ull; h ^= h >> 29; }
    return h;
}

/* ---- order: a Q store and a Q load as the lift writes them, on two cores -------------------------------------------- */
#ifdef ORDER
static volatile int stop;
static uint64_t data_at, flag_at;
static __attribute__((noinline)) void put(Ctx *c, uint64_t a) { recomp_stq(c, a, c->vreg[0]); }
static __attribute__((noinline)) void get(Ctx *c, uint64_t a) { recomp_ldq(c, a, c->vreg[0]); }
static uint64_t twice(uint32_t n) { return (uint64_t)n << 32 | n; }
static void writer(void) {
    static Ctx c;
    for (uint32_t n = 1; !stop; n++) {
        c.vreg[0][0] = c.vreg[0][1] = twice(n);
        put(&c, data_at);
        put(&c, flag_at);   /* (published by a later Q store) */
    }
}
#ifdef _WIN32
static DWORD WINAPI writer_main(void *p) { (void)p; writer(); return 0; }
#else
static void *writer_main(void *p) { (void)p; writer(); return 0; }
#endif
static int order(void) {
    static const unsigned at[] = {0, 8, 56, 120, 4088};   /* (8-aligned: within a line, across a line, across a page) */
    int bad = 0;
    for (unsigned k = 0; k < sizeof at / sizeof *at; k++) {
        static Ctx c;
        unsigned long torn = 0, early = 0, mixed = 0, changes = 0;
        uint64_t last = 0;
        data_at = BASE + at[k], flag_at = BASE + 0x8000 + at[k];
        memset(A64_PTR(data_at), 0, 16), memset(A64_PTR(flag_at), 0, 16);
        stop = 0;
#ifdef _WIN32
        HANDLE th = CreateThread(NULL, 0, writer_main, NULL, 0, NULL);
#else
        pthread_t th; pthread_create(&th, NULL, writer_main, NULL);
#endif
        for (long i = 0; i < 20000000; i++) {
            get(&c, flag_at);
            const uint64_t f0 = c.vreg[0][0], f1 = c.vreg[0][1];
            get(&c, data_at);
            const uint64_t d0 = c.vreg[0][0], d1 = c.vreg[0][1];
            torn += (uint32_t)d0 != d0 >> 32 || (uint32_t)d1 != d1 >> 32 || (uint32_t)f0 != f0 >> 32 || (uint32_t)f1 != f1 >> 32;
            const uint32_t f = (uint32_t)(f0 > f1 ? f0 : f1);
            early += (uint32_t)d0 < f || (uint32_t)d1 < f;   /* (the flag seen, the data before it not) */
            mixed += d0 != d1;
            changes += d0 != last, last = d0;
        }
        stop = 1;
#ifdef _WIN32
        WaitForSingleObject(th, INFINITE), CloseHandle(th);
#else
        pthread_join(th, NULL);
#endif
        printf("offset %u: %lu new values seen, torn halves %lu, flag before data %lu, halves of two stores %lu\n", at[k], changes, torn, early, mixed);
        bad |= torn || early || changes < 1000;
    }
    return bad;
}
#endif

int main(int argc, char **argv) {
    map();
#ifdef ORDER
    if (argc > 1 && !strcmp(argv[1], "order")) return order();
#endif
    const int states = argc > 1 ? atoi(argv[1]) : 64;
    static uint8_t mem0[SIZE];
    for (size_t i = 0; i < SIZE; i += 8) { const uint64_t v = rnd(); memcpy(mem0 + i, &v, 8); }
    memcpy(A64_MEM + LO, mem0, SIZE);
    for (size_t t = 0; t < sizeof T / sizeof *T; t++) {
        uint64_t h = 0xcbf29ce484222325ull;
        for (int s = 0; s < states; s++) {
            static Ctx c;
            memset(&c, 0, sizeof c);
            for (int i = 0; i < 32; i++) c.x[i] = rnd();
            for (int i = 0; i < 32; i++) for (int j = 0; j < 4; j++) {
                const uint64_t r = rnd();
                union { float f; uint32_t u; } v;
                switch (r >> 60) {
                case 0: v.u = (uint32_t)r & 0x80000000u; break;                       /* zero */
                case 1: v.u = (uint32_t)r & 0x807fffffu; break;                       /* subnormal */
                case 2: v.u = (uint32_t)r | 0x7f800000u; break;                       /* infinity, NaN */
                case 3: v.u = ((uint32_t)r & 0x80ffffffu) | 0x20000000u; break;       /* small: products below the range */
                case 4: v.u = ((uint32_t)r & 0x80ffffffu) | 0x5f000000u; break;       /* big: products above it */
                case 5: case 6: v.u = (uint32_t)r & 0x1f1f1f1fu; break;               /* (TBL indexes) */
                case 7: case 8: case 9: v.f = (float)(int32_t)r / 65536.0f; break;
                default: v.u = (uint32_t)r; }
                memcpy((uint8_t *)c.vreg[i] + 4 * j, &v, 4);
            }
            c.n = rnd() & 1, c.z = rnd() & 1, c.c = rnd() & 1, c.v = rnd() & 1;
            c.fpcr = rnd() & 1 ? 1u << 24 : 0;
            static const uint32_t fpsr[] = {0, 0x10, 0x10, 0x14, 0x18, 0x1c, 0x9f, 0x10};
            c.fpsr = fpsr[rnd() & 7];
            if (T[t].index < 32) c.x[T[t].index] = rnd() & 63;
            /* (the access starts up to 63 bytes before a page boundary) */
            if (T[t].base < 32) c.x[T[t].base] = BASE - T[t].imm - (rnd() & 63) + (rnd() & 1 ? 0xA5ull << 56 : 0);
            T[t].fn(&c);
            h = fnv(fnv(h, &c, sizeof c), A64_MEM + LO, SIZE);
            h = fnv(h, a64_dirty + (LO >> 12), SIZE >> 12);
#ifdef A64_DIRTY_SUM
            h = fnv(h, a64_dirty_sum + (LO >> 18), 8);
            memset(a64_dirty_sum + (LO >> 18), 0, 8);
#endif
            memset(a64_dirty + (LO >> 12), 0, SIZE >> 12);
            memcpy(A64_MEM + LO, mem0, SIZE);
        }
        printf("%08x %016llx\n", T[t].word, (unsigned long long)h);
    }
    return 0;
}
