/* HOS_AI_PATH_SHARED=1|2 (default off): the AI's "is there a direct path" query, f_81c604c4, for several characters at once.
   The game runs its AI jobs one per character on six threads, but this query holds the AI world's mutex (world + 0x98) from start to
   end, so the jobs queue there. The query
   only reads the world; all that changes it takes the same mutex.
   Here the first query takes that mutex for itself and for the queries that arrive while it runs. It lets go when the last of them is
   done, so to everything else the mutex is held as before. Each query gets a stand-in for the world object: the one field it reads
   (+0x48) and a mutex of its own thread's.
   =2, check: every shared query is run again the game's way, under the real mutex, and the two results are compared (24 bytes). */
#include <stdlib.h>
#include <string.h>
#include "hos.h"
#ifdef _WIN32
#include <windows.h>
#define AI_YIELD() SwitchToThread()
#else
#include <sched.h>
#define AI_YIELD() sched_yield()
#endif

#ifndef AFTERGLOW_GAME_LIB
void f_81c604c4(Ctx *A64_NOESC);
#endif
void imp__ZN2nn2os15InitializeMutexEPNS0_9MutexTypeEbi(Ctx *c);
void imp__ZN2nn2os9LockMutexEPNS0_9MutexTypeE(Ctx *c);
void imp__ZN2nn2os12TryLockMutexEPNS0_9MutexTypeE(Ctx *c);
void imp__ZN2nn2os11UnlockMutexEPNS0_9MutexTypeE(Ctx *c);
void imp__ZN2nn2os28IsMutexLockedByCurrentThreadEPKNS0_9MutexTypeE(Ctx *c);

enum { OPEN = 1 << 30, RESULT = 24, WORLD = 0xc0, MUTEX = 0x98, EVERY = 20000 };
static int mode = -1;
static volatile int door;                          /* OPEN: the holder lets queries in; below it: how many are in */
static _Thread_local int inside, ready;            /* ready: 0 not asked, 1 this thread has Havok memory */
static _Thread_local uint64_t standin;
static volatile long n_all, n_first, n_joined, n_alone, n_held, n_nomem, n_differ, n_compared;

static uint64_t call(Ctx *c, void (*f)(Ctx *), uint64_t a, uint64_t b) {     /* leaves the guest registers as they were */
    const uint64_t x0 = c->x[0], x1 = c->x[1], x2 = c->x[2];
    c->x[0] = a; c->x[1] = b; c->x[2] = 0;
    f(c);
    const uint64_t r = c->x[0];
    c->x[0] = x0; c->x[1] = x1; c->x[2] = x2;
    return r;
}
static void add(volatile long *n) { __atomic_fetch_add(n, 1, __ATOMIC_RELAXED); }
static long take(volatile long *n) { return __atomic_exchange_n(n, 0, __ATOMIC_RELAXED); }

static int knob(void) {
    const char *e = getenv("HOS_AI_PATH_SHARED");
    int m = e && (atoi(e) == 1 || atoi(e) == 2) ? atoi(e) : 0;
    if (m && hos_vcores_on()) { hos_log("patch: HOS_AI_PATH_SHARED refused: not with HOS_VCORES"); m = 0; }
    int was = -1;
    if (__atomic_compare_exchange_n(&mode, &was, m, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED) && m)
        hos_log("patch: HOS_AI_PATH_SHARED=%d (game patch): the AI's direct path queries share their lock%s", m,
                m == 2 ? "; check: each is run again alone and compared" : "");
    return __atomic_load_n(&mode, __ATOMIC_RELAXED);
}
/* A Havok thread has its own scratch memory (TLS slot [0x86adca5c], entry [0x86add380]). Without it the query uses a common one,
   which only the mutex protected. */
static int has_memory(Ctx *c) {
    A64Fn tls = a64_lookup(0x84929090);            /* nn::os::GetTlsValue, the game's import */
    if (!tls) return 0;
    Ctx t = *c;
    t.x[0] = G32(0x86adca5c);
    tls(&t);
    return t.x[0] && G64(t.x[0] + 8ull * *(uint16_t *)GP(0x86add380)) != 0;
}
static void leave_shared(Ctx *c, int first, uint64_t m) {
    if (!first) { __atomic_fetch_sub(&door, 1, __ATOMIC_SEQ_CST); return; }
    __atomic_fetch_and(&door, ~OPEN, __ATOMIC_SEQ_CST);
    for (int i = 0; __atomic_load_n(&door, __ATOMIC_SEQ_CST) != 0; i++)
        if (i < 4000) __builtin_ia32_pause(); else AI_YIELD();
    call(c, imp__ZN2nn2os11UnlockMutexEPNS0_9MutexTypeE, m, 0);
}
static void report(void) {
    const long first = take(&n_first), joined = take(&n_joined), alone = take(&n_alone), held = take(&n_held), nomem = take(&n_nomem);
    hos_log("patch: AI direct path: %d queries: %ld took the lock, %ld joined one; not shared: %ld other world, %ld lock already "
            "held, %ld no Havok memory%s", EVERY, first, joined, alone, held, nomem, mode == 2 ? "" : ".");
    if (mode == 2) hos_log("patch: AI direct path check: %ld compared, %ld DIFFERENT (since the start)", n_compared, n_differ);
}

/* f_81c604c4(world, query, w2, s0..s7, one float on the stack), the result at x8 */
ENTRY_HOOK(0x81c604c4) {
    const int m = __atomic_load_n(&mode, __ATOMIC_RELAXED);
    if (__builtin_expect(m == 0, 1)) return 0;
    if (inside) return 0;                          /* (the calls made below) */
    if ((m < 0 ? knob() : m) == 0) return 0;
    const uint64_t world = c->x[0], mutex = world + MUTEX, man = G64(0x85b3cda0), out = c->x[8], sp = c->x[31];
    if (__atomic_add_fetch(&n_all, 1, __ATOMIC_RELAXED) % EVERY == 0) report();
    if (!man || G64(man + 8) != world) { add(&n_alone); return 0; }
    if (!ready) ready = has_memory(c);
    if (!ready) { add(&n_nomem); return 0; }
    if (call(c, imp__ZN2nn2os28IsMutexLockedByCurrentThreadEPKNS0_9MutexTypeE, mutex, 0) & 0xff) { add(&n_held); return 0; }
    if (!standin) {
        const uint64_t s = hos_sys_alloc(WORLD, 0x10);
        call(c, imp__ZN2nn2os15InitializeMutexEPNS0_9MutexTypeEbi, s + MUTEX, 1);
        standin = s;
    }
    Ctx again;
    if (mode == 2) again = *c;

    int first = 0;
    for (int i = 0;; i++) {
        int d = __atomic_load_n(&door, __ATOMIC_SEQ_CST);
        if (d & OPEN) {
            if (__atomic_compare_exchange_n(&door, &d, d + 1, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) break;
            continue;
        }
        if (i >= 1000) call(c, imp__ZN2nn2os9LockMutexEPNS0_9MutexTypeE, mutex, 0);     /* (someone changes the world) */
        else if (!(call(c, imp__ZN2nn2os12TryLockMutexEPNS0_9MutexTypeE, mutex, 0) & 0xff)) { __builtin_ia32_pause(); continue; }
        first = 1;
        __atomic_store_n(&door, OPEN, __ATOMIC_SEQ_CST);
        break;
    }
    add(first ? &n_first : &n_joined);
    G64(standin + 0x48) = G64(world + 0x48);       /* (read with the mutex held, as the query does) */
    c->x[0] = standin;
    inside = 1;
    f_81c604c4(c);
    inside = 0;
    leave_shared(c, first, mutex);

    if (mode == 2) {
        uint8_t got[RESULT];
        memcpy(got, GP(out), RESULT);
        inside = 1;
        f_81c604c4(&again);                        /* the game's way: takes the real mutex */
        inside = 0;
        add(&n_compared);
        if (memcmp(got, GP(out), RESULT)) {
            const uint32_t *a = (const uint32_t *)got, *b = (const uint32_t *)GP(out);
            if (__atomic_fetch_add(&n_differ, 1, __ATOMIC_RELAXED) < 10)
                hos_log("patch: AI direct path DIFFERENT (%s): shared %08x %08x %08x %08x %08x %08x, alone %08x %08x %08x %08x %08x %08x",
                        first ? "took the lock" : "joined", a[0], a[1], a[2], a[3], a[4], a[5], b[0], b[1], b[2], b[3], b[4], b[5]);
        }
    }
    c->x[31] = sp;
    return 1;
}
