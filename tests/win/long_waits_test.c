/* HOS_LONG_WAITS (host/nn_os_sync.c) without the game: a condition-variable wait, a light-event wait and a plain event
   wait that another thread ends after 400 ms, with host/nn_os_sync.c linked in and the rest of the host stubbed.
   tests/win/long_waits.py runs it with the switch unset, 0, 1 and 100.
   long_waits_test <limit ms expected: 0 = off> */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include "hos.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void imp__ZN2nn2os15InitializeMutexEPNS0_9MutexTypeEbi(Ctx *c);
void imp__ZN2nn2os9LockMutexEPNS0_9MutexTypeE(Ctx *c);
void imp__ZN2nn2os11UnlockMutexEPNS0_9MutexTypeE(Ctx *c);
void imp__ZN2nn2os27InitializeConditionVariableEPNS0_21ConditionVariableTypeE(Ctx *c);
void imp__ZN2nn2os23SignalConditionVariableEPNS0_21ConditionVariableTypeE(Ctx *c);
void imp__ZN2nn2os26BroadcastConditionVariableEPNS0_21ConditionVariableTypeE(Ctx *c);
void imp__ZN2nn2os21WaitConditionVariableEPNS0_21ConditionVariableTypeEPNS0_9MutexTypeE(Ctx *c);
void imp__ZN2nn2os15InitializeEventEPNS0_9EventTypeEbNS0_14EventClearModeE(Ctx *c);
void imp__ZN2nn2os11SignalEventEPNS0_9EventTypeE(Ctx *c);
void imp__ZN2nn2os9WaitEventEPNS0_9EventTypeE(Ctx *c);
void imp__ZN2nn2os20InitializeLightEventEPNS0_14LightEventTypeEbNS0_14EventClearModeE(Ctx *c);
void imp__ZN2nn2os16SignalLightEventEPNS0_14LightEventTypeE(Ctx *c);
void imp__ZN2nn2os14WaitLightEventEPNS0_14LightEventTypeE(Ctx *c);

/* ---- the host, stubbed ---------------------------------------------------------------------------------------- */
struct HosThread { const char *name; };
static _Thread_local HosThread *self_thread;
HosThread *hos_self(void) { return self_thread; }
const char *hos_thread_name(HosThread *t) { return t ? t->name : "none"; }
int hos_trace;
static SRWLOCK lines_lk = SRWLOCK_INIT;
static char lines[64][400];
static int nlines;
void hos_log(const char *fmt, ...) {
    char line[400];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    printf("log: %s\n", line);
    AcquireSRWLockExclusive(&lines_lk);
    if (nlines < 64) strcpy(lines[nlines], line);
    nlines++;
    ReleaseSRWLockExclusive(&lines_lk);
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
int hos_ws_on(void) { return 0; }
void hos_ws_count(int which, int64_t ns) { (void)which, (void)ns; }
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
    char detail[400] = "";
    if (!ok && fmt) {
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(detail, sizeof detail, fmt, ap);
        va_end(ap);
    }
    printf("%-4s %s%s%s\n", ok ? "ok" : "FAIL", what, ok ? "" : ": ", detail);
    if (!ok) fails++;
}
/* the logged line that contains every one of the given parts, or NULL */
static const char *line_with(const char *a, const char *b, const char *d) {
    for (int i = 0; i < nlines && i < 64; i++)
        if (strstr(lines[i], a) && (!b || strstr(lines[i], b)) && (!d || strstr(lines[i], d))) return lines[i];
    return NULL;
}

/* ---- the HLEs as the game calls them, with a guest caller (lr) ------------------------------------------------ */
static uint64_t call(void (*fn)(Ctx *), uint64_t a0, uint64_t a1, uint64_t a2, uint64_t lr) {
    Ctx c = {0};
    c.x[0] = a0, c.x[1] = a1, c.x[2] = a2, c.x[30] = lr;
    fn(&c);
    return c.x[0];
}
#define LR_WAIT_CV 0x84788cd4ull
#define LR_SIGNAL_CV 0x8a11bee0ull
#define LR_WAIT_EV 0x84790010ull
#define LR_SIGNAL_EV 0x8a22c0d0ull
static const uint64_t MUTEX = 0x200000100ull, CV = 0x200000200ull, EV = 0x200000300ull, LEV = 0x200000400ull;

typedef struct { int what; int delay_ms; } Later;   /* what: 0 cv signal, 1 cv broadcast, 2 event, 3 light event */
static HosThread th_main = {"MainThread"}, th_render = {"GXRenderThread"};
static DWORD WINAPI later_main(void *p) {
    Later *l = (Later *)p;
    self_thread = &th_render;
    Sleep((DWORD)l->delay_ms);
    switch (l->what) {
    case 0:
    case 1:
        call(imp__ZN2nn2os9LockMutexEPNS0_9MutexTypeE, MUTEX, 0, 0, LR_SIGNAL_CV);
        call(l->what ? imp__ZN2nn2os26BroadcastConditionVariableEPNS0_21ConditionVariableTypeE
                     : imp__ZN2nn2os23SignalConditionVariableEPNS0_21ConditionVariableTypeE,
             CV, 0, 0, LR_SIGNAL_CV);
        call(imp__ZN2nn2os11UnlockMutexEPNS0_9MutexTypeE, MUTEX, 0, 0, LR_SIGNAL_CV);
        break;
    case 2: call(imp__ZN2nn2os11SignalEventEPNS0_9EventTypeE, EV, 0, 0, LR_SIGNAL_EV); break;
    case 3: call(imp__ZN2nn2os16SignalLightEventEPNS0_14LightEventTypeE, LEV, 0, 0, LR_SIGNAL_EV); break;
    }
    return 0;
}
/* MainThread waits; GXRenderThread ends the wait after delay_ms. Returns how long the wait took (ms). */
static double wait_ended_by_other(int what, int delay_ms) {
    Later l = {what, delay_ms};
    const int64_t t0 = hos_now_ns();
    HANDLE h = CreateThread(NULL, 0, later_main, &l, 0, NULL);
    if (what <= 1) {
        call(imp__ZN2nn2os9LockMutexEPNS0_9MutexTypeE, MUTEX, 0, 0, LR_WAIT_CV);
        call(imp__ZN2nn2os21WaitConditionVariableEPNS0_21ConditionVariableTypeEPNS0_9MutexTypeE, CV, MUTEX, 0, LR_WAIT_CV);
        call(imp__ZN2nn2os11UnlockMutexEPNS0_9MutexTypeE, MUTEX, 0, 0, LR_WAIT_CV);
    } else if (what == 2) {
        call(imp__ZN2nn2os9WaitEventEPNS0_9EventTypeE, EV, 0, 0, LR_WAIT_EV);
    } else {
        call(imp__ZN2nn2os14WaitLightEventEPNS0_14LightEventTypeE, LEV, 0, 0, LR_WAIT_EV);
    }
    WaitForSingleObject(h, INFINITE);
    CloseHandle(h);
    return (double)(hos_now_ns() - t0) / 1e6;
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IONBF, 0);
    if (argc != 2) {
        fprintf(stderr, "usage: long_waits_test <limit ms expected, 0 = off>\n");
        return 2;
    }
    const long limit = atol(argv[1]);
    if (!VirtualAlloc(A64_MEM, 1 << 20, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE)) { puts("no guest memory"); return 2; }
    self_thread = &th_main;
    call(imp__ZN2nn2os15InitializeMutexEPNS0_9MutexTypeEbi, MUTEX, 0, 0, 0);
    call(imp__ZN2nn2os27InitializeConditionVariableEPNS0_21ConditionVariableTypeE, CV, 0, 0, 0);
    call(imp__ZN2nn2os15InitializeEventEPNS0_9EventTypeEbNS0_14EventClearModeE, EV, 0, 1, 0);
    call(imp__ZN2nn2os20InitializeLightEventEPNS0_14LightEventTypeEbNS0_14EventClearModeE, LEV, 0, 1, 0);
    /* the wait lasts 400 ms; with a limit of 100 ms it is logged, with 5000 (HOS_LONG_WAITS=1) it is not */
    const int logs = limit > 0 && limit < 400;
    const char *names[4] = {"condition variable (Signal)", "condition variable (Broadcast)", "plain event", "light event"};
    for (int what = 0; what < 4; what++) {
        const int before = nlines;
        const double took = wait_ended_by_other(what, 400);
        char name[128];
        snprintf(name, sizeof name, "%s: the wait ends when the other thread signals (%.0f ms)", names[what], took);
        expect(name, took >= 350 && took < 3000, "took %.0f ms", took);
        const int added = nlines - before;
        if (!logs) {
            snprintf(name, sizeof name, "%s: no line (%s)", names[what], limit ? "limit over the wait" : "off");
            expect(name, added == 0, "%d lines", added);
            continue;
        }
        char want_block[160], want_came[160], key[32], lr_wait[32], lr_sig[80], ms[32];
        const uint64_t k = what <= 1 ? CV : what == 2 ? EV : LEV;
        snprintf(key, sizeof key, "%#llx", (unsigned long long)k);
        snprintf(lr_wait, sizeof lr_wait, "lr %#llx", what <= 1 ? LR_WAIT_CV : LR_WAIT_EV);
        snprintf(lr_sig, sizeof lr_sig, "signaled by GXRenderThread (lr %#llx)", what <= 1 ? LR_SIGNAL_CV : LR_SIGNAL_EV);
        snprintf(ms, sizeof ms, "blocked %ld ms", limit);
        snprintf(want_block, sizeof want_block, "wait: MainThread %s on %s", ms,
                 what <= 1 ? "condition variable" : what == 2 ? "a plain event" : "a light event");
        snprintf(want_came, sizeof want_came, "wait: MainThread's %s",
                 what <= 1 ? "condition variable" : what == 2 ? "plain event" : "light event");
        snprintf(name, sizeof name, "%s: a line at the limit names the thread, the object and the waiting caller", names[what]);
        expect(name, line_with(want_block, key, lr_wait) != NULL, "no line with '%s', '%s', '%s'", want_block, key, lr_wait);
        if (what <= 1) {
            snprintf(name, sizeof name, "%s: and the mutex", names[what]);
            char mtx[48];
            snprintf(mtx, sizeof mtx, "(mutex %#llx", (unsigned long long)MUTEX);
            expect(name, line_with(want_block, key, mtx) != NULL, "no '%s'", mtx);
        }
        snprintf(name, sizeof name, "%s: the end names the signaling thread and its caller", names[what]);
        const char *came = line_with(want_came, key, lr_sig);
        expect(name, came != NULL, "no line with '%s', '%s', '%s'", want_came, key, lr_sig);
        double after = 0;
        if (came) {
            const char *a = strstr(came, "came after ");
            if (a) after = atof(a + 11);
        }
        snprintf(name, sizeof name, "%s: and how long the whole wait took (%.0f ms)", names[what], after);
        expect(name, after >= 350 && after < 3000, "%.0f ms", after);
        expect("two lines per long wait", added == 2, "%d lines", added);
    }
    /* a short wait (under the limit) is never logged */
    if (limit > 0) {
        const int before = nlines;
        wait_ended_by_other(0, 10);
        expect("a 10 ms condition-variable wait: no line", nlines == before, "%d lines", nlines - before);
    }
    printf(fails ? "%d FAILED\n" : "ALL PASSED\n", fails);
    return fails != 0;
}
