/* Horizon supervisor calls that lifted SDK code still makes (the game itself has none; the SDK has ~60 wrappers).
   The HLE above nn:: should keep most of them from ever running: what reaches here is either trivial
   (debug output, ticks, info queries) or a sign that an SDK function above it wants an HLE. Unknown ones stop the
   run with the svc number and the caller, so the log says what to do next. Numbers: switchbrew.org "SVC". */
#include "hos.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#define R_OK 0
/* (afterglow) the region of GetInfo 29/30: 128 GB at 192 GB, between the heap (up from 64 GB) and the address
   regions (down from 512 GB); the SDK's VAMM backs pieces of it with MapPhysicalMemory */
#define HOS_NX2_REGION_BASE 0x3000000000ULL
#define HOS_NX2_REGION_SIZE 0x2000000000ULL
#define R_INVALID_ENUM 0xF001   /* svc::ResultInvalidEnumValue */

/* once-per-(service name, command) logging for the generic IPC paths; a few raw sfdnsres requests too */
#define IPC_SEEN_MAX 128
struct ipc_seen_slot { char name[9]; uint32_t cmd; uint32_t count; };
static struct ipc_seen_slot ipc_empty_seen[IPC_SEEN_MAX];
static volatile LONG ipc_empty_n;
static struct ipc_seen_slot ipc_raw_seen[IPC_SEEN_MAX];
static volatile LONG ipc_raw_n;

/* 1 while (name, cmd) has been logged fewer than limit times (best effort under threads) */
static int ipc_allow(struct ipc_seen_slot *tab, volatile LONG *n, const char *name, uint32_t cmd, uint32_t limit) {
    const LONG cnt = InterlockedCompareExchange(n, 0, 0);
    for (LONG i = 0; i < cnt && i < IPC_SEEN_MAX; i++)
        if (tab[i].cmd == cmd && strcmp(tab[i].name, name) == 0) return ++tab[i].count <= limit;
    const LONG slot = InterlockedIncrement(n) - 1;
    if (slot >= IPC_SEEN_MAX) return 0;
    strncpy(tab[slot].name, name, 8);
    tab[slot].name[8] = 0;
    tab[slot].cmd = cmd;
    tab[slot].count = 1;
    return 1 <= limit;
}

static uint64_t get_info(uint32_t id0, uint64_t id1, int *ok) {
    *ok = 1;
    switch (id0) {
    case 0: return (1u << hos_cores()) - 1;               /* CoreMask: cores 0 to hos_cores() - 1 */
    case 1: return 0xFFFFFFFFFFFFFFFFULL;                  /* PriorityMask */
    case 2: return HOS_HEAP_BASE;                          /* AliasRegionAddress */
    case 3: return HOS_SPACE_END - HOS_HEAP_BASE;          /* AliasRegionSize */
    case 4: return HOS_HEAP_BASE;                          /* HeapRegionAddress */
    case 5: return HOS_SPACE_END - HOS_HEAP_BASE;          /* HeapRegionSize */
    case 6: return hos_total_memory;                       /* TotalMemorySize */
    case 7: return hos_program_size + hos_heap_size;       /* UsedMemorySize */
    case 8: return 0;                                      /* DebuggerAttached */
    case 11: return 0x5A3C9E1F0B7D2468ULL ^ (id1 * 0x9E3779B97F4A7C15ULL);   /* RandomEntropy */
    case 12: return 0x08000000ULL;                         /* AslrRegionAddress */
    case 13: return HOS_SPACE_END - 0x08000000ULL;         /* AslrRegionSize */
    case 14: return HOS_SYSTEM_BASE;                       /* StackRegionAddress */
    case 15: return HOS_SYSTEM_END - HOS_SYSTEM_BASE;      /* StackRegionSize */
    case 16: return 0x200000ULL;                           /* SystemResourceSize total: 2 MB, VAMM enabled */
    case 17: return 0x2000ULL;                             /* SystemResourceSize used: 8 KB */
    case 18: return hos_program_id;                        /* ProgramId (main.npdm's, gen/hos_image.c) */
    case 20: {   /* UserExceptionContextAddress: (afterglow) OoT's nn::os::SetDyingMessageRegionPrivate writes its
                    dying-message region into it; a zeroed page, made once */
        static uint64_t ctx_page;
        if (!ctx_page) ctx_page = hos_sys_alloc(0x1000, 0x1000);
        return ctx_page;
    }
    case 21: return hos_total_memory;                      /* TotalNonSystemMemorySize */
    case 22: return 0xc621000ULL + hos_heap_size;          /* UsedNonSystemMemorySize */
    case 23: return 1;                                     /* IsApplication */
    /* the Switch 2 SDK's (ids from Eglantine's svc_types.h / svc_info.cpp) */
    case 24: return 256;                                   /* FreeThreadCount */
    case 28: return 0;                                     /* AliasRegionExtraSize */
    case 29: return HOS_NX2_REGION_BASE;                   /* the VAMM region nnosInitialize asks for */
    case 30: return HOS_NX2_REGION_SIZE;
    case 31: return 0x20000000ULL;                         /* Nx2RemoteMemorySize: 512 MiB (Lichii PR 552) */
    case 32: return 0ULL;                                  /* Nx2RemoteMemoryUsed: 0 */
    case 33: return 0x1000ULL;                             /* Nx2VammSize: 4 KiB page granule */
    case 34: return 0;                                     /* TransferMemoryHint */
    case 37: case 38: return 0;
    default: *ok = 0; return 0;
    }
}

/* ---- mutex arbitration and process-wide condition variables -------------------------------------------------
   Horizon's user-mode mutex: the word holds the owner's handle, bit 30 means "has waiters". A thread that loses the
   race sets bit 30 and calls ArbitrateLock; the owner's ArbitrateUnlock hands the word straight to the
   highest-priority waiter. A condition variable wait releases the mutex and sleeps on the key; a signal moves a
   waiter back to its mutex, or gives it the mutex if free (switchbrew "SVC", libnx mutex.c / condvar.c). */
#define HANDLE_WAIT_MASK 0x40000000u
#define R_TIMED_OUT 0xEA01
#define HS0() const uint64_t _hs0 = hos_sync_stats_on() ? hos_sync_rdtsc() : 0
#define HSE(idx) do { if (_hs0) hos_sync_stat((idx), hos_sync_rdtsc() - _hs0); } while (0)

typedef struct { HosThread *t; uint64_t mutex, key; uint32_t tag; int on_key; int next, prev, used; uint64_t seq; } Waiter;
static Waiter waiters[1024];
static int nwaiters;
static int nactive, nfree, free_stack[1024];
static uint64_t wait_seq;
#define WAIT_BUCKETS 256
static int wb_head[WAIT_BUCKETS], wb_init;
static int wait_buckets = -1;
static int buckets_on(void) {
    int on = __atomic_load_n(&wait_buckets, __ATOMIC_RELAXED);
    if (__builtin_expect(on < 0, 0)) {
        const char *v = getenv("HOS_WAIT_BUCKETS");
        const int want = v && *v && strcmp(v, "0") != 0;
        int was = -1;
        if (__atomic_compare_exchange_n(&wait_buckets, &was, want, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED) && want)
            hos_log("kernel: per-key waiter buckets (HOS_WAIT_BUCKETS=1)");
        on = __atomic_load_n(&wait_buckets, __ATOMIC_RELAXED);
    }
    return on;
}
static void wb_ensure(void) {
    if (!wb_init) {
        for (int i = 0; i < WAIT_BUCKETS; i++) wb_head[i] = -1;
        wb_init = 1;
    }
}
static unsigned wb_of(uint64_t addr, int on_key) {
    return (unsigned)(((addr >> 3) ^ (addr >> 11) ^ ((uint64_t)on_key * 0x9E3779B1u)) & (WAIT_BUCKETS - 1));
}
static void wb_link(int i) {
    const unsigned b = wb_of(waiters[i].on_key ? waiters[i].key : waiters[i].mutex, waiters[i].on_key);
    waiters[i].prev = -1;
    waiters[i].next = wb_head[b];
    if (wb_head[b] >= 0) waiters[wb_head[b]].prev = i;
    wb_head[b] = i;
}
static void wb_unlink(int i) {
    Waiter *w = &waiters[i];
    const unsigned b = wb_of(w->on_key ? w->key : w->mutex, w->on_key);
    if (w->prev >= 0) waiters[w->prev].next = w->next; else wb_head[b] = w->next;
    if (w->next >= 0) waiters[w->next].prev = w->prev;
    w->next = w->prev = -1;
}
static int waiter_add(Waiter w) {
    if (!buckets_on()) {
        if (nwaiters == 1024) hos_fatal(NULL, "kernel: too many waiters");
        waiters[nwaiters] = w;
        waiters[nwaiters].used = 1;
        waiters[nwaiters].seq = ++wait_seq;
        return nwaiters++;
    }
    wb_ensure();
    int i;
    if (nfree) i = free_stack[--nfree];
    else if (nwaiters < 1024) i = nwaiters++;
    else hos_fatal(NULL, "kernel: too many waiters");
    waiters[i] = w;
    waiters[i].used = 1;
    waiters[i].seq = ++wait_seq;
    wb_link(i);
    nactive++;
    return i;
}
static void waiter_rekey(int i, int on_key) {
    if (!buckets_on()) { waiters[i].on_key = on_key; return; }
    wb_unlink(i);
    waiters[i].on_key = on_key;
    wb_link(i);
}
static int waiter_live(int i) { return !buckets_on() || waiters[i].used; }
static int waiter_count(void) { return buckets_on() ? nactive : nwaiters; }
static SRWLOCK klock = SRWLOCK_INIT;
/* klock taken / let go, with HOS_HANDOFF_STATS=1 the time waited for it and held */
static _Thread_local int64_t klock_at;
static void klock_take(void) {
    if (!hos_ws_on()) { AcquireSRWLockExclusive(&klock); return; }
    const int64_t t0 = hos_now_ns();
    AcquireSRWLockExclusive(&klock);
    klock_at = hos_now_ns();
    hos_ws_count(HWS_KLOCK_WAIT, klock_at - t0);
}
static void klock_give(void) {
    if (klock_at) hos_ws_count(HWS_KLOCK_HOLD, hos_now_ns() - klock_at), klock_at = 0;
    ReleaseSRWLockExclusive(&klock);
}

static uint32_t word_get(uint64_t a) { return __atomic_load_n((uint32_t *)GP(a), __ATOMIC_SEQ_CST); }
static void word_set(uint64_t a, uint32_t v) { __atomic_store_n((uint32_t *)GP(a), v, __ATOMIC_SEQ_CST); }
/* User mode changes a mutex word with exclusives (compare-and-swap here) while the kernel holds klock: a kernel
   read-modify-write of a word user mode may change must be a compare-and-swap too. */
static int word_cas(uint64_t a, uint32_t expect, uint32_t v) {
    return __atomic_compare_exchange_n((uint32_t *)GP(a), &expect, v, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
}

/* The best waiter (lowest priority value, then oldest) for a mutex (on_key 0) or a key (on_key 1). */
static int best_waiter(uint64_t addr, int on_key, int *others) {
    int best = -1;
    *others = 0;
    if (!buckets_on()) {
        for (int i = 0; i < nwaiters; i++) {
            Waiter *w = &waiters[i];
            if (w->on_key != on_key || (on_key ? w->key : w->mutex) != addr) continue;
            if (best < 0) best = i;
            else {
                (*others)++;
                if (hos_thread_prio(w->t) < hos_thread_prio(waiters[best].t)) best = i;
            }
        }
        return best;
    }
    wb_ensure();
    const unsigned b = wb_of(addr, on_key);
    for (int i = wb_head[b]; i >= 0; i = waiters[i].next) {
        Waiter *w = &waiters[i];
        if (!w->used || w->on_key != on_key || (on_key ? w->key : w->mutex) != addr) continue;
        if (best < 0) best = i;
        else {
            (*others)++;
            const int pw = hos_thread_prio(w->t), pb = hos_thread_prio(waiters[best].t);
            if (pw < pb || (pw == pb && w->seq < waiters[best].seq)) best = i;
        }
    }
    return best;
}
static void remove_waiter(int i) {
    if (!buckets_on()) {
        memmove(&waiters[i], &waiters[i + 1], (nwaiters - i - 1) * sizeof *waiters);
        nwaiters--;
        return;
    }
    if (!waiters[i].used) return;
    wb_unlink(i);
    waiters[i].used = 0;
    free_stack[nfree++] = i;
    nactive--;
}
static int find_thread(HosThread *t) {
    if (!buckets_on()) {
        for (int i = 0; i < nwaiters; i++) if (waiters[i].t == t) return i;
        return -1;
    }
    for (int i = 0; i < nwaiters; i++) if (waiters[i].used && waiters[i].t == t) return i;
    return -1;
}
void hos_kernel_dump(void);

/* ---- (afterglow) HOS_KERNEL_LONG_WAITS=<ms> (diagnostic, off by default; 1 or not a number = 5000, 0 = off) ---------
   HOS_LONG_WAITS for this kernel's waits. A thread still blocked in svcArbitrateLock, svcWaitProcessWideKey or
   svcWaitForAddress after that long is logged: the thread, the wait, the address and its word, the mutex's owner (the
   handle in the word, by thread name), the other waiters on it, the guest caller. Then it goes on waiting, and when the
   wait ends a second line says after how long and which thread signaled it / handed it the mutex (or that it timed
   out). A mutex wait past the limit also dumps the kernel's waiter table (hos_kernel_dump: every waiting thread, its
   words, the handles), 4 times at most: who holds what in a hang. Under HOS_MUTEX_FAST every contended nn::os mutex and
   condition variable wait comes here (the HLE's own 10 s line and HOS_LONG_WAITS do not see them), with or without
   HOS_KERNEL_WAITADDR; the sdk's own SdkMutex / SdkConditionVariable always did. Lines: 64 pairs for waits on a mutex
   (svcArbitrateLock, or a signaled svcWaitProcessWideKey now queued on its mutex) and 64 pairs for the condition
   variable / address waits, 4 per thread each: the game's ~40 idle pool threads wait on condition variables for
   minutes and would otherwise use up the lines in the boot, before a hang. tests/win/mutex_fast.cmd. */
static int64_t klong_ns(void) {
    static int64_t v = -1;
    int64_t l = __atomic_load_n(&v, __ATOMIC_ACQUIRE);
    if (__builtin_expect(l >= 0, 1)) return l;
    const char *e = getenv("HOS_KERNEL_LONG_WAITS");
    char *end = NULL;
    const long ms = e ? strtol(e, &end, 10) : 0;
    l = !e || (end != e && ms == 0) ? 0 : ms > 1 ? (int64_t)ms * 1000000 : 5000000000LL;
    int64_t was = -1;
    if (__atomic_compare_exchange_n(&v, &was, l, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE) && l)
        hos_log("kernel: waits in svcArbitrateLock / svcWaitProcessWideKey / svcWaitForAddress over %.0f ms are logged "
                "with the owner and who ended them (HOS_KERNEL_LONG_WAITS; 64 pairs of lines for mutex waits, 64 for "
                "condition variable / address waits, 4 per thread each)", l / 1e6);
    return __atomic_load_n(&v, __ATOMIC_ACQUIRE);
}
/* who signaled a waiting thread and who handed it its mutex (written by them under klock, read by it under klock) */
#define KLONG_WHO 512
static struct { HosThread *t; const char *sig, *hand; } klong_who[KLONG_WHO];
static unsigned klong_slot(HosThread *t) { return (unsigned)(((uintptr_t)t >> 4) * 2654435761u >> 7) % KLONG_WHO; }
static const char *klong_me(void) {
    HosThread *me = hos_self();
    return me ? hos_thread_name(me) : "a host thread";
}
static void klong_clear(HosThread *t) {   /* (klock held: a new wait of t) */
    if (!klong_ns()) return;
    const unsigned i = klong_slot(t);
    klong_who[i].t = t, klong_who[i].sig = klong_who[i].hand = NULL;
}
static void klong_note(HosThread *t, int hand) {   /* (klock held: the calling thread signals t, or hands it a mutex) */
    if (!klong_ns()) return;
    const unsigned i = klong_slot(t);
    if (klong_who[i].t != t) klong_who[i].t = t, klong_who[i].sig = klong_who[i].hand = NULL;
    if (hand) klong_who[i].hand = klong_me();
    else klong_who[i].sig = klong_me();
}
static const char *klong_got(HosThread *t, int hand) {   /* (klock held) */
    const unsigned i = klong_slot(t);
    const char *n = klong_who[i].t == t ? (hand ? klong_who[i].hand : klong_who[i].sig) : NULL;
    return n ? n : "not seen";
}
enum { KW_LOCK, KW_KEY, KW_ADDR };
static const char *const kw_name[] = {"svcArbitrateLock", "svcWaitProcessWideKey", "svcWaitForAddress"};
typedef struct { int64_t t0; int told; } KLong;   /* (one wait; told: 1 a line went out, 2 none may) */
static const char *klong_owner(uint32_t word, char *buf, size_t cap) {   /* the thread whose handle is in a mutex word */
    const uint32_t h = word & ~HANDLE_WAIT_MASK;
    if (!h) return "nobody (free)";
    HosThread *o = hos_thread_by_handle(h);
    if (o) snprintf(buf, cap, "%s, handle %#x", hos_thread_name(o), h);
    else snprintf(buf, cap, "no thread has handle %#x", h);
    return buf;
}
/* a pair of lines may go out: 64 for waits on a mutex (cls 1) and 64 for condition variable / address waits (cls 0),
   4 per thread each (the idle pool threads' condition variable waits cannot use up the mutex lines of a later hang) */
static int klong_lines(int cls) {
    static int n[2];
    static _Thread_local int mine[2];
    if (mine[cls] >= 4) return 0;
    mine[cls]++;
    return __atomic_fetch_add(&n[cls], 1, __ATOMIC_RELAXED) < 64;
}
/* the limit passed: the line, if the thread still waits (woken meanwhile: none) */
static void klong_tell(HosThread *self, int kind, uint64_t addr, int64_t limit, KLong *lw) {
    klock_take();
    const int i = find_thread(self);
    if (i < 0) { klock_give(); return; }
    const Waiter w = waiters[i];
    int others = 0;
    for (int k = 0; k < nwaiters; k++)
        if (k != i && waiter_live(k) && waiters[k].on_key == w.on_key &&
            (w.on_key ? waiters[k].key == w.key : waiters[k].mutex == w.mutex))
            others++;
    const uint32_t mw = w.mutex ? word_get(w.mutex) : 0, kv = word_get(addr);
    const char *sig = klong_got(self, 0);
    klock_give();
    if (!klong_lines(kind != KW_ADDR && !w.on_key)) { lw->told = 2; return; }
    lw->told = 1;
    const Ctx *c = hos_thread_ctx(self);
    const unsigned long long lr = c ? (unsigned long long)c->x[30] : 0;
    char ob[96];
    const char *me = hos_thread_name(self);
    if (kind == KW_ADDR)
        hos_log("wait: %s blocked %.0f ms in svcWaitForAddress on address %#llx = %#x (%d other waiters; lr %#llx)", me,
                limit / 1e6, (unsigned long long)addr, kv, others, lr);
    else if (kind == KW_LOCK)
        hos_log("wait: %s blocked %.0f ms in svcArbitrateLock on mutex %#llx = %#x (held by %s; %d other waiters; lr "
                "%#llx)", me, limit / 1e6, (unsigned long long)w.mutex, mw, klong_owner(mw, ob, sizeof ob), others, lr);
    else if (w.on_key)
        hos_log("wait: %s blocked %.0f ms in svcWaitProcessWideKey on key %#llx = %#x (mutex %#llx = %#x held by %s; %d "
                "other waiters; lr %#llx)", me, limit / 1e6, (unsigned long long)addr, kv, (unsigned long long)w.mutex, mw,
                klong_owner(mw, ob, sizeof ob), others, lr);
    else
        hos_log("wait: %s blocked %.0f ms in svcWaitProcessWideKey: key %#llx signaled by %s, now waits for mutex %#llx = "
                "%#x (held by %s; %d other waiters; lr %#llx)", me, limit / 1e6, (unsigned long long)addr, sig,
                (unsigned long long)w.mutex, mw, klong_owner(mw, ob, sizeof ob), others, lr);
    static int dumps;
    if (!w.on_key && __atomic_fetch_add(&dumps, 1, __ATOMIC_RELAXED) < 4) hos_kernel_dump();
}
/* hos_thread_wait with the limit: up to it, the line if the thread still waits, then the rest of the timeout (ns, < 0:
   none). As hos_thread_wait for the caller: *to = 1 only when its own timeout passed. */
static void kwait(HosThread *self, int64_t timeout, int *to, int kind, uint64_t addr, KLong *lw) {
    const int64_t limit = klong_ns();
    if (!limit || lw->told || (timeout >= 0 && timeout <= limit)) { hos_thread_wait(self, timeout, to); return; }
    if (!lw->t0) lw->t0 = hos_now_ns();
    int64_t first = lw->t0 + limit - hos_now_ns();
    hos_thread_wait(self, first > 0 ? first : 0, to);
    if (!*to) return;
    klong_tell(self, kind, addr, limit, lw);
    if (!lw->told) lw->told = 2;   /* (woken meanwhile: its wake-up is pending, the wait below takes it) */
    if (timeout < 0) { hos_thread_wait(self, -1, to); return; }
    const int64_t left = lw->t0 + timeout - hos_now_ns();
    if (left <= 0) { *to = 1; return; }
    hos_thread_wait(self, left, to);
}
/* the wait's end, after a line */
static void klong_end(HosThread *self, int kind, uint64_t addr, int timed_out, const KLong *lw) {
    if (lw->told != 1) return;
    klock_take();
    const char *sig = klong_got(self, 0), *hand = klong_got(self, 1);
    klock_give();
    const double ms = (hos_now_ns() - lw->t0) / 1e6;
    const char *me = hos_thread_name(self);
    if (timed_out)
        hos_log("wait: %s's %s on %#llx timed out after %.0f ms", me, kw_name[kind], (unsigned long long)addr, ms);
    else if (kind == KW_LOCK)
        hos_log("wait: %s's svcArbitrateLock on mutex %#llx came after %.0f ms, handed over by %s", me,
                (unsigned long long)addr, ms, hand);
    else if (kind == KW_KEY)
        hos_log("wait: %s's svcWaitProcessWideKey on key %#llx came after %.0f ms, signaled by %s, its mutex handed over "
                "by %s", me, (unsigned long long)addr, ms, sig, hand);
    else
        hos_log("wait: %s's svcWaitForAddress on address %#llx came after %.0f ms, signaled by %s", me,
                (unsigned long long)addr, ms, sig);
}

/* Hand a held mutex to its next waiter, or free it. Caller holds klock; the wake is the caller's, after it lets go. */
static HosThread *release_locked(uint64_t mutex) {
    int others, i = best_waiter(mutex, 0, &others);
    if (i < 0) { word_set(mutex, 0); return NULL; }
    Waiter w = waiters[i];
    remove_waiter(i);
    word_set(mutex, w.tag | (others ? HANDLE_WAIT_MASK : 0));
    if (hos_ws_on()) hos_ws_count(HWS_KERNEL_HANDOFF, 0);   /* (owned by a thread not yet running) */
    klong_note(w.t, 1);
    return w.t;
}

#if (defined(__x86_64__) || defined(_M_X64)) && !defined(__EMSCRIPTEN__)
#include <emmintrin.h>
static int spin_for_release(uint64_t mutex, uint32_t held) {
    static int64_t limit = -1;
    if (limit < 0) {
        const char *e = getenv("HOS_SPIN_US");
        limit = (e ? atoll(e) : 20) * 1000;
    }
    static int misses[256], tries[256];
    const unsigned slot = (unsigned)(mutex >> 3 ^ mutex >> 11) & 255;
    const int m = __atomic_load_n(&misses[slot], __ATOMIC_RELAXED);
    if (limit <= 0 || (m >= 4 && (__atomic_add_fetch(&tries[slot], 1, __ATOMIC_RELAXED) & 31))) return 0;
    const int64_t start = hos_now_ns(), end = start + limit;
    for (int64_t loops = 1;; loops++) {
        for (int i = 0; i < 16; i++) {
            if (word_get(mutex) != held) {
                __atomic_store_n(&misses[slot], 0, __ATOMIC_RELAXED);
                if (hos_ws_on()) hos_ws_spin("spin: svcArbitrateLock", hos_now_ns() - start, 1, loops);
                return 1;
            }
            _mm_pause();
        }
        if (hos_now_ns() >= end) {
            if (m < 4) __atomic_store_n(&misses[slot], m + 1, __ATOMIC_RELAXED);
            if (hos_ws_on()) hos_ws_spin("spin: svcArbitrateLock", hos_now_ns() - start, 0, loops);
            return 0;
        }
    }
}
#else
static int spin_for_release(uint64_t mutex, uint32_t held) { (void)mutex; (void)held; return 0; }
#endif

/* svcArbitrateLock(owner handle, mutex address, own tag) */
static uint32_t arbitrate_lock_word(uint32_t owner, uint64_t mutex, uint32_t tag);
static uint32_t arbitrate_lock(uint32_t owner, uint64_t mutex, uint32_t tag) {
    HS0();
    if (hos_sync_is_host_object(mutex))
        hos_fatal(NULL, "svcArbitrateLock called on host-managed sync object %#llx", (unsigned long long)mutex);
    const uint32_t r = arbitrate_lock_word(owner, mutex, tag);
    HSE(HSS_KARB_LOCK);
    return r;
}
/* (the *_word functions: the kernel side alone, without the svc's check for an HLE object at the address; also called
   by HOS_MUTEX_FAST's nn::os mutexes and condition variables (nn_os_sync.c), whose words are the guest's own
   structures by construction: an HLE object left at the same address (finalized never, memory reused) must not stop
   them) */
static uint32_t arbitrate_lock_word(uint32_t owner, uint64_t mutex, uint32_t tag) {
    HosThread *self = hos_self();
    if (spin_for_release(mutex, owner | HANDLE_WAIT_MASK)) return 0;
    klock_take();
    if (word_get(mutex) != (owner | HANDLE_WAIT_MASK)) {   /* released meanwhile: let user mode retry */
        klock_give();
        return 0;
    }
    waiter_add((Waiter){self, mutex, 0, tag, 0});
    klong_clear(self);
    klock_give();
    int to;
    KLong lw = {0, 0};
    hos_thread_set_wait(self, "svcArbitrateLock", mutex);
    kwait(self, -1, &to, KW_LOCK, mutex, &lw);   /* woken once release_locked made us the owner */
    hos_thread_clear_wait(self);
    klong_end(self, KW_LOCK, mutex, 0, &lw);
    return 0;
}

/* svcArbitrateUnlock(mutex address) */
static uint32_t arbitrate_unlock_word(uint64_t mutex);
static uint32_t arbitrate_unlock(uint64_t mutex) {
    HS0();
    if (hos_sync_is_host_object(mutex))
        hos_fatal(NULL, "svcArbitrateUnlock called on host-managed sync object %#llx", (unsigned long long)mutex);
    const uint32_t r = arbitrate_unlock_word(mutex);
    HSE(HSS_KARB_UNLOCK);
    return r;
}
static uint32_t arbitrate_unlock_word(uint64_t mutex) {
    klock_take();
    HosThread *wake = release_locked(mutex);
    klock_give();
    if (wake) hos_thread_wake(wake);
    return 0;
}

/* svcWaitProcessWideKeyAtomic(mutex address, key address, own tag, timeout ns) */
static uint32_t wait_key_word(uint64_t mutex, uint64_t key, uint32_t tag, int64_t timeout);
static uint32_t wait_key(uint64_t mutex, uint64_t key, uint32_t tag, int64_t timeout) {
    HS0();
    if (hos_sync_is_host_object(mutex) || hos_sync_is_host_object(key))
        hos_fatal(NULL, "svcWaitProcessWideKeyAtomic called on host-managed sync object mtx=%#llx key=%#llx",
                  (unsigned long long)mutex, (unsigned long long)key);
    const uint32_t r = wait_key_word(mutex, key, tag, timeout);
    HSE(HSS_KWAIT_KEY);
    return r;
}
static uint32_t wait_key_word(uint64_t mutex, uint64_t key, uint32_t tag, int64_t timeout) {
    HosThread *self = hos_self();
    klock_take();
    /* The key says "a waiter" before the mutex is released (as Horizon's kernel does): user mode signals only when it
       reads a nonzero key, so a signaller that took the mutex the moment it was free saw 0, skipped the signal, and
       this thread slept forever (the rare stall while loading: a thread on a key of 1 with its mutex free). */
    word_set(key, 1);
    waiter_add((Waiter){self, mutex, key, tag, 1});
    klong_clear(self);
    HosThread *wake = release_locked(mutex);
    klock_give();
    if (wake) hos_thread_wake(wake);
    int to;
    KLong lw = {0, 0};
    hos_thread_set_wait(self, "svcWaitProcessWideKey", key);
    kwait(self, timeout, &to, KW_KEY, key, &lw);
    if (!to) { hos_thread_clear_wait(self); klong_end(self, KW_KEY, key, 0, &lw); return 0; }
    klock_take();
    int i = find_thread(self);
    if (i >= 0 && waiters[i].on_key) {   /* still waiting on the key: a real timeout; user mode relocks */
        remove_waiter(i);
        klock_give();
        hos_thread_clear_wait(self);
        klong_end(self, KW_KEY, key, 1, &lw);
        return R_TIMED_OUT;
    }
    klock_give();
    /* signaled meanwhile: either moved to the mutex queue (wait for the hand-over) or already handed the mutex
       (the wake is pending); both end with one wake-up */
    kwait(self, -1, &to, KW_KEY, key, &lw);
    hos_thread_clear_wait(self);
    klong_end(self, KW_KEY, key, 0, &lw);
    return 0;
}

/* svcSignalProcessWideKey(key address, count): count <= 0 wakes all */
static void signal_key_word(uint64_t key, int32_t count);
static void signal_key(uint64_t key, int32_t count) {
    HS0();
    if (hos_sync_is_host_object(key))
        hos_fatal(NULL, "svcSignalProcessWideKey called on host-managed sync object key=%#llx", (unsigned long long)key);
    signal_key_word(key, count);
    HSE(HSS_KSIGNAL_KEY);
}
static void signal_key_word(uint64_t key, int32_t count) {
    HosThread *wake[1024];
    int nwake = 0;
    klock_take();
    for (int n = 0; count <= 0 || n < count; n++) {
        int others, i = best_waiter(key, 1, &others);
        if (i < 0) break;
        Waiter *w = &waiters[i];
        /* The owner may unlock (owner -> 0) and other threads lock (0 -> them) in user mode meanwhile: a plain store
           here once left the word naming a thread that had unlocked it (its next Lock aborted: "locked by the
           current thread"), or gave a free mutex to two threads. */
        for (;;) {
            const uint32_t cur = word_get(w->mutex);
            if (cur == 0) {                           /* mutex free: it is theirs */
                if (!word_cas(w->mutex, 0, w->tag)) continue;
                HosThread *t = w->t;
                remove_waiter(i);
                klong_note(t, 0), klong_note(t, 1);
                if (nwake < 1024) wake[nwake++] = t;
            } else {                                  /* queue on the mutex */
                if (!(cur & HANDLE_WAIT_MASK) && !word_cas(w->mutex, cur, cur | HANDLE_WAIT_MASK)) continue;
                waiter_rekey(i, 0);
                klong_note(w->t, 0);
            }
            break;
        }
    }
    int others;
    if (best_waiter(key, 1, &others) < 0) word_set(key, 0);
    klock_give();
    for (int i = 0; i < nwake; i++) hos_thread_wake(wake[i]);
}

/* The same four for HOS_MUTEX_FAST (nn_os_sync.c: the nn::os mutex and condition variable HLEs run the SDK's own
   user-mode code on the guest words and come here on contention, as the SDK's svc calls would). */
uint32_t hos_kernel_arbitrate_lock(uint32_t owner, uint64_t mutex, uint32_t tag) {
    HS0();
    const uint32_t r = arbitrate_lock_word(owner, mutex, tag);
    HSE(HSS_KARB_LOCK);
    return r;
}
uint32_t hos_kernel_arbitrate_unlock(uint64_t mutex) {
    HS0();
    const uint32_t r = arbitrate_unlock_word(mutex);
    HSE(HSS_KARB_UNLOCK);
    return r;
}
uint32_t hos_kernel_wait_key(uint64_t mutex, uint64_t key, uint32_t tag, int64_t timeout_ns) {
    HS0();
    const uint32_t r = wait_key_word(mutex, key, tag, timeout_ns);
    HSE(HSS_KWAIT_KEY);
    return r;
}
void hos_kernel_signal_key(uint64_t key, int32_t count) {
    HS0();
    signal_key_word(key, count);
    HSE(HSS_KSIGNAL_KEY);
}

/* ---- (afterglow) the address arbiter: svcWaitForAddress / svcSignalToAddress -----------------------------------
   OoT's SDK (22.2.8) uses them; MKW's never did. Waiters share the table above (on_key 2, key = the address) and klock,
   so the condition check and the sleep are atomic against a signal, as in Horizon's KAddressArbiter (mesosphere).
   Wait types: 0 WaitIfLessThan, 1 DecrementAndWaitIfLessThan, 2 WaitIfEqual (32-bit), 3 WaitIfEqual64 (21.0+).
   Signal types: 0 Signal, 1 SignalAndIncrementIfEqual, 2 SignalAndModifyByWaitingCountIfEqual. */
#define R_INVALID_STATE 0xFA01   /* svc::ResultInvalidState: the value did not match */
static int addr_waiters(uint64_t addr) {
    if (!buckets_on()) {
        int n = 0;
        for (int i = 0; i < nwaiters; i++) if (waiters[i].on_key == 2 && waiters[i].key == addr) n++;
        return n;
    }
    wb_ensure();
    int n = 0;
    const unsigned b = wb_of(addr, 2);
    for (int i = wb_head[b]; i >= 0; i = waiters[i].next)
        if (waiters[i].used && waiters[i].on_key == 2 && waiters[i].key == addr) n++;
    return n;
}
static int wake_address_locked(uint64_t addr, int32_t count, HosThread **out, int cap) {
    int nwake = 0;
    for (int n = 0; count <= 0 || n < count; n++) {
        int others, i = best_waiter(addr, 2, &others);
        if (i < 0) break;
        HosThread *t = waiters[i].t;
        remove_waiter(i);
        klong_note(t, 0);
        if (nwake < cap) out[nwake++] = t;
    }
    return nwake;
}
static uint32_t wait_address(uint64_t addr, uint32_t type, uint64_t value, int64_t timeout) {
    if (hos_sync_is_host_object(addr))
        hos_fatal(NULL, "svcWaitForAddress called on host-managed sync object %#llx", (unsigned long long)addr);
    HosThread *self = hos_self();
    klock_take();
    int wait;
    switch (type) {
    case 0: wait = (int32_t)word_get(addr) < (int32_t)value; break;
    case 1: {
        uint32_t cur;
        for (;;) {
            cur = word_get(addr);
            if ((int32_t)cur >= (int32_t)value) { wait = 0; break; }
            if (word_cas(addr, cur, cur - 1)) { wait = 1; break; }
        }
        break;
    }
    case 2: wait = (int32_t)word_get(addr) == (int32_t)value; break;
    case 3: wait = __atomic_load_n((uint64_t *)GP(addr), __ATOMIC_SEQ_CST) == value; break;
    default:
        klock_give();
        hos_log("svcWaitForAddress: arbitration type %u", type);
        return R_INVALID_ENUM;
    }
    if (!wait) { klock_give(); return R_INVALID_STATE; }
    if (timeout == 0) { klock_give(); return R_TIMED_OUT; }
    waiter_add((Waiter){self, 0, addr, 0, 2});
    klong_clear(self);
    klock_give();
    int to;
    KLong lw = {0, 0};
    hos_thread_set_wait(self, "svcWaitForAddress", addr);
    kwait(self, timeout, &to, KW_ADDR, addr, &lw);
    if (!to) { hos_thread_clear_wait(self); klong_end(self, KW_ADDR, addr, 0, &lw); return 0; }
    klock_take();
    int i = find_thread(self);
    if (i >= 0 && waiters[i].on_key == 2) {   /* still queued: a real timeout */
        remove_waiter(i);
        klock_give();
        hos_thread_clear_wait(self);
        klong_end(self, KW_ADDR, addr, 1, &lw);
        return R_TIMED_OUT;
    }
    klock_give();
    hos_thread_wait(self, -1, &to);   /* signaled meanwhile: take the pending wake-up */
    hos_thread_clear_wait(self);
    klong_end(self, KW_ADDR, addr, 0, &lw);
    return 0;
}
static uint32_t signal_address(uint64_t addr, uint32_t type, int32_t value, int32_t count) {
    if (hos_sync_is_host_object(addr))
        hos_fatal(NULL, "svcSignalToAddress called on host-managed sync object %#llx", (unsigned long long)addr);
    HosThread *wake[1024];
    int nwake = 0;
    klock_take();
    uint32_t r = 0;
    if (type == 1) {
        if (!word_cas(addr, (uint32_t)value, (uint32_t)value + 1)) r = R_INVALID_STATE;
    } else if (type == 2) {
        /* the new value from the number of waiters, as mesosphere's KAddressArbiter computes it */
        const int n = addr_waiters(addr);
        int32_t nv;
        if (count <= 0) nv = n > 0 ? value - 2 : value + 1;
        else if (n > 0) {
            const int more = n - 1 < count + 1 ? n - 1 : count + 1;   /* the waiters after the first, capped */
            nv = more == 0 ? value + 1 : more <= count ? value - 1 : value;
        } else nv = value + 1;
        if (!word_cas(addr, (uint32_t)value, (uint32_t)nv)) r = R_INVALID_STATE;
    } else if (type != 0) {
        klock_give();
        hos_log("svcSignalToAddress: signal type %u", type);
        return R_INVALID_ENUM;
    }
    if (!r) nwake = wake_address_locked(addr, count, wake, 1024);
    klock_give();
    for (int i = 0; i < nwake; i++) hos_thread_wake(wake[i]);
    return r;
}

/* Every thread waiting in the kernel's locks and condition variables, with the words they wait on (printed with the
   thread stacks at HOS_EXIT_AFTER: who holds what in a hang). */
void hos_kernel_dump(void) {
    klock_take();
    hos_log("kernel: %d threads waiting", waiter_count());
    for (int i = 0; i < nwaiters; i++) {
        if (!waiter_live(i)) continue;
        const Waiter *w = &waiters[i];
        hos_log("kernel:   %s (tag %#x) on %s %#llx: mutex %#llx = %#x, key %#llx = %#x", hos_thread_name(w->t), w->tag,
                w->on_key ? "key" : "mutex", (unsigned long long)(w->on_key ? w->key : w->mutex),
                (unsigned long long)w->mutex, w->mutex ? word_get(w->mutex) : 0, (unsigned long long)w->key,
                w->key ? word_get(w->key) : 0);
    }
    klock_give();
    void hos_thread_log_handles(void);
    hos_thread_log_handles();
}

/* svcQueryMemory: MemoryInfo { u64 addr, size; u32 state, attr, perm, ipc_refs, device_refs, pad } */
#ifndef AFTERGLOW_GAME_LIB
extern const uint64_t hos_image_end;
#endif
static void query_memory(uint64_t out, uint64_t addr) {
    uint64_t base = 0, size = 0;
    uint32_t state = 0, perm = 0;   /* Free */
    uint64_t stack, stack_size;
    hos_thread_stack(hos_self(), &stack, &stack_size);
    if (stack_size && addr >= stack && addr < stack + stack_size) {
        base = stack; size = stack_size; state = 0x0B; perm = 3;   /* Stack */
    } else {
        static const struct {
            uint64_t addr, size;
            uint32_t state, perm;
        } module_segs[] = {
            { 0x80000000ULL, 0x0492b000ULL, 0x03, 5 },
            { 0x8492b000ULL, 0x00d14000ULL, 0x03, 1 },
            { 0x8563f000ULL, 0x014f1000ULL, 0x04, 3 },
            { 0x86b30000ULL, 0x000e5000ULL, 0x03, 5 },
            { 0x86c15000ULL, 0x0002b000ULL, 0x03, 1 },
            { 0x86c40000ULL, 0x034a0000ULL, 0x04, 3 },
            { 0x8a0e0000ULL, 0x007b7000ULL, 0x03, 5 },
            { 0x8a897000ULL, 0x005ef000ULL, 0x03, 1 },
            { 0x8ae86000ULL, 0x0024a000ULL, 0x04, 3 },
        };
        int found = 0;
        for (size_t i = 0; i < sizeof(module_segs) / sizeof(module_segs[0]); i++) {
            if (addr >= module_segs[i].addr && addr < module_segs[i].addr + module_segs[i].size) {
                base = module_segs[i].addr;
                size = module_segs[i].size;
                state = module_segs[i].state;
                perm = module_segs[i].perm;
                found = 1;
                break;
            }
        }
        if (!found) {
            if (hos_heap_size && addr >= HOS_HEAP_BASE && addr < HOS_HEAP_BASE + hos_heap_size) {
                base = HOS_HEAP_BASE; size = hos_heap_size; state = 0x05; perm = 3;
            } else if (addr >= HOS_SYSTEM_BASE && addr < HOS_SYSTEM_END) {
                base = HOS_SYSTEM_BASE; size = HOS_SYSTEM_END - HOS_SYSTEM_BASE; state = 0x05; perm = 3;
            } else if (hos_query_region(addr, &base, &size)) {
                state = 0x05; perm = 3;
            } else {
                base = addr & ~0xFFFULL; size = 0x1000;
            }
        }
    }
    memset(GP(out), 0, 0x28);
    G64(out) = base;
    G64(out + 8) = size;
    G32(out + 16) = state;
    G32(out + 24) = perm;
}

/* A thread handle, with Horizon's pseudo-handle for the current thread. */
#define CUR_THREAD 0xFFFF8000u
static HosThread *thread_handle(uint32_t h) { return h == CUR_THREAD ? hos_self() : hos_thread_by_handle(h); }

void a64_svc(Ctx *c, uint32_t imm) {
    hos_vcore_checkpoint();
    switch (imm) {
    case 0x01:   /* SetHeapSize(-, size) -> (result, heap address) */
        hos_heap_size = c->x[1];
        c->x[0] = R_OK;
        c->x[1] = HOS_HEAP_BASE;
        return;
    case 0x02:   /* SetMemoryPermission */
    case 0x03:   /* SetMemoryAttribute */
    case 0x16:   /* CloseHandle */
    case 0x2A:   /* FlushEntireDataCache */
    case 0x2B:   /* FlushDataCache */
        c->x[0] = R_OK;
        return;
    case 0x0A:   /* ExitThread */
        hos_vcore_away();
        ExitThread(0);
        return;
    case 0x07:   /* ExitProcess */
        hos_log("svcExitProcess");
        hos_log_flush();
        ExitProcess(0);
        return;
    case 0x0C: { /* GetThreadPriority(-, handle) -> (result, priority) */
        HosThread *t = thread_handle((uint32_t)c->x[1]);
        c->x[1] = t ? (uint32_t)hos_thread_prio(t) : 44;
        c->x[0] = t ? R_OK : 0xE401;   /* svc::ResultInvalidHandle */
        return;
    }
    case 0x0D: { /* SetThreadPriority(handle, priority) */
        HosThread *t = thread_handle((uint32_t)c->x[0]);
        if (t) hos_thread_priority(t, 1, (int)c->x[1]);
        c->x[0] = t ? R_OK : 0xE401;
        return;
    }
    case 0x0E: { /* GetThreadCoreMask(-, -, handle) -> (result, ideal core, affinity mask) */
        HosThread *t = thread_handle((uint32_t)c->x[2]);
        c->x[1] = t ? (uint32_t)hos_thread_core(t) : 0;
        c->x[2] = t && hos_thread_mask(t) ? hos_thread_mask(t) : 0x7;
        c->x[0] = t ? R_OK : 0xE401;
        return;
    }
    case 0x0F: { /* SetThreadCoreMask(handle, ideal core, mask): -1 keeps the ideal core, -2/-3 defaults */
        HosThread *t = thread_handle((uint32_t)c->x[0]);
        if (t) hos_thread_affinity(t, (int)c->x[1], c->x[2]);
        c->x[0] = t ? R_OK : 0xE401;
        return;
    }
    case 0x24:   /* GetProcessId(-, handle) -> (result, id) */
        c->x[1] = 0x51;
        c->x[0] = R_OK;
        return;
    case 0x06:   /* QueryMemory(MemoryInfo* out, -, address) -> (result, page info) */
        query_memory(c->x[0], c->x[2]);
        c->x[0] = R_OK;
        c->x[1] = 0;
        return;
    case 0x1A:   /* ArbitrateLock(owner handle, mutex, tag) */
        c->x[0] = arbitrate_lock((uint32_t)c->x[0], c->x[1], (uint32_t)c->x[2]);
        return;
    case 0x1B:   /* ArbitrateUnlock(mutex) */
        c->x[0] = arbitrate_unlock(c->x[0]);
        return;
    case 0x1C:   /* WaitProcessWideKeyAtomic(mutex, key, tag, timeout) */
        c->x[0] = wait_key(c->x[0], c->x[1], (uint32_t)c->x[2], (int64_t)c->x[3]);
        return;
    case 0x34:   /* WaitForAddress(address, type, value, timeout) (afterglow) */
        c->x[0] = wait_address(c->x[0], (uint32_t)c->x[1], c->x[2], (int64_t)c->x[3]);
        return;
    case 0x35:   /* SignalToAddress(address, type, value, count) (afterglow) */
        c->x[0] = signal_address(c->x[0], (uint32_t)c->x[1], (int32_t)c->x[2], (int32_t)c->x[3]);
        return;
    case 0x1D:   /* SignalProcessWideKey(key, count) */
        signal_key(c->x[0], (int32_t)c->x[1]);
        return;
    case 0x0B: { /* SleepThread(ns) */
        void hos_sleep_logged(int64_t ns, uint64_t lr);
        hos_sleep_logged((int64_t)c->x[0], c->x[30] | 1);
        return;
    }
    case 0x10:   /* GetCurrentProcessorNumber */
        c->x[0] = (uint32_t)hos_thread_core(hos_self());
        hos_ws_core(hos_self(), (int)c->x[0]);
        return;
    case 0x1E:   /* GetSystemTick */
        c->x[0] = hos_ticks();
        return;
    case 0x25: { /* GetThreadId(-, handle) -> (result, id) */
        HosThread *t = thread_handle((uint32_t)c->x[1]);
        c->x[1] = hos_thread_id(t ? t : hos_self());
        c->x[0] = R_OK;
        return;
    }
    case 0x26: { /* Break(reason, info, size) */
        hos_fatal(c, "svcBreak(reason %#llx, info %#llx, size %#llx)", (unsigned long long)c->x[0],
                  (unsigned long long)c->x[1], (unsigned long long)c->x[2]);
        return;
    }
    case 0x27: { /* OutputDebugString(str, size) */
        uint64_t n = c->x[1] > 4096 ? 4096 : c->x[1];
        char buf[4097];
        memcpy(buf, GP(c->x[0]), n);
        buf[n] = 0;
        hos_log("debug: %s", buf);
        c->x[0] = R_OK;
        return;
    }
    case 0x2C:   /* MapPhysicalMemory(address, size) */
        hos_commit_mapped(c->x[0], c->x[1]);
        if (hos_trace) hos_log("MapPhysicalMemory(%#llx, %#llx)", (unsigned long long)c->x[0], (unsigned long long)c->x[1]);
        c->x[0] = R_OK;
        return;
    case 0x2D:   /* UnmapPhysicalMemory(address, size): the pages read as zero if mapped again */
        {   /* (pages under a Vulkan import stay committed, zeroed: hos_mem.c FreeMemoryPages) */
            extern int rx_guest_imported(uint64_t lo, uint64_t hi);
            if (rx_guest_imported(c->x[0], c->x[0] + c->x[1])) memset(GP(c->x[0]), 0, (size_t)c->x[1]);
            else VirtualFree(GP(c->x[0]), (SIZE_T)c->x[1], MEM_DECOMMIT);
        }
        c->x[0] = R_OK;
        return;
    case 0x1F: { /* ConnectToNamedPort(-, name) -> (result, session handle): (afterglow) SDK code that resolves a
                    service through "sm:" (nn::sm::Initialize, from nn::nsd's HIPC client in OoT) gets a session
                    whose requests svc 0x21 answers empty, as for any service the runtime does not emulate. */
        static volatile LONG next = 0;
        const char *name = c->x[1] ? (const char *)GP(c->x[1]) : "";
        uint32_t h = 0x7E000000u | (uint32_t)InterlockedIncrement(&next);
        hos_log("ipc: ConnectToNamedPort(\"%.11s\") -> session %#x (requests answered empty) (lr %#llx)", name, h,
                (unsigned long long)c->x[30]);
        hos_ipc_service_opened(h, name);
        c->x[0] = R_OK;
        c->x[1] = h;
        return;
    }
    case 0x21: { /* SendSyncRequest(session handle) */
        uint8_t *tls = (uint8_t *)GP(c->tpidrro_el0);
        const uint32_t w0 = *(uint32_t *)tls, w1 = *(uint32_t *)(tls + 4);
        uint32_t type = w0 & 0xFFFF;
        static volatile LONG next_sess = 0x10;
        if (type >= 16) {
            uint32_t cmd = type - 16;
            const uint32_t *p = (const uint32_t *)(tls + 8);
            if (w1 & 0x80000000u) {
                uint32_t hd = *p++;
                if (hd & 1) p += 2;
                p += ((hd >> 1) & 0xF) + ((hd >> 5) & 0xF);
            }
            if (cmd == 1) { /* sm::GetServiceHandle returns 1 move handle */
                char sname[9] = {0};
                memcpy(sname, p, 8);
                uint32_t new_h = 0x7E000000u | (uint32_t)InterlockedIncrement(&next_sess);
                hos_ipc_service_opened(new_h, sname);
                hos_log("ipc: TIPC sm::GetServiceHandle(\"%s\") -> session %#x (lr %#llx)", sname, new_h,
                        (unsigned long long)c->x[30]);
                memset(tls, 0, 0x100);
                uint32_t *msg = (uint32_t *)tls;
                msg[0] = type;
                msg[1] = 1 | 0x80000000u;
                msg[2] = (1 << 5);
                msg[3] = new_h;
                msg[4] = 0;
                c->x[0] = R_OK;
                return;
            }
            const char *sname = hos_ipc_service_name((uint32_t)c->x[0]);
            if (ipc_allow(ipc_empty_seen, &ipc_empty_n, sname, cmd, 1))
                hos_log("ipc: %s handle %#x cmd %u (type %u, lr %#llx): answered ok", sname, (uint32_t)c->x[0], cmd, type,
                        (unsigned long long)c->x[30]);
            memset(tls, 0, 0x100);
            uint32_t *msg = (uint32_t *)tls;
            msg[0] = type;
            msg[1] = 1;
            msg[2] = 0;
            c->x[0] = R_OK;
            return;
        }
        uint32_t cmd = 0;
        for (int off = 8; off < 0x40; off += 4)
            if (*(uint32_t *)(tls + off) == 0x49434653u) { cmd = *(uint32_t *)(tls + off + 8); break; }
        if (hos_ipc_dispatch((uint32_t)c->x[0], cmd, tls)) { c->x[0] = R_OK; return; }
        const char *sname = hos_ipc_service_name((uint32_t)c->x[0]);
        if (ipc_allow(ipc_empty_seen, &ipc_empty_n, sname, cmd, 1))
            hos_log("ipc: %s handle %#x cmd %u (hipc %08x %08x, lr %#llx): answered empty", sname, (uint32_t)c->x[0],
                    cmd, w0, w1, (unsigned long long)c->x[30]);
        if ((strncmp(sname, "sfdnsres", 8) == 0 || strstr(sname, "dns") || strncmp(sname, "ssl", 3) == 0) &&
            ipc_allow(ipc_raw_seen, &ipc_raw_n, sname, cmd, 4)) {
            const uint32_t *rw = (const uint32_t *)tls;
            hos_log("ipc: raw %s cmd %u: %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x "
                    "%08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x",
                    sname, cmd, rw[0], rw[1], rw[2], rw[3], rw[4], rw[5], rw[6], rw[7], rw[8], rw[9], rw[10], rw[11],
                    rw[12], rw[13], rw[14], rw[15], rw[16], rw[17], rw[18], rw[19], rw[20], rw[21], rw[22], rw[23]);
        }
        memset(tls, 0, 0x100);
        *(uint32_t *)(tls + 0) = 0;                 /* HIPC: type 0, no descriptors */
        *(uint32_t *)(tls + 4) = 16;                /* 16 raw data words, no handle descriptor */
        *(uint32_t *)(tls + 16) = 0x4F434653u;      /* CMIF response 'SFCO', version 0, result 0 */
        c->x[0] = R_OK;
        return;
    }
    case 0x29: { /* GetInfo(id0, handle, id1) -> (result, value) */
        int ok;
        uint64_t v = get_info((uint32_t)c->x[1], c->x[3], &ok);
        if (!ok) hos_log("svcGetInfo: unknown id %#x/%#llx (lr %#llx)", (uint32_t)c->x[1],
                         (unsigned long long)c->x[3], (unsigned long long)c->x[30]);
        c->x[1] = v;
        c->x[0] = ok ? R_OK : R_INVALID_ENUM;
        return;
    }
    default:
        hos_fatal(c, "svc %#x not implemented (x0 %#llx x1 %#llx x2 %#llx)", imm, (unsigned long long)c->x[0],
                  (unsigned long long)c->x[1], (unsigned long long)c->x[2]);
    }
}
