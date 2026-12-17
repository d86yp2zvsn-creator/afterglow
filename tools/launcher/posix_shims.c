/* POSIX shims for host/hos_sdl.c and host/pad_sdl.c in the Rust launcher, plus fatal-signal build guards. */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <signal.h>
#include <sched.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>
#include <windows.h>
#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif

void Sleep(DWORD ms) {
    if (!ms) {
        sched_yield();
        return;
    }
    struct timespec ts = {(time_t)(ms / 1000), (long)(ms % 1000) * 1000000L};
    while (nanosleep(&ts, &ts) && errno == EINTR) {}
}

/* (pad_sdl.c starts its polling thread this way and never waits for it: detached, and the handle is only a marker) */
HANDLE CreateThread(void *attr, SIZE_T stack, LPTHREAD_START_ROUTINE fn, void *arg, DWORD flags, DWORD *id) {
    (void)attr, (void)stack, (void)flags;
    pthread_t t;
    if (pthread_create(&t, NULL, (void *(*)(void *))fn, arg) != 0) return NULL;
    pthread_detach(t);
    if (id) *id = 0;
    return (HANDLE)(uintptr_t)1;
}
HANDLE GetCurrentThread(void) { return (HANDLE)(uintptr_t)1; }
HRESULT SetThreadDescription(HANDLE thread, PCWSTR name) {
    (void)thread, (void)name; /* (the name is a Windows debugger's: nothing here reads it) */
    return 0;
}

/* a Windows library name, as the Linux one: SDL3.dll -> libSDL3.so.0, SDL2.dll -> libSDL2-2.0.so.0 (win32_posix.c's map) */
static const char *linux_name(const char *base) {
#ifdef __APPLE__
    static const char *const map[][2] = {
        {"sdl3.dll", "libSDL3.dylib"},
        {"sdl2.dll", "libSDL2-2.0.0.dylib"},
    };
#else
    static const char *const map[][2] = {{"sdl3.dll", "libSDL3.so.0"}, {"sdl2.dll", "libSDL2-2.0.so.0"}};
#endif
    for (size_t i = 0; i < sizeof map / sizeof map[0]; i++)
        if (!strcasecmp(base, map[i][0])) return map[i][1];
    return NULL;
}

HMODULE LoadLibraryA(LPCSTR name) {
    if (!name) return NULL;
    char path[PATH_MAX];
    snprintf(path, sizeof path, "%s", name);
    for (char *p = path; *p; p++)
        if (*p == '\\') *p = '/';
    char *slash = strrchr(path, '/');
    char *base = slash ? slash + 1 : path;
    const char *mapped = linux_name(base);
    if (mapped) {
        snprintf(base, sizeof path - (size_t)(base - path), "%s", mapped);
    } else {
        const size_t n = strlen(path);
        if (n > 4 && !strcasecmp(path + n - 4, ".dll")) {
            if (!slash) return NULL; /* (a Windows system library: kernel32, xinput ...) */
#ifdef __APPLE__
            strcpy(path + n - 4, ".dylib");
#else
            strcpy(path + n - 4, ".so");
#endif
        }
    }
    return dlopen(path, RTLD_NOW | RTLD_LOCAL);
}
FARPROC GetProcAddress(HMODULE m, LPCSTR name) { return m ? (FARPROC)dlsym(m, name) : NULL; }

DWORD GetModuleFileNameA(HMODULE m, LPSTR out, DWORD cap) {
    (void)m; /* (the launcher's own module) */
#ifdef __APPLE__
    /* macOS has no /proc: _NSGetExecutablePath writes the path into a buffer
       whose size the caller passes in. */
    char resolved[PATH_MAX];
    uint32_t size = (uint32_t)sizeof resolved;
    if (!cap || _NSGetExecutablePath(resolved, &size) != 0) {
        if (cap) out[0] = 0;
        return 0;
    }
    snprintf(out, cap, "%s", resolved);
    return (DWORD)strlen(out);
#else
    const ssize_t n = readlink("/proc/self/exe", out, cap ? cap - 1 : 0);
    out[n > 0 ? n : 0] = 0;
    return (DWORD)(n > 0 ? n : 0);
#endif
}

typedef void (*AgStopFn)(void);
static AgStopFn ag_stop_fn;
static struct sigaction ag_prev_sa[32];
static volatile sig_atomic_t ag_prev_set[32];

static void ag_reraise_default(int sig) {
    struct sigaction dfl;
    memset(&dfl, 0, sizeof dfl);
    dfl.sa_handler = SIG_DFL;
    sigemptyset(&dfl.sa_mask);
    sigaction(sig, &dfl, NULL);
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, sig);
    sigprocmask(SIG_UNBLOCK, &set, NULL);
    raise(sig);
}

static void ag_sig_handler(int sig, siginfo_t *info, void *uctx) {
    if (ag_stop_fn) ag_stop_fn();
    if (sig == SIGSEGV && info && info->si_code <= 0) {
        ag_reraise_default(sig);
        return;
    }
    if (sig > 0 && sig < 32 && ag_prev_set[sig]) {
        const struct sigaction prev = ag_prev_sa[sig];
        sigaction(sig, &prev, NULL);
        if ((prev.sa_flags & SA_SIGINFO) && prev.sa_sigaction) {
            prev.sa_sigaction(sig, info, uctx);
            return;
        }
        if (prev.sa_handler != SIG_DFL && prev.sa_handler != SIG_IGN && prev.sa_handler) {
            prev.sa_handler(sig);
            return;
        }
    }
    ag_reraise_default(sig);
}

void ag_install_sig_guards(AgStopFn stop_fn) {
    ag_stop_fn = stop_fn;
#ifdef __APPLE__
    const int sigbus = 10;
#else
    const int sigbus = 7;
#endif
    const int sigs[] = {SIGHUP, SIGINT, SIGQUIT, SIGILL, SIGABRT, SIGFPE, SIGSEGV, SIGTERM, sigbus};
    for (size_t i = 0; i < sizeof sigs / sizeof sigs[0]; i++) {
        const int sig = sigs[i];
        if (sig <= 0 || sig >= 32) continue;
        struct sigaction old;
        if (sigaction(sig, NULL, &old) != 0) continue;
        if (!(old.sa_flags & SA_SIGINFO) && old.sa_handler == SIG_IGN) continue;
        ag_prev_sa[sig] = old;
        ag_prev_set[sig] = 1;
        struct sigaction sa;
        memset(&sa, 0, sizeof sa);
        sigemptyset(&sa.sa_mask);
        sa.sa_flags = SA_SIGINFO | SA_RESETHAND;
        sa.sa_sigaction = ag_sig_handler;
        sigaction(sig, &sa, NULL);
    }
}
