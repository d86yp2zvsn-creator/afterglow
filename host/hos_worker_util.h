/* Shared helpers for host worker/phase-table patches (hos_patches.c, hos_phase_edit.c, hos_ragdoll_split.c, hos_tail_jobs.c). */
#pragma once
#include <stdint.h>
#include "hos.h"

/* ---- Phase table edits (hos_phase_edit.c) ---- */
typedef struct {
    uint8_t ph, col;
    uint32_t was, now;
} HosPhaseEdit;

/* Verifies every cell against `was` and writes `now` (unprotecting .rodata on POSIX). Returns 1 on success, 0 if refused. */
int hos_phase_edit_apply(const char *knob, const HosPhaseEdit *e, int n);

/* ---- Havok per-thread scratch memory setup (hos_patches.c) ---- */
/* Mirrors f_81de0820 (0x81de0988..0x81de09ec) once per helper/draw thread. Returns 1 on success, 0 if Havok memory is absent. */
int hos_havok_thread_memory_init(Ctx *c, uint64_t sp, const char *thread_name, const char *log_prefix);

/* ---- Lock-free worker ticket list (list_no << 32 | entries << 16 | next_entry) ---- */
static inline void hos_ticket_publish(volatile long long *ticket, int list_no, int count) {
    const long long v = ((long long)(list_no & 0x7fffffff) << 32) | ((long long)(count & 0xffff) << 16);
    __atomic_store_n(ticket, v, __ATOMIC_RELEASE);
}

static inline int hos_ticket_claim(volatile long long *ticket) {
    long long t = __atomic_load_n(ticket, __ATOMIC_ACQUIRE);
    while ((t & 0xffff) < ((t >> 16) & 0xffff)) {
        if (__atomic_compare_exchange_n(ticket, &t, t + 1, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
            return (int)(t & 0xffff);
    }
    return -1;
}
