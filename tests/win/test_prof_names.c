/* Windows host test for host/win/prof.c's thread names: a thread with neither a guest name nor a description is listed
   as "tid <id> @<module>+<RVA>" (its start address), a described thread by its description, a guest thread by its guest
   name; with HOS_PROFILE an unnamed thread over half a core gets a "prof: unnamed busy thread" line whose stack holds its
   loop. No game, no image: prof.c is included whole, with the four host functions it calls stubbed.

   Build and run from the repo root after scripts\win_env.cmd (a64.h needs the lift's generated headers: <work>\sa\gen):
     clang --target=x86_64-pc-windows-msvc -fms-extensions -D_CRT_SECURE_NO_WARNINGS -mcx16 -O2 -g0 -Ihost
       -I<work>\sa\gen tests/win/test_prof_names.c -fuse-ld=lld -o <folder>\test_prof_names.exe
     <folder>\test_prof_names.exe
   Prints PASS / FAIL per check and exits 0 only when all pass. */
#include "../../host/win/prof.c"
#include <process.h>

/* ---- stubs of the host functions prof.c calls ---- */
static SRWLOCK log_lock_t = SRWLOCK_INIT;
static char log_buf[1 << 16];
static size_t log_len;
void hos_log(const char *fmt, ...) {
    char line[2048];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    AcquireSRWLockExclusive(&log_lock_t);
    const size_t n = strlen(line);
    if (log_len + n + 2 < sizeof log_buf) {
        memcpy(log_buf + log_len, line, n);
        log_len += n;
        log_buf[log_len++] = '\n';
        log_buf[log_len] = 0;
    }
    ReleaseSRWLockExclusive(&log_lock_t);
}
int64_t hos_now_ns(void) {
    static LARGE_INTEGER f;
    LARGE_INTEGER c;
    if (!f.QuadPart) QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&c);
    return (int64_t)((double)c.QuadPart * 1e9 / (double)f.QuadPart);
}
void hos_handoff_report(double wall_ns) { (void)wall_ns; }
static HANDLE main_handle;
int hos_thread_handles(HANDLE *out, const char **names, int max) {
    if (max < 1) return 0;
    out[0] = main_handle;
    names[0] = "MainThread";
    return 1;
}

/* ---- the threads ---- */
static volatile LONG stop;
static volatile uint64_t spins;
__declspec(noinline) static DWORD WINAPI spin_main(void *p) {   /* (a loop with no calls: the leaf is in here) */
    (void)p;
    while (!stop) spins++;
    return 0;
}
static DWORD WINAPI quiet_main(void *p) {
    (void)p;
    SetThreadDescription(GetCurrentThread(), L"named one");
    while (!stop) Sleep(5);
    return 0;
}
static unsigned __stdcall crt_main(void *p) {
    (void)p;
    while (!stop) Sleep(5);
    return 0;
}

static int failed;
static void check(int ok, const char *what) {
    printf("%s: %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) failed = 1;
}
static const Task *find(const Task *t, int n, DWORD tid) {
    for (int i = 0; i < n; i++)
        if (t[i].tid == tid) return &t[i];
    return NULL;
}

int main(void) {
    DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &main_handle, 0, FALSE,
                    DUPLICATE_SAME_ACCESS);
    DWORD spin_tid = 0, quiet_tid = 0;
    unsigned crt_tid = 0;
    HANDLE spin = CreateThread(NULL, 0, spin_main, NULL, 0, &spin_tid);
    HANDLE quiet = CreateThread(NULL, 0, quiet_main, NULL, 0, &quiet_tid);
    HANDLE crt = (HANDLE)_beginthreadex(NULL, 0, crt_main, NULL, 0, &crt_tid);
    Sleep(100);

    static Task t[512];
    const int n = tasks(t, 512);
    const uintptr_t exe = exe_base();
    char exe_name[MAX_PATH], want[160];
    const DWORD len = GetModuleFileNameA(NULL, exe_name, sizeof exe_name);
    const char *slash = strrchr(exe_name, '\\');
    const char *exe_file = len ? (slash ? slash + 1 : exe_name) : "?";

    const Task *s = find(t, n, spin_tid), *q = find(t, n, quiet_tid), *c = find(t, n, crt_tid),
               *m = find(t, n, GetCurrentThreadId());
    snprintf(want, sizeof want, "tid %lu @%s+%llx", (unsigned long)spin_tid, exe_file,
             (unsigned long long)((uintptr_t)spin_main - exe));
    printf("unnamed CreateThread: %s (want %s)\n", s ? s->name : "(not listed)", want);
    check(s && !s->guest && !strcmp(s->name, want), "an unnamed thread is named by its start address, module+RVA");
    check(q && !strcmp(q->name, "named one"), "a described thread keeps its description");
    printf("unnamed _beginthreadex: %s\n", c ? c->name : "(not listed)");
    check(c && !strncmp(c->name, "tid ", 4) && strchr(c->name, '@') && strchr(c->name, '+'),
          "a C runtime thread gets a module+RVA too (the runtime's thread start)");
    check(m && m->guest && !strcmp(m->name, "MainThread"), "a guest thread keeps its guest name");
    const int n2 = tasks(t, 512);
    s = find(t, n2, spin_tid);
    check(s && !strcmp(s->name, want), "the label is the same on the next listing (remembered)");

    /* HOS_PROFILE=1: the prof thread's own lines over two intervals */
    _putenv("HOS_PROFILE=1");
    hos_prof_start();
    Sleep(2600);
    AcquireSRWLockExclusive(&log_lock_t);
    char *logcopy = _strdup(log_buf);
    ReleaseSRWLockExclusive(&log_lock_t);
    char busy[200];
    snprintf(busy, sizeof busy, "prof: unnamed busy thread %s,", want);
    const char *line = strstr(logcopy, busy);
    check(strstr(logcopy, "prof: busiest threads") && strstr(logcopy, want), "the busiest-threads line uses the label");
    check(line != NULL, "a thread over half a core gets an unnamed-busy line");
    int in_loop = 0;
    if (line) {
        const char *end = strchr(line, '\n');
        char frame[160];
        for (const char *p = strstr(line, "leaf first:"); p && (!end || p < end); p = strchr(p + 1, ' ')) {
            unsigned long long rva = 0;
            if (sscanf(p, " %159[^+ ]+%llx", frame, &rva) == 2 && !strcmp(frame, exe_file) &&
                rva >= (uintptr_t)spin_main - exe && rva < (uintptr_t)spin_main - exe + 0x100)
                in_loop = 1;
        }
        printf("%.*s\n", end ? (int)(end - line) : (int)strlen(line), line);
    }
    check(in_loop, "its stack has a frame inside the spinning function");
    char quiet_id[32];
    snprintf(quiet_id, sizeof quiet_id, "tid %lu ", (unsigned long)quiet_tid);
    check(!strstr(logcopy, quiet_id), "a described thread is never listed by its id");

    stop = 1;
    WaitForSingleObject(spin, 2000);
    WaitForSingleObject(quiet, 2000);
    WaitForSingleObject(crt, 2000);
    printf("%s\n", failed ? "FAILED" : "ALL PASSED");
    fflush(stdout);
    ExitProcess(failed ? 1 : 0);   /* (the prof thread runs forever) */
}
