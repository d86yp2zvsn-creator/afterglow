#pragma once
#include <stdint.h>

/* HOS_CONDVAR_FAST=1: a zero-waiter signal/broadcast need not find the HLE object, take its SRW lock or call
   WakeConditionVariable. A waiter registers in this small direct-mapped index before it sleeps and leaves after it
   wakes; the signal checks one relaxed 64-bit word (guest address << 32 | count). A hash collision can only make a
   signal take the old full path (the slot then belongs to another address), never hide a tracked waiter: a waiter
   that cannot claim an occupied slot is simply not tracked. The tag is kept when the count reaches zero so later
   signals for a condition variable that has been waited on can take the fast path too. */
typedef struct {
    uint64_t slot[1 << 16];
} CvFast;

static inline uint32_t cvf_hash(uint64_t key) {
    return (uint32_t)((key * 0x9E3779B97F4A7C15ULL) >> 48) & ((1u << 16) - 1);
}
static inline void cvf_register(CvFast *c, uint64_t key) {
    uint64_t *s = &c->slot[cvf_hash(key)];
    uint64_t e = __atomic_load_n(s, __ATOMIC_RELAXED);
    if ((uint32_t)e == 0) {
        uint64_t want = (uint64_t)(uint32_t)key << 32;
        if (!__atomic_compare_exchange_n(s, &e, want, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
            if ((uint32_t)e == 0 && (uint32_t)(e >> 32) != (uint32_t)key) {
                uint64_t again = e;
                __atomic_compare_exchange_n(s, &again, want, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED);
            }
        }
    }
}
static inline void cvf_add(CvFast *c, uint64_t key) {
    uint64_t *s = &c->slot[cvf_hash(key)];
    uint64_t e = __atomic_load_n(s, __ATOMIC_RELAXED);
    for (;;) {
        const uint32_t tag = (uint32_t)(e >> 32), n = (uint32_t)e;
        if (tag == (uint32_t)key) {
            if (n == 0xFFFFFFFFu) return;
            const uint64_t want = e + 1;
            if (__atomic_compare_exchange_n(s, &e, want, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) return;
        } else if (n == 0) {
            const uint64_t want = (uint64_t)(uint32_t)key << 32 | 1;
            if (__atomic_compare_exchange_n(s, &e, want, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) return;
        } else {
            return;   // another address has waiters here: leave this waiter untracked (signals stay on the slow path)
        }
    }
}
static inline void cvf_remove(CvFast *c, uint64_t key) {
    uint64_t *s = &c->slot[cvf_hash(key)];
    uint64_t e = __atomic_load_n(s, __ATOMIC_RELAXED);
    for (;;) {
        if ((uint32_t)(e >> 32) != (uint32_t)key || (uint32_t)e == 0) return;
        const uint64_t want = e - 1;
        if (__atomic_compare_exchange_n(s, &e, want, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) return;
    }
}
static inline int cvf_zero(CvFast *c, uint64_t key) {
    const uint64_t e = __atomic_load_n(&c->slot[cvf_hash(key)], __ATOMIC_RELAXED);
    return (uint32_t)(e >> 32) == (uint32_t)key && (uint32_t)e == 0;
}
static inline uint32_t cvf_count(CvFast *c, uint64_t key) {
    const uint64_t e = __atomic_load_n(&c->slot[cvf_hash(key)], __ATOMIC_RELAXED);
    return (uint32_t)(e >> 32) == (uint32_t)key ? (uint32_t)e : 0;
}
