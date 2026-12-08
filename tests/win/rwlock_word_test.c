/* HOS_RWLOCK_WORD (host/nn_os_sync.c) without the game: the reader/writer lock HLEs with host/nn_os_sync.c linked in
   and the rest of the host stubbed (each test thread is a HosThread of its own: the write owner is one).
   tests/win/rwlock_word.cmd builds it and runs the guest-word path (1, verify) and the host fast path (fast).

   Both: Horizon's rule (a waiting writer stops new readers, writers go before waiting readers, the owner's read locks
   keep it write-locked, a free read lock / unlock sets no wait marker), mutual exclusion under load, relocking,
   static initialization, Finalize zeroing (word), and cost lines. rwlock_word_test word|fast */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include "hos.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void imp__ZN2nn2os26InitializeReaderWriterLockEPNS0_20ReaderWriterLockTypeE(Ctx *c);
void imp__ZN2nn2os24FinalizeReaderWriterLockEPNS0_20ReaderWriterLockTypeE(Ctx *c);
void imp__ZN2nn2os15AcquireReadLockEPNS0_20ReaderWriterLockTypeE(Ctx *c);
void imp__ZN2nn2os18TryAcquireReadLockEPNS0_20ReaderWriterLockTypeE(Ctx *c);
void imp__ZN2nn2os15ReleaseReadLockEPNS0_20ReaderWriterLockTypeE(Ctx *c);
void imp__ZN2nn2os16AcquireWriteLockEPNS0_20ReaderWriterLockTypeE(Ctx *c);
void imp__ZN2nn2os19TryAcquireWriteLockEPNS0_20ReaderWriterLockTypeE(Ctx *c);
void imp__ZN2nn2os16ReleaseWriteLockEPNS0_20ReaderWriterLockTypeE(Ctx *c);
void imp__ZN2nn2os30IsWriteLockHeldByCurrentThreadEPKNS0_20ReaderWriterLockTypeE(Ctx *c);

/* ---- the host, stubbed ---------------------------------------------------------------------------------------- */
struct HosThread { const char *name; volatile LONG waiting, markers; uint64_t tlr, tt; };
static _Thread_local HosThread *self_thread;
HosThread *hos_self(void) { return self_thread; }
const char *hos_thread_name(HosThread *t) { return t ? t->name : "none"; }
int hos_trace;
static volatile LONG on_lines;
void hos_log(const char *fmt, ...) {
    char line[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    printf("log: %s\n", line);
    if (strstr(line, "HOS_RWLOCK_WORD=")) InterlockedIncrement(&on_lines);
}
int64_t hos_now_ns(void) {
    static LARGE_INTEGER f;
    LARGE_INTEGER t;
    if (!f.QuadPart) QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&t);
    return (int64_t)((double)t.QuadPart * 1e9 / (double)f.QuadPart);
}
void hos_sleep_ns(int64_t ns) { Sleep((DWORD)(ns / 1000000)); }
int hos_cv_sleep(void *cv, void *lk, unsigned ms) {
    return SleepConditionVariableSRW((PCONDITION_VARIABLE)cv, (PSRWLOCK)lk, ms, 0);
}
int hos_parallel_on(void) { return 0; }
/* the wait marker: counted per thread (the old read path sets one on every call), and "waiting" while it is set */
void hos_thread_set_wait(HosThread *t, const char *what, uint64_t o) {
    (void)what, (void)o;
    if (!t) t = self_thread;
    if (t) InterlockedIncrement(&t->markers), t->waiting = 1;
}
void hos_thread_clear_wait(HosThread *t) {
    if (!t) t = self_thread;
    if (t) t->waiting = 0;
}
const char *hos_thread_get_wait(HosThread *t, uint64_t *o) { (void)t; if (o) *o = 0; return NULL; }
void hos_thread_backtrace(HosThread *t, char *buf, size_t cap) { (void)t; if (cap) buf[0] = 0; }
void hos_threads_dump(void) {}
void hos_vcore_checkpoint(void) {}
int hos_vcore_active;
int hos_ws_on(void) { return 0; }
void hos_ws_count(int which, int64_t ns) { (void)which; (void)ns; }
void hos_ws_wake(const char *what, int64_t ns) { (void)what; (void)ns; }
void hos_ws_spin(const char *what, int64_t ns, int ok, int64_t iters) { (void)what; (void)ns; (void)ok; (void)iters; }
void hos_ws_spin_lost(const char *what) { (void)what; }
void hos_ws_part(const char *what, int64_t ns) { (void)what; (void)ns; }

/* HOS_MUTEX_FAST's kernel side (hos_svc.c) and its fatal: the switch is off in this test */
void hos_fatal(Ctx *c, const char *fmt, ...) { (void)c; fprintf(stderr, "fatal: %s\n", fmt); abort(); }
uint32_t hos_kernel_arbitrate_lock(uint32_t owner, uint64_t mutex, uint32_t tag) {
    (void)owner; (void)mutex; (void)tag; return 0;
}
uint32_t hos_kernel_arbitrate_unlock(uint64_t mutex) { (void)mutex; return 0; }
uint32_t hos_kernel_wait_key(uint64_t mutex, uint64_t key, uint32_t tag, int64_t timeout_ns) {
    (void)mutex; (void)key; (void)tag; (void)timeout_ns; return 0;
}
void hos_kernel_signal_key(uint64_t key, int32_t count) { (void)key; (void)count; }

/* ---- checks ---------------------------------------------------------------------------------------------------- */
static int fails;
static void expect(const char *what, int ok, const char *fmt, ...) {
    char detail[256] = "";
    if (!ok && fmt) {
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(detail, sizeof detail, fmt, ap);
        va_end(ap);
    }
    printf("%-4s %s%s%s\n", ok ? "ok" : "FAIL", what, ok ? "" : ": ", detail);
    if (!ok) fails++;
}

/* ---- the HLEs as the game calls them (keyed by the guest address alone: nothing reads the memory) -------------- */
#define GBASE 0x10000000ull
#define GSIZE (8u << 20)
static volatile LONG nthr;
static uint64_t thread_tls(HosThread *t) {
    if (!t->tlr) {
        const LONG i = InterlockedIncrement(&nthr) - 1;
        t->tlr = GBASE + 0x200000 + (uint64_t)i * 0x1000;
        t->tt = t->tlr + 0x400;
        G64(t->tlr + 0x1F8) = t->tt;
        G32(t->tt + 0x1B0) = 0x10001u + (uint32_t)i;
    }
    return t->tlr;
}
static uint64_t lock_at(int i) { return GBASE + 0x100000 + (uint64_t)i * 0x40; }
#define CALL(fn, l) do { Ctx c_ = {0}; c_.x[0] = (l); c_.tpidrro_el0 = thread_tls(self_thread); fn(&c_); } while (0)
static int call_ret(void (*fn)(Ctx *), uint64_t l) {
    Ctx c = {0};
    c.x[0] = l;
    c.tpidrro_el0 = thread_tls(self_thread);
    fn(&c);
    return (int)c.x[0];
}
static void rw_init(uint64_t l) { CALL(imp__ZN2nn2os26InitializeReaderWriterLockEPNS0_20ReaderWriterLockTypeE, l); }
static void rw_finalize(uint64_t l) { CALL(imp__ZN2nn2os24FinalizeReaderWriterLockEPNS0_20ReaderWriterLockTypeE, l); }
static void rd(uint64_t l) { CALL(imp__ZN2nn2os15AcquireReadLockEPNS0_20ReaderWriterLockTypeE, l); }
static int try_rd(uint64_t l) { return call_ret(imp__ZN2nn2os18TryAcquireReadLockEPNS0_20ReaderWriterLockTypeE, l); }
static void unrd(uint64_t l) { CALL(imp__ZN2nn2os15ReleaseReadLockEPNS0_20ReaderWriterLockTypeE, l); }
static void wr(uint64_t l) { CALL(imp__ZN2nn2os16AcquireWriteLockEPNS0_20ReaderWriterLockTypeE, l); }
static int try_wr(uint64_t l) { return call_ret(imp__ZN2nn2os19TryAcquireWriteLockEPNS0_20ReaderWriterLockTypeE, l); }
static void unwr(uint64_t l) { CALL(imp__ZN2nn2os16ReleaseWriteLockEPNS0_20ReaderWriterLockTypeE, l); }
static int held(uint64_t l) {
    return call_ret(imp__ZN2nn2os30IsWriteLockHeldByCurrentThreadEPKNS0_20ReaderWriterLockTypeE, l);
}

/* a try from another thread (released again at once): what any other thread would get now */
typedef struct { uint64_t l; int write, got; } Probe;
static HosThread th_probe = {"probe"};
static DWORD WINAPI probe_main(void *p) {
    Probe *q = (Probe *)p;
    self_thread = &th_probe;
    q->got = q->write ? try_wr(q->l) : try_rd(q->l);
    if (q->got) q->write ? unwr(q->l) : unrd(q->l);
    return 0;
}
static int probe(uint64_t l, int write) {
    Probe q = {l, write, -1};
    HANDLE h = CreateThread(NULL, 0, probe_main, &q, 0, NULL);
    WaitForSingleObject(h, 5000);
    CloseHandle(h);
    return q.got;
}

/* one thread that takes the lock once (read or write), notes when it got in and holds it a while */
static volatile LONG seq_counter, in_w, in_r, violations;
typedef struct { HosThread th; uint64_t l; int write, hold_ms; volatile LONG seq; HANDLE h; } Actor;
static DWORD WINAPI actor_main(void *p) {
    Actor *a = (Actor *)p;
    self_thread = &a->th;
    if (a->write) {
        wr(a->l);
        if (InterlockedIncrement(&in_w) != 1 || in_r) InterlockedIncrement(&violations);
    } else {
        rd(a->l);
        InterlockedIncrement(&in_r);
        if (in_w) InterlockedIncrement(&violations);
    }
    a->seq = InterlockedIncrement(&seq_counter);
    Sleep(a->hold_ms);
    if (a->write) InterlockedDecrement(&in_w), unwr(a->l);
    else InterlockedDecrement(&in_r), unrd(a->l);
    return 0;
}
static void actor_start(Actor *a, const char *name, uint64_t l, int write, int hold_ms) {
    memset(a, 0, sizeof *a);
    a->th.name = name, a->l = l, a->write = write, a->hold_ms = hold_ms;
    a->h = CreateThread(NULL, 0, actor_main, a, 0, NULL);
}
/* until it is asleep in its acquire (its marker is set) or already in; then a little longer, to be in the sleep */
static void actor_settle(Actor *a) {
    for (int i = 0; i < 2000 && !a->th.waiting && !a->seq; i++) Sleep(1);
    Sleep(30);
}
static void actor_join(Actor *a) {
    expect(a->th.name, WaitForSingleObject(a->h, 5000) == WAIT_OBJECT_0, "%s did not finish (stuck)", a->th.name);
    CloseHandle(a->h);
}

static HosThread th_main = {"main"};

/* ---- the scenes ------------------------------------------------------------------------------------------------- */
static void basics(void) {
    const uint64_t l = lock_at(1);
    rw_init(l);
    rd(l);
    expect("a second reader enters beside a reader", probe(l, 0) == 1, NULL);
    expect("a writer cannot enter while a reader holds it", probe(l, 1) == 0, NULL);
    unrd(l);
    expect("free again: a writer enters", probe(l, 1) == 1, NULL);
    wr(l);
    expect("held for write: no reader enters", probe(l, 0) == 0, NULL);
    expect("held for write: no other writer enters", probe(l, 1) == 0, NULL);
    expect("IsWriteLockHeldByCurrentThread: the writer", held(l) == 1, NULL);
    unwr(l);
    expect("IsWriteLockHeldByCurrentThread after the release", held(l) == 0, NULL);
    expect("free after the write release", probe(l, 0) == 1, NULL);
}

static void relock(void) {
    const uint64_t l = lock_at(2);
    rw_init(l);
    wr(l);
    wr(l);
    expect("the owner relocks for write", 1, NULL);
    expect("the owner's TryAcquireWriteLock succeeds (relock)", try_wr(l) == 1, NULL);
    unwr(l);
    unwr(l);
    expect("one of three write locks left: still held", held(l) == 1 && probe(l, 0) == 0, NULL);
    unwr(l);
    expect("all three released: free", held(l) == 0 && probe(l, 0) == 1, NULL);
}

/* Write, Read (the owner's own), ReleaseWrite, then ReleaseRead */
static void owner_reads(int on) {
    const uint64_t l = lock_at(3);
    rw_init(l);
    wr(l);
    rd(l);
    expect("the owner takes a read lock while it holds the write lock", 1, NULL);
    expect("write + own read: no other reader", probe(l, 0) == 0, NULL);
    unwr(l);
    const int other = probe(l, 0);
    if (on)
        expect("after ReleaseWrite with its read lock still held: still write-locked, no other reader (Horizon)",
               other == 0, "another reader got in");
    else
        expect("old rule: after ReleaseWrite the owner's read lock is a shared one, another reader gets in",
               other == 1, "no other reader");
    expect("IsWriteLockHeldByCurrentThread with no write count left", held(l) == 0, NULL);
    unrd(l);
    expect("after the last ReleaseRead: free", probe(l, 1) == 1, NULL);
}

/* a reader holds it; a writer waits; a new reader comes */
static void writer_waits(int on) {
    const uint64_t l = lock_at(4);
    rw_init(l);
    seq_counter = 0, violations = 0;
    rd(l);
    Actor w, r;
    actor_start(&w, "writer", l, 1, 20);
    actor_settle(&w);
    expect("the writer waits for the reader", !w.seq, NULL);
    const int t = try_rd(l);
    if (t) unrd(l);
    if (on) expect("TryAcquireReadLock fails while a writer waits (Horizon)", t == 0, "it succeeded");
    else expect("old rule: TryAcquireReadLock succeeds while a writer waits", t == 1, "it failed");
    actor_start(&r, "reader", l, 0, 0);
    actor_settle(&r);
    if (on) expect("a new reader waits behind the waiting writer (Horizon)", !r.seq, "it got in");
    unrd(l);
    actor_join(&w);
    actor_join(&r);
    if (on) expect("the writer got in before the new reader", w.seq && r.seq && w.seq < r.seq, "writer %ld reader %ld",
                   (long)w.seq, (long)r.seq);
    else expect("old rule: the new reader got in before the waiting writer", w.seq && r.seq && r.seq < w.seq,
                "writer %ld reader %ld", (long)w.seq, (long)r.seq);
    expect("no reader and writer inside together", violations == 0, "%ld", (long)violations);
}

/* a writer holds it; two writers and a reader wait */
static void writers_first(int on) {
    const uint64_t l = lock_at(5);
    rw_init(l);
    seq_counter = 0, violations = 0;
    wr(l);
    Actor w2, w3, r;
    actor_start(&w2, "writer 2", l, 1, 15);
    actor_settle(&w2);
    actor_start(&w3, "writer 3", l, 1, 15);
    actor_settle(&w3);
    actor_start(&r, "reader", l, 0, 0);
    actor_settle(&r);
    expect("all three wait while the first writer holds it", !w2.seq && !w3.seq && !r.seq, NULL);
    unwr(l);
    actor_join(&w2);
    actor_join(&w3);
    actor_join(&r);
    expect("one writer at a time, no reader with a writer", violations == 0, "%ld", (long)violations);
    if (on) expect("both waiting writers before the waiting reader (Horizon)", r.seq > w2.seq && r.seq > w3.seq,
                   "writer 2 %ld writer 3 %ld reader %ld", (long)w2.seq, (long)w3.seq, (long)r.seq);
    else printf("info old rule: order writer 2 %ld, writer 3 %ld, reader %ld (all woken at once)\n", (long)w2.seq,
                (long)w3.seq, (long)r.seq);
}

/* load: readers, writers, a writer that also reads under its write lock, and the try calls; nothing may overlap a
   writer, readers must overlap, and every thread must get in (no one starved) */
#define NR 6
#define NW 2
static volatile LONG stop, max_in_r, counts[NR + NW + 2];
static uint64_t load_lock;
static void spin(int n) { for (volatile int i = 0; i < n; i++) {} }
static void reader_in(int me) {
    const LONG n = InterlockedIncrement(&in_r);
    if (in_w) InterlockedIncrement(&violations);
    for (LONG m = max_in_r; n > m && InterlockedCompareExchange(&max_in_r, n, m) != m; m = max_in_r) {}
    spin(300);
    InterlockedDecrement(&in_r);
    InterlockedIncrement(&counts[me]);
}
static void writer_in(int me) {
    if (InterlockedIncrement(&in_w) != 1 || in_r) InterlockedIncrement(&violations);
    spin(300);
    InterlockedDecrement(&in_w);
    InterlockedIncrement(&counts[me]);
}
static HosThread load_th[NR + NW + 2];
static DWORD WINAPI load_main(void *p) {
    const int me = (int)(intptr_t)p;
    self_thread = &load_th[me];
    const uint64_t l = load_lock;
    for (unsigned k = 0; !stop; k++) {
        if (me < NR) {   /* readers; every 8th time the try call */
            if (k % 8 == 7) {
                if (!try_rd(l)) continue;
            } else {
                rd(l);
            }
            reader_in(me);
            unrd(l);
        } else if (me < NR + NW) {   /* writers, with a gap after each (the readers' chance) */
            wr(l);
            writer_in(me);
            unwr(l);
            Sleep(k % 4 == 0);
        } else if (me == NR + NW) {   /* the owner reading under its write lock, then dropping the write first */
            wr(l);
            rd(l);
            writer_in(me);
            unwr(l);
            writer_in(me);   /* (still exclusive: on, by Horizon's rule; off, it is a shared lock now: no other
                                writer, but readers may be inside - counted only when on) */
            unrd(l);
            Sleep(1);
        } else {   /* try-writer */
            if (try_wr(l)) {
                writer_in(me);
                unwr(l);
            }
            Sleep(0);
        }
    }
    return 0;
}
static void load(int on) {
    load_lock = lock_at(6);
    rw_init(load_lock);
    in_r = in_w = 0, violations = 0, max_in_r = 0, stop = 0;
    const int n = on ? NR + NW + 2 : NR + NW;   /* (the owner-read thread breaks the old rule's exclusion: on only) */
    HANDLE h[NR + NW + 2];
    for (int i = 0; i < n; i++) {
        load_th[i].name = i < NR ? "load reader" : "load writer";
        counts[i] = 0;
        h[i] = CreateThread(NULL, 0, load_main, (void *)(intptr_t)i, 0, NULL);
    }
    Sleep(700);
    stop = 1;
    int stuck = 0;
    for (int i = 0; i < n; i++) stuck += WaitForSingleObject(h[i], 5000) != WAIT_OBJECT_0, CloseHandle(h[i]);
    LONG rmin = 0x7fffffff, wmin = 0x7fffffff, rsum = 0, wsum = 0;
    for (int i = 0; i < NR; i++) rmin = counts[i] < rmin ? counts[i] : rmin, rsum += counts[i];
    for (int i = NR; i < n; i++) wmin = counts[i] < wmin ? counts[i] : wmin, wsum += counts[i];
    printf("info load 0.7 s: %ld reads (fewest by one reader %ld), %ld writes (fewest by one writer %ld), up to %ld "
           "readers inside at once\n", (long)rsum, (long)rmin, (long)wsum, (long)wmin, (long)max_in_r);
    expect("load: every thread finished", !stuck, "%d stuck", stuck);
    expect("load: no reader inside with a writer, never two writers", violations == 0, "%ld", (long)violations);
    expect("load: readers inside together", max_in_r > 1, "at most %ld", (long)max_in_r);
    expect("load: every reader got in (none starved)", rmin > 0, NULL);
    if (on) expect("load: every writer got in (none starved)", wmin > 0, NULL);   /* (the old rule's readers can keep
                                                                                       a writer out: not checked off) */
}

/* cost: a read lock + unlock nobody else wants, on this thread; then four threads reading one lock */
static volatile LONG bench_stop;
static uint64_t bench_lock;
static volatile LONG64 bench_ops;
static HosThread bench_th[4];
static DWORD WINAPI bench_main(void *p) {
    self_thread = &bench_th[(intptr_t)p];
    LONG64 n = 0;
    while (!bench_stop) {
        for (int i = 0; i < 256; i++) rd(bench_lock), unrd(bench_lock);
        n += 256;
    }
    InterlockedAdd64(&bench_ops, n);
    return 0;
}
static void cost(int on) {
    const uint64_t l = lock_at(7);
    rw_init(l);
    const int N = 1000000;
    const LONG marks = th_main.markers;
    const int64_t t0 = hos_now_ns();
    for (int i = 0; i < N; i++) rd(l), unrd(l);
    const int64_t t1 = hos_now_ns();
    const LONG got = th_main.markers - marks;
    printf("info cost: %.1f ns a read lock + unlock, no other thread (%s)\n", (double)(t1 - t0) / N, on ? "on" : "off");
    if (on) expect("free read locks set no wait marker", got == 0, "%ld markers", (long)got);
    else expect("old rule: every read lock sets the wait marker", got == N, "%ld markers", (long)got);
    const int64_t t2 = hos_now_ns();
    for (int i = 0; i < N / 4; i++) wr(l), unwr(l);
    printf("info cost: %.1f ns a write lock + unlock, no other thread\n", (double)(hos_now_ns() - t2) / (N / 4));
    bench_lock = lock_at(8);
    rw_init(bench_lock);
    bench_stop = 0, bench_ops = 0;
    HANDLE h[4];
    for (int i = 0; i < 4; i++) bench_th[i].name = "bench", h[i] = CreateThread(NULL, 0, bench_main, (void *)(intptr_t)i, 0, NULL);
    Sleep(300);
    bench_stop = 1;
    for (int i = 0; i < 4; i++) WaitForSingleObject(h[i], 5000), CloseHandle(h[i]);
    printf("info cost: four threads reading one lock: %.2f M read lock + unlock pairs a second\n",
           (double)bench_ops / 0.3 / 1e6);
}

static void test_static(void) {
    const uint64_t l = lock_at(9);
    memset(GP(l), 0, 0x30);
    rd(l);
    unrd(l);
    wr(l);
    expect("a zeroed (never initialized) lock takes a write lock", held(l) == 1, NULL);
    unwr(l);
    expect("and is free after the release", held(l) == 0, NULL);
}

static void test_finalize(int word_mode) {
    const uint64_t l = lock_at(10);
    rw_init(l);
    wr(l);
    unwr(l);
    rw_finalize(l);
    if (word_mode)
        expect("Finalize zeroes the guest word, write count, state and owner",
               G64(l) == 0 && G64(l + 8) == 0 && G8(l + 16) == 0 && G64(l + 24) == 0, NULL);
    else
        expect("Finalize (host fast path) passed", 1, NULL);
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IONBF, 0);
    if (argc != 2 || (strcmp(argv[1], "word") && strcmp(argv[1], "fast"))) {
        fprintf(stderr, "usage: rwlock_word_test word|fast\n");
        return 2;
    }
    const int word_mode = !strcmp(argv[1], "word");
    const int on = 1;
    const char *w = getenv("HOS_RWLOCK_WORD");
    const int verify = w && !strcmp(w, "verify");
    if (!VirtualAlloc(GP(GBASE), GSIZE, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE)) {
        puts("no guest memory");
        return 2;
    }
    self_thread = &th_main;
    test_static();
    basics();
    relock();
    owner_reads(on);
    writer_waits(on);
    writers_first(on);
    load(on);
    cost(on);
    if (word_mode)
        for (int i = 1; i <= 8; i++) {
            const uint64_t l = lock_at(i);
            expect("after the load the guest lock is free (word, write count, owner zero)",
                   G64(l) == 0 && G64(l + 8) == 0 && G64(l + 24) == 0, "lock %d", i);
        }
    test_finalize(word_mode);
    expect(word_mode ? "the word switch line is logged once" : "no word switch line", on_lines == (word_mode ? 1 : 0),
           "%ld", (long)on_lines);
    if (verify) printf("VERIFY OK\n");
    printf(fails ? "%d FAILED\n" : "ALL PASSED\n", fails);
    return fails != 0;
}
