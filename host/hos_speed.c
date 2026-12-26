/* Fast paths for hot guest library calls. Each is on unless its knob is set to something other than 1, and needs a lift with
   scripts/hooks/speed.txt (lift.py --hooks, or AG_LIFT_HOOKS), which puts it in front of the lifted body. */
#include "hos.h"
#include <stdlib.h>
#include <string.h>

/* HOS_FAST_TOWLOWER (default 1; 0: off): the sdk's towlower answers ASCII here (Wwise's name lookups lower every character of both names,
   10.6 % of the main thread with boot); anything else runs the lifted musl casemap. tests/win/towlower_fast.cmd. */
static int fast_towlower = -1;

int hos_towlower_ascii(Ctx *A64_NOESC c) {
    int on = __atomic_load_n(&fast_towlower, __ATOMIC_RELAXED);
    if (__builtin_expect(on < 0, 0)) {
        const char *v = getenv("HOS_FAST_TOWLOWER");
        int want = v ? strcmp(v, "1") == 0 : 1, was = -1;
        if (__atomic_compare_exchange_n(&fast_towlower, &was, want, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED) && want)
            hos_log("speed: towlower answers ASCII on the host (HOS_FAST_TOWLOWER=1)");
        on = want;
    }
    uint32_t ch = (uint32_t)c->x[0];
    if (!on || ch >= 0x80) return 0;
    c->x[0] = ch - 'A' < 26u ? ch + 32 : ch;   /* (zero-extended, as the lifted body leaves an ASCII result) */
    return 1;
}

/* HOS_FAST_MEMOPS (default 1; 0: off): the sdk's __memcpy_aarch64 (memcpy's target through the sdk's PLT) and memset copy / fill on the host,
   writing the same bytes and marking the same pages; a range outside the guest window runs the lifted body. tests/win/memops_fast.cmd. */
static int fast_memops = -1;

static int memops_on(void) {
    int on = __atomic_load_n(&fast_memops, __ATOMIC_RELAXED);
    if (__builtin_expect(on < 0, 0)) {
        const char *v = getenv("HOS_FAST_MEMOPS");
        int want = v ? strcmp(v, "1") == 0 : 1, was = -1;
        if (__atomic_compare_exchange_n(&fast_memops, &was, want, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED) && want)
            hos_log("speed: memcpy / memset run on the host (HOS_FAST_MEMOPS=1)");
        on = want;
    }
    return on;
}

/* host bytes of guest [a, a + n), n > 0, when they are one run inside the window the lifted body may touch without a
   fault it cannot take (below 1 MB nothing is committed, past the window nothing is reserved); else NULL */
static uint8_t *guest_run(uint64_t a, uint64_t n) {
    uint8_t *p = (uint8_t *)A64_PTR(a);
    const uint64_t off = (uint64_t)(p - A64_MEM);
    if (off < 0x100000 || off >= HOS_SPACE_END || n > HOS_SPACE_END - off) return NULL;
    return (uint8_t *)A64_PTR(a + n - 1) == p + n - 1 ? p : NULL;   /* (the address mask wraps inside the range) */
}

int hos_fast_memcpy(Ctx *A64_NOESC c) {
    if (!memops_on()) return 0;
    const uint64_t d = c->x[0], s = c->x[1], n = c->x[2];
    if (!n || (n > 128 && d == s)) return 1;   /* (the lifted body returns at once: nothing read or written) */
    uint8_t *dp = guest_run(d, n), *sp = guest_run(s, n);
    if (!dp || !sp) return 0;
    if (n <= 16) {   /* (as the lifted body: both ends loaded, then stored; no library call for the short ones) */
        if (n >= 8) {
            uint64_t a, b;
            memcpy(&a, sp, 8), memcpy(&b, sp + n - 8, 8), memcpy(dp, &a, 8), memcpy(dp + n - 8, &b, 8);
        } else if (n >= 4) {
            uint32_t a, b;
            memcpy(&a, sp, 4), memcpy(&b, sp + n - 4, 4), memcpy(dp, &a, 4), memcpy(dp + n - 4, &b, 4);
        } else {
            const uint8_t a = sp[0], m = sp[n >> 1], b = sp[n - 1];
            dp[0] = a, dp[n >> 1] = m, dp[n - 1] = b;
        }
    } else {
        memmove(dp, sp, n);   /* (overlap: the lifted body loads all of n <= 128 first and copies longer runs away from it) */
    }
    HOS_WRITTEN(dp, n);
    return 1;   /* (x0 = dst, as the lifted body leaves it; x1-x17 and the flags are scratch to every caller) */
}

int hos_fast_memset(Ctx *A64_NOESC c) {
    if (!memops_on()) return 0;
    const uint64_t d = c->x[0], n = c->x[2];
    if (!n) return 1;
    uint8_t *dp = guest_run(d, n);
    if (!dp) return 0;
    if (n <= 16) {
        const uint64_t v = 0x0101010101010101ULL * (uint8_t)c->x[1];
        if (n >= 8) memcpy(dp, &v, 8), memcpy(dp + n - 8, &v, 8);
        else if (n >= 4) memcpy(dp, &v, 4), memcpy(dp + n - 4, &v, 4);
        else dp[0] = dp[n >> 1] = dp[n - 1] = (uint8_t)v;
    } else {
        memset(dp, (int)(uint8_t)c->x[1], n);
    }
    HOS_WRITTEN(dp, n);
    return 1;
}
