/* The hand-off rule's cost in HOS_HANDOFF_STATS / HOS_MUTEX_TRACE (host/nn_os_sync.c mutex_barred_note) without the
   game: host/nn_os_sync.c linked in, the rest of the host stubbed. tests/win/handoff_barred.cmd runs it under several
   switch sets and says what to expect.

   The scene: A holds the mutex; B waits for it and is slow to run once woken (60 ms); A unlocks, which reserves the
   free mutex for B; 10 ms later C asks for it and, with the hand-off rule, is refused while it is free and waits until
   B has had it. Then D waits while A holds it again (no refusal while free).
   handoff_barred_test <C's waits counted as barred: 0|1> <trace lines: off | on | barred (C's refusal named too)> */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include "hos.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void imp__ZN2nn2os15InitializeMutexEPNS0_9MutexTypeEbi(Ctx *c);
void imp__ZN2nn2os9LockMutexEPNS0_9MutexTypeE(Ctx *c);
void imp__ZN2nn2os11UnlockMutexEPNS0_9MutexTypeE(Ctx *c);

/* ---- the host, stubbed (each test thread is a HosThread of its own: the mutex owner is one) -------------------- */
struct HosThread { const char *name; int slow_wake; };
static _Thread_local HosThread *self_thread;
HosThread *hos_self(void) { return self_thread; }
const char *hos_thread_name(HosThread *t) { return t ? t->name : "none"; }
int hos_trace;
static SRWLOCK log_lk = SRWLOCK_INIT;
static char log_text[16384];
void hos_log(const char *fmt, ...) {
    char line[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    AcquireSRWLockExclusive(&log_lk);
    printf("log: %s\n", line);
    strncat(log_text, line, sizeof log_text - strlen(log_text) - 2);
    strcat(log_text, "\n");
    ReleaseSRWLockExclusive(&log_lk);
}
int64_t hos_now_ns(void) {
    static LARGE_INTEGER f;
    LARGE_INTEGER t;
    if (!f.QuadPart) QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&t);
    return (int64_t)((double)t.QuadPart * 1e9 / (double)f.QuadPart);
}
void hos_sleep_ns(int64_t ns) { Sleep((DWORD)(ns / 1000000)); }
/* B, once woken, runs only 60 ms later (a woken waiter the OS has not run yet): the window the rule bars C in */
int hos_cv_sleep(void *cv, void *lk, unsigned ms) {
    const BOOL r = SleepConditionVariableSRW((PCONDITION_VARIABLE)cv, (PSRWLOCK)lk, ms, 0);
    if (self_thread && self_thread->slow_wake) {
        self_thread->slow_wake = 0;
        ReleaseSRWLockExclusive((PSRWLOCK)lk);
        Sleep(60);
        AcquireSRWLockExclusive((PSRWLOCK)lk);
    }
    return r;
}
int hos_parallel_on(void) { return 0; }
void hos_thread_set_wait(HosThread *t, const char *what, uint64_t o) { (void)t; (void)what; (void)o; }
void hos_thread_clear_wait(HosThread *t) { (void)t; }
const char *hos_thread_get_wait(HosThread *t, uint64_t *o) { (void)t; if (o) *o = 0; return NULL; }
void hos_thread_backtrace(HosThread *t, char *buf, size_t cap) { (void)t; if (cap) buf[0] = 0; }
void hos_threads_dump(void) {}
void hos_vcore_checkpoint(void) {}
int hos_vcore_active;
int hos_ws_on(void) {
    static int on = -1;
    if (on < 0) on = getenv("HOS_HANDOFF_STATS") && atoi(getenv("HOS_HANDOFF_STATS")) != 0;
    return on;
}
void hos_ws_wake(const char *what, int64_t ns) { (void)what; (void)ns; }
void hos_ws_spin(const char *what, int64_t ns, int ok, int64_t iters) { (void)what; (void)ns; (void)ok; (void)iters; }
void hos_ws_spin_lost(const char *what) { (void)what; }
/* the counters under test */
static volatile LONG part_n[4], count_n;
static int64_t part_ns[4], count_ns;
void hos_ws_part(const char *what, int64_t ns) {
    const int who = self_thread ? self_thread->name[0] - 'A' : 3;
    if (!strcmp(what, "mutex wait: refused while free (hand-off rule)") && who >= 0 && who < 4) {
        InterlockedIncrement(&part_n[who]);
        part_ns[who] += ns;
    } else {
        printf("unexpected part kind %s\n", what);
    }
}
void hos_ws_count(int which, int64_t ns) {
    if (which == HWS_MUTEX_BARRED_WAIT) InterlockedIncrement(&count_n), count_ns += ns;
}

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

/* ---- the scene ------------------------------------------------------------------------------------------------- */
static const uint64_t MUTEX = 0x100001000ULL;
static void lock(void) { Ctx c = {0}; c.x[0] = MUTEX; c.x[30] = 0x81234560; imp__ZN2nn2os9LockMutexEPNS0_9MutexTypeE(&c); }
static void unlock(void) { Ctx c = {0}; c.x[0] = MUTEX; imp__ZN2nn2os11UnlockMutexEPNS0_9MutexTypeE(&c); }

static HosThread th_a = {"A", 0}, th_b = {"B", 1}, th_c = {"C", 0}, th_d = {"D", 0};
static HANDLE a_go_unlock, a_locked, a_go_relock, a_relocked;
static DWORD WINAPI run_a(void *p) {
    (void)p;
    self_thread = &th_a;
    lock();
    SetEvent(a_locked);
    WaitForSingleObject(a_go_unlock, INFINITE);
    unlock();
    WaitForSingleObject(a_go_relock, INFINITE);
    lock();
    SetEvent(a_relocked);
    Sleep(40);   /* (D waits on a held mutex meanwhile) */
    unlock();
    return 0;
}
static DWORD WINAPI run_waiter(void *p) {
    self_thread = (HosThread *)p;
    lock();
    Sleep(20);   /* (holds it a little) */
    unlock();
    return 0;
}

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

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IONBF, 0);
    if (argc != 3 || (strcmp(argv[2], "off") && strcmp(argv[2], "on") && strcmp(argv[2], "barred"))) {
        fprintf(stderr, "usage: handoff_barred_test <C's waits counted as barred: 0|1> <trace lines: off|on|barred>\n");
        return 2;
    }
    const int want_c = atoi(argv[1]), want_trace = strcmp(argv[2], "off") != 0, want_named = !strcmp(argv[2], "barred");
    Ctx c = {0};
    c.x[0] = MUTEX, c.x[1] = 0, c.x[2] = 0;
    imp__ZN2nn2os15InitializeMutexEPNS0_9MutexTypeEbi(&c);
    a_go_unlock = CreateEventA(NULL, FALSE, FALSE, NULL), a_locked = CreateEventA(NULL, FALSE, FALSE, NULL);
    a_go_relock = CreateEventA(NULL, FALSE, FALSE, NULL), a_relocked = CreateEventA(NULL, FALSE, FALSE, NULL);

    HANDLE ha = CreateThread(NULL, 0, run_a, NULL, 0, NULL);
    WaitForSingleObject(a_locked, INFINITE);
    HANDLE hb = CreateThread(NULL, 0, run_waiter, &th_b, 0, NULL);
    Sleep(40);   /* (B asleep in its wait) */
    SetEvent(a_go_unlock);   /* reserved for B, who runs 60 ms later */
    Sleep(10);
    HANDLE hc = CreateThread(NULL, 0, run_waiter, &th_c, 0, NULL);   /* barred while free, with the rule */
    WaitForSingleObject(hb, 5000);
    WaitForSingleObject(hc, 5000);
    SetEvent(a_go_relock);
    WaitForSingleObject(a_relocked, INFINITE);
    HANDLE hd = CreateThread(NULL, 0, run_waiter, &th_d, 0, NULL);   /* waits on a held mutex: not barred */
    WaitForSingleObject(hd, 5000);
    WaitForSingleObject(ha, 5000);

    char why[160];
    snprintf(why, sizeof why, "C: %d wait(s) refused while free (got %ld, %.1f ms)", want_c, (long)part_n[2],
             part_ns[2] / 1e6);
    expect(why, part_n[2] == want_c && (!want_c || part_ns[2] > 20000000), NULL);
    expect("A, B, D: no wait refused while free", !part_n[0] && !part_n[1] && !part_n[3], "A %ld B %ld D %ld",
           (long)part_n[0], (long)part_n[1], (long)part_n[3]);
    snprintf(why, sizeof why, "global: %d barred wait(s) counted (got %ld, %.1f ms)", want_c, (long)count_n, count_ns / 1e6);
    expect(why, count_n == want_c && count_ns == part_ns[2], NULL);
    const int t_b = strstr(log_text, "held by A\n") != NULL;
    const int t_c = strstr(log_text, "held by nobody (free, owed to a woken waiter); refused while free (hand-off rule)") != NULL;
    if (want_trace) {
        expect("trace: B's wait, held by A", t_b, "%s", log_text);
        expect(want_named ? "trace: C's wait, free and owed, refused" : "trace: no refusal line",
               want_named ? t_c : !t_c, "%s", log_text);
    } else {
        expect("no trace lines", !strstr(log_text, "waited"), "%s", log_text);
    }
    printf(fails ? "%d FAILED\n" : "ALL PASSED\n", fails);
    return fails != 0;
}
