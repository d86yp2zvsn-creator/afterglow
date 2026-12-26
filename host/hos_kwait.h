/* HOS_KERNEL_WAITADDR=1 (default off): the kernel side's one-shot wake-up (hos_thread_wait / hos_thread_wake in
   hos_thread.c, the block under svcArbitrateLock, svcWaitProcessWideKeyAtomic and svcWaitForAddress in hos_svc.c) as a
   word per thread with WaitOnAddress / WakeByAddressSingle instead of an auto-reset event. The same contract as the
   event: a wake-up before the wait is kept (the word stays 1) and one wait takes it (the word back to 0), so the
   kernel's queues, its hand-off order and what the mutex word says are unchanged: only how a thread sleeps and is
   woken. The word: 0 idle, 1 a wake-up pending, 2 its thread asleep or about to be. Only that thread sets 2 (from 0)
   and 0; a waker swaps in 1 and makes the system call only when that took out a 2. No wake-up is lost: the swap comes
   before the thread's 0 -> 2, which then fails, or after it, and either ends its WaitOnAddress(2) or wakes it.
   So a wake-up costs no system call while the thread has not gone to sleep yet, and a waiter first spins a few
   microseconds on the word (HOS_KERNEL_WAITADDR_SPIN_US, default 4; 0: none): a hand-off that comes that soon (a
   short critical section, a condition variable answered at once) needs no sleep and no wake. On POSIX hosts
   WaitOnAddress / WakeByAddressSingle are the futex shims of host/posix/win32_posix.c.
   (A header so tests/win/mutex_fast_test.c, which stubs the thread side, runs the same code.) */
#pragma once
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#if (defined(__x86_64__) || defined(_M_X64)) && !defined(__EMSCRIPTEN__)
#include <emmintrin.h>
#define HOS_KW_PAUSE() _mm_pause()
#else
#define HOS_KW_PAUSE() ((void)0)
#endif

/* -1: not read yet, 0 off, 1 on (read once: a thread never changes sides between a wait and its wake-up) */
static int hos_kw_state = -1;
static int64_t hos_kw_spin_ns;
static int hos_kw_adapt = -1;
static __thread int64_t hos_kw_adapt_ns;
static __thread int hos_kw_adapt_miss;
static inline int hos_kw_on(void) {
    int s = __atomic_load_n(&hos_kw_state, __ATOMIC_ACQUIRE);
    if (__builtin_expect(s < 0, 0)) {
        const char *v = getenv("HOS_KERNEL_WAITADDR");
        const char *sp = getenv("HOS_KERNEL_WAITADDR_SPIN_US");
        hos_kw_spin_ns = (sp && *sp ? atoll(sp) : 4) * 1000;
        if (hos_kw_spin_ns < 0) hos_kw_spin_ns = 0;
        const char *ad = getenv("HOS_KWAIT_ADAPTIVE");
        hos_kw_adapt = ad && *ad && strcmp(ad, "0") != 0;
        int want = v && *v && strcmp(v, "0") != 0, was = -1;
        if (__atomic_compare_exchange_n(&hos_kw_state, &was, want, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE) && want)
            hos_log("kernel: a blocked thread waits on a word of its own (WaitOnAddress) after a %lld us spin, not an "
                    "event (HOS_KERNEL_WAITADDR=1)", (long long)(hos_kw_spin_ns / 1000));
        s = __atomic_load_n(&hos_kw_state, __ATOMIC_ACQUIRE);
    }
    return s;
}

/* Wake the thread whose word this is (one pending wake-up at most, as an auto-reset event). */
static inline void hos_kw_wake(volatile LONG *word) {
    if (__atomic_exchange_n(word, 1, __ATOMIC_SEQ_CST) == 2) WakeByAddressSingle((void *)word);
}

/* Take a pending wake-up (the word back to 0): 1 if there was one. (The word's own thread, awake: the word is 0 or 1) */
static inline int hos_kw_take(volatile LONG *word) {
    return __atomic_load_n(word, __ATOMIC_RELAXED) == 1 && __atomic_exchange_n(word, 0, __ATOMIC_SEQ_CST) == 1;
}
/* Before a sleep, while the thread still holds its (virtual) core: a pending wake-up, else spin on the word up to
   HOS_KERNEL_WAITADDR_SPIN_US (or the timeout if shorter). 1: woken (the wake-up taken), 0: go to sleep */
static inline int hos_kw_spin(volatile LONG *word, int64_t timeout_ns) {
    if (hos_kw_take(word)) return 1;
    int64_t cur = hos_kw_spin_ns;
    if (hos_kw_adapt == 1) {
        if (!hos_kw_adapt_ns) hos_kw_adapt_ns = cur > 0 ? cur : 4000;
        cur = hos_kw_adapt_ns;
    }
    const int64_t limit = timeout_ns >= 0 && timeout_ns < cur ? timeout_ns : cur;
    if (limit <= 0) return 0;
    const int64_t end = hos_now_ns() + limit;
    for (;;) {
        for (int i = 0; i < 16; i++) {
            if (hos_kw_take(word)) {
                if (hos_kw_adapt == 1) {
                    hos_kw_adapt_miss = 0;
                    hos_kw_adapt_ns = cur < 8000 ? cur * 2 : 16000;
                }
                return 1;
            }
            HOS_KW_PAUSE();
        }
        if (hos_now_ns() >= end) {
            if (hos_kw_adapt == 1) {
                ++hos_kw_adapt_miss;
                hos_kw_adapt_ns = cur > 1000 ? cur / 2 : 1000;
            }
            return 0;
        }
    }
}
/* Sleep until a wake-up (taken) or the timeout (< 0: forever). -> 1 timed out, 0 woken. The word is never left at 2 */
static inline int hos_kw_sleep(volatile LONG *word, int64_t timeout_ns) {
    const int64_t start = hos_now_ns();
    const int64_t deadline = timeout_ns < 0 || timeout_ns > INT64_MAX - start ? INT64_MAX : start + timeout_ns;
    for (;;) {
        LONG was = 0;
        if (!__atomic_compare_exchange_n(word, &was, 2, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) {   /* (1: pending) */
            __atomic_exchange_n(word, 0, __ATOMIC_SEQ_CST);
            return 0;
        }
        DWORD ms = INFINITE;
        if (deadline != INT64_MAX) {
            const int64_t left = deadline - hos_now_ns();
            if (left <= 0) return __atomic_exchange_n(word, 0, __ATOMIC_SEQ_CST) != 1;
            ms = left / 1000000 >= (int64_t)INFINITE - 1 ? INFINITE - 1 : (DWORD)((left + 999999) / 1000000);
        }
        LONG asleep = 2;
        WaitOnAddress(word, &asleep, sizeof asleep, ms);   /* (back on a wake-up, a time-out or spuriously) */
        if (__atomic_exchange_n(word, 0, __ATOMIC_SEQ_CST) == 1) return 0;
    }
}
