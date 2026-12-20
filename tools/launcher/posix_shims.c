/* Fatal-signal build guards for the Rust launcher (host/posix/win32_posix.c owns the POSIX Win32 shims). */
#include <signal.h>
#include <string.h>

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
