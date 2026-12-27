/* nn::os synchronization: mutexes, condition variables, events (light, normal, system, timer), semaphores,
   message queues, reader/writer locks, multi-wait.

   With HOS_MUTEX_FAST (on by default; 0: off) mutexes and condition variables run the sdk's own user-mode code on the
   guest's structures, the kernel side only on contention: see there. Every other guest object is a host monitor (SRW
   lock + condition variable + state) found by the guest address of its nn::os struct; the guest struct itself is left
   alone. An object the game never initialized (nn::os has static
   initializers) is created on first use. Mutexes are always recursive: relocking a non-recursive nn::os mutex
   would be a game bug on hardware anyway. */
#include "hos.h"
#include "cv_fast.h"
#include <stdlib.h>
#include <stddef.h>
#include <string.h>
#include <stdio.h>
#if defined(_MSC_VER) && (defined(_M_X64) || defined(_M_IX86))
#include <intrin.h>
#elif defined(__x86_64__) || defined(__i386__)
#include <x86intrin.h>   /* (Linux: __rdtsc and _mm_pause; MSVC's own <intrin.h> is not a system header here) */
#elif defined(__aarch64__)
/* (macOS on Apple silicon) the generic timer stands in for the TSC: the sync stats only compare its deltas */
static inline uint64_t __rdtsc(void) { uint64_t v; __asm__ __volatile__("mrs %0, cntvct_el0" : "=r"(v)); return v; }
#endif
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#ifdef _WIN32
#include <malloc.h>
#endif

enum { K_MUTEX = 1, K_COND, K_EVENT, K_SEMA, K_QUEUE, K_RWLOCK, K_MULTIWAIT, K_HOLDER, K_TIMER };

static const char *const hs_name[HSS_COUNT] = {
    "AcquireReadLock", "TryAcquireReadLock", "ReleaseReadLock", "AcquireWriteLock", "TryAcquireWriteLock",
    "ReleaseWriteLock", "LockMutex", "TryLockMutex", "UnlockMutex", "WaitConditionVariable",
    "TimedWaitConditionVariable", "SignalConditionVariable", "BroadcastConditionVariable", "YieldThread",
    "svcArbitrateLock", "svcArbitrateUnlock", "svcWaitProcessWideKey", "svcSignalProcessWideKey",
    "svcWaitForAddress", "svcSignalToAddress"};
static uint64_t hs_n[HSS_COUNT], hs_cyc[HSS_COUNT];
static int hs_on = -1;

uint64_t hos_sync_rdtsc(void) { return __rdtsc(); }

int hos_sync_stats_on(void) {
    int on = __atomic_load_n(&hs_on, __ATOMIC_RELAXED);
    if (__builtin_expect(on < 0, 0)) {
        const char *v = getenv("HOS_SYNC_STATS");
        const int want = v && *v && strcmp(v, "0") != 0;
        int was = -1;
        if (__atomic_compare_exchange_n(&hs_on, &was, want, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED) && want) {
            const char *p = getenv("HOS_PROFILE");
            if (!(p && atoi(p) > 0)) hos_log("HOS_SYNC_STATS: printed every HOS_PROFILE=<seconds>, which is not set");
            hos_log("sync: per-HLE counts and inclusive __rdtsc deltas (HOS_SYNC_STATS=1)");
        }
        on = __atomic_load_n(&hs_on, __ATOMIC_RELAXED);
    }
    return on;
}

void hos_sync_stat(int which, uint64_t cycles) {
    if (which < 0 || which >= HSS_COUNT) return;
    __atomic_fetch_add(&hs_n[which], 1, __ATOMIC_RELAXED);
    __atomic_fetch_add(&hs_cyc[which], cycles, __ATOMIC_RELAXED);
}

#define HS0() const uint64_t _hs0 = hos_sync_stats_on() ? hos_sync_rdtsc() : 0
#define HSE(idx) do { if (_hs0) hos_sync_stat((idx), hos_sync_rdtsc() - _hs0); } while (0)
#define HS_RET(idx, v) do { if (_hs0) hos_sync_stat((idx), hos_sync_rdtsc() - _hs0); RET(v); } while (0)

void hos_sync_stats_report(void) {
    if (!hos_sync_stats_on()) return;
    static uint64_t was_n[HSS_COUNT], was_cyc[HSS_COUNT];
    char line[2048];
    int len = snprintf(line, sizeof line, "sync:");
    for (int i = 0; i < HSS_COUNT; i++) {
        const uint64_t n = __atomic_load_n(&hs_n[i], __ATOMIC_RELAXED);
        const uint64_t c = __atomic_load_n(&hs_cyc[i], __ATOMIC_RELAXED);
        const uint64_t dn = n - was_n[i], dc = c - was_cyc[i];
        was_n[i] = n, was_cyc[i] = c;
        if (!dn) continue;
        len += snprintf(line + len, sizeof line - len, " %s %llu/%llu cyc (%.0f)", hs_name[i],
                        (unsigned long long)dn, (unsigned long long)dc, (double)dc / dn);
        if (len >= (int)sizeof line - 96) break;
    }
    hos_log("%s", len > 5 ? line : "sync: no HLE time in the interval");
}

typedef struct Obj {
    uint64_t key;
    int kind;
    SRWLOCK lk;
    CONDITION_VARIABLE cv;
    /* mutex / rwlock */
    HosThread *owner;
    int count, readers;
    /* rwlock with HOS_RWLOCK_FAST=1 (Horizon's rule, see rwf_read): the word the read path takes without the lock */
    uint64_t rw;
    int rw_wcount, rw_orc, rw_rwait;   /* the owner's write relocks and its own read locks; readers asleep on cv */
    CONDITION_VARIABLE rw_wcv;   /* writers asleep */
    int mwait;   /* mutex: threads asleep on it (or about to be): unlock wakes only then */
    /* event / timer */
    int signaled, autoclear;
    int64_t due_ns, period_ns;
    /* semaphore */
    int sem, sem_max;
    int swait;   /* (HOS_SEM_EVENT_FAST) threads asleep on it: a fast take is only when zero */
    /* queue */
    uint64_t *q;
    int qcap, qhead, qlen;
    /* condvar */
    uint64_t gen;
    /* (Afterglow) Horizon's handoff: mutex handoff reservations (m_reserved for mutex_give, cv_reserved for condvars) */
    int reserved;   /* (used by rwlock) */
    int m_reserved, cv_reserved;
    int cv_waiting, cv_owed, cv_mixed;
    struct Obj *cv_mutex, *cv_owed_mutex[8];
    /* multi-wait holder: its event; multi-wait: linked holders */
    uint64_t event;
    struct Obj **links;
    int nlinks, caplinks;
    struct Obj *mw;    /* holder -> the multi-wait it is linked to */
    /* (HOS_WAITANY_TARGETED=1, Horizon's object lists) an object: the holders now in a WaitAny on it (wl_first);
       a holder: its place in that list and the WaitAny's multi-wait (wl_obj, wl_mw); a multi-wait: the holder
       notified first and whether a notify came since its WaitAny last looked (mw_notified, mw_poked) */
    struct Obj *wl_first, *wl_next, *wl_prev, *wl_obj, *wl_mw, *mw_notified;
    int mw_poked;
    int spin_misses, spin_waits;
    int64_t sig_ns;      /* (HOS_WAKE_LAT: when it was last signaled / sent to) */
    const char *sig_thread;   /* (HOS_LONG_WAITS: the thread that signaled it last, and its guest caller) */
    uint64_t sig_lr;
    int64_t res_ns, cvres_ns;   /* (HOS_HANDOFF_STATS: when an unlock / a signal reserved this mutex) */
    struct Obj *spare;   /* (on the spare list: see spares) */
} __attribute__((aligned(64))) Obj;

static int wake_lat_on(void);   /* (HOS_WAKE_LAT, below) */

/* ---- the object table: open addressing on the guest address --------------------------------------------- */
static SRWLOCK table_lock = SRWLOCK_INIT;
static Obj **table;
static uint64_t *table_keys;   /* each slot's object's key, beside it: a probe compares keys without visiting objects */
static uint64_t cap, used;
typedef struct Table {   /* (the slots, then the keys: cap of each) */
    uint64_t cap;
    Obj *slot[];
} Table;
static uint64_t *table_keys_of(const Table *t) { return (uint64_t *)(void *)(t->slot + t->cap); }
static Table *live;

static uint64_t slot_of(uint64_t key, uint64_t c) { return (key * 0x9E3779B97F4A7C15ULL >> 20) & (c - 1); }

static Obj *find_locked(uint64_t key) {
    if (!table) return NULL;
    for (uint64_t i = slot_of(key, cap);; i = (i + 1) & (cap - 1)) {
        if (!table[i]) return NULL;
        if (table_keys[i] == key && table[i]->kind) return table[i];
    }
}

int hos_sync_is_host_object(uint64_t addr) {
    if (!addr) return 0;
    AcquireSRWLockShared(&table_lock);
    Obj *o = find_locked(addr);
    ReleaseSRWLockShared(&table_lock);
    return o != NULL;
}

/* An object finalized (or initialized again) is a tombstone (kind 0). The same address initialized again reuses it in
   place (obj): the game initializes and finalizes ~25 short-lived mutexes and events a frame, and a new object each
   time leaked 13 MB a minute in the browser build. A tombstone whose slot another address takes (or that a rehash
   drops) is freed 30 s later, unless it still links or is linked by a multi-wait (links, mw): freeing one still
   linked (after 10 s, 2026-10-16) hung most boots. */
static Obj **graves;
static int64_t *grave_times;
static size_t grave_head, grave_count, grave_cap;

/* Objects are not given back to the heap: a freed one goes to this list (under table_lock) and a new object takes it,
   so a pointer obj()'s per-thread caches hold always points to an object, which they check by its key and kind. (A
   global count of frees that invalidated every cache missed nearly always: the game's ~25 short-lived objects a frame
   are freed 30 s later, each its own invalidation.) */
static Obj *spares;
static CvFast cv_fast;

static void bury_locked(Obj *o) {
    static int keep = -1;
    if (keep < 0) keep = getenv("HOS_KEEP_DEAD_OBJECTS") != NULL;
    if (keep) return;
    const int64_t now = hos_now_ns();
    while (grave_count && now - grave_times[grave_head] > 30000000000LL) {
        Obj *d = graves[grave_head];
        grave_head = (grave_head + 1) % grave_cap;
        grave_count--;
        if (!d->kind && !d->mw && !d->nlinks && !d->wl_first && !d->wl_obj) {
            free(d->q);
            free(d->links);
            d->q = NULL;
            d->links = NULL;
            d->spare = spares;
            spares = d;
        }
    }
    if (grave_count == grave_cap) {
        const size_t ncap = grave_cap ? grave_cap * 2 : 1024;
        Obj **ng = (Obj **)malloc(ncap * sizeof *ng);
        int64_t *nt = (int64_t *)malloc(ncap * sizeof *nt);
        if (!ng || !nt) {
            free(ng);
            free(nt);
            return;
        }
        for (size_t i = 0; i < grave_count; i++) {
            ng[i] = graves[(grave_head + i) % grave_cap];
            nt[i] = grave_times[(grave_head + i) % grave_cap];
        }
        free(graves);
        free(grave_times);
        graves = ng;
        grave_times = nt;
        grave_cap = ncap;
        grave_head = 0;
    }
    graves[(grave_head + grave_count) % grave_cap] = o;
    grave_times[(grave_head + grave_count) % grave_cap] = now;
    grave_count++;
}

/* the tombstone of this address, if it still has its slot */
static Obj *find_dead_locked(uint64_t key) {
    if (!table) return NULL;
    for (uint64_t i = slot_of(key, cap);; i = (i + 1) & (cap - 1)) {
        if (!table[i]) return NULL;
        if (table_keys[i] == key && !table[i]->kind) return table[i];
    }
}

static void insert_locked(Obj *o) {
    if (!table || used * 2 >= cap) {
        uint64_t ncap = cap ? cap * 2 : 1 << 16;
        Table *t = (Table *)calloc(1, sizeof(Table) + ncap * (sizeof(Obj *) + sizeof(uint64_t)));
        Obj **nt = t->slot;
        t->cap = ncap;
        uint64_t *nk = table_keys_of(t);
        for (uint64_t i = 0; i < cap; i++)
            if (table[i] && table[i]->kind) {
                uint64_t j = slot_of(table[i]->key, ncap);
                while (nt[j]) j = (j + 1) & (ncap - 1);
                nt[j] = table[i];
                nk[j] = table[i]->key;
            } else if (table[i]) {
                bury_locked(table[i]);
            }
        table = nt;
        table_keys = nk;
        cap = ncap;
        used = 0;
        for (uint64_t i = 0; i < cap; i++) used += table[i] != NULL;
        __atomic_store_n(&live, t, __ATOMIC_RELEASE);
    }
    uint64_t i = slot_of(o->key, cap);
    while (table[i] && table[i]->kind) i = (i + 1) & (cap - 1);
    if (!table[i]) used++;
    else bury_locked(table[i]);   /* (a tombstone of another address) */
    __atomic_store_n(&table_keys[i], o->key, __ATOMIC_RELAXED);   /* (before the object: see find_unlocked) */
    __atomic_store_n(&table[i], o, __ATOMIC_RELEASE);
}

static Obj *find_unlocked(uint64_t key, int kind) {
    const Table *t = __atomic_load_n(&live, __ATOMIC_ACQUIRE);
    if (!t) return NULL;
    const uint64_t *keys = table_keys_of(t);
    for (uint64_t i = slot_of(key, t->cap), n = 0; n < t->cap; i = (i + 1) & (t->cap - 1), n++) {
        Obj *o = __atomic_load_n(&t->slot[i], __ATOMIC_ACQUIRE);
        if (!o) return NULL;
        /* (the key beside the slot first; a slot changing meanwhile gives a miss, and the locked lookup answers) */
        if (__atomic_load_n(&keys[i], __ATOMIC_RELAXED) == key && o->key == key &&
            __atomic_load_n(&o->kind, __ATOMIC_ACQUIRE) == kind)
            return o;
    }
    return NULL;
}

static Obj *obj_lookup(uint64_t key, int kind);
/* Every nn::os call looks its object up by the guest address (~1.6% of the game threads' time at the castle: a probe
   of the shared table and a cache miss on a scattered object). Game threads use a few objects over and over: a small
   direct-mapped cache per thread answers those. An entry holds while its object is still that address's and of the
   kind asked for (objects are reused, never freed: spares). HOS_NO_OBJ_CACHE=1: off. */
static Obj *obj(uint64_t key, int kind) {
    hos_vcore_checkpoint_fast();   /* (virtual cores: every nn::os call, where a better waiter takes the core) */
    /* (afterglow: 128 still missed: obj_lookup was the busiest leaf in dense Kokiri, 3.2% of all samples, 4.3% of the instants when one
       thread alone ran; each actor has its own mutexes) */
    static _Thread_local struct { uint64_t key; Obj *o; } cache[1024];
    static int off = -1;
    if (off < 0) off = getenv("HOS_NO_OBJ_CACHE") != NULL;
    if (!off) {
        const unsigned i = (unsigned)((key * 0x9E3779B97F4A7C15ULL) >> 54);
        Obj *o = cache[i].o;
        if (cache[i].key == key && o && __atomic_load_n(&o->key, __ATOMIC_RELAXED) == key &&
            __atomic_load_n(&o->kind, __ATOMIC_ACQUIRE) == kind)
            return o;
        o = obj_lookup(key, kind);
        cache[i].key = key, cache[i].o = o;
        return o;
    }
    return obj_lookup(key, kind);
}

static Obj *obj_lookup(uint64_t key, int kind) {
    static int locked_reads = -1;
    if (locked_reads < 0) locked_reads = getenv("HOS_SYNC_TABLE_LOCK") != NULL;
    Obj *o;
    if (!locked_reads) {
        if ((o = find_unlocked(key, kind))) return o;
    } else {
        AcquireSRWLockShared(&table_lock);
        o = find_locked(key);
        ReleaseSRWLockShared(&table_lock);
        if (o && o->kind == kind) return o;
    }
    AcquireSRWLockExclusive(&table_lock);
    o = find_locked(key);
    if (o && o->kind != kind) { __atomic_store_n(&o->kind, 0, __ATOMIC_RELEASE); o = NULL; }   /* memory reused for another kind of object */
    if (!o && (o = find_dead_locked(key))) {
        /* the same address initialized again (an object on a stack, every frame): its own tombstone, as new (the
           lock and condition variable stay as they are: nothing holds them now) */
        free(o->q);
        free(o->links);
        memset(&o->owner, 0, sizeof *o - offsetof(Obj, owner));
        __atomic_store_n(&o->kind, kind, __ATOMIC_RELEASE);
    }
    if (!o) {
        if ((o = spares)) {   /* (its old address's caches see the new key: see spares) */
            spares = o->spare;
            memset(&o->owner, 0, sizeof *o - offsetof(Obj, owner));
            __atomic_store_n(&o->kind, 0, __ATOMIC_RELAXED);
        } else {
#ifdef _WIN32
            o = (Obj *)_aligned_malloc(sizeof *o, 64);
#else
            o = (Obj *)aligned_alloc(64, (sizeof *o + 63) & ~(size_t)63);
#endif
            if (!o) hos_fatal(NULL, "nn::os sync: no memory for an object");
            memset(o, 0, sizeof *o);
        }
        InitializeSRWLock(&o->lk);
        InitializeConditionVariable(&o->cv);
        __atomic_store_n(&o->key, key, __ATOMIC_RELAXED);
        __atomic_store_n(&o->kind, kind, __ATOMIC_RELEASE);
        insert_locked(o);
    }
    ReleaseSRWLockExclusive(&table_lock);
    return o;
}

static Obj *fresh(uint64_t key, int kind) {
    AcquireSRWLockExclusive(&table_lock);
    Obj *o = find_locked(key);
    if (o) __atomic_store_n(&o->kind, 0, __ATOMIC_RELEASE);   /* re-initialized: forget the old one */
    ReleaseSRWLockExclusive(&table_lock);
    return obj(key, kind);
}

static void drop(uint64_t key) {
    AcquireSRWLockExclusive(&table_lock);
    Obj *o = find_locked(key);
    if (o) __atomic_store_n(&o->kind, 0, __ATOMIC_RELEASE);   /* tombstone (see bury_locked) */
    ReleaseSRWLockExclusive(&table_lock);
}

/* Wait on o->cv until `deadline` (ns, 0 = forever). Returns 0 on timeout. */
static int wait_until(Obj *o, int64_t deadline) {
    if (!deadline) return hos_cv_sleep(&o->cv, &o->lk, INFINITE), 1;
    int64_t left = deadline - hos_now_ns();
    if (left <= 0) return 0;
    hos_cv_sleep(&o->cv, &o->lk, (DWORD)((left + 999999) / 1000000));
    return 1;
}

/* ---- multi-wait wake-ups: any event change pokes waiting WaitAny calls --------------------------------- */
static SRWLOCK mw_lock = SRWLOCK_INIT;
static CONDITION_VARIABLE mw_cv = CONDITION_VARIABLE_INIT;
static volatile LONG mw_waiting;
static void mw_lock_take(void) {   /* (HOS_HANDOFF_STATS: the time waited for mw_lock) */
    if (!hos_ws_on()) { AcquireSRWLockExclusive(&mw_lock); return; }
    const int64_t t0 = hos_now_ns();
    AcquireSRWLockExclusive(&mw_lock);
    hos_ws_count(HWS_MWLOCK_WAIT, hos_now_ns() - t0);
}
static int mw_targeted_on(void);
/* (every caller has just let its object's lock go or added to a semaphore, a full barrier on x86: a plain load after it
   cannot miss a WaitAny that then missed the change. Targeted waits are notified by object: one that fell back to the old
   path, without memory for its list, is left to its 5 ms re-check) */
static void poke_multiwait(void) {
#if !defined(__x86_64__) && !defined(_M_X64)
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
#endif
    if (mw_targeted_on() || !__atomic_load_n(&mw_waiting, __ATOMIC_ACQUIRE)) return;
    mw_lock_take();
    ReleaseSRWLockExclusive(&mw_lock);
    WakeAllConditionVariable(&mw_cv);
    if (hos_ws_on()) hos_ws_count(HWS_MW_POKE, 0);
}

/* (afterglow) HOS_WAITANY_TARGETED=1: Horizon's rule for who a change wakes (default off: the poke above, which wakes
   every waiting WaitAny in the process on any event / semaphore / queue change; the network threads woke 12-33k times
   a second with nothing ready, THREADS.md 20). From the sdk: WaitAny (detail::MultiWaitImpl::WaitAnyImpl 0x8a22a920)
   adds each holder to its object's list (the holder's AddToObjectList, e.g. MultiWaitHolderOfEvent 0x8a22b2e4, under
   the object's lock; it returns whether the object is signaled now), takes the first signaled one, else waits; it
   removes them all again at the end. SignalEvent (0x8a223f00) returns at once if the event is already signaled; else,
   still under the event's lock, it calls NotifyAndWakeupThread (0x8a22afe0) for each holder in its list: under the
   multi-wait's lock, the first notified holder is kept and the waiting thread's wait is cancelled once.
   ReleaseSemaphore (0x8a227ea0) does the same after every count it adds. So a change wakes only the WaitAny calls
   that wait on that object, and WaitAny returns the holder notified first.
   Here: an object's list is wl_first (under the object's lock); a notify sets the multi-wait's mw_notified (first
   only) and mw_poked under its lock and wakes its condition variable; WaitAny clears mw_poked before it looks and
   sleeps only while it is clear (no lost wake between look and sleep). Lock order: object, then multi-wait.
   Kept from the old code: the re-check every <= 5 ms (holders no notify covers: threads, native handles; a missed
   notify shows as "found only by a re-poll"). HOS_HANDOFF_STATS "pokes" are targeted wakes then (one multi-wait).
   tests/win/waitany_targeted.cmd. */
static int mw_targeted = -1;
static int mw_targeted_on(void) {
    int on = __atomic_load_n(&mw_targeted, __ATOMIC_RELAXED);
    if (__builtin_expect(on < 0, 0)) {
        const char *v = getenv("HOS_WAITANY_TARGETED");
        int want = v && *v && strcmp(v, "0") != 0, was = -1;
        if (__atomic_compare_exchange_n(&mw_targeted, &was, want, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED) && want)
            hos_log("sync: a change wakes only the WaitAny calls waiting on that object (Horizon's object lists, "
                    "HOS_WAITANY_TARGETED=1)");
        on = want;
    }
    return on;
}
/* (afterglow) HOS_WAITANY_NOCLEAR=1: WaitAny leaves an auto-clear event's signal set, as Horizon's holder does
   (MultiWaitHolderOfEvent::IsSignaled 0x8a22b2a0 and AddToObjectList read the flag, nothing clears it; callers clear
   it themselves, e.g. nvidia's event loop at 0x8a6586b4: WaitAny, GetMultiWaitHolderUserData, ClearSystemEvent).
   Default off: the old rule, WaitAny takes an auto-clear event's signal (a following TryWaitEvent then fails). */
static int mw_noclear = -1;
static int mw_noclear_on(void) {
    int on = __atomic_load_n(&mw_noclear, __ATOMIC_RELAXED);
    if (__builtin_expect(on < 0, 0)) {
        const char *v = getenv("HOS_WAITANY_NOCLEAR");
        int want = v && *v && strcmp(v, "0") != 0, was = -1;
        if (__atomic_compare_exchange_n(&mw_noclear, &was, want, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED) && want)
            hos_log("sync: WaitAny leaves an auto-clear event's signal set, as Horizon's holder does "
                    "(HOS_WAITANY_NOCLEAR=1)");
        on = want;
    }
    return on;
}
/* the kind of object a holder watches (in its sem_max) */
enum { H_EVENT, H_TIMER, H_THREAD, H_SEMA, H_QUEUE_NOT_EMPTY, H_QUEUE_NOT_FULL, H_NATIVE };
/* (HOS_WAITANY_TARGETED) o changed so that its holders of kind `what` (-1: any) may be ready; o->lk is held */
static void mw_notify_locked(Obj *o, int what) {
    for (Obj *h = o->wl_first; h; h = h->wl_next) {
        if (what >= 0 && h->sem_max != what) continue;
        Obj *mw = h->wl_mw;
        AcquireSRWLockExclusive(&mw->lk);
        if (!mw->mw_notified) mw->mw_notified = h;
        const int wake = !mw->mw_poked;   /* (Horizon cancels the wait once) */
        mw->mw_poked = 1;
        ReleaseSRWLockExclusive(&mw->lk);
        if (wake) {
            WakeAllConditionVariable(&mw->cv);
            if (hos_ws_on()) hos_ws_count(HWS_MW_POKE, 0);
        }
    }
}

#if (defined(__x86_64__) || defined(_M_X64)) && !defined(__EMSCRIPTEN__)
#include <emmintrin.h>
static int64_t spin_ns(void) {
    static int64_t ns = -1;
    if (ns < 0) {
        const char *e = getenv("HOS_SPIN_US");
        ns = (e ? atoll(e) : 20) * 1000;
    }
    return ns;
}
/* (afterglow) HOS_SPIN_SEMA_US: the spin before a semaphore sleep alone, in us (default: HOS_SPIN_US). The title's
   semaphore spins are the worker pools' (Havok_Worker_* in f_839fa380, GXWorker:* under f_8417c7c0): a worker's wait
   for the next frame's work spins the whole length and misses, and a hit earlier in the frame keeps the adaptive rule
   (4 misses in a row) from backing off (THREADS.md section 16) */
static int64_t obj_spin_ns(const Obj *o) {
    static int64_t sema = -2;
    if (o->kind != K_SEMA) return spin_ns();
    if (sema == -2) {
        const char *e = getenv("HOS_SPIN_SEMA_US");
        sema = !e ? -1 : atoll(e) > 0 ? atoll(e) * 1000 : 0;   /* (0 or less: no spin) */
    }
    return sema >= 0 ? sema : spin_ns();
}
static int spin_begin(Obj *o, int *misses) {
    if (obj_spin_ns(o) <= 0) return 0;
    static int adaptive = -1;
    if (adaptive < 0) adaptive = getenv("HOS_SPIN_ALWAYS") == NULL;
    *misses = __atomic_load_n(&o->spin_misses, __ATOMIC_RELAXED);
    return !(adaptive && *misses >= 4 && (__atomic_add_fetch(&o->spin_waits, 1, __ATOMIC_RELAXED) & 31));
}
static void spin_end(Obj *o, int misses, int ok) {
    if (ok) __atomic_store_n(&o->spin_misses, 0, __ATOMIC_RELAXED);
    else if (misses < 4) __atomic_store_n(&o->spin_misses, misses + 1, __ATOMIC_RELAXED);
}
static const char *spin_name(const Obj *o) {   /* (HOS_HANDOFF_STATS) */
    switch (o->kind) {
    case K_MUTEX: return "spin: mutex";
    case K_EVENT: return "spin: event";
    case K_SEMA: return "spin: semaphore";
    case K_QUEUE: return "spin: message queue";
    default: return "spin: other";
    }
}
static void spin_note(Obj *o, int64_t start, int ok, int64_t loops) {
    if (hos_ws_on()) hos_ws_spin(spin_name(o), hos_now_ns() - start, ok, loops);
}
/* Returns 1 when the spin saw the flag set (0: it was set already, the spin was skipped or ran out) */
static int spin_until_set(Obj *o, volatile int *flag) {
    int misses;
    if (__atomic_load_n(flag, __ATOMIC_ACQUIRE) > 0 || !spin_begin(o, &misses)) return 0;
    const int64_t start = hos_now_ns(), end = start + obj_spin_ns(o);
    for (int64_t loops = 1;; loops++) {
        for (int i = 0; i < 16; i++) {
            if (__atomic_load_n(flag, __ATOMIC_ACQUIRE) > 0) {
                spin_end(o, misses, 1);
                spin_note(o, start, 1, loops);
                return 1;
            }
            _mm_pause();
        }
        if (hos_now_ns() >= end) {
            spin_end(o, misses, 0);
            spin_note(o, start, 0, loops);
            return 0;
        }
    }
}
/* A semaphore spin that saw a count and then slept anyway: another thread took the count (a semaphore with several
   waiters; the Havok pool's are one per worker). HOS_HANDOFF_STATS counts it ("lost"). HOS_SPIN_LOST_MISS=1 also
   counts it as a miss for the adaptive rule, which otherwise takes it for a hit and keeps every waiter spinning. */
static void spin_lost(Obj *o) {
    static int miss = -1;
    if (miss < 0) miss = getenv("HOS_SPIN_LOST_MISS") != NULL;
    if (hos_ws_on()) hos_ws_spin_lost(spin_name(o));
    if (!miss) return;
    const int m = __atomic_load_n(&o->spin_misses, __ATOMIC_RELAXED);
    if (m < 4) __atomic_store_n(&o->spin_misses, m + 1, __ATOMIC_RELAXED);
}
static void spin_until_free(Obj *o) {
    int misses;
    if (!__atomic_load_n(&o->owner, __ATOMIC_RELAXED) || !spin_begin(o, &misses)) return;
    const int64_t start = hos_now_ns(), end = start + spin_ns();
    for (int64_t loops = 1;; loops++) {
        for (int i = 0; i < 16; i++) {
            if (!__atomic_load_n(&o->owner, __ATOMIC_RELAXED)) {
                spin_end(o, misses, 1);
                spin_note(o, start, 1, loops);
                return;
            }
            _mm_pause();
        }
        if (hos_now_ns() >= end) {
            spin_end(o, misses, 0);
            spin_note(o, start, 0, loops);
            return;
        }
    }
}
#else
static int spin_until_set(Obj *o, volatile int *flag) { (void)o; (void)flag; return 0; }
static void spin_lost(Obj *o) { (void)o; }
static void spin_until_free(Obj *o) { (void)o; }
#endif

/* ---- mutex ----------------------------------------------------------------------------------------------- */
/* Mutexes: the owner is taken with one compare-and-swap and given back with one exchange; the SRW lock and condition
   variable are only for threads that must sleep (mwait counts them, and unlock wakes only then). The engine locks
   mutexes all the time (its job queues lock one per item); an uncontended lock and unlock were two SRW lock pairs and
   a wake. No wake-up is lost: a sleeper raises mwait, then tries the CAS, under m->lk; an unlocker exchanges the owner,
   then reads mwait (both sequentially consistent): either it sees the sleeper and takes m->lk (held until the sleeper
   sleeps) to wake it, or the sleeper's CAS sees the mutex free. */
/* (EvilOOT, 11-07) Horizon hands a mutex to its waiters: a condition variable's signal makes the woken thread one of
   the mutex's waiters in the kernel, and the unlock gives the mutex to it. Here any thread could take it first: the
   movie player's thread signalled its decoder to stop, unlocked, locked again before the decoder had the mutex, and
   joined it holding the mutex: a freeze after Load about one start in four. A signal now reserves the mutex for the
   thread it wakes (reserved): others cannot take it until that thread has. */
static int handoff_on(void) {   /* HOS_NO_HANDOFF=1: the old way (any thread may take a mutex a signal's waiter is owed) */
    static int v = -1;
    if (v < 0) v = getenv("HOS_NO_HANDOFF") ? 0 : 1;
    return v;
}
static int mutex_refused(Obj *m) {   /* (HOS_HANDOFF_STATS: a take refused while the mutex is free) */
    if (hos_ws_on() && !__atomic_load_n(&m->owner, __ATOMIC_RELAXED)) hos_ws_count(HWS_MUTEX_BARRED, 0);
    return 0;
}
/* (HOS_HANDOFF_STATS, HOS_MUTEX_TRACE) a waiter's take just failed and the mutex is free: it is owed to a woken waiter
   (the hand-off rule barred this thread). A wait with such a refusal is the rule's cost to this thread (the time it
   would not have waited without the rule, at most): "mutex wait: refused while free (hand-off rule)", a part of the
   thread's mutex waits, and the global count / time. (Read right after the failed take: a state change in between
   can miss one or count one; counters only.) */
static int mutex_barred(Obj *m) {
    return !__atomic_load_n(&m->owner, __ATOMIC_RELAXED) &&
           (__atomic_load_n(&m->m_reserved, __ATOMIC_RELAXED) > 0 || __atomic_load_n(&m->cv_reserved, __ATOMIC_RELAXED) > 0);
}
static void mutex_barred_note(int barred, int64_t t0) {
    if (!barred || !t0 || !hos_ws_on()) return;
    const int64_t waited = hos_now_ns() - t0;
    hos_ws_part("mutex wait: refused while free (hand-off rule)", waited);
    hos_ws_count(HWS_MUTEX_BARRED_WAIT, waited);
}
static int mutex_take(Obj *m, HosThread *self) {
    if (__atomic_load_n(&m->m_reserved, __ATOMIC_SEQ_CST) > 0) {
        if (__atomic_load_n(&m->mwait, __ATOMIC_SEQ_CST) == 0)
            __atomic_store_n(&m->m_reserved, 0, __ATOMIC_SEQ_CST);
        else
            return mutex_refused(m);
    }
    if (__atomic_load_n(&m->cv_reserved, __ATOMIC_SEQ_CST) > 0)
        return mutex_refused(m);   /* (owed to a woken waiter) */
    HosThread *none = NULL;
    return __atomic_compare_exchange_n(&m->owner, &none, self, 0, __ATOMIC_SEQ_CST, __ATOMIC_RELAXED);
}
static int mutex_take_owed(Obj *m, HosThread *self) {   /* (the woken waiter the mutex is reserved for) */
    if (__atomic_load_n(&m->m_reserved, __ATOMIC_SEQ_CST) <= 0 &&
        __atomic_load_n(&m->cv_reserved, __ATOMIC_SEQ_CST) <= 0)
        return 0;
    HosThread *none = NULL;
    if (!__atomic_compare_exchange_n(&m->owner, &none, self, 0, __ATOMIC_SEQ_CST, __ATOMIC_RELAXED)) return 0;
    if (__atomic_load_n(&m->m_reserved, __ATOMIC_SEQ_CST) > 0) {
        __atomic_sub_fetch(&m->m_reserved, 1, __ATOMIC_SEQ_CST);
        if (hos_ws_on() && m->res_ns) hos_ws_wake("mutex hand-off (unlock to woken waiter)", hos_now_ns() - m->res_ns);
    } else if (__atomic_load_n(&m->cv_reserved, __ATOMIC_SEQ_CST) > 0) {
        __atomic_sub_fetch(&m->cv_reserved, 1, __ATOMIC_SEQ_CST);
        if (hos_ws_on() && m->cvres_ns) hos_ws_wake("mutex hand-off (signal to woken waiter)", hos_now_ns() - m->cvres_ns);
    }
    return 1;
}
static void mutex_give(Obj *m) {   /* (the owner's count already 0) */
    if (handoff_on() && __atomic_load_n(&m->mwait, __ATOMIC_SEQ_CST)) {
        AcquireSRWLockExclusive(&m->lk);
        if (__atomic_load_n(&m->mwait, __ATOMIC_SEQ_CST) &&
            !__atomic_load_n(&m->m_reserved, __ATOMIC_SEQ_CST) &&
            !__atomic_load_n(&m->cv_reserved, __ATOMIC_SEQ_CST)) {
            if (hos_ws_on()) m->res_ns = hos_now_ns();
            __atomic_store_n(&m->m_reserved, 1, __ATOMIC_SEQ_CST);
        }
        __atomic_exchange_n(&m->owner, (HosThread *)NULL, __ATOMIC_SEQ_CST);
        /* (HOS_PARALLEL: one, as only one can take it; it takes it or, timed out, passes the wake on) */
        if (hos_parallel_on()) WakeConditionVariable(&m->cv);
        else {
            WakeAllConditionVariable(&m->cv);
            if (hos_ws_on()) hos_ws_count(HWS_MUTEX_WAKEALL, 0);
        }
        ReleaseSRWLockExclusive(&m->lk);
    } else {
        __atomic_exchange_n(&m->owner, (HosThread *)NULL, __ATOMIC_SEQ_CST);
        if (__atomic_load_n(&m->mwait, __ATOMIC_SEQ_CST)) {
            AcquireSRWLockExclusive(&m->lk);
            ReleaseSRWLockExclusive(&m->lk);
            WakeConditionVariable(&m->cv);
        }
    }
}
static void mutex_lock(Obj *m, uint64_t guest, Ctx *c);
static int mutex_timed_lock(Obj *m, uint64_t guest, int64_t timeout_ns, Ctx *c);
/* the lock at the end of a condition variable wait: owed = the signal that woke it reserved the mutex for it */
static void mutex_lock_owed(Obj *m, uint64_t guest, int owed) {
    if (!owed) { mutex_lock(m, guest, NULL); return; }
    HosThread *self = hos_self();
    if (mutex_take_owed(m, self) || mutex_take(m, self)) { m->count = 1; return; }
    const int64_t t0 = hos_ws_on() ? hos_now_ns() : 0;
    int barred = 0;
    hos_thread_set_wait(self, "mutex wait (owed)", guest);
    AcquireSRWLockExclusive(&m->lk);
    __atomic_add_fetch(&m->mwait, 1, __ATOMIC_SEQ_CST);
    while (!mutex_take_owed(m, self) && !mutex_take(m, self)) {
        if (t0 && !barred) barred = mutex_barred(m);
        hos_cv_sleep(&m->cv, &m->lk, 2000);
    }
    __atomic_sub_fetch(&m->mwait, 1, __ATOMIC_SEQ_CST);
    ReleaseSRWLockExclusive(&m->lk);
    hos_thread_clear_wait(self);
    m->count = 1;
    mutex_barred_note(barred, t0);
}
static int condvar_fast_on(void);
/* a waiter in: (cv->lk held) */
static void cv_enter(Obj *cv, Obj *m) {
    if (cv->cv_waiting && cv->cv_mutex != m) cv->cv_mixed = 1;
    if (!cv->cv_waiting) cv->cv_mixed = 0;
    cv->cv_mutex = m;
    cv->cv_waiting++;
    if (condvar_fast_on()) cvf_add(&cv_fast, cv->key);
}
/* a waiter out (cv->lk held): whether a signal reserved its mutex m for it. A reservation made on another mutex (a
   waiter with a different one came in after the signal) is given back: never left owed to nobody */
static int cv_leave(Obj *cv, Obj *m) {
    cv->cv_waiting--;
    if (condvar_fast_on()) cvf_remove(&cv_fast, cv->key);
    if (cv->cv_waiting == 0) {
        int had_m = 0;
        while (cv->cv_owed > 0) {
            Obj *r = cv->cv_owed_mutex[--cv->cv_owed];
            if (r == m && !had_m) { had_m = 1; continue; }
            __atomic_sub_fetch(&r->cv_reserved, 1, __ATOMIC_SEQ_CST);
        }
        return had_m;
    }
    if (cv->cv_owed <= 0) return 0;
    Obj *r = cv->cv_owed_mutex[--cv->cv_owed];
    if (r == m) return 1;
    __atomic_sub_fetch(&r->cv_reserved, 1, __ATOMIC_SEQ_CST);
    return 0;
}
/* a signal (cv->lk held): the mutex reserved for the waiter it wakes */
static void cv_reserve(Obj *cv) {
    if (!handoff_on() || cv->cv_mixed || !cv->cv_mutex || cv->cv_waiting <= cv->cv_owed || cv->cv_owed >= 8) return;
    cv->cv_owed_mutex[cv->cv_owed++] = cv->cv_mutex;
    if (hos_ws_on()) cv->cv_mutex->cvres_ns = hos_now_ns();
    __atomic_add_fetch(&cv->cv_mutex->cv_reserved, 1, __ATOMIC_SEQ_CST);
}
static void mutex_lock(Obj *m, uint64_t guest, Ctx *c) {
    HosThread *self = hos_self();
    if (__atomic_load_n(&m->owner, __ATOMIC_RELAXED) == self) { m->count++; return; }
    if (mutex_take(m, self)) { m->count = 1; return; }
    spin_until_free(m);
    if (mutex_take(m, self)) { m->count = 1; return; }
    /* HOS_MUTEX_TRACE=<ms> (diagnostic): waits longer than that are logged with the thread that held the mutex when the
       wait began ("nobody": it was free, owed to a woken waiter) and whether the hand-off rule refused this thread */
    static int trace_ms = -1;
    if (trace_ms < 0) { const char *e = getenv("HOS_MUTEX_TRACE"); trace_ms = e ? atoi(e) : 0; }
    HosThread *holder = __atomic_load_n(&m->owner, __ATOMIC_RELAXED);   /* (NULL: free, owed to a woken waiter) */
    const int64_t t0 = trace_ms || hos_ws_on() ? hos_now_ns() : 0;
    int barred = 0;
    hos_thread_set_wait(self, "mutex wait", guest);
    AcquireSRWLockExclusive(&m->lk);
    __atomic_add_fetch(&m->mwait, 1, __ATOMIC_SEQ_CST);
    {   /* (EvilOOT, 11-07: a wait of over 10 s says who holds the mutex, once per wait: the freeze after Load) */
        static int wait_ms = -1;
        if (wait_ms < 0) { const char *e = getenv("HOS_MUTEX_WAIT_MS"); wait_ms = e ? atoi(e) : 10000; }
        int64_t told_at = hos_now_ns() + (int64_t)wait_ms * 1000000ll;
        int slept = 0;
        while (!((slept && mutex_take_owed(m, self)) || mutex_take(m, self))) {
            if (t0 && !barred) barred = mutex_barred(m);
            hos_cv_sleep(&m->cv, &m->lk, 2000);
            slept = 1;
            if (told_at && hos_now_ns() > told_at) {
                HosThread *h = __atomic_load_n(&m->owner, __ATOMIC_RELAXED);
                static int sync_trace = -1;
                if (sync_trace < 0) sync_trace = getenv("HOS_SYNC_TRACE") != NULL;
                if (sync_trace) {
                    uint64_t h_wait_obj = 0;
                    const char *h_wait = h ? hos_thread_get_wait(h, &h_wait_obj) : NULL;
                    char bt[1024];
                    bt[0] = 0;
                    if (h) hos_thread_backtrace(h, bt, sizeof bt);
                    hos_log("mutex %#llx (obj %p): %s waiting %d s; held by %s (count %d, %d waiting); holder wait: %s (obj %#llx); holder bt: %s",
                            (unsigned long long)guest, (void *)m,
                            hos_thread_name(self), wait_ms / 1000, h ? hos_thread_name(h) : "nobody", m->count, (int)m->mwait,
                            h_wait ? h_wait : "none", (unsigned long long)h_wait_obj, bt);
                    hos_threads_dump();
                } else {
                    hos_log("mutex %#llx (obj %p): %s waiting %d s; held by %s (count %d, %d waiting)",
                            (unsigned long long)guest, (void *)m,
                            hos_thread_name(self), wait_ms / 1000, h ? hos_thread_name(h) : "nobody", m->count, (int)m->mwait);
                }
                told_at = 0;
            }
        }
    }
    __atomic_sub_fetch(&m->mwait, 1, __ATOMIC_SEQ_CST);
    ReleaseSRWLockExclusive(&m->lk);
    hos_thread_clear_wait(self);
    m->count = 1;
    mutex_barred_note(barred, t0);
    if (t0 && trace_ms) {
        const int64_t waited = hos_now_ns() - t0;
        static volatile LONG logged;
        if (waited > (int64_t)trace_ms * 1000000 && InterlockedIncrement(&logged) <= 60)
            hos_log("mutex %#llx: waited %.1f ms (lr %#llx); held by %s%s", (unsigned long long)guest, waited / 1e6,
                    (unsigned long long)(c ? c->x[30] : 0),
                    holder ? hos_thread_name(holder) : "nobody (free, owed to a woken waiter)",
                    barred ? "; refused while free (hand-off rule)" : "");
    }
}

static int mutex_timed_lock(Obj *m, uint64_t guest, int64_t timeout_ns, Ctx *c) {
    (void)c;
    HosThread *self = hos_self();
    if (__atomic_load_n(&m->owner, __ATOMIC_RELAXED) == self) { m->count++; return 1; }
    if (mutex_take(m, self)) { m->count = 1; return 1; }
    if (timeout_ns <= 0) return 0;
    spin_until_free(m);
    if (mutex_take(m, self)) { m->count = 1; return 1; }

    const int64_t deadline = hos_now_ns() + timeout_ns;
    const int64_t t0 = hos_ws_on() ? hos_now_ns() : 0;
    int barred = 0;
    hos_thread_set_wait(self, "mutex timed wait", guest);
    AcquireSRWLockExclusive(&m->lk);
    __atomic_add_fetch(&m->mwait, 1, __ATOMIC_SEQ_CST);
    int slept = 0;
    int acquired = 0;
    while (!(acquired = (slept && mutex_take_owed(m, self)) || mutex_take(m, self))) {
        if (t0 && !barred) barred = mutex_barred(m);
        int64_t left_ns = deadline - hos_now_ns();
        if (left_ns <= 0) break;
        DWORD ms = (DWORD)((left_ns + 999999) / 1000000);
        if (ms > 2000) ms = 2000;
        hos_cv_sleep(&m->cv, &m->lk, ms);
        slept = 1;
    }
    if (!acquired) {
        if (__atomic_sub_fetch(&m->mwait, 1, __ATOMIC_SEQ_CST) == 0) {
            if (!__atomic_load_n(&m->owner, __ATOMIC_SEQ_CST))
                __atomic_store_n(&m->m_reserved, 0, __ATOMIC_SEQ_CST);
        } else if (__atomic_load_n(&m->m_reserved, __ATOMIC_SEQ_CST) > 0 &&
                   !__atomic_load_n(&m->owner, __ATOMIC_SEQ_CST)) {
            WakeConditionVariable(&m->cv);
        }
    } else {
        __atomic_sub_fetch(&m->mwait, 1, __ATOMIC_SEQ_CST);
        m->count = 1;
    }
    ReleaseSRWLockExclusive(&m->lk);
    hos_thread_clear_wait(self);
    mutex_barred_note(barred, t0);
    return acquired;
}

static int mutex_unlock(Obj *m) {   /* returns the count it had */
    if (__atomic_load_n(&m->owner, __ATOMIC_RELAXED) != hos_self()) return m->count;
    const int had = m->count;
    if (--m->count == 0) mutex_give(m);
    return had;
}
/* a condition variable's wait: the mutex given back whatever its count; the count it had */
static int mutex_release_all(Obj *m) {
    const int count = m->count;
    m->count = 0;
    mutex_give(m);
    return count;
}

/* (EvilOOT, 11-07) HOS_MUTEX_WATCH=<guest address>: every operation on that mutex, and the signals of the condition
   variables waited on with it, logged with the thread and the caller (lr). The freeze after Load: MovieOperateThread
   holds 0x106a387d58 and joins VideoDecoderThread, which waits for it on its way out of a condition variable wait. */
static uint64_t watch_mutex(void) {
    static int looked;
    static uint64_t addr;
    if (!looked) { const char *e = getenv("HOS_MUTEX_WATCH"); addr = e ? strtoull(e, NULL, 16) : 0; looked = 1; }
    return addr;
}
static volatile uint64_t watch_cvs[8];
static void watch_log(const char *what, uint64_t m, uint64_t cv, Ctx *c, Obj *o) {
    HosThread *self = hos_self(), *own = o ? __atomic_load_n(&o->owner, __ATOMIC_RELAXED) : NULL;
    hos_log("watch %s: mutex %#llx cv %#llx by %s (lr %#llx); owner %s count %d", what, (unsigned long long)m,
            (unsigned long long)cv, self ? hos_thread_name(self) : "?", (unsigned long long)(c ? c->x[30] : 0),
            own ? hos_thread_name(own) : "none", o ? o->count : -1);
}
static int watched(uint64_t m) { return m && m == watch_mutex(); }
static int watched_cv(uint64_t cv) {
    if (!watch_mutex()) return 0;
    for (int i = 0; i < 8; i++) if (watch_cvs[i] == cv) return 1;
    return 0;
}

/* ---- HOS_MUTEX_FAST: Horizon's user-mode mutex and condition variable in the guest's own structures -------------
   (Default on; 0: off.) The sdk's nn::os mutex is user mode (this game's sdk: InternalCriticalSectionImplByHorizon Enter
   0x8a231ea4, TryEnter 0x8a231f3c, Leave 0x8a231f5c; LockMutex 0x8a227510, UnlockMutex 0x8a2275e0): a lock swaps the
   word at MutexType+0x18 from 0 to the thread's handle with one compare-and-swap; only when another thread holds it
   does it set bit 30 (waiters) in the word and call svcArbitrateLock. An unlock swaps the handle back to 0 and calls
   svcArbitrateUnlock only when bit 30 is set; the kernel then writes the best waiter's handle into the word. A
   condition variable is the word at ConditionVariableType+4, which the kernel sets while a thread waits: Signal and
   Broadcast call svcSignalProcessWideKey only when it is nonzero (0x8a2316ec / 0x8a231700); Wait calls
   svcWaitProcessWideKeyAtomic (0x8a231714), which lets the mutex word go and gives it back to the woken thread.
   The HLE's own mutexes and condition variables (below) keep a host object per guest address instead and never write
   the guest's structure: every call looks the object up (a per-thread cache, else the shared table), a broadcast with
   no waiter still takes the object's lock and wakes its condition variable, and guest code that reads a MutexType
   sees zeros. With the switch, these HLEs run the sdk's code above field by field on the guest's structure, and on
   contention the kernel side of hos_svc.c (the one the sdk's own SdkMutex / SdkConditionVariable, never hooked,
   already use). Layouts (sdk InitializeMutex 0x8a2274b0, InitializeConditionVariable 0x8a223cf0): MutexType +0 state
   (1: initialized), +1 recursive, +4 lock level, +8 nest count, +0x10 the owner's ThreadType*, +0x18 the word;
   ConditionVariableType +0 state, +4 the word. The current ThreadType* is at TLR+0x1F8 and its handle at
   ThreadType+0x1B0 (hos_thread.c writes both). The sdk's checks abort (nn::diag); here they stop the run (hos_fatal).
   Not with the switch: the host objects' diagnostics for these two kinds (HOS_MUTEX_TRACE, HOS_MUTEX_WATCH, the 10 s
   line of a mutex wait, HOS_LONG_WAITS on condition variables, the hand-off counters). A thread blocked on one shows
   in a thread dump as "svcArbitrateLock" / "svcWaitProcessWideKey" with the word's address (MutexType + 0x18,
   ConditionVariableType + 4). Long waits with the switch: HOS_KERNEL_LONG_WAITS (hos_svc.c) logs them on the kernel
   side, with the owner and who ended them. The switch is read once, at the first call, so a mutex never changes sides.
   tests/win/mutex_fast.cmd. */
#define FM_WAITERS 0x40000000u          /* the word's bit 30: threads wait in the kernel */
#define FM_TIMED_OUT 0xEA01u            /* svc::ResultTimedOut (module and description bits) */
#define FM_LONGEST_NS 1000000000000000LL   /* (a longer timed wait: ~11 days; hos_thread_wait takes ms) */
static int mutex_fast = -1;
static int mutex_fast_on(void) {
    int on = __atomic_load_n(&mutex_fast, __ATOMIC_RELAXED);
    if (__builtin_expect(on < 0, 0)) {
        const char *v = getenv("HOS_MUTEX_FAST");
        int want = !v || strcmp(v, "0") != 0, was = -1;
        if (__atomic_compare_exchange_n(&mutex_fast, &was, want, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED) && want)
            hos_log("sync: nn::os mutexes and condition variables by Horizon's user-mode code in the guest's own "
                    "structures, the kernel side only on contention (HOS_MUTEX_FAST=1)");
        on = __atomic_load_n(&mutex_fast, __ATOMIC_RELAXED);
    }
    return on;
}
static int condvar_fast = -1;
static int condvar_fast_on(void) {
    int on = __atomic_load_n(&condvar_fast, __ATOMIC_RELAXED);
    if (__builtin_expect(on < 0, 0)) {
        const char *v = getenv("HOS_CONDVAR_FAST");
        int want = v && *v && strcmp(v, "0") != 0;
        if (want && mutex_fast_on()) want = 0;   /* (mutex fast has its own guest-word waiter check) */
        int was = -1;
        if (__atomic_compare_exchange_n(&condvar_fast, &was, want, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED) && want)
            hos_log("sync: zero-waiter condition-variable signals skip the HLE object and wake (HOS_CONDVAR_FAST=1)");
        on = __atomic_load_n(&condvar_fast, __ATOMIC_RELAXED);
    }
    return on;
}
/* the calling thread's ThreadType* (TLR+0x1F8, as the sdk reads it) and its handle (ThreadType+0x1B0). Every HLE call
   comes from lifted code with the thread's own context, and hos_thread.c gives every guest thread both (the main
   thread's before nnosInitialize too): a call without them is a host bug, not a game's */
static uint64_t fm_tt(Ctx *c) {
    const uint64_t tt = c->tpidrro_el0 ? G64(c->tpidrro_el0 + 0x1F8) : 0;
    if (!tt) hos_fatal(c, "HOS_MUTEX_FAST: an nn::os mutex call without the thread's ThreadType at TLR+0x1F8");
    return tt;
}
static uint32_t fm_tag(Ctx *c, uint64_t tt) {
    const uint32_t tag = G32(tt + 0x1B0);
    if (!tag) hos_fatal(c, "HOS_MUTEX_FAST: ThreadType %#llx has no handle at +0x1B0", (unsigned long long)tt);
    return tag;
}
static int fm_cas(uint64_t word, uint32_t *expect, uint32_t v) {
    return __atomic_compare_exchange_n((uint32_t *)GP(word), expect, v, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
}
static uint64_t fm_owner(uint64_t m) { return __atomic_load_n((uint64_t *)GP(m + 0x10), __ATOMIC_RELAXED); }
static void fm_set_owner(uint64_t m, uint64_t tt) { __atomic_store_n((uint64_t *)GP(m + 0x10), tt, __ATOMIC_RELAXED); }
/* InternalCriticalSectionImplByHorizon::Enter (0x8a231ea4) */
static void fm_enter(Ctx *c, uint64_t cs, uint32_t tag) {
    for (;;) {
        uint32_t old = 0;
        if (fm_cas(cs, &old, tag)) return;
        if ((old & ~FM_WAITERS) == tag) return;   /* (the sdk's: this thread's already, or the kernel handed it over) */
        if (!(old & FM_WAITERS)) {
            uint32_t seen = old;
            if (!fm_cas(cs, &seen, old | FM_WAITERS)) continue;
        }
        if (hos_kernel_arbitrate_lock(old & ~FM_WAITERS, cs, tag))
            hos_fatal(c, "HOS_MUTEX_FAST: svcArbitrateLock failed on %#llx (the sdk aborts)", (unsigned long long)cs);
    }
}
/* ::Leave (0x8a231f5c) */
static void fm_leave(Ctx *c, uint64_t cs, uint32_t tag) {
    uint32_t old = tag;
    if (fm_cas(cs, &old, 0)) return;
    if (hos_kernel_arbitrate_unlock(cs))
        hos_fatal(c, "HOS_MUTEX_FAST: svcArbitrateUnlock failed on %#llx (the sdk aborts)", (unsigned long long)cs);
}
/* nn::os::InitializeMutex (0x8a2274b0) / FinalizeMutex (0x8a227500) */
static void fm_init(uint64_t m, int recursive, int lock_level) {
    __atomic_store_n((uint32_t *)GP(m + 0x18), 0, __ATOMIC_RELAXED);
    G8(m + 1) = (uint8_t)recursive;
    G32(m + 4) = (uint32_t)lock_level;
    G32(m + 8) = 0;
    fm_set_owner(m, 0);
    G8(m) = 1;
}
/* LockMutex (0x8a227510): a recursive mutex this thread holds is relocked without the word */
static void fm_lock(Ctx *c, uint64_t m) {
    const uint64_t tt = fm_tt(c);
    if (!(G8(m + 1) && fm_owner(m) == tt)) fm_enter(c, m + 0x18, fm_tag(c, tt));
    fm_set_owner(m, tt);
    G32(m + 8) += 1;
}
/* TryLockMutex (0x8a227570): TryEnter is one compare-and-swap (a non-recursive mutex this thread holds: false) */
static int fm_trylock(Ctx *c, uint64_t m) {
    const uint64_t tt = fm_tt(c);
    if (!(G8(m + 1) && fm_owner(m) == tt)) {
        uint32_t old = 0;
        if (!fm_cas(m + 0x18, &old, fm_tag(c, tt))) return 0;
    }
    fm_set_owner(m, tt);
    G32(m + 8) += 1;
    return 1;
}
/* UnlockMutex (0x8a2275e0): no owner check, as in the sdk */
static void fm_unlock(Ctx *c, uint64_t m) {
    const int32_t n = (int32_t)G32(m + 8) - 1;
    G32(m + 8) = (uint32_t)n;
    if (n != 0) return;
    fm_set_owner(m, 0);
    fm_leave(c, m + 0x18, fm_tag(c, fm_tt(c)));
}
/* (this game's sdk has no TimedLockMutex and nothing imports it: tries until the deadline, a stand-in) */
static int fm_timed_lock(Ctx *c, uint64_t m, int64_t timeout_ns) {
    const int64_t deadline = hos_now_ns() + (timeout_ns > 0 ? timeout_ns : 0);
    for (;;) {
        if (fm_trylock(c, m)) return 1;
        if (hos_now_ns() >= deadline) return 0;
        hos_sleep_ns(100000);
    }
}
/* the start of WaitConditionVariable / TimedWaitConditionVariable (0x8a223d50 / 0x8a223dc0): the caller must hold
   the mutex; its nest count down by one (the owner cleared at 0), the word let go whatever the count */
static uint32_t fm_cv_begin(Ctx *c, uint64_t m, uint64_t tt, const char *what) {
    if (fm_owner(m) != tt)
        hos_fatal(c, "HOS_MUTEX_FAST: %s with mutex %#llx not held by this thread (the sdk aborts)", what,
                  (unsigned long long)m);
    const int32_t n = (int32_t)G32(m + 8) - 1;
    G32(m + 8) = (uint32_t)n;
    if (n == 0) fm_set_owner(m, 0);
    return fm_tag(c, tt);
}
static void fm_cv_end(uint64_t m, uint64_t tt) {
    G32(m + 8) += 1;
    fm_set_owner(m, tt);
}
/* InternalConditionVariableImplByHorizon::Wait / TimedWait's check (0x8a231714 / 0x8a231784) */
static void fm_cv_check(Ctx *c, uint64_t m, uint32_t tag) {
    if ((__atomic_load_n((uint32_t *)GP(m + 0x18), __ATOMIC_SEQ_CST) & ~FM_WAITERS) != tag)
        hos_fatal(c, "HOS_MUTEX_FAST: condition variable wait on mutex %#llx whose word is not this thread's (the sdk "
                  "aborts)", (unsigned long long)m);
}
static void fm_cv_wait(Ctx *c, uint64_t cv, uint64_t m) {
    const uint64_t tt = fm_tt(c);
    const uint32_t tag = fm_cv_begin(c, m, tt, "WaitConditionVariable");
    fm_cv_check(c, m, tag);
    if (hos_kernel_wait_key(m + 0x18, cv + 4, tag, -1))
        hos_fatal(c, "HOS_MUTEX_FAST: svcWaitProcessWideKeyAtomic failed on %#llx (the sdk aborts)",
                  (unsigned long long)cv);
    fm_cv_end(m, tt);
}
/* -> 1 signaled, 0 timed out (ConditionVariableStatus). A timeout of 0: the mutex let go and taken again; below 0:
   timed out at once, the mutex kept (both as the sdk does) */
static int fm_cv_timed_wait(Ctx *c, uint64_t cv, uint64_t m, int64_t timeout_ns) {
    const uint64_t tt = fm_tt(c);
    const uint32_t tag = fm_cv_begin(c, m, tt, "TimedWaitConditionVariable");
    int status = 0;
    if (timeout_ns == 0) {
        fm_leave(c, m + 0x18, tag);
        fm_enter(c, m + 0x18, tag);
    } else {
        const int64_t now = hos_now_ns();
        const int64_t deadline = timeout_ns > INT64_MAX - now ? INT64_MAX : now + timeout_ns;
        fm_cv_check(c, m, tag);
        int64_t left = deadline - hos_now_ns();
        if (left >= 1) {
            if (left > FM_LONGEST_NS) left = FM_LONGEST_NS;
            const uint32_t r = hos_kernel_wait_key(m + 0x18, cv + 4, tag, left);
            if (r == 0) status = 1;
            else if ((r & 0x3FFFFF) == FM_TIMED_OUT) fm_enter(c, m + 0x18, tag);   /* (the kernel let it go) */
            else hos_fatal(c, "HOS_MUTEX_FAST: svcWaitProcessWideKeyAtomic failed on %#llx (%#x; the sdk aborts)",
                           (unsigned long long)cv, r);
        }
    }
    fm_cv_end(m, tt);
    return status;
}
/* Signal / Broadcast (0x8a2316ec / 0x8a231700): the kernel only when a thread waits */
static void fm_cv_signal(uint64_t cv, int32_t count) {
    if (__atomic_load_n((uint32_t *)GP(cv + 4), __ATOMIC_SEQ_CST)) hos_kernel_signal_key(cv + 4, count);
}

HLE(_ZN2nn2os15InitializeMutexEPNS0_9MutexTypeEbi) {
    if (mutex_fast_on()) { hos_vcore_checkpoint_fast(); fm_init(ARG(0), (int)(ARG(1) & 0xFF), (int)ARG(2)); return; }
    fresh(ARG(0), K_MUTEX);
    if (watched(ARG(0))) watch_log("init", ARG(0), 0, c, NULL);
}
HLE(_ZN2nn2os13FinalizeMutexEPNS0_9MutexTypeE) {
    if (mutex_fast_on()) { hos_vcore_checkpoint_fast(); G8(ARG(0)) = 0; return; }
    if (watched(ARG(0))) watch_log("finalize", ARG(0), 0, c, NULL);
    drop(ARG(0));
}
HLE(_ZN2nn2os9LockMutexEPNS0_9MutexTypeE) {
    HS0();
    if (mutex_fast_on()) { hos_vcore_checkpoint_fast(); fm_lock(c, ARG(0)); HSE(HSS_MUTEX_LOCK); return; }
    Obj *m = obj(ARG(0), K_MUTEX);
    if (watched(ARG(0))) watch_log("lock", ARG(0), 0, c, m);
    mutex_lock(m, ARG(0), c);
    if (watched(ARG(0))) watch_log("locked", ARG(0), 0, c, m);
    HSE(HSS_MUTEX_LOCK);
}
HLE(_ZN2nn2os11UnlockMutexEPNS0_9MutexTypeE) {
    HS0();
    if (mutex_fast_on()) { hos_vcore_checkpoint_fast(); fm_unlock(c, ARG(0)); HSE(HSS_MUTEX_UNLOCK); return; }
    Obj *m = obj(ARG(0), K_MUTEX);
    if (watched(ARG(0))) watch_log("unlock", ARG(0), 0, c, m);
    mutex_unlock(m);
    HSE(HSS_MUTEX_UNLOCK);
}
HLE(_ZN2nn2os12TryLockMutexEPNS0_9MutexTypeE) {
    HS0();
    if (mutex_fast_on()) { hos_vcore_checkpoint_fast(); HS_RET(HSS_MUTEX_TRY, fm_trylock(c, ARG(0))); return; }
    Obj *m = obj(ARG(0), K_MUTEX);
    HosThread *self = hos_self();
    if (__atomic_load_n(&m->owner, __ATOMIC_RELAXED) == self) { m->count++; HS_RET(HSS_MUTEX_TRY, 1); return; }
    const int ok = mutex_take(m, self);
    if (ok) m->count = 1;
    if (watched(ARG(0))) watch_log(ok ? "trylock ok" : "trylock failed", ARG(0), 0, c, m);
    HS_RET(HSS_MUTEX_TRY, ok);
}
HLE(_ZN2nn2os14TimedLockMutexEPNS0_9MutexTypeENS_8TimeSpanE) {
    if (mutex_fast_on()) { hos_vcore_checkpoint_fast(); RET(fm_timed_lock(c, ARG(0), (int64_t)ARG(1))); return; }
    RET(mutex_timed_lock(obj(ARG(0), K_MUTEX), ARG(0), (int64_t)ARG(1), c));
}
HLE(_ZN2nn2os28IsMutexLockedByCurrentThreadEPKNS0_9MutexTypeE) {
    if (mutex_fast_on()) { hos_vcore_checkpoint_fast(); RET(fm_owner(ARG(0)) == fm_tt(c)); return; }
    RET(__atomic_load_n(&obj(ARG(0), K_MUTEX)->owner, __ATOMIC_RELAXED) == hos_self());
}

/* ---- long waits (diagnostic) ---------------------------------------------------------------------------------- */
/* HOS_LONG_WAITS=<ms> (diagnostic, off by default; 1 or not a number = 5000, 0 = off): an untimed event or
   condition-variable wait still blocked after that long is logged (thread, object, guest caller), then goes on; when it
   ends a second line says after how long and which thread (and guest caller) signaled the object last: what a stuck
   thread waited for and who let it go. 64 pairs of lines. */
static int64_t long_wait_ns(void) {
    static int64_t v = -1;
    int64_t l = __atomic_load_n(&v, __ATOMIC_RELAXED);
    if (l >= 0) return l;
    const char *e = getenv("HOS_LONG_WAITS");
    char *end = NULL;
    const long ms = e ? strtol(e, &end, 10) : 0;
    l = !e || (end != e && ms == 0) ? 0 : ms > 1 ? (int64_t)ms * 1000000 : 5000000000LL;
    __atomic_store_n(&v, l, __ATOMIC_RELAXED);
    return l;
}
static int long_lines(void) {   /* a pair of lines may go out */
    static int n;
    return __atomic_fetch_add(&n, 1, __ATOMIC_RELAXED) < 64;
}
/* (a signal from guest code) who signaled o last, for the line at the end of a long wait */
static void long_note_signal(Obj *o, Ctx *c) {
    if (!long_wait_ns()) return;
    HosThread *t = hos_self();
    __atomic_store_n(&o->sig_thread, t ? hos_thread_name(t) : "a host thread", __ATOMIC_RELAXED);
    __atomic_store_n(&o->sig_lr, c ? c->x[30] : 0, __ATOMIC_RELAXED);
}
static const char *long_signaler(Obj *o, uint64_t *lr) {
    const char *t = __atomic_load_n(&o->sig_thread, __ATOMIC_RELAXED);
    *lr = __atomic_load_n(&o->sig_lr, __ATOMIC_RELAXED);
    return t ? t : "nobody seen (signaled before the switch was read, or by host code)";
}

/* ---- condition variable ---------------------------------------------------------------------------------- */
HLE(_ZN2nn2os27InitializeConditionVariableEPNS0_21ConditionVariableTypeE) {
    if (mutex_fast_on()) {   /* (sdk 0x8a223cf0) */
        hos_vcore_checkpoint_fast();
        __atomic_store_n((uint32_t *)GP(ARG(0) + 4), 0, __ATOMIC_RELAXED);
        G8(ARG(0)) = 1;
        return;
    }
    fresh(ARG(0), K_COND);
    if (condvar_fast_on()) cvf_register(&cv_fast, ARG(0));
}
HLE(_ZN2nn2os25FinalizeConditionVariableEPNS0_21ConditionVariableTypeE) {
    if (mutex_fast_on()) { hos_vcore_checkpoint_fast(); G8(ARG(0)) = 0; return; }   /* (sdk 0x8a223d20) */
    drop(ARG(0));
}
HLE(_ZN2nn2os23SignalConditionVariableEPNS0_21ConditionVariableTypeE) {
    HS0();
    if (mutex_fast_on()) { hos_vcore_checkpoint_fast(); fm_cv_signal(ARG(0), 1); HSE(HSS_CV_SIGNAL); return; }
    if (condvar_fast_on() && cvf_zero(&cv_fast, ARG(0))) { HSE(HSS_CV_SIGNAL); return; }
    Obj *cv = obj(ARG(0), K_COND);
    if (watched_cv(ARG(0))) watch_log("signal", watch_mutex(), ARG(0), c, NULL);
    AcquireSRWLockExclusive(&cv->lk);
    cv_reserve(cv);
    cv->gen++;
    if (hos_ws_on()) cv->sig_ns = hos_now_ns();
    long_note_signal(cv, c);
    ReleaseSRWLockExclusive(&cv->lk);
    WakeConditionVariable(&cv->cv);
    HSE(HSS_CV_SIGNAL);
}
HLE(_ZN2nn2os26BroadcastConditionVariableEPNS0_21ConditionVariableTypeE) {
    HS0();
    if (mutex_fast_on()) { hos_vcore_checkpoint_fast(); fm_cv_signal(ARG(0), -1); HSE(HSS_CV_BROADCAST); return; }
    if (condvar_fast_on() && cvf_zero(&cv_fast, ARG(0))) { HSE(HSS_CV_BROADCAST); return; }
    Obj *cv = obj(ARG(0), K_COND);
    if (watched_cv(ARG(0))) watch_log("broadcast", watch_mutex(), ARG(0), c, NULL);
    AcquireSRWLockExclusive(&cv->lk);
    cv_reserve(cv);
    cv->gen++;
    if (hos_ws_on()) cv->sig_ns = hos_now_ns();
    long_note_signal(cv, c);
    ReleaseSRWLockExclusive(&cv->lk);
    WakeAllConditionVariable(&cv->cv);
    HSE(HSS_CV_BROADCAST);
}
/* (HOS_LONG_WAITS) a condition-variable wait in slices: a line once it passes the limit, another when it ends
   (cv->lk held, as in the plain loop) */
static void cv_wait_long(Ctx *c, Obj *cv, uint64_t gen, uint64_t mutex, int64_t limit) {
    const int64_t t0 = hos_now_ns();
    int told = 0;
    while (cv->gen == gen) {
        const int64_t left = t0 + limit - hos_now_ns();
        if (!told && left <= 0) {
            told = long_lines() ? 1 : 2;
            if (told == 1)
                hos_log("wait: %s blocked %.0f ms on condition variable %#llx (mutex %#llx, lr %#llx)",
                        hos_thread_name(hos_self()), limit / 1e6, (unsigned long long)cv->key, (unsigned long long)mutex,
                        (unsigned long long)c->x[30]);
        }
        hos_cv_sleep(&cv->cv, &cv->lk, told ? INFINITE : (unsigned)((left + 999999) / 1000000));
    }
    if (told == 1) {
        uint64_t lr;
        const char *by = long_signaler(cv, &lr);
        hos_log("wait: %s's condition variable %#llx came after %.0f ms, signaled by %s (lr %#llx)",
                hos_thread_name(hos_self()), (unsigned long long)cv->key, (hos_now_ns() - t0) / 1e6, by,
                (unsigned long long)lr);
    }
}
HLE(_ZN2nn2os21WaitConditionVariableEPNS0_21ConditionVariableTypeEPNS0_9MutexTypeE) {
    HS0();
    if (mutex_fast_on()) { hos_vcore_checkpoint_fast(); fm_cv_wait(c, ARG(0), ARG(1)); HSE(HSS_CV_WAIT); return; }
    Obj *cv = obj(ARG(0), K_COND), *m = obj(ARG(1), K_MUTEX);
    const int w = watched(ARG(1));
    if (w) {
        int i = 0;
        while (i < 8 && watch_cvs[i] && watch_cvs[i] != ARG(0)) i++;
        if (i < 8) watch_cvs[i] = ARG(0);
        watch_log("cv wait", ARG(1), ARG(0), c, m);
    }
    AcquireSRWLockExclusive(&cv->lk);
    uint64_t gen = cv->gen;
    cv_enter(cv, m);
    /* release the guest mutex fully while holding the condvar's lock: a signal cannot slip in between */
    const int count = mutex_release_all(m);
    hos_thread_set_wait(hos_self(), "WaitConditionVariable", ARG(0));
    const int64_t long_limit = long_wait_ns();
    if (long_limit) cv_wait_long(c, cv, gen, ARG(1), long_limit);
    else
        while (cv->gen == gen) hos_cv_sleep(&cv->cv, &cv->lk, INFINITE);
    hos_thread_clear_wait(hos_self());
    if (hos_ws_on()) hos_ws_wake("WaitConditionVariable", hos_now_ns() - cv->sig_ns);
    const int owed = cv_leave(cv, m);
    ReleaseSRWLockExclusive(&cv->lk);
    if (w) watch_log(owed ? "cv woken, owed the mutex" : "cv woken", ARG(1), ARG(0), c, m);
    mutex_lock_owed(m, ARG(1), owed);
    m->count = count;
    if (w) watch_log("cv relocked", ARG(1), ARG(0), c, m);
    HSE(HSS_CV_WAIT);
}

/* ---- events (EventType, LightEventType, SystemEventType share this) ------------------------------------------ */
static void event_init(uint64_t key, int signaled, int clear_mode) {
    Obj *e = fresh(key, K_EVENT);
    e->signaled = signaled;
    e->autoclear = clear_mode == 1;   /* EventClearMode_AutoClear = 1, ManualClear = 0 */
}
static void event_signal(Obj *e) {
    AcquireSRWLockExclusive(&e->lk);
    const int was = e->signaled;
    e->signaled = 1;
    if (wake_lat_on() || hos_ws_on()) e->sig_ns = hos_now_ns();
    const int one = e->autoclear && hos_parallel_on();   /* (HOS_PARALLEL: only one sleeper can clear it) */
    if (!was && mw_targeted_on()) mw_notify_locked(e, -1);   /* (Horizon: none if it was signaled already) */
    ReleaseSRWLockExclusive(&e->lk);
    if (one) WakeConditionVariable(&e->cv);
    else WakeAllConditionVariable(&e->cv);
    poke_multiwait();
}
static void event_clear(Obj *e) {
    AcquireSRWLockExclusive(&e->lk);
    e->signaled = 0;
    ReleaseSRWLockExclusive(&e->lk);
}

/* HOS_WAKE_LAT=1 (diagnostic): for event and message queue waits by thread, every 5 s: how many found it ready at once,
   after spinning, or after sleeping, and for the sleepers the time from the signal to running again (a hand-off's
   cost on the frame's chain of threads) */
static int wake_lat_on(void) {
    static int on = -1;
    if (on < 0) on = getenv("HOS_WAKE_LAT") != NULL;
    return on;
}
static void wake_lat_note(int how, int64_t lat_ns) {   /* how: 0 ready, 1 spun, 2 slept */
    static SRWLOCK lk = SRWLOCK_INIT;
    static struct { const char *thread; int64_t n[3], lat, max; } tab[32];
    static int64_t last;
    const char *thread = hos_thread_name(hos_self());
    AcquireSRWLockExclusive(&lk);
    int i = 0;
    while (i < 32 && tab[i].thread && tab[i].thread != thread) i++;
    if (i < 32) {
        tab[i].thread = thread;
        tab[i].n[how]++;
        if (how == 2) {
            tab[i].lat += lat_ns;
            if (lat_ns > tab[i].max) tab[i].max = lat_ns;
        }
    }
    const int64_t now = hos_now_ns();
    if (now - last > 5000000000LL) {
        last = now;
        for (int k = 0; k < 32 && tab[k].thread; k++)
            if (tab[k].n[2] > 100)
                hos_log("wake: %s: %lld ready, %lld after spinning, %lld after sleeping (signal to running %.1f us average, "
                        "%.0f us longest)", tab[k].thread, (long long)tab[k].n[0], (long long)tab[k].n[1],
                        (long long)tab[k].n[2], tab[k].lat / 1e3 / (double)tab[k].n[2], tab[k].max / 1e3);
        memset(tab, 0, sizeof tab);
    }
    ReleaseSRWLockExclusive(&lk);
}

static int event_wait(Obj *e, int64_t timeout_ns, int try_only) {
    int64_t deadline = timeout_ns > 0 ? hos_now_ns() + timeout_ns : 0;
    const int was_set = e->signaled > 0;
    if (!try_only) spin_until_set(e, &e->signaled);
    int slept = 0;
    if (!try_only && !e->signaled) hos_thread_set_wait(hos_self(), e->autoclear ? "WaitEvent (autoclear)" : "WaitEvent (manual)", e->key);
    AcquireSRWLockExclusive(&e->lk);
    const int spun = !was_set && e->signaled;
    while (!e->signaled) {
        if (try_only || (timeout_ns > 0 && !wait_until(e, deadline))) break;
        if (timeout_ns <= 0) hos_cv_sleep(&e->cv, &e->lk, INFINITE);
        slept = 1;
    }
    if (!try_only) hos_thread_clear_wait(hos_self());
    int got = e->signaled;
    if (got && !try_only && wake_lat_on()) wake_lat_note(slept ? 2 : spun ? 1 : 0, slept ? hos_now_ns() - e->sig_ns : 0);
    if (got && slept && hos_ws_on()) hos_ws_wake(e->autoclear ? "WaitEvent (autoclear)" : "WaitEvent (manual)", hos_now_ns() - e->sig_ns);
    if (got && e->autoclear) e->signaled = 0;
    ReleaseSRWLockExclusive(&e->lk);
    return got;
}

/* SignalEvent from host code (any host thread): devices the OS layer emulates, the video decoder for one. */
void hos_event_signal(uint64_t guest_event) {
    Obj *e = obj(guest_event, K_EVENT);
    long_note_signal(e, NULL);
    event_signal(e);
}

HLE(_ZN2nn2os15InitializeEventEPNS0_9EventTypeEbNS0_14EventClearModeE) { event_init(ARG(0), (int)(ARG(1) & 1), (int)ARG(2)); }
HLE(_ZN2nn2os13FinalizeEventEPNS0_9EventTypeE) { drop(ARG(0)); }
HLE(_ZN2nn2os11SignalEventEPNS0_9EventTypeE) {
    Obj *e = obj(ARG(0), K_EVENT);
    long_note_signal(e, c);
    event_signal(e);
}
HLE(_ZN2nn2os10ClearEventEPNS0_9EventTypeE) { event_clear(obj(ARG(0), K_EVENT)); }

/* HOS_WAIT_LOG=1 (diagnostic): event waits by guest caller and thread every 5 s (count, total, longest), the
   longest first: what a thread blocks on */
static int logged_wait(Ctx *c, Obj *e, int64_t timeout_ns, int try_only, const char *what) {
    static int on = -1;
    if (on < 0) on = getenv("HOS_WAIT_LOG") != NULL;
    /* HOS_LONG_WAITS=<ms> (diagnostic; long_wait_ns above): an untimed wait still blocked after that long is logged
       (thread, caller), then goes on, and its end with the last signaler: what a stuck game waits for */
    const int64_t long_limit = long_wait_ns();
    if (long_limit && !try_only && timeout_ns == 0) {
        const int64_t t0 = hos_now_ns();
        if (event_wait(e, long_limit, 0)) return 1;
        const int tell = long_lines();
        if (tell) hos_log("wait: %s blocked %.0f ms on a %s event %#llx (lr %#llx)", hos_thread_name(hos_self()),
                          long_limit / 1e6, what, (unsigned long long)e->key, (unsigned long long)c->x[30]);
        const int r = event_wait(e, 0, 0);
        if (tell) {
            uint64_t lr;
            const char *by = long_signaler(e, &lr);
            hos_log("wait: %s's %s event %#llx came after %.0f ms (lr %#llx), signaled by %s (lr %#llx)",
                    hos_thread_name(hos_self()), what, (unsigned long long)e->key, (hos_now_ns() - t0) / 1e6,
                    (unsigned long long)c->x[30], by, (unsigned long long)lr);
        }
        return r;
    }
    if (!on || try_only) return event_wait(e, timeout_ns, try_only);
    const int64_t t0 = hos_now_ns();
    const int r = event_wait(e, timeout_ns, try_only);
    const int64_t took = hos_now_ns() - t0;
    static SRWLOCK lk = SRWLOCK_INIT;
    static struct { uint64_t lr; const char *thread, *what; int64_t n, total, max; } tab[128];
    static int64_t last;
    const char *thread = hos_thread_name(hos_self());
    AcquireSRWLockExclusive(&lk);
    int i = 0;
    while (i < 128 && tab[i].lr && !(tab[i].lr == c->x[30] && tab[i].thread == thread)) i++;
    if (i < 128) {
        tab[i].lr = c->x[30];
        tab[i].thread = thread;
        tab[i].what = what;
        tab[i].n++;
        tab[i].total += took;
        if (took > tab[i].max) tab[i].max = took;
    }
    const int64_t now = hos_now_ns();
    if (now - last > 5000000000LL) {
        last = now;
        for (int k = 0; k < 12; k++) {   /* the 12 longest totals */
            int best = -1;
            for (int j = 0; j < 128 && tab[j].lr; j++)
                if (tab[j].n && (best < 0 || tab[j].total > tab[best].total)) best = j;
            if (best < 0) break;
            hos_log("wait: %s %s lr %#llx: %lld waits, %.1f ms in all, longest %.2f ms", tab[best].thread ? tab[best].thread : "?",
                    tab[best].what, (unsigned long long)tab[best].lr, (long long)tab[best].n, tab[best].total / 1e6,
                    tab[best].max / 1e6);
            tab[best].n = 0;
        }
        memset(tab, 0, sizeof tab);
    }
    ReleaseSRWLockExclusive(&lk);
    return r;
}

HLE(_ZN2nn2os20InitializeLightEventEPNS0_14LightEventTypeEbNS0_14EventClearModeE) { event_init(ARG(0), (int)(ARG(1) & 1), (int)ARG(2)); }
HLE(_ZN2nn2os18FinalizeLightEventEPNS0_14LightEventTypeE) { drop(ARG(0)); }
/* HOS_WAIT_WHO=<thread name> (diagnostic): which threads (and guest callers) signal the light events that thread
   waits on, every 5 s: the other end of its waits */
static const char *who_thread;
static uint64_t who_keys[64];
static int nwho_keys;
static void who_note_wait(Ctx *c, uint64_t key) {   /* HOS_WAIT_WHO_LR=<hex>: only waits from that caller */
    static int on = -1;
    static uint64_t only_lr;
    if (on < 0) {
        who_thread = getenv("HOS_WAIT_WHO");
        on = who_thread != NULL;
        const char *l = getenv("HOS_WAIT_WHO_LR");
        only_lr = l ? strtoull(l, NULL, 16) : 0;
    }
    if (!on || strcmp(hos_thread_name(hos_self()), who_thread) || (only_lr && c->x[30] != only_lr)) return;
    for (int i = 0; i < nwho_keys; i++)
        if (who_keys[i] == key) return;
    static int next;
    if (nwho_keys < 64) who_keys[nwho_keys++] = key;
    else who_keys[next++ & 63] = key;
}
static void who_note_signal(Ctx *c, uint64_t key) {
    if (!who_thread) return;
    int hit = 0;
    for (int i = 0; i < nwho_keys && !hit; i++) hit = who_keys[i] == key;
    if (!hit) return;
    static SRWLOCK lk = SRWLOCK_INIT;
    static struct { uint64_t key, lr; const char *thread; int64_t n; } tab[64];
    static int64_t last;
    const char *thread = hos_thread_name(hos_self());
    AcquireSRWLockExclusive(&lk);
    int i = 0;
    while (i < 64 && tab[i].key && !(tab[i].key == key && tab[i].lr == c->x[30] && tab[i].thread == thread)) i++;
    if (i < 64) {
        tab[i].key = key, tab[i].lr = c->x[30], tab[i].thread = thread;
        tab[i].n++;
    }
    const int64_t now = hos_now_ns();
    if (now - last > 5000000000LL) {
        last = now;
        for (int k = 0; k < 64 && tab[k].key; k++)
            hos_log("who: %s's event %#llx signaled by %s (lr %#llx) %lld times", who_thread,
                    (unsigned long long)tab[k].key, tab[k].thread, (unsigned long long)tab[k].lr, (long long)tab[k].n);
        memset(tab, 0, sizeof tab);
    }
    ReleaseSRWLockExclusive(&lk);
}
HLE(_ZN2nn2os16SignalLightEventEPNS0_14LightEventTypeE) {
    who_note_signal(c, ARG(0));
    Obj *e = obj(ARG(0), K_EVENT);
    long_note_signal(e, c);
    event_signal(e);
}
HLE(_ZN2nn2os15ClearLightEventEPNS0_14LightEventTypeE) { event_clear(obj(ARG(0), K_EVENT)); }
/* HOS_PROFILE_GATE=<thread name part>:<lr hex> (diagnostic, with HOS_PROFILE): the profiler samples only while that
   thread waits on a light event from that caller (hos_prof.c): what the other threads run while it waits, the frame's
   critical path when it is the one the frame waits for */
volatile long hos_prof_gate;
static int prof_gate_match(Ctx *c) {
    static int on = -1;
    static char thread[64];
    static uint64_t lr;
    if (on < 0) {
        const char *e = getenv("HOS_PROFILE_GATE"), *colon = e ? strchr(e, ':') : NULL;
        on = colon && colon - e < (long)sizeof thread;
        if (on) {
            memcpy(thread, e, (size_t)(colon - e));
            thread[colon - e] = 0;
            lr = strtoull(colon + 1, NULL, 16);
        }
    }
    return on && c->x[30] == lr && strstr(hos_thread_name(hos_self()), thread) != NULL;
}
HLE(_ZN2nn2os14WaitLightEventEPNS0_14LightEventTypeE) {
    who_note_wait(c, ARG(0));
    const int gate = prof_gate_match(c);
    if (gate) __atomic_add_fetch(&hos_prof_gate, 1, __ATOMIC_SEQ_CST);
    logged_wait(c, obj(ARG(0), K_EVENT), 0, 0, "light");
    if (gate) __atomic_sub_fetch(&hos_prof_gate, 1, __ATOMIC_SEQ_CST);
}
HLE(_ZN2nn2os19TimedWaitLightEventEPNS0_14LightEventTypeENS_8TimeSpanE) {
    RET(event_wait(obj(ARG(0), K_EVENT), (int64_t)ARG(1) > 0 ? (int64_t)ARG(1) : 1, (int64_t)ARG(1) <= 0));
}

/* System events are created by other HLE APIs (vsync, audio device changes ...) with hos_system_event_init. */
void hos_system_event_init(uint64_t key, int autoclear) { event_init(key, 0, autoclear); }
void hos_system_event_signal(uint64_t key) { event_signal(obj(key, K_EVENT)); }
HLE(_ZN2nn2os18DestroySystemEventEPNS0_15SystemEventTypeE) { drop(ARG(0)); }
HLE(_ZN2nn2os16ClearSystemEventEPNS0_15SystemEventTypeE) { event_clear(obj(ARG(0), K_EVENT)); }
HLE(_ZN2nn2os15WaitSystemEventEPNS0_15SystemEventTypeE) { logged_wait(c, obj(ARG(0), K_EVENT), 0, 0, "system"); }
HLE(_ZN2nn2os18TryWaitSystemEventEPNS0_15SystemEventTypeE) { RET(event_wait(obj(ARG(0), K_EVENT), 0, 1)); }

/* ---- timer events ------------------------------------------------------------------------------------------ */
HLE(_ZN2nn2os20InitializeTimerEventEPNS0_14TimerEventTypeENS0_14EventClearModeE) {
    Obj *t = fresh(ARG(0), K_TIMER);
    t->autoclear = (int)ARG(1) == 1;
}
HLE(_ZN2nn2os18FinalizeTimerEventEPNS0_14TimerEventTypeE) { drop(ARG(0)); }
/* StartPeriodicTimerEvent(TimerEventType*, TimeSpan first, TimeSpan interval) */
HLE(_ZN2nn2os23StartPeriodicTimerEventEPNS0_14TimerEventTypeENS_8TimeSpanES3_) {
    Obj *t = obj(ARG(0), K_TIMER);
    AcquireSRWLockExclusive(&t->lk);
    t->due_ns = hos_now_ns() + (int64_t)ARG(1);
    t->period_ns = (int64_t)ARG(2);
    t->signaled = 0;
    if (mw_targeted_on()) mw_notify_locked(t, -1);   /* (a WaitAny on it takes its new due time) */
    ReleaseSRWLockExclusive(&t->lk);
    WakeAllConditionVariable(&t->cv);   /* (a first wait that beat this start sleeps on the cv) */
    poke_multiwait();
}
HLE(_ZN2nn2os14WaitTimerEventEPNS0_14TimerEventTypeE) {
    Obj *t = obj(ARG(0), K_TIMER);
    hos_thread_set_wait(hos_self(), "WaitTimerEvent", ARG(0));
    AcquireSRWLockExclusive(&t->lk);
    while (!t->due_ns) hos_cv_sleep(&t->cv, &t->lk, INFINITE);   /* (the rumble thread can wait before the start, a pad connected at boot) */
    int64_t due = t->due_ns;
    ReleaseSRWLockExclusive(&t->lk);
    /* (chrispository, PR 55: a first wait before the start blocks until it, as on Horizon) */
    hos_sleep_ns(due - hos_now_ns());
    hos_thread_clear_wait(hos_self());
    AcquireSRWLockExclusive(&t->lk);
    if (t->period_ns > 0) {
        int64_t now = hos_now_ns();
        while (t->due_ns <= now) t->due_ns += t->period_ns;   /* skip missed periods, as a hardware timer would */
    }
    ReleaseSRWLockExclusive(&t->lk);
}

/* ---- semaphores (normal and light) ------------------------------------------------------------------------ */
/* HOS_SEM_EVENT_FAST=1 (off): an uncontended Acquire takes the count with one compare-and-swap, and Release adds
   its counts atomically. The object lock and its wake are still used when a thread is asleep on the semaphore, so
   a release cannot miss a waiter; with HOS_WAITANY_TARGETED=1 also when a WaitAny is linked to it (wl_first). The count
   is atomic in both modes. */
static int sem_event_fast = -1;
static int sem_event_fast_on(void) {
    int on = __atomic_load_n(&sem_event_fast, __ATOMIC_RELAXED);
    if (__builtin_expect(on < 0, 0)) {
        const char *v = getenv("HOS_SEM_EVENT_FAST");
        int want = v && *v && strcmp(v, "0") != 0, was = -1;
        if (__atomic_compare_exchange_n(&sem_event_fast, &was, want, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED) && want)
            hos_log("sync: uncontended semaphores take/release with one atomic (HOS_SEM_EVENT_FAST=1)");
        on = __atomic_load_n(&sem_event_fast, __ATOMIC_RELAXED);
    }
    return on;
}
static int sem_take(int *p) {
    int c = __atomic_load_n(p, __ATOMIC_SEQ_CST);
    while (c > 0) {
        if (__atomic_compare_exchange_n(p, &c, c - 1, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) return 1;
    }
    return 0;
}
static void sem_add(int *p, int max, int n) {
    int c = __atomic_load_n(p, __ATOMIC_SEQ_CST);
    for (;;) {
        int want = c + n;
        if (max && want > max) want = max;
        if (__atomic_compare_exchange_n(p, &c, want, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) return;
    }
}
static void sema_init(uint64_t key, int initial, int max) {
    Obj *s = fresh(key, K_SEMA);
    __atomic_store_n(&s->sem, initial, __ATOMIC_RELAXED);
    s->sem_max = max;
}
static void sema_acquire(Obj *s) {
    if (sem_event_fast_on()) {
        if (__atomic_load_n(&s->swait, __ATOMIC_RELAXED) == 0 && sem_take(&s->sem)) return;
        __atomic_add_fetch(&s->swait, 1, __ATOMIC_SEQ_CST);
    }
    const int found = spin_until_set(s, &s->sem);
    hos_thread_set_wait(hos_self(), "AcquireSemaphore", s->key);
    AcquireSRWLockExclusive(&s->lk);
    int slept = 0;
    while (!sem_take(&s->sem)) hos_cv_sleep(&s->cv, &s->lk, INFINITE), slept = 1;
    if (slept && hos_ws_on()) hos_ws_wake("AcquireSemaphore", hos_now_ns() - s->sig_ns);
    ReleaseSRWLockExclusive(&s->lk);
    if (found && slept) spin_lost(s);
    hos_thread_clear_wait(hos_self());
    if (sem_event_fast_on()) __atomic_sub_fetch(&s->swait, 1, __ATOMIC_RELAXED);
}
static void sema_release(Obj *s, int n) {
    /* count first, then swait and wl_first (all seq_cst): either we see the sleeper / the linked holder or it sees the
       count (sema_acquire, wl_link) */
    const int fast = sem_event_fast_on();
    if (fast) {
        sem_add(&s->sem, s->sem_max, n);
        if (__atomic_load_n(&s->swait, __ATOMIC_SEQ_CST) == 0 &&
            (!mw_targeted_on() || !__atomic_load_n(&s->wl_first, __ATOMIC_SEQ_CST))) {
            if (n > 0) poke_multiwait();
            return;
        }
    }
    AcquireSRWLockExclusive(&s->lk);
    if (!fast) sem_add(&s->sem, s->sem_max, n);
    if (hos_ws_on()) s->sig_ns = hos_now_ns();
    if (n > 0 && mw_targeted_on()) mw_notify_locked(s, -1);   /* (Horizon: after every count added) */
    ReleaseSRWLockExclusive(&s->lk);
    if (hos_parallel_on() && n > 0)   /* (HOS_PARALLEL: n sleepers, the ones that can take a count) */
        for (int i = 0; i < n && i < 64; i++) WakeConditionVariable(&s->cv);
    else
        WakeAllConditionVariable(&s->cv);
    poke_multiwait();
}
HLE(_ZN2nn2os19InitializeSemaphoreEPNS0_13SemaphoreTypeEii) { sema_init(ARG(0), (int)ARG(1), (int)ARG(2)); }
HLE(_ZN2nn2os17FinalizeSemaphoreEPNS0_13SemaphoreTypeE) { drop(ARG(0)); }
HLE(_ZN2nn2os16AcquireSemaphoreEPNS0_13SemaphoreTypeE) {
    sema_acquire(obj(ARG(0), K_SEMA));
}
HLE(_ZN2nn2os16ReleaseSemaphoreEPNS0_13SemaphoreTypeEi) {
    sema_release(obj(ARG(0), K_SEMA), (int)ARG(1));
}
HLE(_ZN2nn2os24InitializeLightSemaphoreEPNS0_18LightSemaphoreTypeEii) { sema_init(ARG(0), (int)ARG(1), (int)ARG(2)); }
HLE(_ZN2nn2os22FinalizeLightSemaphoreEPNS0_18LightSemaphoreTypeE) { drop(ARG(0)); }
HLE(_ZN2nn2os21AcquireLightSemaphoreEPNS0_18LightSemaphoreTypeE) {
    sema_acquire(obj(ARG(0), K_SEMA));
}
HLE(_ZN2nn2os21ReleaseLightSemaphoreEPNS0_18LightSemaphoreTypeE) {
    sema_release(obj(ARG(0), K_SEMA), 1);
}
/* (afterglow) the count overload, which OoT imports: left to the guest SDK it would bypass the host's state */
HLE(_ZN2nn2os21ReleaseLightSemaphoreEPNS0_18LightSemaphoreTypeEi) { sema_release(obj(ARG(0), K_SEMA), (int)ARG(1)); }

/* (afterglow) HOS_SEMA_TIMED (default 1; 0: off): TimedAcquireSemaphore and GetCurrentSemaphoreCount answer on the host's semaphore.
   Neither has an HLE: their lifted SDK bodies wait on / read the guest SemaphoreType, which the HLE'd Initialize never
   fills and the HLE'd Release never signals. Off, a release never wakes a timed waiter: it sleeps to its timeout, then
   sem_timedwait's caller takes the count with TryAcquire (HLE). Wwise's job workers (moodycamel LightweightSemaphore:
   sem_timedwait 33 ms) lose every wake-up that way, and AK::EventManager waits for them inside its perform while it
   holds the sound engine's lock (g_csMain), which the bank loader needs (THREADS.md 18). Callers in the sdk: sem_timedwait,
   nnosTimedAcquireSemaphore, nlib's semaphore_trywait_for; sem_getvalue for the count. Address hooks in
   scripts/hooks/speed.txt (BEFORE: off = the lifted body, as before). tests/win/sema_timed.cmd. */
static int sema_timed = -1;
static int sema_timed_on(void) {
    int on = __atomic_load_n(&sema_timed, __ATOMIC_RELAXED);
    if (__builtin_expect(on < 0, 0)) {
        const char *v = getenv("HOS_SEMA_TIMED");
        int want = v ? strcmp(v, "1") == 0 : 1, was = -1;
        if (__atomic_compare_exchange_n(&sema_timed, &was, want, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED))
            hos_log(want ? "sync: TimedAcquireSemaphore and GetCurrentSemaphoreCount answer on the host (HOS_SEMA_TIMED=1)"
                         : "sync: TimedAcquireSemaphore runs the SDK's body, which a ReleaseSemaphore does not wake "
                           "(HOS_SEMA_TIMED=1 answers it on the host)");
        on = want;
    }
    return on;
}
static int sema_timed_acquire(Obj *s, int64_t timeout_ns) {
    if ((!sem_event_fast_on() || __atomic_load_n(&s->swait, __ATOMIC_RELAXED) == 0) && sem_take(&s->sem)) return 1;
    const int wait = timeout_ns > 0;
    const int64_t deadline = wait ? hos_now_ns() + timeout_ns : 0;
    const int found = wait ? spin_until_set(s, &s->sem) : 0;
    if (wait) hos_thread_set_wait(hos_self(), "TimedAcquireSemaphore", s->key);
    if (wait && sem_event_fast_on()) __atomic_add_fetch(&s->swait, 1, __ATOMIC_SEQ_CST);
    AcquireSRWLockExclusive(&s->lk);
    int slept = 0, ok = sem_take(&s->sem);
    while (!ok && wait && wait_until(s, deadline)) slept = 1, ok = sem_take(&s->sem);
    if (ok && slept && hos_ws_on()) hos_ws_wake("TimedAcquireSemaphore", hos_now_ns() - s->sig_ns);
    ReleaseSRWLockExclusive(&s->lk);
    if (found && slept) spin_lost(s);
    if (wait) hos_thread_clear_wait(hos_self());
    if (wait && sem_event_fast_on()) __atomic_sub_fetch(&s->swait, 1, __ATOMIC_RELAXED);
    return ok;
}
/* TimedAcquireSemaphore(SemaphoreType*, TimeSpan): bool */
int hos_sema_timed_acquire(Ctx *A64_NOESC c) {
    if (!sema_timed_on()) return 0;
    c->x[0] = (uint64_t)sema_timed_acquire(obj(c->x[0], K_SEMA), (int64_t)c->x[1]);
    return 1;
}
/* GetCurrentSemaphoreCount(const SemaphoreType*): int */
int hos_sema_count(Ctx *A64_NOESC c) {
    if (!sema_timed_on()) return 0;
    Obj *s = obj(c->x[0], K_SEMA);
    c->x[0] = (uint32_t)__atomic_load_n(&s->sem, __ATOMIC_RELAXED);   /* (w0: zero-extended) */
    return 1;
}

/* ---- message queues (normal and light): the guest's buffer size is the capacity ------------------------------ */
static void queue_init(uint64_t key, int capacity) {
    Obj *q = fresh(key, K_QUEUE);
    q->qcap = capacity > 0 ? capacity : 1;
    q->q = (uint64_t *)calloc(q->qcap, 8);
}
/* (afterglow) HOS_QUEUE_TRACE=1: the first 400 puts (thread, queue, value) */
static void queue_trace(Obj *q, uint64_t v, const char *what) {
    static int on = -1;
    static volatile LONG n;
    if (on < 0) on = getenv("HOS_QUEUE_TRACE") != NULL;
    if (on && InterlockedIncrement(&n) <= 400)
        hos_log("queue: %s %s %#llx value %#llx (len %d)", hos_thread_name(hos_self()), what, (unsigned long long)q->key,
                (unsigned long long)v, q->qlen);
}
/* mode: 0 send (back), 1 jam (front). try: do not block. Returns 1 if done. */
static int queue_put(Obj *q, uint64_t v, int jam, int try_only) {
    queue_trace(q, v, jam ? "jam" : "send");
    hos_thread_set_wait(hos_self(), "SendMessageQueue", q->key);
    AcquireSRWLockExclusive(&q->lk);
    while (q->qlen == q->qcap) {
        if (try_only) { ReleaseSRWLockExclusive(&q->lk); hos_thread_clear_wait(hos_self()); return 0; }
        hos_cv_sleep(&q->cv, &q->lk, INFINITE);
    }
    if (jam) {
        q->qhead = (q->qhead + q->qcap - 1) % q->qcap;
        q->q[q->qhead] = v;
    } else {
        q->q[(q->qhead + q->qlen) % q->qcap] = v;
    }
    q->qlen++;
    if (wake_lat_on() || hos_ws_on()) q->sig_ns = hos_now_ns();
    if (mw_targeted_on()) mw_notify_locked(q, H_QUEUE_NOT_EMPTY);
    ReleaseSRWLockExclusive(&q->lk);
    hos_thread_clear_wait(hos_self());
    WakeAllConditionVariable(&q->cv);
    poke_multiwait();
    return 1;
}
/* take: remove it; timeout_ns: < 0 forever, 0 try, > 0 timed. Returns 1 if a value was read. */
static int queue_get(Obj *q, uint64_t *out, int take, int64_t timeout_ns) {
    int64_t deadline = timeout_ns > 0 ? hos_now_ns() + timeout_ns : 0;
    const int was_set = q->qlen > 0;
    if (timeout_ns != 0) spin_until_set(q, &q->qlen);
    int slept = 0;
    if (timeout_ns != 0 && !q->qlen) hos_thread_set_wait(hos_self(), "ReceiveMessageQueue", q->key);
    AcquireSRWLockExclusive(&q->lk);
    const int spun = !was_set && q->qlen;
    while (!q->qlen) {
        if (timeout_ns == 0 || (timeout_ns > 0 && !wait_until(q, deadline))) {
            ReleaseSRWLockExclusive(&q->lk);
            if (timeout_ns != 0) hos_thread_clear_wait(hos_self());
            return 0;
        }
        if (timeout_ns < 0) hos_cv_sleep(&q->cv, &q->lk, INFINITE);
        slept = 1;
    }
    if (timeout_ns != 0) hos_thread_clear_wait(hos_self());
    if (timeout_ns != 0 && wake_lat_on()) wake_lat_note(slept ? 2 : spun ? 1 : 0, slept ? hos_now_ns() - q->sig_ns : 0);
    if (slept && hos_ws_on()) hos_ws_wake("ReceiveMessageQueue", hos_now_ns() - q->sig_ns);
    *out = q->q[q->qhead];
    if (take) {
        q->qhead = (q->qhead + 1) % q->qcap;
        q->qlen--;
        if (mw_targeted_on()) mw_notify_locked(q, H_QUEUE_NOT_FULL);
    }
    ReleaseSRWLockExclusive(&q->lk);
    if (take) {
        WakeAllConditionVariable(&q->cv);
        poke_multiwait();
    }
    return 1;
}

HLE(_ZN2nn2os22InitializeMessageQueueEPNS0_16MessageQueueTypeEPmm) { queue_init(ARG(0), (int)ARG(2)); }
HLE(_ZN2nn2os20FinalizeMessageQueueEPNS0_16MessageQueueTypeE) { drop(ARG(0)); }
HLE(_ZN2nn2os16SendMessageQueueEPNS0_16MessageQueueTypeEm) { queue_put(obj(ARG(0), K_QUEUE), ARG(1), 0, 0); }
HLE(_ZN2nn2os19ReceiveMessageQueueEPmPNS0_16MessageQueueTypeE) {
    uint64_t v;
    queue_get(obj(ARG(1), K_QUEUE), &v, 1, -1);
    G64(ARG(0)) = v;
}

HLE(_ZN2nn2os27InitializeLightMessageQueueEPNS0_21LightMessageQueueTypeEPmm) { queue_init(ARG(0), (int)ARG(2)); }
HLE(_ZN2nn2os25FinalizeLightMessageQueueEPNS0_21LightMessageQueueTypeE) { drop(ARG(0)); }
HLE(_ZN2nn2os21SendLightMessageQueueEPNS0_21LightMessageQueueTypeEm) { queue_put(obj(ARG(0), K_QUEUE), ARG(1), 0, 0); }
HLE(_ZN2nn2os24TrySendLightMessageQueueEPNS0_21LightMessageQueueTypeEm) { RET(queue_put(obj(ARG(0), K_QUEUE), ARG(1), 0, 1)); }
HLE(_ZN2nn2os20JamLightMessageQueueEPNS0_21LightMessageQueueTypeEm) { queue_put(obj(ARG(0), K_QUEUE), ARG(1), 1, 0); }
HLE(_ZN2nn2os23TryJamLightMessageQueueEPNS0_21LightMessageQueueTypeEm) { RET(queue_put(obj(ARG(0), K_QUEUE), ARG(1), 1, 1)); }
HLE(_ZN2nn2os24ReceiveLightMessageQueueEPmPNS0_21LightMessageQueueTypeE) {
    uint64_t v;
    queue_get(obj(ARG(1), K_QUEUE), &v, 1, -1);
    G64(ARG(0)) = v;
}
HLE(_ZN2nn2os27TryReceiveLightMessageQueueEPmPNS0_21LightMessageQueueTypeE) {
    uint64_t v;
    int ok = queue_get(obj(ARG(1), K_QUEUE), &v, 1, 0);
    if (ok) G64(ARG(0)) = v;
    RET(ok);
}
HLE(_ZN2nn2os24TryPeekLightMessageQueueEPmPKNS0_21LightMessageQueueTypeE) {
    uint64_t v;
    int ok = queue_get(obj(ARG(1), K_QUEUE), &v, 0, 0);
    if (ok) G64(ARG(0)) = v;
    RET(ok);
}
HLE(_ZN2nn2os26TimedPeekLightMessageQueueEPmPKNS0_21LightMessageQueueTypeENS_8TimeSpanE) {
    uint64_t v;
    int64_t t = (int64_t)ARG(2);
    int ok = queue_get(obj(ARG(1), K_QUEUE), &v, 0, t > 0 ? t : 0);
    if (ok) G64(ARG(0)) = v;
    RET(ok);
}

/* ---- reader/writer locks: the write owner may also take read locks and relock for write --------------------- */
static void rw_read(Obj *l) {
    HosThread *self = hos_self();
    hos_thread_set_wait(self, "AcquireReadLock", l->key);
    AcquireSRWLockExclusive(&l->lk);
    while (l->owner && l->owner != self) {
        l->reserved++;
        hos_cv_sleep(&l->cv, &l->lk, INFINITE);
        l->reserved--;
    }
    l->readers++;
    ReleaseSRWLockExclusive(&l->lk);
    hos_thread_clear_wait(self);
}
static int rw_try_read(Obj *l) {
    HosThread *self = hos_self();
    AcquireSRWLockExclusive(&l->lk);
    int ok = !l->owner || l->owner == self;
    if (ok) l->readers++;
    ReleaseSRWLockExclusive(&l->lk);
    return ok;
}
static void rw_unread(Obj *l) {
    AcquireSRWLockExclusive(&l->lk);
    if (l->readers > 0) l->readers--;
    int wake = (l->readers == 0 && l->reserved > 0);
    ReleaseSRWLockExclusive(&l->lk);
    if (wake) WakeAllConditionVariable(&l->cv);
}
static int rw_write(Obj *l, int try_only) {
    HosThread *self = hos_self();
    if (!try_only) hos_thread_set_wait(self, "AcquireWriteLock", l->key);
    AcquireSRWLockExclusive(&l->lk);
    if (l->owner == self) { l->count++; ReleaseSRWLockExclusive(&l->lk); if (!try_only) hos_thread_clear_wait(self); return 1; }
    while (l->owner || l->readers) {
        if (try_only) { ReleaseSRWLockExclusive(&l->lk); return 0; }
        l->reserved++;
        hos_cv_sleep(&l->cv, &l->lk, INFINITE);
        l->reserved--;
    }
    l->owner = self;
    l->count = 1;
    ReleaseSRWLockExclusive(&l->lk);
    if (!try_only) hos_thread_clear_wait(self);
    return 1;
}
static void rw_unwrite(Obj *l) {
    AcquireSRWLockExclusive(&l->lk);
    if (l->owner == hos_self() && --l->count == 0) l->owner = NULL;
    int wake = (l->reserved > 0);
    ReleaseSRWLockExclusive(&l->lk);
    if (wake) WakeAllConditionVariable(&l->cv);
}
/* (afterglow) HOS_RWLOCK_FAST=1: Horizon's own rule (default off: the code above, whose readers pass a waiting writer).
   MainThread makes 193k-259k of these calls a second in menus (THREADS.md 20); each took the object's lock exclusively,
   so readers on two threads queued on each other. This keeps the state in one word, rw: readers (bits 0-19), writers
   waiting (20-39), write-locked (bit 40). A read lock or unlock that no writer holds or waits for is one compare-and-swap
   on it: no object lock, no wait marker; only a thread that must sleep takes the lock (and sets the marker).
   The rule, from the sdk's detail::ReaderWriterLockImplByHorizon (AcquireReadLock 0x8a2321a0, TryAcquireReadLock
   0x8a2323c0, ReleaseReadLock 0x8a2325e0, AcquireWriteLock 0x8a232780, TryAcquireWriteLock 0x8a232920,
   ReleaseWriteLock 0x8a2329a0; the HLEs replace the public nn::os calls 0x8a227710-0x8a2277c0, which call those):
   - a reader enters only while no writer holds the lock or waits for it (writer preference); else it sleeps until
     none does (Horizon: its readers' condition variable, until the writer-waiting count is 0). TryAcquireReadLock fails
     in the same case.
   - a writer enters when there are no readers and no writer; else it counts itself as waiting and sleeps. The last
     reader out wakes one waiting writer; a writer's release wakes one waiting writer if any wait, else all readers.
   - the owner relocks for write (count) and takes read locks of its own (a count beside the readers, Horizon's +12);
     the lock is released when both counts are 0 (a Write, Read, ReleaseWrite stays write-locked until ReleaseRead).
   - TryAcquireWriteLock succeeds with no readers and no writer, even when writers wait (Horizon checks only those).
   Horizon also lets a new writer in before a waiting one in the moment between its wake and its run; here the same. Its
   writers queue on a kernel lock by thread priority; here on a host condition variable (about first come, first served).
   IsWriteLockHeldByCurrentThread: the owner with a write count (its body is hooked away, not read here; Atmosphere's
   open copy checks both). tests/win/rwlock_fast.cmd. */
#define RW_READ 1ULL
#define RW_READERS 0xfffffULL
#define RW_WWAIT (1ULL << 20)
#define RW_WWAITERS (0xfffffULL << 20)
#define RW_WLOCKED (1ULL << 40)
static int rw_fast = -1;
static int rw_fast_on(void) {
    int on = __atomic_load_n(&rw_fast, __ATOMIC_RELAXED);
    if (__builtin_expect(on < 0, 0)) {
        const char *v = getenv("HOS_RWLOCK_FAST");
        int want = v && *v && strcmp(v, "0") != 0, was = -1;
        if (__atomic_compare_exchange_n(&rw_fast, &was, want, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED) && want)
            hos_log("sync: reader/writer locks by Horizon's rule, reads without the object lock (HOS_RWLOCK_FAST=1)");
        on = want;
    }
    return on;
}
/* only the owner sets owner to itself or clears it, so the test is exact for the calling thread */
static int rw_mine(Obj *l, HosThread *self) { return self && __atomic_load_n(&l->owner, __ATOMIC_RELAXED) == self; }
static int rwf_try_read(Obj *l) {
    if (rw_mine(l, hos_self())) return l->rw_orc++, 1;
    uint64_t w = __atomic_load_n(&l->rw, __ATOMIC_RELAXED);
    while (!(w & (RW_WWAITERS | RW_WLOCKED)))
        if (__atomic_compare_exchange_n(&l->rw, &w, w + RW_READ, 1, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) return 1;
    return 0;
}
static void rwf_read(Obj *l) {
    if (rwf_try_read(l)) return;
    HosThread *self = hos_self();
    hos_thread_set_wait(self, "AcquireReadLock", l->key);
    AcquireSRWLockExclusive(&l->lk);   /* (writers change the waiting count and the write bit under it) */
    l->rw_rwait++;
    for (uint64_t w = __atomic_load_n(&l->rw, __ATOMIC_RELAXED);;) {
        if (!(w & (RW_WWAITERS | RW_WLOCKED))) {
            if (__atomic_compare_exchange_n(&l->rw, &w, w + RW_READ, 1, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) break;
            continue;
        }
        hos_cv_sleep(&l->cv, &l->lk, INFINITE);
        w = __atomic_load_n(&l->rw, __ATOMIC_RELAXED);
    }
    l->rw_rwait--;
    ReleaseSRWLockExclusive(&l->lk);
    hos_thread_clear_wait(self);
}
/* the write lock's end: no owner, the bit cleared; one writer woken if any wait, else every reader */
static void rwf_release(Obj *l) {
    AcquireSRWLockExclusive(&l->lk);
    __atomic_store_n(&l->owner, NULL, __ATOMIC_RELAXED);
    const uint64_t w = __atomic_fetch_and(&l->rw, ~RW_WLOCKED, __ATOMIC_RELEASE);
    const int writer = (w & RW_WWAITERS) != 0, readers = !writer && l->rw_rwait > 0;
    ReleaseSRWLockExclusive(&l->lk);
    if (writer) WakeConditionVariable(&l->rw_wcv);
    else if (readers) WakeAllConditionVariable(&l->cv);
}
static void rwf_unread(Obj *l) {
    if (rw_mine(l, hos_self())) {
        if (l->rw_orc > 0 && --l->rw_orc == 0 && l->rw_wcount == 0) rwf_release(l);
        return;
    }
    uint64_t w = __atomic_load_n(&l->rw, __ATOMIC_RELAXED);
    do {
        if (!(w & RW_READERS)) return;   /* (no read lock held: a game bug; ignored, as before) */
    } while (!__atomic_compare_exchange_n(&l->rw, &w, w - RW_READ, 1, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED));
    if ((w & RW_READERS) == 1 && (w & RW_WWAITERS)) {   /* the last reader out while a writer waits: wake one */
        AcquireSRWLockExclusive(&l->lk);   /* (the writer looks under the lock: now it sleeps, or it saw no readers) */
        ReleaseSRWLockExclusive(&l->lk);
        WakeConditionVariable(&l->rw_wcv);
    }
}
static int rwf_write(Obj *l, int try_only) {
    HosThread *self = hos_self();
    if (rw_mine(l, self)) return l->rw_wcount++, 1;
    uint64_t w = 0;
    if (!__atomic_compare_exchange_n(&l->rw, &w, RW_WLOCKED, 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
        if (try_only) {
            while (!(w & (RW_READERS | RW_WLOCKED)))   /* (Horizon: no readers, no writer; writers waiting or not) */
                if (__atomic_compare_exchange_n(&l->rw, &w, w | RW_WLOCKED, 1, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
                    goto got;
            return 0;
        }
        hos_thread_set_wait(self, "AcquireWriteLock", l->key);
        AcquireSRWLockExclusive(&l->lk);
        int counted = 0;
        for (w = __atomic_load_n(&l->rw, __ATOMIC_RELAXED);;) {
            if (!(w & (RW_READERS | RW_WLOCKED))) {
                if (__atomic_compare_exchange_n(&l->rw, &w, (w - (counted ? RW_WWAIT : 0)) | RW_WLOCKED, 1,
                                                __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
                    break;
            } else if (!counted) {   /* (from now on no new reader enters) */
                if (__atomic_compare_exchange_n(&l->rw, &w, w + RW_WWAIT, 1, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
                    counted = 1, w += RW_WWAIT;
            } else {
                hos_cv_sleep(&l->rw_wcv, &l->lk, INFINITE);
                w = __atomic_load_n(&l->rw, __ATOMIC_RELAXED);
            }
        }
        ReleaseSRWLockExclusive(&l->lk);
        hos_thread_clear_wait(self);
    }
got:
    l->rw_wcount = 1;
    __atomic_store_n(&l->owner, self, __ATOMIC_RELAXED);
    return 1;
}
static void rwf_unwrite(Obj *l) {
    if (!rw_mine(l, hos_self()) || l->rw_wcount <= 0) return;   /* (not the writer: Horizon asserts; ignored, as before) */
    if (--l->rw_wcount == 0 && l->rw_orc == 0) rwf_release(l);
}

/* ---- HOS_RWLOCK_WORD=1: Horizon's ReaderWriterLockType in the guest's own structure --------------------------
   The lock count is the guest's aligned 64-bit word: the low 32 bits are its critical-section handle word, the
   high 32 the bitpacked counter (readers 0-14, write-locked 15, read waiters 16-23, writer waiters 24-31).  The
   owner is the guest ThreadType pointer at +24 and write_lock_count the u32 at +8.  An uncontended read lock or its
   release is one CAS on that word; only contention creates the host object and sleeps on its condition variables. */
#define RWW_WLOCKED       ((uint64_t)1u << 47)
#define RWW_READER        ((uint64_t)1u << 32)
#define RWW_RWAIT_ONE     ((uint64_t)1u << 48)
#define RWW_WWAIT_ONE     ((uint64_t)1u << 56)
static int rw_word = -1;
static int rw_word_on(void) {
    int on = __atomic_load_n(&rw_word, __ATOMIC_RELAXED);
    if (__builtin_expect(on < 0, 0)) {
        const char *v = getenv("HOS_RWLOCK_WORD");
        const int want = v && *v && strcmp(v, "0") != 0, verify = v && strcmp(v, "verify") == 0;
        int was = -1;
        if (__atomic_compare_exchange_n(&rw_word, &was, want, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED) && want) {
            hos_log("sync: reader/writer locks in the guest's own word (HOS_RWLOCK_WORD=%s)", verify ? "verify" : "1");
        }
        on = __atomic_load_n(&rw_word, __ATOMIC_RELAXED);
    }
    return on;
}
static int rww_use(uint64_t a) { return rw_word_on() && !(a & 7); }
static uint64_t rww_load(uint64_t a) { return __atomic_load_n((uint64_t *)GP(a), __ATOMIC_ACQUIRE); }
static int rww_cas(uint64_t a, uint64_t *exp, uint64_t val, int mo) {
    return __atomic_compare_exchange_n((uint64_t *)GP(a), exp, val, 0, mo, __ATOMIC_RELAXED);
}
static uint64_t rww_owner(uint64_t a) { return __atomic_load_n((uint64_t *)GP(a + 24), __ATOMIC_ACQUIRE); }
static void rww_set_owner(uint64_t a, uint64_t tt) { __atomic_store_n((uint64_t *)GP(a + 24), tt, __ATOMIC_RELEASE); }
static uint32_t rww_hi(uint64_t lc) { return (uint32_t)(lc >> 32); }
static uint32_t rww_wcount(uint64_t a) { return __atomic_load_n((uint32_t *)GP(a + 8), __ATOMIC_RELAXED); }
static void rww_set_wcount(uint64_t a, uint32_t v) { __atomic_store_n((uint32_t *)GP(a + 8), v, __ATOMIC_RELAXED); }
static void rww_check(uint64_t a) { (void)a; }
static void rww_init(uint64_t a) {
    drop(a);
    memset(GP(a), 0, 0x30);
    G8(a + 16) = 1;
}
static void rww_finalize(uint64_t a) {
    drop(a);
    memset(GP(a), 0, 0x30);
}
static Obj *rww_host(uint64_t a) { return obj(a, K_RWLOCK); }
/* (the count first: not write-locked, the caller is not the writer and its thread and the owner need no look) */
static int rww_try_read(Ctx *c, uint64_t a) {
    uint64_t lc = rww_load(a);
    for (;;) {
        const uint32_t cnt = rww_hi(lc);
        if ((cnt & (0x8000u | 0xFF000000u)) && (!(cnt & 0x8000u) || rww_owner(a) != fm_tt(c))) return 0;
        if (rww_cas(a, &lc, lc + RWW_READER, __ATOMIC_ACQ_REL)) return 1;
    }
}
static void rww_read(Ctx *c, uint64_t a) {
    if (rww_try_read(c, a)) return;
    HosThread *self = hos_self();
    hos_thread_set_wait(self, "AcquireReadLock", a);
    Obj *l = rww_host(a);
    AcquireSRWLockExclusive(&l->lk);
    int counted = 0;
    uint64_t lc = rww_load(a);
    for (;;) {
        const uint32_t cnt = rww_hi(lc);
        if (!(cnt & (0x8000u | 0xFF000000u))) {
            uint64_t nv = lc + RWW_READER;
            if (counted) nv -= RWW_RWAIT_ONE;
            if (rww_cas(a, &lc, nv, __ATOMIC_ACQ_REL)) break;
            continue;
        }
        if (!counted) {
            if (rww_cas(a, &lc, lc + RWW_RWAIT_ONE, __ATOMIC_ACQ_REL)) counted = 1;
            continue;
        }
        hos_cv_sleep(&l->cv, &l->lk, INFINITE);
        lc = rww_load(a);
    }
    ReleaseSRWLockExclusive(&l->lk);
    hos_thread_clear_wait(self);
    rww_check(a);
}
/* No thread waits: one CAS. (A waiter counts itself in the word, under the host object's lock, before it sleeps: either
   the CAS fails on its count, or it comes after the CAS and finds the lock free.) */
static void rww_release_write(uint64_t a) {
    rww_set_owner(a, 0);
    uint64_t lc = rww_load(a);
    while (!(rww_hi(lc) & 0xFFFF0000u))
        if (rww_cas(a, &lc, lc & ~RWW_WLOCKED, __ATOMIC_SEQ_CST)) return;
    Obj *l = rww_host(a);
    AcquireSRWLockExclusive(&l->lk);
    for (;;) {
        lc = rww_load(a);
        if (rww_cas(a, &lc, lc & ~RWW_WLOCKED, __ATOMIC_RELEASE)) break;
    }
    const uint32_t cnt = rww_hi(lc);
    if (cnt & 0xFF000000u) WakeConditionVariable(&l->rw_wcv);
    else if (cnt & 0xFF0000u) WakeAllConditionVariable(&l->cv);
    ReleaseSRWLockExclusive(&l->lk);
}
static void rww_unread(Ctx *c, uint64_t a) {
    uint64_t lc = rww_load(a);
    uint32_t cnt = rww_hi(lc);
    if ((cnt & 0x8000u) && rww_owner(a) == fm_tt(c)) {   /* (write-locked: the reads are the writer's own) */
        for (;;) {
            lc = rww_load(a), cnt = rww_hi(lc);
            if (!(cnt & 0x7FFFu)) return;
            if (rww_cas(a, &lc, lc - RWW_READER, __ATOMIC_ACQ_REL)) break;
        }
        if ((cnt & 0x7FFFu) == 1 && rww_wcount(a) == 0) rww_release_write(a);
        return;
    }
    for (;;) {
        cnt = rww_hi(lc);   /* (a CAS that fails reads the word again) */
        if (!(cnt & 0x7FFFu)) return;
        if (rww_cas(a, &lc, lc - RWW_READER, __ATOMIC_ACQ_REL)) break;
    }
    if ((cnt & 0x7FFFu) == 1 && (cnt & 0xFF000000u)) {
        Obj *l = rww_host(a);
        AcquireSRWLockExclusive(&l->lk);
        ReleaseSRWLockExclusive(&l->lk);
        WakeConditionVariable(&l->rw_wcv);
    }
    rww_check(a);
}
static int rww_write(Ctx *c, uint64_t a, int try_only) {
    const uint64_t tt = fm_tt(c);
    if (rww_owner(a) == tt) { rww_set_wcount(a, rww_wcount(a) + 1); return 1; }
    uint64_t lc = rww_load(a);
    for (;;) {
        const uint32_t cnt = rww_hi(lc);
        if (!(cnt & 0x7FFFu) && !(cnt & 0x8000u)) {
            if (rww_cas(a, &lc, lc | RWW_WLOCKED, __ATOMIC_ACQ_REL)) {
                rww_set_owner(a, tt), rww_set_wcount(a, 1);
                return 1;
            }
            continue;
        }
        break;
    }
    if (try_only) return 0;
    HosThread *self = hos_self();
    hos_thread_set_wait(self, "AcquireWriteLock", a);
    Obj *l = rww_host(a);
    AcquireSRWLockExclusive(&l->lk);
    int counted = 0;
    for (;;) {
        const uint32_t cnt = rww_hi(lc);
        if (!(cnt & 0x7FFFu) && !(cnt & 0x8000u)) {
            uint64_t nv = lc | RWW_WLOCKED;
            if (counted) nv -= RWW_WWAIT_ONE;
            if (rww_cas(a, &lc, nv, __ATOMIC_ACQ_REL)) break;
            continue;
        }
        if (!counted) {
            if (rww_cas(a, &lc, lc + RWW_WWAIT_ONE, __ATOMIC_ACQ_REL)) counted = 1;
            continue;
        }
        hos_cv_sleep(&l->rw_wcv, &l->lk, INFINITE);
        lc = rww_load(a);
    }
    rww_set_owner(a, tt), rww_set_wcount(a, 1);
    ReleaseSRWLockExclusive(&l->lk);
    hos_thread_clear_wait(self);
    rww_check(a);
    return 1;
}
static void rww_unwrite(Ctx *c, uint64_t a) {
    const uint64_t tt = fm_tt(c);
    if (rww_owner(a) != tt) return;
    const uint32_t wc = rww_wcount(a);
    if (!wc) return;
    rww_set_wcount(a, wc - 1);
    if (wc == 1 && !(rww_hi(rww_load(a)) & 0x7FFFu)) rww_release_write(a);
    rww_check(a);
}
static int rww_held(Ctx *c, uint64_t a) { return rww_owner(a) == fm_tt(c) && rww_wcount(a) > 0; }

HLE(_ZN2nn2os26InitializeReaderWriterLockEPNS0_20ReaderWriterLockTypeE) {
    if (rww_use(ARG(0))) { rww_init(ARG(0)); return; }
    fresh(ARG(0), K_RWLOCK);
}
HLE(_ZN2nn2os24FinalizeReaderWriterLockEPNS0_20ReaderWriterLockTypeE) {
    if (rww_use(ARG(0))) { rww_finalize(ARG(0)); return; }
    drop(ARG(0));
}
HLE(_ZN2nn2os15AcquireReadLockEPNS0_20ReaderWriterLockTypeE) {
    HS0();
    if (rww_use(ARG(0))) rww_read(c, ARG(0));
    else {
        Obj *l = obj(ARG(0), K_RWLOCK);
        if (rw_fast_on()) rwf_read(l); else rw_read(l);
    }
    HSE(HSS_RD_ACQUIRE);
}
HLE(_ZN2nn2os18TryAcquireReadLockEPNS0_20ReaderWriterLockTypeE) {
    HS0();
    int ok;
    if (rww_use(ARG(0))) ok = rww_try_read(c, ARG(0));
    else {
        Obj *l = obj(ARG(0), K_RWLOCK);
        ok = rw_fast_on() ? rwf_try_read(l) : rw_try_read(l);
    }
    HS_RET(HSS_RD_TRY, ok);
}
HLE(_ZN2nn2os15ReleaseReadLockEPNS0_20ReaderWriterLockTypeE) {
    HS0();
    if (rww_use(ARG(0))) rww_unread(c, ARG(0));
    else {
        Obj *l = obj(ARG(0), K_RWLOCK);
        if (rw_fast_on()) rwf_unread(l); else rw_unread(l);
    }
    HSE(HSS_RD_RELEASE);
}
HLE(_ZN2nn2os16AcquireWriteLockEPNS0_20ReaderWriterLockTypeE) {
    HS0();
    if (rww_use(ARG(0))) rww_write(c, ARG(0), 0);
    else {
        Obj *l = obj(ARG(0), K_RWLOCK);
        if (rw_fast_on()) rwf_write(l, 0); else rw_write(l, 0);
    }
    HSE(HSS_WR_ACQUIRE);
}
HLE(_ZN2nn2os19TryAcquireWriteLockEPNS0_20ReaderWriterLockTypeE) {
    HS0();
    int ok;
    if (rww_use(ARG(0))) ok = rww_write(c, ARG(0), 1);
    else {
        Obj *l = obj(ARG(0), K_RWLOCK);
        ok = rw_fast_on() ? rwf_write(l, 1) : rw_write(l, 1);
    }
    HS_RET(HSS_WR_TRY, ok);
}
HLE(_ZN2nn2os16ReleaseWriteLockEPNS0_20ReaderWriterLockTypeE) {
    HS0();
    if (rww_use(ARG(0))) rww_unwrite(c, ARG(0));
    else {
        Obj *l = obj(ARG(0), K_RWLOCK);
        if (rw_fast_on()) rwf_unwrite(l); else rw_unwrite(l);
    }
    HSE(HSS_WR_RELEASE);
}
HLE(_ZN2nn2os30IsWriteLockHeldByCurrentThreadEPKNS0_20ReaderWriterLockTypeE) {
    if (rww_use(ARG(0))) { RET(rww_held(c, ARG(0))); return; }
    Obj *l = obj(ARG(0), K_RWLOCK);
    RET(rw_fast_on() ? rw_mine(l, hos_self()) && l->rw_wcount > 0 : l->owner == hos_self());
}

/* ---- multi-wait: holders over events, timers, threads, semaphores, queues; WaitAny returns the first ready one -- */
static void holder(Ctx *c, int what) {
    Obj *h = fresh(ARG(0), K_HOLDER);
    h->event = ARG(1);
    h->sem_max = what;   /* the kind of object watched (Obj fields reused: a holder has no semaphore) */
}
/* Ready now? Consumes an auto-clear event's signal (the old rule; HOS_WAITANY_NOCLEAR=1: Horizon's holder only reads
   it). */
static int holder_ready(Obj *h) {
    switch (h->sem_max) {
    case H_EVENT:
        if (mw_noclear_on()) return __atomic_load_n(&obj(h->event, K_EVENT)->signaled, __ATOMIC_ACQUIRE) != 0;
        return event_wait(obj(h->event, K_EVENT), 0, 1);
    case H_TIMER: { Obj *t = obj(h->event, K_TIMER); return t->due_ns && hos_now_ns() >= t->due_ns; }
    case H_THREAD: return 0;   /* thread exit is not tracked as an object yet */
    case H_SEMA: { Obj *s = obj(h->event, K_SEMA); return __atomic_load_n(&s->sem, __ATOMIC_RELAXED) > 0; }
    case H_QUEUE_NOT_EMPTY: { Obj *q = obj(h->event, K_QUEUE); return q->qlen > 0; }
    case H_QUEUE_NOT_FULL: { Obj *q = obj(h->event, K_QUEUE); return q->qlen < q->qcap; }
    default: return 0;         /* native handles: never, without a kernel behind them */
    }
}
HLE(_ZN2nn2os19InitializeMultiWaitEPNS0_13MultiWaitTypeE) { fresh(ARG(0), K_MULTIWAIT); }
HLE(_ZN2nn2os17FinalizeMultiWaitEPNS0_13MultiWaitTypeE) { drop(ARG(0)); }
HLE(_ZN2nn2os25InitializeMultiWaitHolderEPNS0_19MultiWaitHolderTypeEPNS0_9EventTypeE) { holder(c, H_EVENT); }
HLE(_ZN2nn2os25InitializeMultiWaitHolderEPNS0_19MultiWaitHolderTypeEPNS0_15SystemEventTypeE) { holder(c, H_EVENT); }
HLE(_ZN2nn2os25InitializeMultiWaitHolderEPNS0_19MultiWaitHolderTypeEPNS0_14TimerEventTypeE) { holder(c, H_TIMER); }
HLE(_ZN2nn2os25InitializeMultiWaitHolderEPNS0_19MultiWaitHolderTypeEPNS0_10ThreadTypeE) { holder(c, H_THREAD); }
HLE(_ZN2nn2os25InitializeMultiWaitHolderEPNS0_19MultiWaitHolderTypeEPNS0_13SemaphoreTypeE) { holder(c, H_SEMA); }
HLE(_ZN2nn2os25InitializeMultiWaitHolderEPNS0_19MultiWaitHolderTypeEPNS0_16MessageQueueTypeENS0_20MessageQueueWaitTypeE) {
    holder(c, (int)ARG(2) == 0 ? H_QUEUE_NOT_FULL : H_QUEUE_NOT_EMPTY);   /* MessageQueueWaitType: ForNotFull = 0 (assumed) */
}
HLE(_ZN2nn2os25InitializeMultiWaitHolderEPNS0_19MultiWaitHolderTypeEj) { holder(c, H_NATIVE); }
HLE(_ZN2nn2os26SetMultiWaitHolderUserDataEPNS0_19MultiWaitHolderTypeEm) { obj(ARG(0), K_HOLDER)->period_ns = (int64_t)ARG(1); }
HLE(_ZN2nn2os26GetMultiWaitHolderUserDataEPKNS0_19MultiWaitHolderTypeE) { RET(obj(ARG(0), K_HOLDER)->period_ns); }
HLE(_ZN2nn2os23FinalizeMultiWaitHolderEPNS0_19MultiWaitHolderTypeE) { drop(ARG(0)); }
HLE(_ZN2nn2os19LinkMultiWaitHolderEPNS0_13MultiWaitTypeEPNS0_19MultiWaitHolderTypeE) {
    Obj *mw = obj(ARG(0), K_MULTIWAIT), *h = obj(ARG(1), K_HOLDER);
    AcquireSRWLockExclusive(&mw_lock);
    if (mw->nlinks == mw->caplinks) {
        mw->caplinks = mw->caplinks ? mw->caplinks * 2 : 8;
        mw->links = (Obj **)realloc(mw->links, mw->caplinks * sizeof *mw->links);
    }
    mw->links[mw->nlinks++] = h;
    h->mw = mw;
    ReleaseSRWLockExclusive(&mw_lock);
}
HLE(_ZN2nn2os21UnlinkMultiWaitHolderEPNS0_19MultiWaitHolderTypeE) {
    Obj *h = obj(ARG(0), K_HOLDER), *mw = h->mw;
    AcquireSRWLockExclusive(&mw_lock);
    if (mw)
        for (int i = 0; i < mw->nlinks; i++)
            if (mw->links[i] == h) { mw->links[i] = mw->links[--mw->nlinks]; break; }
    h->mw = NULL;
    ReleaseSRWLockExclusive(&mw_lock);
}
/* ---- (HOS_WAITANY_TARGETED) WaitAny by Horizon's object lists: see mw_notify_locked ---- */
/* the object a holder watches (NULL: threads, native handles: nothing notifies them) */
static Obj *holder_obj(Obj *h) {
    switch (h->sem_max) {
    case H_EVENT: return obj(h->event, K_EVENT);
    case H_TIMER: return obj(h->event, K_TIMER);
    case H_SEMA: return obj(h->event, K_SEMA);
    case H_QUEUE_NOT_EMPTY:
    case H_QUEUE_NOT_FULL: return obj(h->event, K_QUEUE);
    default: return NULL;
    }
}
/* holder_ready with its object's lock held (o = holder_obj(h)) */
static int holder_ready_locked(Obj *h, Obj *o) {
    switch (h->sem_max) {
    case H_EVENT:
        if (!o->signaled) return 0;
        if (o->autoclear && !mw_noclear_on()) o->signaled = 0;   /* (the old rule: WaitAny takes the signal) */
        return 1;
    case H_TIMER: return o->due_ns && hos_now_ns() >= o->due_ns;
    case H_SEMA: return __atomic_load_n(&o->sem, __ATOMIC_SEQ_CST) > 0;
    case H_QUEUE_NOT_EMPTY: return o->qlen > 0;
    case H_QUEUE_NOT_FULL: return o->qlen < o->qcap;
    default: return 0;
    }
}
/* holder i into its object's list (Horizon's AddToObjectList), and whether it is ready (only while `look`) */
static int wl_link(Obj *mw, Obj *h, Obj *o, int look) {
    AcquireSRWLockExclusive(&o->lk);
    if (!h->wl_obj) {   /* (a holder twice in the links, or in another thread's WaitAny: linked once) */
        h->wl_obj = o, h->wl_mw = mw, h->wl_prev = NULL, h->wl_next = o->wl_first;
        if (o->wl_first) o->wl_first->wl_prev = h;
        __atomic_store_n(&o->wl_first, h, __ATOMIC_SEQ_CST);   /* (before the look below: sema_release) */
    }
    const int ready = look && holder_ready_locked(h, o);
    ReleaseSRWLockExclusive(&o->lk);
    return ready;
}
static void wl_unlink(Obj *mw, Obj *h, Obj *o) {
    AcquireSRWLockExclusive(&o->lk);
    if (h->wl_obj == o && h->wl_mw == mw) {
        if (h->wl_prev) h->wl_prev->wl_next = h->wl_next;
        else __atomic_store_n(&o->wl_first, h->wl_next, __ATOMIC_RELEASE);
        if (h->wl_next) h->wl_next->wl_prev = h->wl_prev;
        h->wl_obj = h->wl_mw = h->wl_next = h->wl_prev = NULL;
    }
    ReleaseSRWLockExclusive(&o->lk);
}
/* look at the holders: `first` (the one notified first, if any) before the rest in link order, as Horizon returns the
   notified holder; the earliest timer due among the rest lowers *wake */
static uint64_t wl_look(Obj **hs, Obj **os, int n, Obj *first, int64_t *wake) {
    if (first)
        for (int i = 0; i < n; i++)
            if (hs[i] == first && os[i]) {
                AcquireSRWLockExclusive(&os[i]->lk);
                const int ready = holder_ready_locked(hs[i], os[i]);
                ReleaseSRWLockExclusive(&os[i]->lk);
                if (ready) return hs[i]->key;
                break;
            }
    for (int i = 0; i < n; i++) {
        if (!os[i]) continue;
        AcquireSRWLockExclusive(&os[i]->lk);
        const int ready = holder_ready_locked(hs[i], os[i]);
        const int64_t due = hs[i]->sem_max == H_TIMER ? os[i]->due_ns : 0;
        ReleaseSRWLockExclusive(&os[i]->lk);
        if (ready) return hs[i]->key;
        if (due && due < *wake) *wake = due;
    }
    return 0;
}
/* 0 if it could not run (no memory for a long holder list: the caller takes the old path, whose pokes stay on) */
static int wait_any_targeted(Obj *mw, uint64_t multiwait, int64_t timeout_ns, uint64_t *out) {
    /* the holders as linked now (Horizon also builds its array once per wait) and their objects */
    Obj *hs_stack[32], *os_stack[32], **hs = hs_stack, **os = os_stack;
    mw_lock_take();
    const int n = mw->nlinks;
    if (n > 32) {
        hs = (Obj **)malloc(2 * (size_t)n * sizeof *hs);
        if (!hs) { ReleaseSRWLockExclusive(&mw_lock); return 0; }
        os = hs + n;
    }
    if (n) memcpy(hs, mw->links, (size_t)n * sizeof *hs);
    ReleaseSRWLockExclusive(&mw_lock);
    int64_t deadline = timeout_ns > 0 ? hos_now_ns() + timeout_ns : 0;
    if (timeout_ns != 0) hos_thread_set_wait(hos_self(), "WaitAny", multiwait);
    for (int i = 0; i < n; i++) os[i] = holder_obj(hs[i]);
    uint64_t found = 0;
    if (timeout_ns == 0) {   /* TryWaitAny: a look, nothing to link */
        int64_t wake = INT64_MAX;
        found = wl_look(hs, os, n, NULL, &wake);
    } else {
        AcquireSRWLockExclusive(&mw->lk);
        mw->mw_notified = NULL, mw->mw_poked = 0;
        ReleaseSRWLockExclusive(&mw->lk);
        int64_t wake = deadline ? deadline : INT64_MAX;
        for (int i = 0; i < n; i++)   /* (link all; take the first ready one, as Horizon) */
            if (os[i] && wl_link(mw, hs[i], os[i], !found)) found = hs[i]->key;
            else if (os[i] && !found && hs[i]->sem_max == H_TIMER && os[i]->due_ns && os[i]->due_ns < wake)
                wake = os[i]->due_ns;
        while (!found) {
            const int64_t now = hos_now_ns();
            if (timeout_ns > 0 && now >= deadline) break;
            const int64_t left = wake - now;
            AcquireSRWLockExclusive(&mw->lk);
            int woke = 1;   /* (HOS_HANDOFF_STATS: a notify ended it (or came before it), else the re-check time) */
            if (!mw->mw_poked)
                woke = hos_cv_sleep(&mw->cv, &mw->lk,
                                    left < 1000000 ? 1 : left < 5000000 ? (DWORD)((left + 999999) / 1000000) : 5) != 0;
            Obj *first = mw->mw_notified;
            woke = woke || mw->mw_poked;   /* (a timed-out sleep that a notify raced still counts as woken) */
            mw->mw_notified = NULL, mw->mw_poked = 0;   /* (cleared before the look: a later notify is seen) */
            ReleaseSRWLockExclusive(&mw->lk);
            wake = deadline ? deadline : INT64_MAX;
            found = wl_look(hs, os, n, first, &wake);
            if (hos_ws_on())
                hos_ws_count(found ? (woke ? -1 : HWS_MW_FOUND_BY_REPOLL) : woke ? HWS_MW_EMPTY_WAKE : HWS_MW_REPOLL, 0);
        }
        for (int i = 0; i < n; i++)
            if (os[i]) wl_unlink(mw, hs[i], os[i]);
    }
    if (hs != hs_stack) free(hs);
    if (timeout_ns != 0) hos_thread_clear_wait(hos_self());
    *out = found;
    return 1;
}

/* WaitAny / TimedWaitAny / TryWaitAny -> the first ready holder, or 0. timeout_ns: < 0 forever, 0 try.
   Events signaled through event_signal poke mw_cv; everything else is re-checked every 5 ms. */
static uint64_t wait_any(uint64_t multiwait, int64_t timeout_ns) {
    Obj *mw = obj(multiwait, K_MULTIWAIT);
    uint64_t got;
    if (mw_targeted_on() && wait_any_targeted(mw, multiwait, timeout_ns, &got)) return got;
    int64_t deadline = timeout_ns > 0 ? hos_now_ns() + timeout_ns : 0;
    if (timeout_ns != 0) hos_thread_set_wait(hos_self(), "WaitAny", multiwait);
    mw_lock_take();
    InterlockedIncrement(&mw_waiting);
    uint64_t found = 0;
    int woke = -1;   /* (HOS_HANDOFF_STATS: how the last sleep ended: 1 woken, 0 timed out; -1 none yet) */
    for (;;) {
        int64_t wake = deadline ? deadline : INT64_MAX;
        for (int i = 0; i < mw->nlinks && !found; i++) {
            if (holder_ready(mw->links[i])) found = mw->links[i]->key;
            else if (mw->links[i]->sem_max == H_TIMER) {
                const int64_t due = obj(mw->links[i]->event, K_TIMER)->due_ns;
                if (due && due < wake) wake = due;
            }
        }
        if (woke >= 0 && hos_ws_on())
            hos_ws_count(found ? (woke ? -1 : HWS_MW_FOUND_BY_REPOLL) : woke ? HWS_MW_EMPTY_WAKE : HWS_MW_REPOLL, 0);
        if (found) break;
        const int64_t now = hos_now_ns();
        if (timeout_ns == 0 || (timeout_ns > 0 && now >= deadline)) break;
        const int64_t left = wake - now;
        woke = hos_cv_sleep(&mw_cv, &mw_lock, left < 1000000 ? 1 : left < 5000000 ? (DWORD)((left + 999999) / 1000000) : 5) != 0;
    }
    InterlockedDecrement(&mw_waiting);
    ReleaseSRWLockExclusive(&mw_lock);
    if (timeout_ns != 0) hos_thread_clear_wait(hos_self());
    return found;
}
HLE(_ZN2nn2os7WaitAnyEPNS0_13MultiWaitTypeE) { RET(wait_any(ARG(0), -1)); }
HLE(_ZN2nn2os12TimedWaitAnyEPNS0_13MultiWaitTypeENS_8TimeSpanE) { RET(wait_any(ARG(0), (int64_t)ARG(1) > 0 ? (int64_t)ARG(1) : 0)); }
HLE(_ZN2nn2os10TryWaitAnyEPNS0_13MultiWaitTypeE) { RET(wait_any(ARG(0), 0)); }
HLE(_ZN2nn2os24UnlinkAllMultiWaitHolderEPNS0_13MultiWaitTypeE) {
    Obj *mw = obj(ARG(0), K_MULTIWAIT);
    AcquireSRWLockExclusive(&mw_lock);
    for (int i = 0; i < mw->nlinks; i++) mw->links[i]->mw = NULL;
    mw->nlinks = 0;
    ReleaseSRWLockExclusive(&mw_lock);
}
HLE(_ZN2nn2os22MoveAllMultiWaitHolderEPNS0_13MultiWaitTypeES2_) {
    Obj *to = obj(ARG(0), K_MULTIWAIT), *from = obj(ARG(1), K_MULTIWAIT);
    AcquireSRWLockExclusive(&mw_lock);
    for (int i = 0; i < from->nlinks; i++) {
        if (to->nlinks == to->caplinks) {
            to->caplinks = to->caplinks ? to->caplinks * 2 : 8;
            to->links = (Obj **)realloc(to->links, to->caplinks * sizeof *to->links);
        }
        to->links[to->nlinks++] = from->links[i];
        from->links[i]->mw = to;
    }
    from->nlinks = 0;
    ReleaseSRWLockExclusive(&mw_lock);
}

/* ---- system events made by the SDK itself (the game's come from other HLE APIs) ------------------------------- */
/* CreateSystemEvent(SystemEventType*, EventClearMode, bool interProcess) -> Result */
HLE(_ZN2nn2os17CreateSystemEventEPNS0_15SystemEventTypeENS0_14EventClearModeEb) { event_init(ARG(0), 0, (int)ARG(1)); RET(0); }
HLE(_ZN2nn2os17SignalSystemEventEPNS0_15SystemEventTypeE) {
    Obj *e = obj(ARG(0), K_EVENT);
    long_note_signal(e, c);
    event_signal(e);
}
HLE(_ZN2nn2os20TimedWaitSystemEventEPNS0_15SystemEventTypeENS_8TimeSpanE) {
    RET(logged_wait(c, obj(ARG(0), K_EVENT), (int64_t)ARG(1) > 0 ? (int64_t)ARG(1) : 1, (int64_t)ARG(1) <= 0, "system timed"));
}
/* Attaching kernel handles: without a kernel nothing ever signals them, which is what an idle device would do. */
HLE(_ZN2nn2os33AttachReadableHandleToSystemEventEPNS0_15SystemEventTypeEjbNS0_14EventClearModeE) { if ((uint32_t)ARG(1) == HOS_HANDLE_SIGNALED) event_init(ARG(0), 1, 0); else event_init(ARG(0), 0, (int)ARG(3)); }
HLE(_ZN2nn2os33AttachWritableHandleToSystemEventEPNS0_15SystemEventTypeEjbNS0_14EventClearModeE) { event_init(ARG(0), 0, (int)ARG(3)); }
HLE(_ZN2nn2os17AttachSystemEventEPNS0_15SystemEventTypeEjbjbNS0_14EventClearModeE) { event_init(ARG(0), 0, (int)ARG(5)); }
HLE(_ZN2nn2os33DetachReadableHandleOfSystemEventEPNS0_15SystemEventTypeE) { RET(0xFFFF0001u); }
HLE(_ZN2nn2os33DetachWritableHandleOfSystemEventEPNS0_15SystemEventTypeE) { RET(0xFFFF0002u); }
HLE(_ZN2nn2os30GetReadableHandleOfSystemEventEPKNS0_15SystemEventTypeE) { RET(0xFFFF0001u); }
HLE(_ZN2nn2os30GetWritableHandleOfSystemEventEPKNS0_15SystemEventTypeE) { RET(0xFFFF0002u); }
/* nn::os::SystemEvent: the C++ wrapper holds a SystemEventType at offset 0 */
HLE(_ZN2nn2os11SystemEventC2ENS0_14EventClearModeEb) { event_init(ARG(0), 0, (int)ARG(1)); }
HLE(_ZN2nn2os11SystemEventD2Ev) { drop(ARG(0)); }

/* ---- the remaining waits on the HLE's objects ----------------------------------------------------------------- */
HLE(_ZN2nn2os9WaitEventEPNS0_9EventTypeE) { logged_wait(c, obj(ARG(0), K_EVENT), 0, 0, "plain"); }
HLE(_ZN2nn2os12TryWaitEventEPNS0_9EventTypeE) { RET(event_wait(obj(ARG(0), K_EVENT), 0, 1)); }
HLE(_ZN2nn2os14TimedWaitEventEPNS0_9EventTypeENS_8TimeSpanE) {
    RET(event_wait(obj(ARG(0), K_EVENT), (int64_t)ARG(1) > 0 ? (int64_t)ARG(1) : 1, (int64_t)ARG(1) <= 0));
}
HLE(_ZN2nn2os17TryWaitLightEventEPNS0_14LightEventTypeE) { RET(event_wait(obj(ARG(0), K_EVENT), 0, 1)); }
HLE(_ZN2nn2os17TryWaitTimerEventEPNS0_14TimerEventTypeE) {
    Obj *t = obj(ARG(0), K_TIMER);
    int64_t now = hos_now_ns();
    AcquireSRWLockExclusive(&t->lk);
    int ready = t->due_ns && now >= t->due_ns;
    if (ready && t->period_ns > 0) while (t->due_ns <= now) t->due_ns += t->period_ns;
    ReleaseSRWLockExclusive(&t->lk);
    RET(ready);
}
/* TimedWaitConditionVariable(cv, mutex, TimeSpan) -> ConditionVariableStatus (0 timeout, 1 no timeout) */
HLE(_ZN2nn2os26TimedWaitConditionVariableEPNS0_21ConditionVariableTypeEPNS0_9MutexTypeENS_8TimeSpanE) {
    HS0();
    if (mutex_fast_on()) { hos_vcore_checkpoint_fast(); HS_RET(HSS_CV_TIMED_WAIT, fm_cv_timed_wait(c, ARG(0), ARG(1), (int64_t)ARG(2))); return; }
    Obj *cv = obj(ARG(0), K_COND), *m = obj(ARG(1), K_MUTEX);
    int64_t deadline = hos_now_ns() + ((int64_t)ARG(2) > 0 ? (int64_t)ARG(2) : 0);
    AcquireSRWLockExclusive(&cv->lk);
    uint64_t gen = cv->gen;
    cv_enter(cv, m);
    const int count = mutex_release_all(m);
    int signaled = 1;
    hos_thread_set_wait(hos_self(), "TimedWaitConditionVariable", ARG(0));
    while (cv->gen == gen) {
        if (!wait_until(cv, deadline) || hos_now_ns() >= deadline) { signaled = cv->gen != gen; break; }
    }
    hos_thread_clear_wait(hos_self());
    const int owed = cv_leave(cv, m);
    ReleaseSRWLockExclusive(&cv->lk);
    mutex_lock_owed(m, ARG(1), owed);
    m->count = count;
    HS_RET(HSS_CV_TIMED_WAIT, signaled);
}

/* ---- (mkw-recomp) MKW's SDK: the variants TOTK never called. Every call on an object the HLE made must reach the
   HLE: one left to the lifted SDK writes the SDK's own structure and never wakes an HLE waiter (the loader threads
   slept forever on ReceiveMessageQueue while the game posted their work with TrySendMessageQueue). ---------------- */
HLE(_ZN2nn2os19TrySendMessageQueueEPNS0_16MessageQueueTypeEm) { RET(queue_put(obj(ARG(0), K_QUEUE), ARG(1), 0, 1)); }
HLE(_ZN2nn2os15JamMessageQueueEPNS0_16MessageQueueTypeEm) { queue_put(obj(ARG(0), K_QUEUE), ARG(1), 1, 0); }
HLE(_ZN2nn2os18TryJamMessageQueueEPNS0_16MessageQueueTypeEm) { RET(queue_put(obj(ARG(0), K_QUEUE), ARG(1), 1, 1)); }
HLE(_ZN2nn2os22TryReceiveMessageQueueEPmPNS0_16MessageQueueTypeE) {
    uint64_t v;
    const int ok = queue_get(obj(ARG(1), K_QUEUE), &v, 1, 0);
    if (ok) G64(ARG(0)) = v;
    RET(ok);
}
/* ReleaseSemaphore(SemaphoreType*): the Switch 2 SDK's form without a count */
HLE(_ZN2nn2os16ReleaseSemaphoreEPNS0_13SemaphoreTypeE) {
    sema_release(obj(ARG(0), K_SEMA), 1);
}
HLE(_ZN2nn2os19TryAcquireSemaphoreEPNS0_13SemaphoreTypeE) {
    Obj *s = obj(ARG(0), K_SEMA);
    AcquireSRWLockExclusive(&s->lk);
    const int ok = sem_take(&s->sem);
    ReleaseSRWLockExclusive(&s->lk);
    RET(ok);
}
/* StartOneShotTimerEvent(TimerEventType*, TimeSpan): a periodic timer without a period */
HLE(_ZN2nn2os22StartOneShotTimerEventEPNS0_14TimerEventTypeENS_8TimeSpanE) {
    Obj *t = obj(ARG(0), K_TIMER);
    AcquireSRWLockExclusive(&t->lk);
    t->due_ns = hos_now_ns() + (int64_t)ARG(1);
    t->period_ns = 0;
    t->signaled = 0;
    if (mw_targeted_on()) mw_notify_locked(t, -1);
    ReleaseSRWLockExclusive(&t->lk);
    WakeAllConditionVariable(&t->cv);
    poke_multiwait();
}
/* GenerateRandomBytes(void*, size_t) */
HLE(_ZN2nn2os19GenerateRandomBytesEPvm) {
    uint8_t *p = (uint8_t *)GP(ARG(0));
    static volatile LONG64 state = 0x9E3779B97F4A7C15LL;
    for (uint64_t i = 0; i < ARG(1); i++) {
        const uint64_t x = (uint64_t)InterlockedAdd64(&state, 0x9E3779B97F4A7C15LL);
        p[i] = (uint8_t)((x ^ (x >> 29) ^ (x >> 47)) * 0xBF58476D1CE4E5B9ULL >> 56);
    }
}
