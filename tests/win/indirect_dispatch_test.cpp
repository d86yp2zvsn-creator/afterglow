#include "a64.h"
#include <atomic>
#include <cstdio>
#include <cstring>
#include <thread>
#include <vector>
#include <intrin.h>

static std::atomic<long long> hits[3];
static std::atomic<long long> slow_calls;
static int fails;

static void fn0(Ctx *A64_NOESC) { hits[0]++; }
static void fn1(Ctx *A64_NOESC) { hits[1]++; }
static void fn2(Ctx *A64_NOESC) { hits[2]++; }

A64Fn a64_lookup(uint64_t t) {
    switch (t) {
    case 0x1000: return fn0;
    case 0x2000: return fn1;
    case 0x3000: return fn2;
    default: return nullptr;
    }
}

void a64_icall_site(Ctx *A64_NOESC c, uint64_t target, uint64_t* site) {
    slow_calls++;
    A64Fn f = a64_lookup(target);
    if (!f) return;
    const intptr_t d = (intptr_t)f - (intptr_t)&a64_lookup;
    if (d == (int32_t)d) {
        const uint64_t e = target << 32 | (uint32_t)(int32_t)d;
        if (!site[0]) site[0] = e;
        else if (!site[1]) site[1] = e;
    }
    f(c);
}

static void ic2(Ctx* c, uint64_t t) { A64_ICALL(c, t); }
static void before(Ctx* c, uint64_t t) {
    static uint64_t site[2];
    const uint64_t e = __atomic_load_n(&site[0], __ATOMIC_RELAXED);
    if (e >> 32 == t && e) ((A64Fn)((intptr_t)&a64_lookup + (int32_t)(uint32_t)e))(c);
    else a64_icall_site(c, t, site);
}

static void expect(const char* what, bool ok) { printf("%-4s %s\n", ok ? "ok" : "FAIL", what); if (!ok) fails++; }

int main(void) {
    Ctx c{};
    ic2(&c, 0x1000);                       // slot 0 miss -> slow fills A
    ic2(&c, 0x1000);                       // slot 0 inline hit
    ic2(&c, 0x2000);                       // slot 0 miss, slot 1 empty -> slow fills B
    ic2(&c, 0x2000);                       // slot 1 inline hit: this is the new path
    expect("A hits", hits[0] == 2);
    expect("B hits", hits[1] == 2);
    expect("slow path only on first A and first B", slow_calls == 2);
    ic2(&c, 0x3000);                       // both slots full -> slow, no third slot
    expect("C still dispatches", hits[2] == 1 && slow_calls == 3);
    ic2(&c, 0x1000);                       // A remains in slot 0
    expect("A slot preserved", hits[0] == 3 && slow_calls == 3);

    hits[0] = hits[1] = 0;
    std::vector<std::thread> th;
    for (int i = 0; i < 4; i++)
        th.emplace_back([] {
            Ctx t{};
            for (int n = 0; n < 20000; n++) { ic2(&t, (n & 1) ? 0x2000 : 0x1000); before(&t, (n & 1) ? 0x2000 : 0x1000); }
        });
    for (auto& t : th) t.join();
    expect("multithreaded dispatch total", hits[0] + hits[1] == 4 * 20000 * 2);

    const int N = 2000000;
    Ctx m{};
    unsigned long long t0 = __rdtsc();
    for (int i = 0; i < N; i++) before(&m, (i & 1) ? 0x2000 : 0x1000);
    unsigned long long t1 = __rdtsc();
    for (int i = 0; i < N; i++) ic2(&m, (i & 1) ? 0x2000 : 0x1000);
    unsigned long long t2 = __rdtsc();
    printf("cycles/call: before(site0 only) %.2f, IC2(second slot inline) %.2f\n",
           (double)(t1 - t0) / N, (double)(t2 - t1) / N);

    printf(fails ? "%d FAILED\n" : "ALL PASSED\n", fails);
    return fails != 0;
}