/* (windows) the host profilers of host/posix/prof.c, with the same variables and the same lines in the log and files:
   HOS_PROFILE=<seconds> (the busiest threads, and the CPU split game / render / host), HOS_THREAD_TIMES=<seconds>
   (threads over 5% of a core), HOS_SAMPLE=<thread name> + HOS_SAMPLE_FILE (one thread's stacks every millisecond) and
   HOS_SAMPLE_ALL=<path> (every guest thread and the renderer's, every 2 ms, while <path>.go exists).
   - CPU time per thread: GetThreadTimes (kernel + user) over a QueryPerformanceCounter interval;
   - a thread's stack: SuspendThread + GetThreadContext, then RtlLookupFunctionEntry / RtlVirtualUnwind on the .pdata
     clang writes; nothing is allocated or locked while the thread is held.
   Frames are written as <module>+<RVA> (the module's load base subtracted: the lld-link map's address less its base).
   HOS_WATCH (data breakpoints) is Linux only. */
#include "../hos.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <tlhelp32.h>

int hos_thread_handles(HANDLE *out, const char **names, int max);   /* hos_thread.c */
void hos_prof_start(void);

/* ---- the process's threads: id, CPU time, name (the guest thread's, else the thread's own: SetThreadDescription) ---- */
typedef struct { DWORD tid; uint64_t cpu_ns; char name[64]; int guest; } Task;

static uint64_t qpc_ns(void) { return (uint64_t)hos_now_ns(); }
static uint64_t thread_cpu_ns(HANDLE h) {
    FILETIME created, exited, kernel, user;
    if (!GetThreadTimes(h, &created, &exited, &kernel, &user)) return 0;
    const uint64_t k = (uint64_t)kernel.dwHighDateTime << 32 | kernel.dwLowDateTime;
    const uint64_t u = (uint64_t)user.dwHighDateTime << 32 | user.dwLowDateTime;
    return (k + u) * 100;   /* (100 ns units) */
}
static void thread_desc(HANDLE h, char *out, size_t cap) {
    PWSTR w = NULL;
    out[0] = 0;
    if (SUCCEEDED(GetThreadDescription(h, &w)) && w) {
        if (w[0]) WideCharToMultiByte(CP_UTF8, 0, w, -1, out, (int)cap, NULL, NULL);
        LocalFree(w);
    }
}
/* a code address as module + RVA: the module's file name and load base (one table for every profiler thread) */
typedef struct { uintptr_t base; char name[64]; } Module;
static Module mods[64];
static int nmods;
static SRWLOCK mods_lock = SRWLOCK_INIT;
static int module_of(uintptr_t pc, uintptr_t *base) {
    HMODULE m = NULL;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            (LPCWSTR)pc, &m) || !m) { *base = 0; return -1; }
    *base = (uintptr_t)m;
    AcquireSRWLockExclusive(&mods_lock);
    int found = -1;
    for (int i = 0; i < nmods && found < 0; i++)
        if (mods[i].base == *base) found = i;
    if (found < 0 && nmods < 64) {
        char path[MAX_PATH];
        const DWORD len = GetModuleFileNameA(m, path, sizeof path);
        const char *n = len ? path : "afterglow";
        const char *b = strrchr(n, '\\');
        mods[nmods].base = *base;
        snprintf(mods[nmods].name, sizeof mods[nmods].name, "%s", b ? b + 1 : n);
        found = nmods++;
    }
    ReleaseSRWLockExclusive(&mods_lock);
    return found;
}
static uintptr_t exe_base(void) { return (uintptr_t)GetModuleHandleW(NULL); }

/* A thread with neither a guest name nor a description is named by where it started: "tid <id> @<module>+<RVA>" (the
   address CreateThread was given; a std::thread's is the C runtime's thread_start in the module that made it: our exe,
   afterglow_vk.dll, a driver, ntdll for the system's thread pool). Resolve the RVA with the module's lld-link map (the map's
   address less its preferred base). Remembered per thread id and creation time. */
static uintptr_t thread_start_address(DWORD tid) {
    typedef LONG(NTAPI * QueryThread)(HANDLE, int, PVOID, ULONG, PULONG);
    static QueryThread query;
    if (!query) query = (QueryThread)(void *)GetProcAddress(GetModuleHandleA("ntdll.dll"), "NtQueryInformationThread");
    HANDLE h = query ? OpenThread(THREAD_QUERY_INFORMATION, FALSE, tid) : NULL;
    if (!h) return 0;
    uintptr_t a = 0;
    if (query(h, 9 /* ThreadQuerySetWin32StartAddress */, &a, sizeof a, NULL) < 0) a = 0;
    CloseHandle(h);
    return a;
}
static void start_label(HANDLE h, DWORD tid, char *out, size_t cap) {
    enum { SLOTS = 256 };
    static struct { DWORD tid; uint64_t created; char label[64]; } seen[SLOTS];
    static int next;
    FILETIME c, x, k, u;
    const uint64_t created = GetThreadTimes(h, &c, &x, &k, &u) ? (uint64_t)c.dwHighDateTime << 32 | c.dwLowDateTime : 0;
    for (int i = 0; i < SLOTS; i++)
        if (seen[i].tid == tid && seen[i].created == created) { snprintf(out, cap, "%s", seen[i].label); return; }
    const uintptr_t a = thread_start_address(tid);
    uintptr_t base = 0;
    const int mi = a ? module_of(a, &base) : -1;
    if (mi >= 0) snprintf(out, cap, "tid %lu @%s+%llx", (unsigned long)tid, mods[mi].name, (unsigned long long)(a - base));
    else snprintf(out, cap, "tid %lu", (unsigned long)tid);
    seen[next].tid = tid, seen[next].created = created;
    snprintf(seen[next].label, sizeof seen[next].label, "%s", out);
    next = (next + 1) % SLOTS;
}

static SRWLOCK tasks_lock = SRWLOCK_INIT;   /* (every profiler thread lists the threads; the lists below are shared) */
static int tasks(Task *out, int max) {
    static HANDLE gh[1024];
    static const char *gn[1024];
    static DWORD gtid[1024];
    AcquireSRWLockExclusive(&tasks_lock);
    const int ng = hos_thread_handles(gh, gn, 1024);
    for (int i = 0; i < ng; i++) gtid[i] = GetThreadId(gh[i]);
    const DWORD pid = GetCurrentProcessId();
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap == INVALID_HANDLE_VALUE) { ReleaseSRWLockExclusive(&tasks_lock); return 0; }
    THREADENTRY32 te;
    te.dwSize = sizeof te;
    int n = 0;
    for (BOOL ok = Thread32First(snap, &te); ok && n < max; ok = Thread32Next(snap, &te)) {
        if (te.th32OwnerProcessID != pid) continue;
        HANDLE h = OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, te.th32ThreadID);
        if (!h) continue;
        Task *t = &out[n++];
        t->tid = te.th32ThreadID;
        t->cpu_ns = thread_cpu_ns(h);
        t->guest = 0;
        t->name[0] = 0;
        for (int i = 0; i < ng; i++)
            if (gtid[i] == t->tid) { snprintf(t->name, sizeof t->name, "%s", gn[i]); t->guest = 1; break; }
        if (!t->name[0]) thread_desc(h, t->name, sizeof t->name);
        if (!t->name[0]) start_label(h, t->tid, t->name, sizeof t->name);
        CloseHandle(h);
    }
    CloseHandle(snap);
    ReleaseSRWLockExclusive(&tasks_lock);
    return n;
}
static int is_render(const Task *t) { return !t->guest && !strncmp(t->name, "agvk", 4); }
static void unnamed_busy_stack(DWORD tid, const char *name, double pct);

/* HOS_PROFILE=<seconds>: every interval, the busiest threads and their share of a core; then the split of all CPU time
   into game (guest threads), render (the renderer's "agvk" threads) and host (every other thread) */
static DWORD WINAPI prof_thread(void *p) {
    SetThreadDescription(GetCurrentThread(), L"hos prof");
    const DWORD ms = (DWORD)(uintptr_t)p * 1000;
    enum { MAXT = 512 };
    static DWORD ids[MAXT];
    static uint64_t was[MAXT];
    int nwas = 0;
    uint64_t t_was = qpc_ns();
    for (;;) {
        Sleep(ms);
        static Task cur[MAXT];
        static uint64_t delta[MAXT];
        const int n = tasks(cur, MAXT);
        const uint64_t t_now = qpc_ns();
        const double wall_ns = (double)(t_now - t_was);   /* (the real interval: Sleep runs long on a busy machine) */
        t_was = t_now;
        for (int i = 0; i < n; i++) {
            delta[i] = cur[i].cpu_ns;
            for (int k = 0; k < nwas; k++)
                if (ids[k] == cur[i].tid) { delta[i] = cur[i].cpu_ns >= was[k] ? cur[i].cpu_ns - was[k] : 0; break; }
        }
        for (int i = 0; i < n; i++) ids[i] = cur[i].tid, was[i] = cur[i].cpu_ns;
        nwas = n;
        for (int i = 0; i < n; i++)   /* (busiest first) */
            for (int j = i + 1; j < n; j++)
                if (delta[j] > delta[i]) {
                    Task t = cur[i]; cur[i] = cur[j]; cur[j] = t;
                    const uint64_t d = delta[i]; delta[i] = delta[j]; delta[j] = d;
                }
        char line[1024];
        int len = snprintf(line, sizeof line, "prof: busiest threads (%% of a core):");
        uint64_t total = 0, game = 0, render = 0, main_thread = 0;
        for (int i = 0; i < n; i++) {
            total += delta[i];
            if (cur[i].guest) game += delta[i];
            else if (is_render(&cur[i])) render += delta[i];
            if (cur[i].guest && !strcmp(cur[i].name, "MainThread")) main_thread = delta[i];
        }
        for (int i = 0; i < n && i < 10 && len < (int)sizeof line - 80; i++)
            len += snprintf(line + len, sizeof line - len, " %s %.0f,", cur[i].name, delta[i] * 100.0 / wall_ns);
        snprintf(line + len, sizeof line - len, " all %.0f", total * 100.0 / wall_ns);
        hos_log("%s", line);
        hos_log("prof: cpu split (%% of a core) over %.2f s: game %.0f (MainThread %.0f), render %.0f, host %.0f, all %.0f",
                wall_ns / 1e9, game * 100.0 / wall_ns, main_thread * 100.0 / wall_ns, render * 100.0 / wall_ns,
                (total - game - render) * 100.0 / wall_ns, total * 100.0 / wall_ns);
        for (int i = 0, shown = 0; i < n && shown < 2 && delta[i] * 2.0 >= wall_ns; i++)   /* (busiest first) */
            if (!cur[i].guest && !strncmp(cur[i].name, "tid ", 4)) {
                unnamed_busy_stack(cur[i].tid, cur[i].name, delta[i] * 100.0 / wall_ns);
                shown++;
            }
        hos_handoff_report(wall_ns);   /* (HOS_HANDOFF_STATS=1) */
        hos_setjmp_report(wall_ns);    /* (HOS_SETJMP_STATS=1) */
    }
    return 0;
}

/* HOS_THREAD_TIMES=<seconds>: every interval, the threads that used over 5% of a core */
static DWORD WINAPI thread_times_thread(void *p) {
    SetThreadDescription(GetCurrentThread(), L"hos thread times");
    const DWORD ms = (DWORD)(uintptr_t)p * 1000;
    enum { MAXT = 512 };
    static struct { DWORD tid; uint64_t cpu; } last[MAXT];
    int nlast = 0;
    uint64_t t_was = qpc_ns();
    for (;;) {
        Sleep(ms);
        static Task now[MAXT];
        const int n = tasks(now, MAXT);
        const uint64_t t_now = qpc_ns();
        const double wall_ns = (double)(t_now - t_was);
        t_was = t_now;
        char line[4096];
        int len = snprintf(line, sizeof line, "threads in %u s:", (unsigned)(ms / 1000));
        for (int i = 0; i < n; i++) {
            uint64_t before = 0;
            int seen = 0;
            for (int k = 0; k < nlast; k++)
                if (last[k].tid == now[i].tid) before = last[k].cpu, seen = 1;
            const double pct = seen && now[i].cpu_ns >= before ? (double)(now[i].cpu_ns - before) / wall_ns * 100.0 : 0;
            if (pct >= 5.0 && len < (int)sizeof line - 96) len += snprintf(line + len, sizeof line - len, " %s %.0f%%;", now[i].name, pct);
        }
        for (int i = 0; i < n; i++) last[i].tid = now[i].tid, last[i].cpu = now[i].cpu_ns;
        nlast = n;
        hos_log("prof: %s", line);
    }
    return 0;
}

/* ---- one thread's stack: held, read and let go ---- */
enum { DEPTH = 48 };
static int readable(uint64_t a) {
    MEMORY_BASIC_INFORMATION mbi;
    return a && VirtualQuery((void *)(uintptr_t)a, &mbi, sizeof mbi) && mbi.State == MEM_COMMIT &&
           !(mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) && a + 8 <= (uint64_t)(uintptr_t)mbi.BaseAddress + mbi.RegionSize;
}
static int unwind(CONTEXT *ctx, uintptr_t *pcs, int max) {
    int n = 0;
    __try {
        while (n < max && ctx->Rip) {
            pcs[n++] = (uintptr_t)ctx->Rip;
            DWORD64 image = 0;
            PRUNTIME_FUNCTION f = RtlLookupFunctionEntry(ctx->Rip, &image, NULL);
            if (f) {
                void *handler_data = NULL;
                DWORD64 frame = 0;
                RtlVirtualUnwind(UNW_FLAG_NHANDLER, image, ctx->Rip, f, ctx, &handler_data, &frame, NULL);
            } else {   /* (a leaf without unwind data: its return address is at rsp) */
                if (!readable(ctx->Rsp)) break;
                ctx->Rip = *(const DWORD64 *)(uintptr_t)ctx->Rsp;
                ctx->Rsp += 8;
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    return n;
}
/* the thread's frames, leaf first, into pcs; -1 when it has ended, 0 when it could not be read */
static int sample_one(HANDLE h, uintptr_t *pcs, int max) {
    if (WaitForSingleObject(h, 0) == WAIT_OBJECT_0) return -1;
    if (SuspendThread(h) == (DWORD)-1) return -1;
    CONTEXT ctx;
    memset(&ctx, 0, sizeof ctx);
    ctx.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
    int n = 0;
    if (GetThreadContext(h, &ctx)) n = unwind(&ctx, pcs, max);
    ResumeThread(h);
    return n;
}

static HANDLE open_for_sampling(DWORD tid) {
    return OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, tid);
}

/* HOS_PROFILE: a thread with no name ("tid ...") that used over half a core in an interval gets one line with its stack,
   leaf first, as module+RVA: at most two a second, 200 in a run. It is let go before the unwind (the unwinder may take a
   loader lock that a held driver or system thread could hold); the frames under a busy loop stay where they are. */
static void unnamed_busy_stack(DWORD tid, const char *name, double pct) {
    static volatile LONG lines;
    if (InterlockedIncrement(&lines) > 200) return;
    HANDLE h = open_for_sampling(tid);
    if (!h) return;
    CONTEXT ctx;
    memset(&ctx, 0, sizeof ctx);
    ctx.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
    int got = 0;
    if (WaitForSingleObject(h, 0) != WAIT_OBJECT_0 && SuspendThread(h) != (DWORD)-1) {
        got = GetThreadContext(h, &ctx);
        ResumeThread(h);
    }
    CloseHandle(h);
    if (!got) return;
    uintptr_t pcs[24];
    const int n = unwind(&ctx, pcs, 24);
    char line[1536];
    int len = snprintf(line, sizeof line, "prof: unnamed busy thread %s, %.0f%% of a core; stack, leaf first:", name, pct);
    for (int i = 0; i < n && len < (int)sizeof line - 96; i++) {
        uintptr_t base;
        const int mi = module_of(pcs[i], &base);
        len += snprintf(line + len, sizeof line - len, " %s+%llx", mi < 0 ? "?" : mods[mi].name,
                        (unsigned long long)(pcs[i] - base));
    }
    hos_log("%s", line);
}

/* HOS_SAMPLE=<thread name> (with HOS_PROFILE=<seconds>): that thread sampled every millisecond; every interval its
   most frequent places, as module+RVA of the leaf and of the first frame in the exe under it. HOS_SAMPLE_FILE:
   every sample's whole stack too, a line of frames leaf first (scripts/prof.py) */
static DWORD WINAPI sample_thread(void *p) {
    SetThreadDescription(GetCurrentThread(), L"hos prof sample");
    const char *want = (const char *)p;
    const DWORD ms = (DWORD)atoi(getenv("HOS_PROFILE")) * 1000;
    HANDLE th = NULL;
    while (!th) {   /* (the renderer's threads start late) */
        Sleep(1000);
        static Task all[512];
        const int n = tasks(all, 512);
        for (int i = 0; i < n && !th; i++)
            if (all[i].tid != GetCurrentThreadId() && strstr(all[i].name, want)) th = open_for_sampling(all[i].tid);
    }
    hos_log("prof: sampling thread \"%s\"", want);
    const uintptr_t exe = exe_base();
    enum { SLOTS = 4096 };
    static struct { uint64_t key; uint32_t n; } leaf[SLOTS], ours[SLOTS];
    uint32_t total = 0;
    DWORD last = GetTickCount();
    FILE *stacks = getenv("HOS_SAMPLE_FILE") ? fopen(getenv("HOS_SAMPLE_FILE"), "w") : NULL;
    for (;;) {
        Sleep(1);
        uintptr_t pcs[DEPTH];
        const int n = sample_one(th, pcs, DEPTH);
        if (n < 0) { CloseHandle(th); return 0; }   /* (the thread ended) */
        uint64_t keys[2] = {0, 0};
        char stack_line[1024];
        int stack_len = 0;
        for (int depth = 0; depth < n; depth++) {
            uintptr_t base;
            const int mi = module_of(pcs[depth], &base);
            const uint64_t key = (uint64_t)(mi < 0 ? 63 : mi) << 56 | (pcs[depth] - base);
            if (stacks && stack_len < (int)sizeof stack_line - 96)
                stack_len += snprintf(stack_line + stack_len, sizeof stack_line - stack_len, "%s%s+%llx", depth ? ";" : "",
                                      mi < 0 ? "?" : mods[mi].name, (unsigned long long)(pcs[depth] - base));
            if (depth == 0) keys[0] = key;
            if (base == exe && !keys[1]) keys[1] = key;
            if (base == exe && !stacks) break;
        }
        if (stacks && stack_len) fprintf(stacks, "%s\n", stack_line);
        if (n > 0) {
            total++;
            for (int t = 0; t < 2; t++) {
                if (!keys[t]) continue;
                typeof(leaf[0]) *tab = t ? ours : leaf;
                for (uint32_t s = (uint32_t)(keys[t] * 0x9E3779B97F4A7C15ull >> 52), k = 0; k < SLOTS; k++, s = (s + 1) % SLOTS) {
                    if (tab[s].key == keys[t]) { tab[s].n++; break; }
                    if (!tab[s].key) { tab[s].key = keys[t], tab[s].n = 1; break; }
                }
            }
        }
        if (GetTickCount() - last >= ms) {
            last = GetTickCount();
            for (int t = 0; t < 2; t++) {
                typeof(leaf[0]) *tab = t ? ours : leaf;
                char line[2048];
                int len = snprintf(line, sizeof line, "prof-sample %s (%u samples):", t ? "ours" : "leaf", total);
                for (int r = 0; r < 30 && len < (int)sizeof line - 64; r++) {
                    int best = -1;
                    for (int s = 0; s < SLOTS; s++) if (tab[s].n && (best < 0 || tab[s].n > tab[best].n)) best = s;
                    if (best < 0) break;
                    const int mi = (int)(tab[best].key >> 56);
                    len += snprintf(line + len, sizeof line - len, " %s+%llx %u,", mi < nmods ? mods[mi].name : "?",
                                    (unsigned long long)(tab[best].key & ((1ull << 56) - 1)), tab[best].n);
                    tab[best].n = 0;
                }
                hos_log("%s", line);
                memset(tab, 0, sizeof leaf);
            }
            total = 0;
            if (stacks) fflush(stacks);
        }
    }
    return 0;
}

/* HOS_SAMPLE_ALL=<path> (with HOS_PROFILE): while <path>.go exists, every 2 ms every guest thread and the renderer's
   threads (names starting "agvk") sampled one after another: a line per thread, "<ms> <name>|<frames>", 16 frames
   at most (scripts/crit.py, scripts/hotlist.py) */
static DWORD WINAPI sample_all_thread(void *p) {
    SetThreadDescription(GetCurrentThread(), L"hos prof all");
    const char *path = (const char *)p;
    char go[MAX_PATH];
    snprintf(go, sizeof go, "%s.go", path);
    FILE *out = NULL;
    enum { MAXT = 128 };
    static HANDLE th[MAXT];
    static char tn[MAXT][64];
    int nt = 0;
    int64_t t0 = 0;
    const DWORD self = GetCurrentThreadId();
    for (;;) {
        if (GetFileAttributesA(go) == INVALID_FILE_ATTRIBUTES) {
            if (out) {
                fclose(out);
                out = NULL;
                for (int i = 0; i < nt; i++) CloseHandle(th[i]);
                nt = 0;
                hos_log("prof: all-thread sampling stopped");
            }
            Sleep(200);
            continue;
        }
        if (!out) {
            out = fopen(path, "a");
            if (!out) { Sleep(1000); continue; }
            static Task all[512];
            const int n = tasks(all, 512);
            nt = 0;
            for (int i = 0; i < n && nt < MAXT; i++) {
                if (all[i].tid == self || (!all[i].guest && strncmp(all[i].name, "agvk", 4))) continue;
                if (!(th[nt] = open_for_sampling(all[i].tid))) continue;
                snprintf(tn[nt], sizeof tn[nt], "%s", all[i].name);
                for (char *q = tn[nt]; *q; q++) if (*q == ' ' || *q == '|') *q = '_';
                nt++;
            }
            t0 = hos_now_ns();
            hos_log("prof: all-thread sampling of %d threads into %s", nt, path);
        }
        Sleep(2);
        const long ms = (long)((hos_now_ns() - t0) / 1000000);
        for (int i = 0; i < nt; i++) {
            uintptr_t pcs[16];
            const int n = sample_one(th[i], pcs, 16);
            if (n < 0) continue;
            char line[1024];
            int len = snprintf(line, sizeof line, "%ld %s|", ms, tn[i]);
            for (int depth = 0; depth < n && len < (int)sizeof line - 96; depth++) {
                uintptr_t base;
                const int mi = module_of(pcs[depth], &base);
                len += snprintf(line + len, sizeof line - len, "%s%s+%llx", depth ? ";" : "", mi < 0 ? "?" : mods[mi].name,
                                (unsigned long long)(pcs[depth] - base));
            }
            fprintf(out, "%s\n", line);
        }
    }
    return 0;
}

#ifdef AFTERGLOW_PGO_GEN
const char *__llvm_profile_get_filename(void);
void __llvm_profile_set_filename(const char *name);
int __llvm_profile_write_file(void);
/* (instrumented builds, scripts/build_speed.py) the game never exits: the profile is written while it runs, every
   HOS_PGO_WRITE seconds (default 30), atomically replacing LLVM_PROFILE_FILE via a non-.profraw temp file so repeated
   writes neither append without bound nor corrupt the saved profile if the game closes mid-write. */
static char pgo_final[1024];
static char pgo_tmp[1040];
static volatile LONG pgo_busy;

static int pgo_write_atomic(void) {
    if (!pgo_final[0]) return -1;
    if (InterlockedExchange(&pgo_busy, 1)) return 0;
    DeleteFileA(pgo_tmp);
    __llvm_profile_set_filename(pgo_tmp);
    const int r = __llvm_profile_write_file();
    if (r == 0 && !MoveFileExA(pgo_tmp, pgo_final, MOVEFILE_REPLACE_EXISTING)) {
        DeleteFileA(pgo_tmp);
        InterlockedExchange(&pgo_busy, 0);
        return -1;
    }
    InterlockedExchange(&pgo_busy, 0);
    return r;
}

static void pgo_flush_exit(void) {
    (void)pgo_write_atomic();
    __llvm_profile_set_filename("NUL");
}

static DWORD WINAPI pgo_thread(void *p) {
    const DWORD ms = (DWORD)(uintptr_t)p * 1000u;
    for (;;) {
        Sleep(ms);
        const int r = pgo_write_atomic();
        hos_log("prof: PGO profile written (%d)", r);
    }
    return 0;
}

static void pgo_start(void) {
    const char *dst = __llvm_profile_get_filename();
    if (!dst || !dst[0] || _stricmp(dst, "NUL") == 0 || strcmp(dst, "/dev/null") == 0) return;
    if (snprintf(pgo_final, sizeof pgo_final, "%s", dst) >= (int)sizeof pgo_final) return;
    if (snprintf(pgo_tmp, sizeof pgo_tmp, "%s.part", pgo_final) >= (int)sizeof pgo_tmp) {
        pgo_final[0] = 0;
        return;
    }
    __llvm_profile_set_filename(pgo_tmp);
    atexit(pgo_flush_exit);
    const char *pgo = getenv("HOS_PGO_WRITE");
    long sec = (pgo && atoi(pgo) > 0) ? atoi(pgo) : 30;
    if (sec > 86400) sec = 86400;
    CreateThread(NULL, 0, pgo_thread, (void *)(uintptr_t)sec, 0, NULL);
}
#else
static void pgo_start(void) {}
#endif

void hos_prof_start(void) {
    pgo_start();
    const char *tt = getenv("HOS_THREAD_TIMES");
    if (tt && atoi(tt) > 0) CreateThread(NULL, 0, thread_times_thread, (void *)(uintptr_t)atoi(tt), 0, NULL);
    const char *e = getenv("HOS_PROFILE");
    if (e && atoi(e) > 0) CreateThread(NULL, 0, prof_thread, (void *)(uintptr_t)atoi(e), 0, NULL);
    const char *s = getenv("HOS_SAMPLE");
    if (e && atoi(e) > 0 && s && *s) CreateThread(NULL, 0, sample_thread, (void *)s, 0, NULL);
    const char *all = getenv("HOS_SAMPLE_ALL");
    if (all && *all) CreateThread(NULL, 0, sample_all_thread, (void *)all, 0, NULL);
    const char *watch = getenv("HOS_WATCH");
    if (watch && *watch) hos_log("prof: HOS_WATCH (data breakpoints) is not in the Windows build");
}
