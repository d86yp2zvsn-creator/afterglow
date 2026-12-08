/* HOS_RX_SLOW_CALL_MS=<ms> (diagnostic, off by default; used by host/rx_backend.c): a game thread that spends longer than
   <ms> in one call into the renderer is logged with the call, "rx: <thread> spent <t> ms in <call>" (300 lines).

   Why: with the replay inline (RX_VK_ASYNC unset) the Vulkan back end holds its locks (sync_order_mu, replay_mu) for a
   whole submission's replay on the submitting thread, and the CPU-side NVN calls of the other game threads (texture /
   program finalize, ReadTexels / WriteTexels, FenceSync, flushes, pool changes, registrations) take the same locks. On
   the console those calls never wait for another thread's submit. HOS_HANDOFF_STATS counts the time inside them as
   running (no wait marker), so a render stall could not show which game thread sat in which call. This line does.

   The includer declares hos_now_ns, hos_self, hos_thread_name and hos_log (host/hos.h). Host threads (the window loop,
   the back end's own) are not logged: hos_self() is NULL there. */
#ifndef RX_SLOW_H
#define RX_SLOW_H
#include <stdint.h>
#include <stdlib.h>

#define RX_SLOW_LINES 300

/* the limit in ns, 0 = off (read once) */
static inline int64_t rx_slow_limit_ns(void) {
    static int64_t limit = -1;
    int64_t l = __atomic_load_n(&limit, __ATOMIC_ACQUIRE);
    if (l >= 0) return l;
    const char *e = getenv("HOS_RX_SLOW_CALL_MS");
    const long ms = e ? strtol(e, NULL, 10) : 0;
    l = ms > 0 ? (int64_t)ms * 1000000 : 0;
    int64_t unset = -1;
    if (__atomic_compare_exchange_n(&limit, &unset, l, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE) && l)
        hos_log("rx: renderer calls of game threads that take over %ld ms are logged (HOS_RX_SLOW_CALL_MS, %d lines)", ms,
                RX_SLOW_LINES);
    return l;
}
/* at the start of a call: 0 when off (no clock read), else the start time (never 0) */
static inline int64_t rx_slow_begin(void) {
    if (!rx_slow_limit_ns()) return 0;
    const int64_t t = hos_now_ns();
    return t ? t : 1;
}
/* at its end */
static inline void rx_slow_end(const char *what, int64_t t0) {
    if (!t0) return;
    const int64_t took = hos_now_ns() - t0;
    if (took < rx_slow_limit_ns()) return;
    HosThread *t = hos_self();
    if (!t) return;
    static int lines;
    const int n = __atomic_fetch_add(&lines, 1, __ATOMIC_RELAXED);
    if (n >= RX_SLOW_LINES) return;
    hos_log("rx: %s spent %.1f ms in %s%s", hos_thread_name(t), (double)took / 1e6, what,
            n == RX_SLOW_LINES - 1 ? " (the last of these lines)" : "");
}
#endif
