/* HOS_WAITANY_TARGETED / HOS_WAITANY_NOCLEAR (host/nn_os_sync.c) without the game: the multi-wait HLEs with
   host/nn_os_sync.c linked in and the rest of the host stubbed (HOS_HANDOFF_STATS counters on, counted here).
   tests/win/waitany_targeted.cmd builds it and runs it with the switches off and on.

   targeted: a change wakes only the WaitAny calls waiting on that object (Horizon's object lists); off: every change
   pokes every waiting WaitAny. noclear: WaitAny leaves an auto-clear event's signal set (Horizon's holder); off: it
   takes it. Both: each holder kind (event, semaphore, queue not empty / not full, timer) wakes its WaitAny, the
   first ready holder in link order, TimedWaitAny's time-out, unlink; a load run (no lost item, and with targeted no
   wait that only the re-check found); unrelated churn (wake-ups with nothing ready, cost).
   waitany_targeted_test <targeted 0|1> <noclear 0|1> */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include "hos.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void imp__ZN2nn2os15InitializeEventEPNS0_9EventTypeEbNS0_14EventClearModeE(Ctx *c);
void imp__ZN2nn2os11SignalEventEPNS0_9EventTypeE(Ctx *c);
void imp__ZN2nn2os10ClearEventEPNS0_9EventTypeE(Ctx *c);
void imp__ZN2nn2os12TryWaitEventEPNS0_9EventTypeE(Ctx *c);
void imp__ZN2nn2os20InitializeTimerEventEPNS0_14TimerEventTypeENS0_14EventClearModeE(Ctx *c);
void imp__ZN2nn2os22StartOneShotTimerEventEPNS0_14TimerEventTypeENS_8TimeSpanE(Ctx *c);
void imp__ZN2nn2os19InitializeSemaphoreEPNS0_13SemaphoreTypeEii(Ctx *c);
void imp__ZN2nn2os16ReleaseSemaphoreEPNS0_13SemaphoreTypeEi(Ctx *c);
void imp__ZN2nn2os19TryAcquireSemaphoreEPNS0_13SemaphoreTypeE(Ctx *c);
void imp__ZN2nn2os22InitializeMessageQueueEPNS0_16MessageQueueTypeEPmm(Ctx *c);
void imp__ZN2nn2os19TrySendMessageQueueEPNS0_16MessageQueueTypeEm(Ctx *c);
void imp__ZN2nn2os22TryReceiveMessageQueueEPmPNS0_16MessageQueueTypeE(Ctx *c);
void imp__ZN2nn2os19InitializeMultiWaitEPNS0_13MultiWaitTypeE(Ctx *c);
void imp__ZN2nn2os25InitializeMultiWaitHolderEPNS0_19MultiWaitHolderTypeEPNS0_9EventTypeE(Ctx *c);
void imp__ZN2nn2os25InitializeMultiWaitHolderEPNS0_19MultiWaitHolderTypeEPNS0_14TimerEventTypeE(Ctx *c);
void imp__ZN2nn2os25InitializeMultiWaitHolderEPNS0_19MultiWaitHolderTypeEPNS0_13SemaphoreTypeE(Ctx *c);
void imp__ZN2nn2os25InitializeMultiWaitHolderEPNS0_19MultiWaitHolderTypeEPNS0_16MessageQueueTypeENS0_20MessageQueueWaitTypeE(Ctx *c);
void imp__ZN2nn2os19LinkMultiWaitHolderEPNS0_13MultiWaitTypeEPNS0_19MultiWaitHolderTypeE(Ctx *c);
void imp__ZN2nn2os21UnlinkMultiWaitHolderEPNS0_19MultiWaitHolderTypeE(Ctx *c);
void imp__ZN2nn2os7WaitAnyEPNS0_13MultiWaitTypeE(Ctx *c);
void imp__ZN2nn2os12TimedWaitAnyEPNS0_13MultiWaitTypeENS_8TimeSpanE(Ctx *c);
void imp__ZN2nn2os10TryWaitAnyEPNS0_13MultiWaitTypeE(Ctx *c);

/* ---- the host, stubbed ---------------------------------------------------------------------------------------- */
struct HosThread { const char *name; };
static _Thread_local HosThread *self_thread;
HosThread *hos_self(void) { return self_thread; }
const char *hos_thread_name(HosThread *t) { return t ? t->name : "none"; }
int hos_trace;
static volatile LONG targeted_lines, noclear_lines;
void hos_log(const char *fmt, ...) {
    char line[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    printf("log: %s\n", line);
    if (strstr(line, "HOS_WAITANY_TARGETED=1")) InterlockedIncrement(&targeted_lines);
    if (strstr(line, "HOS_WAITANY_NOCLEAR=1")) InterlockedIncrement(&noclear_lines);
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
void hos_thread_set_wait(HosThread *t, const char *what, uint64_t o) { (void)t, (void)what, (void)o; }
void hos_thread_clear_wait(HosThread *t) { (void)t; }
const char *hos_thread_get_wait(HosThread *t, uint64_t *o) { (void)t; if (o) *o = 0; return NULL; }
void hos_thread_backtrace(HosThread *t, char *buf, size_t cap) { (void)t; if (cap) buf[0] = 0; }
void hos_threads_dump(void) {}
void hos_vcore_checkpoint(void) {}
int hos_vcore_active;
/* HOS_HANDOFF_STATS on: the WaitAny counters are what this test reads */
static volatile LONG64 ws[HWS_COUNT];
int hos_ws_on(void) { return 1; }
void hos_ws_count(int which, int64_t ns) {
    (void)ns;
    if (which >= 0 && which < HWS_COUNT) InterlockedIncrement64(&ws[which]);
}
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

/* ---- the HLEs as the game calls them (objects are keyed by the guest address; only a receive writes memory) ---- */
static uint64_t call3(void (*fn)(Ctx *), uint64_t a0, uint64_t a1, uint64_t a2) {
    Ctx c = {0};
    c.x[0] = a0, c.x[1] = a1, c.x[2] = a2;
    fn(&c);
    return c.x[0];
}
#define CALL(fn, ...) call3(fn, __VA_ARGS__)
static uint64_t next_addr = 0x200000000ULL;
static uint64_t ga(void) { return next_addr += 0x100; }   /* a fresh guest object address */
static uint64_t event_new(int autoclear) {
    const uint64_t e = ga();
    CALL(imp__ZN2nn2os15InitializeEventEPNS0_9EventTypeEbNS0_14EventClearModeE, e, 0, autoclear ? 1 : 0);
    return e;
}
static void signal_ev(uint64_t e) { CALL(imp__ZN2nn2os11SignalEventEPNS0_9EventTypeE, e, 0, 0); }
static void clear_ev(uint64_t e) { CALL(imp__ZN2nn2os10ClearEventEPNS0_9EventTypeE, e, 0, 0); }
static int trywait_ev(uint64_t e) { return (int)CALL(imp__ZN2nn2os12TryWaitEventEPNS0_9EventTypeE, e, 0, 0); }
static uint64_t sema_new(int initial, int max) {
    const uint64_t s = ga();
    CALL(imp__ZN2nn2os19InitializeSemaphoreEPNS0_13SemaphoreTypeEii, s, (uint64_t)initial, (uint64_t)max);
    return s;
}
static void release_sema(uint64_t s) { CALL(imp__ZN2nn2os16ReleaseSemaphoreEPNS0_13SemaphoreTypeEi, s, 1, 0); }
static int tryacq_sema(uint64_t s) { return (int)CALL(imp__ZN2nn2os19TryAcquireSemaphoreEPNS0_13SemaphoreTypeE, s, 0, 0); }
static uint64_t queue_new(int cap) {
    const uint64_t q = ga();
    CALL(imp__ZN2nn2os22InitializeMessageQueueEPNS0_16MessageQueueTypeEPmm, q, 0, (uint64_t)cap);
    return q;
}
static int trysend(uint64_t q, uint64_t v) { return (int)CALL(imp__ZN2nn2os19TrySendMessageQueueEPNS0_16MessageQueueTypeEm, q, v, 0); }
static _Thread_local uint64_t recv_slot;   /* this thread's guest word for received values */
static int tryrecv(uint64_t q, uint64_t *v) {
    const int ok = (int)CALL(imp__ZN2nn2os22TryReceiveMessageQueueEPmPNS0_16MessageQueueTypeE, recv_slot, q, 0);
    if (ok && v) *v = G64(recv_slot);
    return ok;
}
static uint64_t timer_new(void) {
    const uint64_t t = ga();
    CALL(imp__ZN2nn2os20InitializeTimerEventEPNS0_14TimerEventTypeENS0_14EventClearModeE, t, 1, 0);
    return t;
}
static void timer_once(uint64_t t, int64_t ns) {
    CALL(imp__ZN2nn2os22StartOneShotTimerEventEPNS0_14TimerEventTypeENS_8TimeSpanE, t, (uint64_t)ns, 0);
}
static uint64_t mw_new(void) {
    const uint64_t m = ga();
    CALL(imp__ZN2nn2os19InitializeMultiWaitEPNS0_13MultiWaitTypeE, m, 0, 0);
    return m;
}
enum { HK_EVENT, HK_SEMA, HK_QNOTEMPTY, HK_QNOTFULL, HK_TIMER };
static uint64_t hold(uint64_t m, int kind, uint64_t o) {   /* a holder over o, linked to m */
    const uint64_t h = ga();
    switch (kind) {
    case HK_EVENT: CALL(imp__ZN2nn2os25InitializeMultiWaitHolderEPNS0_19MultiWaitHolderTypeEPNS0_9EventTypeE, h, o, 0); break;
    case HK_SEMA: CALL(imp__ZN2nn2os25InitializeMultiWaitHolderEPNS0_19MultiWaitHolderTypeEPNS0_13SemaphoreTypeE, h, o, 0); break;
    case HK_QNOTEMPTY:   /* MessageQueueWaitType: 1 = for not empty, 0 = for not full (as host/nn_os_sync.c reads it) */
        CALL(imp__ZN2nn2os25InitializeMultiWaitHolderEPNS0_19MultiWaitHolderTypeEPNS0_16MessageQueueTypeENS0_20MessageQueueWaitTypeE, h, o, 1);
        break;
    case HK_QNOTFULL:
        CALL(imp__ZN2nn2os25InitializeMultiWaitHolderEPNS0_19MultiWaitHolderTypeEPNS0_16MessageQueueTypeENS0_20MessageQueueWaitTypeE, h, o, 0);
        break;
    case HK_TIMER: CALL(imp__ZN2nn2os25InitializeMultiWaitHolderEPNS0_19MultiWaitHolderTypeEPNS0_14TimerEventTypeE, h, o, 0); break;
    }
    CALL(imp__ZN2nn2os19LinkMultiWaitHolderEPNS0_13MultiWaitTypeEPNS0_19MultiWaitHolderTypeE, m, h, 0);
    return h;
}
static void unhold(uint64_t h) { CALL(imp__ZN2nn2os21UnlinkMultiWaitHolderEPNS0_19MultiWaitHolderTypeE, h, 0, 0); }
static uint64_t wait_any(uint64_t m) { return CALL(imp__ZN2nn2os7WaitAnyEPNS0_13MultiWaitTypeE, m, 0, 0); }
static uint64_t timed_any(uint64_t m, int64_t ns) { return CALL(imp__ZN2nn2os12TimedWaitAnyEPNS0_13MultiWaitTypeENS_8TimeSpanE, m, (uint64_t)ns, 0); }
static uint64_t try_any(uint64_t m) { return CALL(imp__ZN2nn2os10TryWaitAnyEPNS0_13MultiWaitTypeE, m, 0, 0); }

/* a change made by another thread after a delay */
enum { DO_SIGNAL, DO_RELEASE, DO_SEND, DO_RECV, DO_TIMER };
typedef struct { int what, delay_ms; uint64_t o, v; } Later;
static HosThread th_later = {"later"};
static DWORD WINAPI later_main(void *p) {
    Later *l = (Later *)p;
    self_thread = &th_later;
    recv_slot = 0x10008;
    Sleep(l->delay_ms);
    switch (l->what) {
    case DO_SIGNAL: signal_ev(l->o); break;
    case DO_RELEASE: release_sema(l->o); break;
    case DO_SEND: trysend(l->o, l->v); break;
    case DO_RECV: tryrecv(l->o, NULL); break;
    case DO_TIMER: timer_once(l->o, (int64_t)l->v); break;
    }
    return 0;
}
static HANDLE later(Later *l) { return CreateThread(NULL, 0, later_main, l, 0, NULL); }
static void join(HANDLE h) { WaitForSingleObject(h, 10000), CloseHandle(h); }
static int64_t ms_since(int64_t t0) { return (hos_now_ns() - t0) / 1000000; }

static HosThread th_main = {"main"};

/* ---- each holder kind wakes its WaitAny ----------------------------------------------------------------------- */
static void basics(int noclear) {
    const uint64_t m = mw_new(), e1 = event_new(1), e2 = event_new(0);
    const uint64_t h1 = hold(m, HK_EVENT, e1), h2 = hold(m, HK_EVENT, e2);
    expect("TryWaitAny with nothing signaled: none", try_any(m) == 0, NULL);
    int64_t t0 = hos_now_ns();
    uint64_t got = timed_any(m, 40000000);
    expect("TimedWaitAny 40 ms with nothing signaled: none after the time", got == 0 && ms_since(t0) >= 35,
           "got %#llx after %lld ms", (unsigned long long)got, (long long)ms_since(t0));
    signal_ev(e2);
    expect("a manual event signaled: TryWaitAny gives its holder", try_any(m) == h2, NULL);
    expect("a manual event stays signaled: WaitAny gives it again", wait_any(m) == h2, NULL);
    clear_ev(e2);
    Later l = {DO_SIGNAL, 40, e1, 0};
    HANDLE th = later(&l);
    t0 = hos_now_ns();
    got = wait_any(m);
    expect("an auto-clear event signaled by another thread wakes WaitAny with its holder", got == h1 && ms_since(t0) >= 30,
           "got %#llx after %lld ms", (unsigned long long)got, (long long)ms_since(t0));
    join(th);
    if (noclear) {
        expect("noclear: WaitAny left the auto-clear event's signal (TryWaitEvent takes it)", trywait_ev(e1) == 1, NULL);
        expect("noclear: after TryWaitEvent, nothing", try_any(m) == 0, NULL);
    } else {
        expect("old rule: WaitAny took the auto-clear event's signal (TryWaitEvent fails)", trywait_ev(e1) == 0, NULL);
    }
    signal_ev(e2), signal_ev(e1);
    expect("two signaled: the first in link order", wait_any(m) == h1, NULL);
    clear_ev(e1), clear_ev(e2);
    trywait_ev(e1);
    unhold(h1);
    l = (Later){DO_SIGNAL, 10, e1, 0};
    th = later(&l);
    expect("an unlinked holder's event does not end the wait", timed_any(m, 60000000) == 0, NULL);
    join(th);

    const uint64_t ms = mw_new(), s = sema_new(0, 10), hs = hold(ms, HK_SEMA, s);
    l = (Later){DO_RELEASE, 40, s, 0};
    th = later(&l);
    t0 = hos_now_ns();
    got = wait_any(ms);
    expect("a semaphore release wakes WaitAny with its holder (the count stays)",
           got == hs && ms_since(t0) >= 30 && tryacq_sema(s) == 1, "got %#llx", (unsigned long long)got);
    join(th);

    recv_slot = 0x10000;
    const uint64_t mq = mw_new(), q = queue_new(4), hq = hold(mq, HK_QNOTEMPTY, q);
    l = (Later){DO_SEND, 40, q, 77};
    th = later(&l);
    t0 = hos_now_ns();
    got = wait_any(mq);
    uint64_t v = 0;
    expect("a queue send wakes a not-empty holder's WaitAny (the message stays)",
           got == hq && ms_since(t0) >= 30 && tryrecv(q, &v) && v == 77, "got %#llx v %llu", (unsigned long long)got,
           (unsigned long long)v);
    join(th);

    const uint64_t mf = mw_new(), q1 = queue_new(1), hf = hold(mf, HK_QNOTFULL, q1);
    trysend(q1, 5);
    expect("a full queue: its not-full holder is not ready", try_any(mf) == 0, NULL);
    l = (Later){DO_RECV, 40, q1, 0};
    th = later(&l);
    t0 = hos_now_ns();
    got = wait_any(mf);
    expect("a receive from a full queue wakes a not-full holder's WaitAny", got == hf && ms_since(t0) >= 30,
           "got %#llx", (unsigned long long)got);
    join(th);

    const uint64_t mt = mw_new(), t = timer_new(), ht = hold(mt, HK_TIMER, t);
    l = (Later){DO_TIMER, 20, t, 40000000};
    th = later(&l);
    t0 = hos_now_ns();
    got = timed_any(mt, 2000000000LL);
    expect("a one-shot timer started while WaitAny waits: its holder when it is due", got == ht && ms_since(t0) >= 55,
           "got %#llx after %lld ms", (unsigned long long)got, (long long)ms_since(t0));
    join(th);
}

/* ---- a load: no item lost, and (targeted) no wait that only the re-check found -------------------------------- */
#define WAITERS 4
#define ROUNDS 20000
static uint64_t ld_s, ld_q, ld_e[WAITERS], ld_m[WAITERS], ld_he[WAITERS], ld_hs[WAITERS], ld_hq[WAITERS];
static volatile LONG ld_done, ld_got, ld_recv, ld_ev[WAITERS], ld_spurious;
static int ld_noclear;
static HosThread ld_th[WAITERS + 1];
static DWORD WINAPI ld_waiter(void *p) {
    const int i = (int)(intptr_t)p;
    self_thread = &ld_th[i];
    recv_slot = 0x10100 + (uint64_t)i * 8;
    for (;;) {
        const uint64_t h = timed_any(ld_m[i], 200000000);
        if (!h) {
            if (ld_done) break;
            continue;
        }
        if (h == ld_he[i]) {
            if (!ld_noclear || trywait_ev(ld_e[i])) InterlockedIncrement(&ld_ev[i]);
        } else if (h == ld_hs[i]) {
            if (tryacq_sema(ld_s)) InterlockedIncrement(&ld_got);
            else InterlockedIncrement(&ld_spurious);
        } else if (h == ld_hq[i]) {
            if (tryrecv(ld_q, NULL)) InterlockedIncrement(&ld_recv);
            else InterlockedIncrement(&ld_spurious);
        }
    }
    return 0;
}
static void load(int targeted, int noclear) {
    ld_noclear = noclear;
    ld_s = sema_new(0, 1 << 30), ld_q = queue_new(64);
    for (int i = 0; i < WAITERS; i++) {
        ld_m[i] = mw_new(), ld_e[i] = event_new(1);
        ld_he[i] = hold(ld_m[i], HK_EVENT, ld_e[i]);
        ld_hs[i] = hold(ld_m[i], HK_SEMA, ld_s);
        ld_hq[i] = hold(ld_m[i], HK_QNOTEMPTY, ld_q);
    }
    const LONG64 repoll0 = ws[HWS_MW_FOUND_BY_REPOLL];
    HANDLE th[WAITERS];
    for (int i = 0; i < WAITERS; i++) ld_th[i].name = "waiter", th[i] = CreateThread(NULL, 0, ld_waiter, (void *)(intptr_t)i, 0, NULL);
    const int64_t t0 = hos_now_ns();
    for (int r = 0; r < ROUNDS; r++) {
        release_sema(ld_s);
        while (!trysend(ld_q, (uint64_t)r)) SwitchToThread();
        signal_ev(ld_e[r % WAITERS]);
        if ((r & 255) == 0) SwitchToThread();
    }
    ld_done = 1;
    for (int i = 0; i < WAITERS; i++) WaitForSingleObject(th[i], 20000), CloseHandle(th[i]);
    const LONG64 repoll = ws[HWS_MW_FOUND_BY_REPOLL] - repoll0;
    printf("info load: %d rounds in %.0f ms, %ld returns whose count another waiter took, %lld found only by the re-check\n",
           ROUNDS, (hos_now_ns() - t0) / 1e6, (long)ld_spurious, (long long)repoll);
    expect("load: every semaphore count taken once", ld_got == ROUNDS, "%ld of %d", (long)ld_got, ROUNDS);
    expect("load: every message received once", ld_recv == ROUNDS, "%ld of %d", (long)ld_recv, ROUNDS);
    int all_ev = 1;
    for (int i = 0; i < WAITERS; i++) all_ev &= ld_ev[i] > 0;
    expect("load: every waiter saw its own event", all_ev, NULL);
    if (targeted) expect("load (targeted): no wait ended only by the re-check (no lost notify)", repoll == 0, "%lld", (long long)repoll);
}

/* ---- churn: changes no WaitAny waits for, while WaitAny calls sleep ------------------------------------------ */
#define CHURN_WAITERS 3
#define CHURN_N 100000
static uint64_t ch_m[CHURN_WAITERS], ch_e[CHURN_WAITERS], ch_h[CHURN_WAITERS];
static volatile LONG ch_ok;
static HosThread ch_th[CHURN_WAITERS];
static DWORD WINAPI ch_waiter(void *p) {
    const int i = (int)(intptr_t)p;
    self_thread = &ch_th[i];
    if (wait_any(ch_m[i]) == ch_h[i]) InterlockedIncrement(&ch_ok);
    return 0;
}
static void churn(int targeted) {
    for (int i = 0; i < CHURN_WAITERS; i++) ch_m[i] = mw_new(), ch_e[i] = event_new(1), ch_h[i] = hold(ch_m[i], HK_EVENT, ch_e[i]);
    const uint64_t other = sema_new(0, 1 << 30);
    HANDLE th[CHURN_WAITERS];
    for (int i = 0; i < CHURN_WAITERS; i++) ch_th[i].name = "idle", th[i] = CreateThread(NULL, 0, ch_waiter, (void *)(intptr_t)i, 0, NULL);
    Sleep(100);   /* (all three asleep in WaitAny) */
    const LONG64 empty0 = ws[HWS_MW_EMPTY_WAKE], poke0 = ws[HWS_MW_POKE];
    const int64_t t0 = hos_now_ns();
    for (int n = 0; n < CHURN_N; n++) release_sema(other);
    const int64_t t1 = hos_now_ns();
    Sleep(50);
    const LONG64 empty = ws[HWS_MW_EMPTY_WAKE] - empty0, pokes = ws[HWS_MW_POKE] - poke0;
    for (int i = 0; i < CHURN_WAITERS; i++) signal_ev(ch_e[i]);
    for (int i = 0; i < CHURN_WAITERS; i++) WaitForSingleObject(th[i], 10000), CloseHandle(th[i]);
    printf("info churn: %d releases of a semaphore no WaitAny waits for, %d WaitAny asleep: %.0f ns a release, %lld pokes, "
           "%lld wake-ups with nothing ready (%s)\n", CHURN_N, CHURN_WAITERS, (double)(t1 - t0) / CHURN_N, (long long)pokes,
           (long long)empty, targeted ? "targeted" : "old rule");
    expect("churn: each WaitAny woke with its own event at the end", ch_ok == CHURN_WAITERS, "%ld", (long)ch_ok);
    if (targeted) expect("churn (targeted): no WaitAny woken by changes it does not wait for", empty == 0 && pokes == 0,
                         "%lld empty, %lld pokes", (long long)empty, (long long)pokes);
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IONBF, 0);
    if (argc != 3) {
        fprintf(stderr, "usage: waitany_targeted_test <targeted 0|1> <noclear 0|1>\n");
        return 2;
    }
    const int targeted = atoi(argv[1]), noclear = atoi(argv[2]);
    if (!VirtualAlloc(A64_MEM, 1 << 20, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE)) { puts("no guest memory"); return 2; }
    self_thread = &th_main;
    basics(noclear);
    load(targeted, noclear);
    churn(targeted);
    expect(targeted ? "the targeted line is logged once" : "no targeted line", targeted_lines == (targeted ? 1 : 0),
           "%ld", (long)targeted_lines);
    expect(noclear ? "the noclear line is logged once" : "no noclear line", noclear_lines == (noclear ? 1 : 0), "%ld",
           (long)noclear_lines);
    printf(fails ? "%d FAILED\n" : "ALL PASSED\n", fails);
    return fails != 0;
}
