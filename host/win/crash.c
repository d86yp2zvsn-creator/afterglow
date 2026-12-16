/* HOS_CRASH_REPORT=1 (off by default; the launcher turns it on): on a FATAL, an abort() or an unhandled exception,
   afterglow_crash.txt beside the game (the one before kept as afterglow_crash.1.txt), for testers to send in: the build,
   the thread, guest lr / sp / backtrace, the host exception and stack as module + offset (with the lifted function each
   frame is in), the knobs, and the last 200 log lines. No memory, save contents or minidump are written. Values of knobs
   whose names look secret (or are listed in HOS_CRASH_HIDE=NAME,NAME) are hidden, also where they appear in a log line,
   and every \Users\<name>\ becomes \Users\<user>\. The report is built in static buffers: a crash may hold the heap lock. */
#include "hos.h"
#include "hos_paths.h"
#include <signal.h>

extern const uint32_t a64_fn_count;
extern const uint32_t a64_fn_addr[];
extern const A64Fn a64_fn_ptr[];
extern char **_environ;

int hos_crash_on;   /* (hos_log: one branch when off) */

enum { RING = 200, LINE = 1100, REPORT_CAP = 1 << 20, HIDE = 64, HIDE_LEN = 160, FRAMES = 32, THREADS_CAP = 192 << 10 };
size_t hos_thread_crash_text(char *out, size_t cap, const HosThread *crashing);   /* (dt17, hos_thread.c) */
static char ring[RING][LINE];
static uint64_t ring_n;   /* (lines kept so far; the newest is ring[(ring_n - 1) % RING]) */
static SRWLOCK ring_lock = SRWLOCK_INIT;
static const char *build = "unknown";
static char crash_path[MAX_PATH + 32];
static char hide_names[512];   /* (HOS_CRASH_HIDE, read at the start: getenv may take a lock a crash holds) */
static LPTOP_LEVEL_EXCEPTION_FILTER prev_filter;

void hos_crash_line(const char *line) {
    AcquireSRWLockExclusive(&ring_lock);
    char *s = ring[ring_n % RING];
    size_t n = strlen(line);
    if (n >= LINE) n = LINE - 1;
    memcpy(s, line, n);
    s[n] = 0;
    ring_n++;
    ReleaseSRWLockExclusive(&ring_lock);
}

/* ---- the report text, in two static buffers: raw, then scrubbed ---- */
static char raw[REPORT_CAP], out[2 * REPORT_CAP];
static size_t raw_len;
static void put(const char *fmt, ...) {
    if (raw_len >= sizeof raw - 1) return;
    va_list ap;
    va_start(ap, fmt);
    const int n = vsnprintf(raw + raw_len, sizeof raw - raw_len, fmt, ap);
    va_end(ap);
    if (n > 0) raw_len += (size_t)n < sizeof raw - raw_len ? (size_t)n : sizeof raw - raw_len - 1;
}

static int lower(int c) { return c >= 'A' && c <= 'Z' ? c + 32 : c; }
static int same_ci(const char *a, const char *b, size_t n) {   /* (ASCII letters folded; other bytes exact) */
    for (size_t i = 0; i < n; i++)
        if (lower((unsigned char)a[i]) != lower((unsigned char)b[i])) return 0;
    return 1;
}
static int contains_ci(const char *s, size_t n, const char *word) {
    const size_t w = strlen(word);
    for (size_t i = 0; i + w <= n; i++)
        if (same_ci(s + i, word, w)) return 1;
    return 0;
}

/* values to hide: of every variable whose name looks secret or is named in HOS_CRASH_HIDE */
static char hide[HIDE][HIDE_LEN];
static int nhide;
static int secret_name(const char *name, size_t n) {
    static const char *const words[] = {"KEY", "SECRET", "TICKET", "PASS", "TOKEN", "NPLN", "AUTH", "COOKIE", "CRED", "NSA",
                                        "ACCOUNT", "NICK"};
    /* (the launcher's --online-package settings, H3's list, also when the game is started without the launcher) */
    static const char *const online[] = {"EDEN_NX2_DUSK_TOKEN", "EDEN_NX2_DUSK_SELF_KEY", "EDEN_NX2_DUSK_CONSOLE",
                                         "EDEN_NX2_DUSK_SERVER_ID", "EDEN_NX2_DUSK_SHARE", "EDEN_NX2_ONLINE_SERVER",
                                         "HOS_NPLN_CA", "EDEN_NX2_PLUGIN", "EDEN_APPDATA_ROAMING", "AG_BRIDGE_FRONTDOOR",
                                         "AG_BRIDGE_RELAY", "HOS_NPLN_CODE", "HOS_NPLN_SECRET", "HOS_NSA_ID"};
    for (size_t i = 0; i < sizeof words / sizeof *words; i++)
        if (contains_ci(name, n, words[i])) return 1;
    for (size_t i = 0; i < sizeof online / sizeof *online; i++)
        if (strlen(online[i]) == n && same_ci(online[i], name, n)) return 1;
    const char *list = hide_names;
    while (list && *list) {
        const char *end = strchr(list, ',');
        const size_t len = end ? (size_t)(end - list) : strlen(list);
        if (len == n && same_ci(list, name, n)) return 1;
        list = end ? end + 1 : NULL;
    }
    return 0;
}
static void add_hidden(const char *v, size_t n) {
    if (n < 4 || n >= HIDE_LEN || nhide >= HIDE) return;   /* (shorter ones would blank half the log) */
    memcpy(hide[nhide], v, n);
    hide[nhide++][n] = 0;
}
static void collect_hidden(void) {
    nhide = 0;
    for (char **e = _environ; e && *e; e++) {
        const char *eq = strchr(*e, '=');
        if (!eq || eq == *e || !secret_name(*e, (size_t)(eq - *e))) continue;
        const char *v = eq + 1;
        size_t n = strlen(v);
        add_hidden(v, n);
        /* (a hex id is logged as %#llx: also without 0x and leading zeros) */
        size_t i = (n > 2 && v[0] == '0' && (v[1] == 'x' || v[1] == 'X')) ? 2 : 0, j = i;
        while (j < n && ((v[j] >= '0' && v[j] <= '9') || (lower(v[j]) >= 'a' && lower(v[j]) <= 'f'))) j++;
        if (j == n && j > i) {
            while (i < n - 1 && v[i] == '0') i++;
            if (i) add_hidden(v + i, n - i);
        }
    }
}

/* raw -> out: hidden values become (hidden), \Users\<name>\ becomes \Users\<user>\ */
static size_t scrub(void) {
    size_t o = 0;
    for (size_t i = 0; i < raw_len && o < sizeof out - 16;) {
        const char c = raw[i];
        if ((c == '\\' || c == '/') && i + 7 <= raw_len && same_ci(raw + i + 1, "users", 5) && (raw[i + 6] == '\\' || raw[i + 6] == '/')) {
            size_t k = i + 7;
            while (k < raw_len && raw[k] != '\\' && raw[k] != '/' && raw[k] != '\n' && raw[k] != '"' && raw[k] != ' ' &&
                   raw[k] != ')' && raw[k] != ';')
                k++;
            memcpy(out + o, raw + i, 7), o += 7;
            memcpy(out + o, "<user>", 6), o += 6;
            i = k;
            continue;
        }
        int hit = 0;
        for (int h = 0; h < nhide && !hit; h++) {
            const size_t n = strlen(hide[h]);
            if (i + n <= raw_len && same_ci(raw + i, hide[h], n)) {
                memcpy(out + o, "(hidden)", 8), o += 8;
                i += n;
                hit = 1;
            }
        }
        if (!hit) out[o++] = raw[i++];
    }
    return o;
}

/* ---- host addresses: module + offset, and the lifted function an exe address is in ---- */
static void put_module(uintptr_t pc) {
    HMODULE m = NULL;
    char path[MAX_PATH];
    if (!GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            (LPCSTR)pc, &m) || !m || !GetModuleFileNameA(m, path, sizeof path)) {
        put("%#llx", (unsigned long long)pc);
        return;
    }
    const char *b = strrchr(path, '\\');
    put("%s+%#llx", b ? b + 1 : path, (unsigned long long)(pc - (uintptr_t)m));
    if (m != GetModuleHandleA(NULL)) return;
    /* (between the nearest lifted function below and the next one above: inside the lower one) */
    uintptr_t below = 0, above = UINTPTR_MAX;
    uint32_t guest = 0;
    for (uint32_t i = 0; i < a64_fn_count; i++) {
        const uintptr_t f = (uintptr_t)a64_fn_ptr[i];
        if (f <= pc && f > below) below = f, guest = a64_fn_addr[i];
        else if (f > pc && f < above) above = f;
    }
    if (below && above != UINTPTR_MAX) put(" (lifted function %#x, host +%#llx)", guest, (unsigned long long)(pc - below));
}

static CONTEXT walk;   /* (static: on a stack overflow there is little stack left) */
static void put_stack(void) {
    int n = 0;
    __try {
        while (n < FRAMES && walk.Rip) {
            put("  ");
            put_module((uintptr_t)walk.Rip);
            put("\n");
            n++;
            DWORD64 image = 0;
            PRUNTIME_FUNCTION f = RtlLookupFunctionEntry(walk.Rip, &image, NULL);
            if (f) {
                void *data = NULL;
                DWORD64 frame = 0;
                RtlVirtualUnwind(UNW_FLAG_NHANDLER, image, walk.Rip, f, &walk, &data, &frame, NULL);
            } else {   /* (a leaf without unwind data: its return address is at rsp) */
                walk.Rip = *(const DWORD64 *)(uintptr_t)walk.Rsp;
                walk.Rsp += 8;
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        put("  (the stack could not be read further)\n");
    }
}

static const char *exception_name(DWORD code) {
    switch (code) {
    case EXCEPTION_ACCESS_VIOLATION: return "access violation";
    case EXCEPTION_ILLEGAL_INSTRUCTION: return "illegal instruction";
    case EXCEPTION_PRIV_INSTRUCTION: return "privileged instruction";
    case EXCEPTION_INT_DIVIDE_BY_ZERO: return "integer divide by zero";
    case EXCEPTION_STACK_OVERFLOW: return "stack overflow";
    case EXCEPTION_IN_PAGE_ERROR: return "in-page error (a file the memory maps could not be read)";
    case EXCEPTION_BREAKPOINT: return "breakpoint";
    case 0xE06D7363: return "C++ exception not caught";
    default: return "exception";
    }
}

/* ---- the report ---- */
static void write_report(const char *what, const EXCEPTION_RECORD *er, const CONTEXT *ctx, HosThread *self, DWORD tid,
                         Ctx *c) {
    raw_len = 0;
    SYSTEMTIME t;
    GetSystemTime(&t);
    put("Afterglow crash report (HOS_CRASH_REPORT=1). It holds no save contents or account name; secret-looking settings "
        "are hidden.\n");
    put("build: %s\n", build);
    put("time (UTC): %04u-%02u-%02u %02u:%02u:%02u\n", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
    if (er) {
        put("what: exception %#lx, %s", (unsigned long)er->ExceptionCode, exception_name(er->ExceptionCode));
        if ((er->ExceptionCode == EXCEPTION_ACCESS_VIOLATION || er->ExceptionCode == EXCEPTION_IN_PAGE_ERROR) &&
            er->NumberParameters >= 2) {
            const ULONG_PTR kind = er->ExceptionInformation[0], a = er->ExceptionInformation[1];
            put(": %s at %#llx", kind == 1 ? "write" : kind == 8 ? "execute" : "read", (unsigned long long)a);
            if (a >= A64_HOST_BASE && a - A64_HOST_BASE < HOS_GUEST_SPACE)
                put(" = guest %#llx", (unsigned long long)(a - A64_HOST_BASE));
        }
        put("\nhost pc: ");
        put_module((uintptr_t)er->ExceptionAddress);
        put("\n");
    } else {
        put("what: %s\n", what);
    }
    put("thread: %s, host thread %lu\n", self ? hos_thread_name(self) : "(not a game thread)", (unsigned long)tid);
    if (c) {
        put("guest: lr %#llx sp %#llx fp %#llx (a trap names its guest pc under what)\n", (unsigned long long)c->x[30],
            (unsigned long long)c->x[31], (unsigned long long)c->x[29]);
        static char bt[1024];
        if (self) hos_thread_backtrace(self, bt, sizeof bt), put("guest backtrace: %s\n", bt);
        /* (dt17) the lifted code keeps guest registers in host registers and locals between calls: the saved ones are older */
        put("guest registers, as this thread saved them at its last call out of lifted code (not at the faulting instruction):\n");
        for (int r = 0; r < 31; r++)
            put("%sx%d %#llx%s", r % 4 ? " " : "  ", r, (unsigned long long)c->x[r], r % 4 == 3 || r == 30 ? "\n" : "");
    }
    if (er && ctx) {   /* (dt17) at the fault itself: the host registers, which hold guest values inside lifted code */
        put("host registers at the exception:\n  rax %#llx rbx %#llx rcx %#llx rdx %#llx\n  rsi %#llx rdi %#llx rbp %#llx rsp %#llx\n"
            "  r8 %#llx r9 %#llx r10 %#llx r11 %#llx\n  r12 %#llx r13 %#llx r14 %#llx r15 %#llx\n",
            (unsigned long long)ctx->Rax, (unsigned long long)ctx->Rbx, (unsigned long long)ctx->Rcx, (unsigned long long)ctx->Rdx,
            (unsigned long long)ctx->Rsi, (unsigned long long)ctx->Rdi, (unsigned long long)ctx->Rbp, (unsigned long long)ctx->Rsp,
            (unsigned long long)ctx->R8, (unsigned long long)ctx->R9, (unsigned long long)ctx->R10, (unsigned long long)ctx->R11,
            (unsigned long long)ctx->R12, (unsigned long long)ctx->R13, (unsigned long long)ctx->R14, (unsigned long long)ctx->R15);
    }
    put("host stack, innermost first:\n");
    walk = *ctx;
    put_stack();
    {   /* (dt17) every game thread. Bounded and without waiting on a lock: see hos_thread_crash_text */
        static char tt[THREADS_CAP];
        size_t tn = 0;
        __try {
            tn = hos_thread_crash_text(tt, sizeof tt, self);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            tn = 0;
        }
        put("every game thread (not stopped for this, so a running thread's values may be a moment old; registers are those saved at "
            "the thread's last call out of lifted code):\n");
        if (tn) put("%.*s", (int)tn, tt);
        else put("(the threads could not be read)\n");
    }
    put("settings:");
    int any = 0;
    static const char *const prefixes[] = {"HOS_", "AG_", "RX_", "DUSK_", "EDEN_NX2_", "AFTERGLOW_", "SDL_"};
    for (char **e = _environ; e && *e; e++) {
        const char *eq = strchr(*e, '=');
        if (!eq) continue;
        int knob = 0;
        for (size_t i = 0; i < sizeof prefixes / sizeof *prefixes && !knob; i++)
            knob = !strncmp(*e, prefixes[i], strlen(prefixes[i]));
        if (!knob) continue;
        if (secret_name(*e, (size_t)(eq - *e))) put(" %.*s=(hidden)", (int)(eq - *e), *e);
        else put(" %s", *e);
        any = 1;
    }
    put("%s\n", any ? "" : " (none)");
    {
        const int locked = TryAcquireSRWLockExclusive(&ring_lock);   /* (a crash inside hos_crash_line: read it anyway) */
        const uint64_t n = ring_n, first = n > RING ? n - RING : 0;
        put("last %llu log lines (of %llu):\n", (unsigned long long)(n - first), (unsigned long long)n);
        for (uint64_t i = first; i < n; i++) {
            const char *s = ring[i % RING];
            const size_t len = strnlen(s, LINE - 1);
            put("%.*s%s", (int)len, s, len && s[len - 1] == '\n' ? "" : "\n");
        }
        if (locked) ReleaseSRWLockExclusive(&ring_lock);
    }
    collect_hidden();
    const size_t n = scrub();
    HANDLE f = CreateFileA(crash_path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    DWORD done = 0;
    const int ok = f != INVALID_HANDLE_VALUE && WriteFile(f, out, (DWORD)n, &done, NULL) && done == n;
    if (f != INVALID_HANDLE_VALUE) FlushFileBuffers(f), CloseHandle(f);
    char msg[MAX_PATH + 96];
    const int m = snprintf(msg, sizeof msg, ok ? "[hos] crash report: %s\n" : "[hos] crash report: %s could not be written\n",
                           crash_path);
    HANDLE err = GetStdHandle(STD_ERROR_HANDLE);
    if (err && err != INVALID_HANDLE_VALUE && m > 0) WriteFile(err, msg, (DWORD)m, &done, NULL);
}

/* one report per process: a second crash while it is written waits for it (or, on the writer's own thread, gives up) */
static volatile LONG writer;
static volatile LONG written;
static int begin(void) {
    const LONG me = (LONG)GetCurrentThreadId();
    const LONG was = InterlockedCompareExchange(&writer, me, 0);
    if (!was) return 1;
    if (was != me)
        for (int i = 0; i < 500 && !written; i++) Sleep(10);
    return 0;
}

static struct { EXCEPTION_POINTERS *e; HosThread *self; DWORD tid; Ctx *c; } pending;
static DWORD WINAPI report_thread(void *p) {   /* (a stack overflow's report runs on a thread with stack to spare) */
    (void)p;
    write_report(NULL, pending.e->ExceptionRecord, pending.e->ContextRecord, pending.self, pending.tid, pending.c);
    return 0;
}
static LONG WINAPI on_exception(EXCEPTION_POINTERS *e) {
    if (begin()) {
        pending.e = e;
        pending.self = hos_self();
        pending.tid = GetCurrentThreadId();
        pending.c = pending.self ? hos_ctx() : NULL;
        if (e->ExceptionRecord->ExceptionCode == EXCEPTION_STACK_OVERFLOW) {
            HANDLE t = CreateThread(NULL, 256 << 10, report_thread, NULL, 0, NULL);
            if (t) WaitForSingleObject(t, 10000), CloseHandle(t);
        } else {
            report_thread(NULL);
        }
        written = 1;
    }
    return prev_filter ? prev_filter(e) : EXCEPTION_CONTINUE_SEARCH;
}

static CONTEXT here;
static void on_abort(int sig) {
    (void)sig;
    if (begin()) {
        RtlCaptureContext(&here);
        HosThread *self = hos_self();
        write_report("abort() (an assert, std::terminate or the C runtime gave up)", NULL, &here, self, GetCurrentThreadId(),
                     self ? hos_ctx() : NULL);
        written = 1;
    }
}

void hos_crash_fatal(Ctx *c, const char *why) {
    if (!hos_crash_on || !begin()) return;
    static char what[1100];
    snprintf(what, sizeof what, "FATAL: %s", why);
    RtlCaptureContext(&here);
    HosThread *self = hos_self();
    write_report(what, NULL, &here, self, GetCurrentThreadId(), c ? c : self ? hos_ctx() : NULL);
    written = 1;
}

void hos_crash_init(const char *build_stamp) {
    const char *e = getenv("HOS_CRASH_REPORT");
    if (!e || strcmp(e, "1")) return;
    build = build_stamp;
    const char *h = getenv("HOS_CRASH_HIDE");
    snprintf(hide_names, sizeof hide_names, "%s", h ? h : "");
    DWORD n = hos_game_path_a(crash_path, MAX_PATH);
    while (n && crash_path[n - 1] != '\\' && crash_path[n - 1] != '/') n--;
    char before[MAX_PATH + 32];
    snprintf(before, sizeof before, "%.*safterglow_crash.1.txt", (int)n, crash_path);
    snprintf(crash_path + n, sizeof crash_path - n, "afterglow_crash.txt");
    MoveFileExA(crash_path, before, MOVEFILE_REPLACE_EXISTING);   /* (a report there is the run before's) */
    prev_filter = SetUnhandledExceptionFilter(on_exception);
    signal(SIGABRT, on_abort);
    hos_crash_on = 1;
    hos_log("crash: a crash writes %s (HOS_CRASH_REPORT=1)", crash_path);
}
