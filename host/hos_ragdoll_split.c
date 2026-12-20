/* HOS_RAGDOLL_HELPERS=<1..3> (default off): phase 50 (RagdollSafe, f_817e0b20) with helper threads.
   The phase is a loop over the characters on MainThread. Most of its time is f_815f88a0(ragdoll, placement, 0, time step), which gives
   the character's own bodies the speed that takes them to the animated pose, and updates their bounding boxes.
   Here the loop runs as before, but those calls are put in a list. At the end of the phase MainThread and the helpers run the list,
   while the rest of the phase waits. One call writes: its own bodies (world + 0x28, 0xb0 each), their motions (world + 0x180, 0x80 each),
   and the broad phase's "this body moved" bits. The bits are shared, so they are noted per call and set by MainThread afterwards.
   Whatever could depend on the order empties the list first: a call of another kind, a change of ragdoll state, a collision filter
   change. A call that would wake a body, or a world with a listener on its body signal or a command recorder, runs the old way.
   HOS_RAGDOLL_CHECK=1: each list is run by the threads, undone, and run by MainThread alone; bodies, motions and bits are compared. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "hos_worker_util.h"
#include <windows.h>

#ifndef AFTERGLOW_GAME_LIB
void f_817e0b20(Ctx *A64_NOESC);
void f_815f88a0(Ctx *A64_NOESC);
void f_837af4a8(Ctx *A64_NOESC);
#endif

enum { JOBS = 64, BODIES = 256, IDS = 512, HELPERS = 3, BODY = 0xb0, MOTION = 0x80,
       EVERY = 600, SPIN_NS = 400000, VTABLE = 0x110 };
#define SHIM 0x815fac80ULL                           /* (not in the enum: on Windows that is a signed 32-bit int) */
#define BP_DIRTY 0x83d90360ULL
typedef struct { uint64_t rag, xf, ids; uint32_t s0; int n_bodies, n_ids; uint32_t body[BODIES]; } Job;
typedef struct { uint8_t body[BODY], motion[MOTION]; } Saved;
static Job job[JOBS];
static int knob = -1, check, n_jobs, in_phase;
static HosThread *owner, *helper[HELPERS];
static _Thread_local Job *mine;                     /* the list entry this thread is running */
static uint64_t world, shadow, real_vt, phase_bp;   /* shadow: the broad phase's table of functions with one entry changed */
static uint64_t phase_fpcr;
static SRWLOCK lk = SRWLOCK_INIT, over = SRWLOCK_INIT;
static CONDITION_VARIABLE cv = CONDITION_VARIABLE_INIT;
static volatile int open_, opened;                  /* open_: a phase is running; opened: counts phases */
static volatile long long ticket;                   /* number of the list << 32 | entries << 16 | next entry */
static volatile int done;
enum { W_OTHER, W_SWITCH, W_WAKE, W_SIGNAL, W_FULL, W_N };
static const char *const why_name[W_N] = { "other kind", "state or filter", "body asleep", "listener", "too big" };
static long why[W_N], n_phases, n_lists, n_calls, n_helped, n_checked, n_differ, n_over;
static long long ns_phase, ns_list;

static void call2(Ctx *c, A64Fn f, uint64_t x0, uint64_t x1) { c->x[0] = x0; c->x[1] = x1; c->x[30] = 0; f(c); }

static int read_knob(void) {
    const char *e = getenv("HOS_RAGDOLL_HELPERS"), *k = getenv("HOS_RAGDOLL_CHECK");
    int n = e ? atoi(e) : 0;
    if (n < 0 || n > HELPERS) n = 0;
    if (n && hos_vcores_on()) { hos_log("patch: HOS_RAGDOLL_HELPERS refused: not with HOS_VCORES"); n = 0; }
    check = k && atoi(k) == 1;
    if (n) hos_log("patch: HOS_RAGDOLL_HELPERS=%d (game patch): phase 50 with helper threads%s", n, check ? "; check: compared" : "");
    return n;
}

/* ---- one entry of the list */
static void run_job(Ctx *c, Job *j) {
    j->n_ids = 0;
    mine = j;
    c->x[0] = j->rag; c->x[1] = j->xf; c->x[2] = 0; c->x[30] = 0;
    c->vreg[0][0] = j->s0; c->vreg[0][1] = 0;
    f_815f88a0(c);
    mine = NULL;
}
static int claim(void) { return hos_ticket_claim(&ticket); }

static void helper_loop(Ctx *c) {
    const uint64_t sp = c->x[31] & ~15ULL;
    const int ok = hos_havok_thread_memory_init(c, sp, "AfterglowRagdoll", NULL);
    hos_log("patch: ragdoll helper: running%s", ok ? "" : ", but no Havok memory: it stays idle");
    for (int seen = 0;;) {
        AcquireSRWLockExclusive(&lk);
        while (opened == seen || !ok) hos_cv_sleep(&cv, &lk, INFINITE);
        seen = opened;
        ReleaseSRWLockExclusive(&lk);
        const int64_t end = hos_now_ns() + 4 * SPIN_NS;         /* (a slow loading frame: back to sleep, MainThread does the rest) */
        for (int i = 0; __atomic_load_n(&open_, __ATOMIC_ACQUIRE); i++) {
            const int k = claim();
            if (k < 0) {
                __builtin_ia32_pause();
                if ((i & 255) == 255 && hos_now_ns() > end) break;
                continue;
            }
            c->x[31] = sp;
            c->fpcr = phase_fpcr;
            run_job(c, &job[k]);
            __atomic_fetch_add(&n_helped, 1, __ATOMIC_RELAXED);
            __atomic_fetch_add(&done, 1, __ATOMIC_ACQ_REL);
        }
    }
}
static void start_helpers(void) {
    for (int i = 0; i < knob; i++) {
        const uint64_t tt = hos_sys_alloc(0x200, 0x10), stack = hos_sys_alloc(0x100000, 0x1000);
        helper[i] = hos_thread_create(tt, 0x817e0b20, 0, stack, 0x100000, 16, -2);
        hos_thread_set_name(helper[i], "RagdollHelper");
        hos_thread_start(helper[i]);
    }
    const uint64_t jobs = hos_sys_alloc(JOBS * (0x40 + 4 * IDS), 0x40);
    for (int i = 0; i < JOBS; i++) job[i].xf = jobs + i * 0x40, job[i].ids = jobs + JOBS * 0x40 + i * 4 * IDS;
    shadow = hos_sys_alloc(VTABLE, 0x10);
}

/* ---- MainThread: the list */
static uint64_t body_at(uint32_t id) { return G64(world + 0x28) + (uint64_t)(id & 0xffffff) * BODY; }
static uint64_t motion_at(uint32_t id) { return G64(world + 0x180) + (uint64_t)G32(body_at(id) + 0x40) * MOTION; }
static void keep(const Job *j, Saved *s) {
    for (int i = 0; i < j->n_bodies; i++) memcpy(s[i].body, GP(body_at(j->body[i])), BODY), memcpy(s[i].motion, GP(motion_at(j->body[i])), MOTION);
}
static void set_bits(Ctx *c, const Job *j) {        /* broadPhase->markDirty(ids, n, stride): a word's bits and the lowest and highest id */
    if (!j->n_ids) return;
    c->x[2] = j->n_ids; c->x[3] = 4;
    call2(c, a64_lookup(BP_DIRTY), G64(world + 0x4d8), j->ids);
}
static void run_list(Ctx *c) {
    const int n = n_jobs;
    if (!n) return;
    const int64_t t0 = hos_now_ns();
    static Saved *before, *split;
    static uint32_t ids[JOBS][IDS]; static int n_ids[JOBS];
    n_jobs = 0;
    const uint64_t bp = G64(world + 0x4d8);
    phase_bp = bp;
    real_vt = G64(bp);
    memcpy(GP(shadow), GP(real_vt - 0x10), VTABLE);
    G64(shadow + 0x10 + 0x40) = SHIM;
    const uint64_t x31 = c->x[31];
    if (check) {
        if (!before) before = malloc(sizeof(Saved) * JOBS * BODIES), split = malloc(sizeof(Saved) * JOBS * BODIES);
        for (int i = 0; i < n; i++) keep(&job[i], before + i * BODIES);
    }
    __atomic_store_n((uint64_t *)GP(bp), shadow + 0x10, __ATOMIC_RELEASE);
    __atomic_store_n(&done, 0, __ATOMIC_RELEASE);
    hos_ticket_publish(&ticket, (int)((ticket >> 32) + 1), n);
    for (int k; (k = claim()) >= 0;) { run_job(c, &job[k]); __atomic_fetch_add(&done, 1, __ATOMIC_ACQ_REL); }
    for (int i = 0; __atomic_load_n(&done, __ATOMIC_ACQUIRE) != n; i++)
        if (i < 20000) __builtin_ia32_pause(); else SwitchToThread();
    if (check) {
        for (int i = 0; i < n; i++) {
            keep(&job[i], split + i * BODIES);
            n_ids[i] = job[i].n_ids;
            memcpy(ids[i], GP(job[i].ids), 4 * (size_t)job[i].n_ids);
        }
        for (int i = n; i-- > 0;)                    /* (backwards: a motion two bodies share ends as it began) */
            for (int b = job[i].n_bodies; b-- > 0;) {
                const Saved *s = &before[i * BODIES + b];
                memcpy(GP(motion_at(job[i].body[b])), s->motion, MOTION);
                memcpy(GP(body_at(job[i].body[b])), s->body, BODY);
            }
        for (int i = 0; i < n; i++) run_job(c, &job[i]);
        for (int i = 0; i < n; i++) {
            Saved now;
            const Job *j = &job[i];
            int bad = n_ids[i] != j->n_ids || memcmp(ids[i], GP(j->ids), 4 * (size_t)j->n_ids);
            for (int b = 0; b < j->n_bodies && !bad; b++) {
                const Job one = { .n_bodies = 1, .body = { j->body[b] } };
                keep(&one, &now);
                bad = memcmp(&now, &split[i * BODIES + b], sizeof now) ? b + 2 : 0;
            }
            n_checked++;
            if (bad && n_differ++ < 10)
                hos_log("patch: ragdoll check: DIFFERENT: entry %d of %d, ragdoll %#llx, %s %d of %d", i, n, (unsigned long long)j->rag,
                        bad == 1 ? "moved bits" : "body", bad == 1 ? 0 : bad - 2, j->n_bodies);
        }
    }
    __atomic_store_n((uint64_t *)GP(bp), real_vt, __ATOMIC_RELEASE);
    for (int i = 0; i < n; i++) set_bits(c, &job[i]);
    c->x[31] = x31;
    n_lists++; n_calls += n;
    ns_list += hos_now_ns() - t0;
}
static void empty_list(Ctx *c) {                     /* from inside a guest function's entry: leaves its arguments as they were */
    if (!in_phase || !n_jobs || mine || hos_self() != owner) return;
    const Ctx keep_c = *c;
    run_list(c);
    memcpy(c->x, keep_c.x, sizeof c->x);
    memcpy(c->vreg, keep_c.vreg, sizeof c->vreg);
}

/* may this call wait for the end of the phase? Fills in the entry's bodies. -1: yes */
static int refuse(Job *j, uint64_t rag) {
    const uint64_t man = G64(0x85b3cde0), holder = man ? G64(man + 0x120) : 0, w = holder ? G64(holder + 8) : 0;
    if (!w || G64(w + 0x990) || G64(w + 0x8f8) & ~3ULL) return W_SIGNAL;
    const uint64_t bp = G64(w + 0x4d8);
    if (!bp || G64(G64(bp) + 0x40) != BP_DIRTY || (n_jobs && w != world)) return W_SIGNAL;
    if (G32(rag + 0x100) || G32(rag + 0x104) || G8(rag + 0x11f)) return W_SWITCH;       /* (the call inside f_815f7be0, a state change) */
    const uint64_t parts = G64(rag + 0x240);         /* (these make f_815f8240 change the bodies' filter right after this call) */
    if (G32(rag + 0xe8) != G32(rag + 0xec) || G8(rag + 0x120) || !parts || G8(parts + 0x1b0)) return W_SWITCH;
    world = w;
    const uint64_t inst = G64(rag + 0x78), bone = G64(inst + 0x58), list = G64(inst + 0x28);
    const int n = (int)G32(G64(inst + 0x50) + 0x38);
    if (n > BODIES) return W_FULL;
    j->n_bodies = 0;
    for (int i = 0; i < n; i++) {
        const int k = (int)G32(bone + 4ull * i);
        if (k == -1) continue;
        const uint32_t id = G32(list + 4ll * k);
        if ((id & 0xffffff) == 0xffffff) continue;
        const uint64_t b = body_at(id);
        if (!(G32(b + 0x44) & 9) && G32(b + 0x78) != 0xffffffffu) return W_WAKE;
        j->body[j->n_bodies++] = id;
    }
    return -1;
}
/* f_815f88a0(ragdoll, placement, kind, s0 = time step) */
ENTRY_HOOK(0x815f88a0) {
    if (__builtin_expect(!in_phase, 1) || mine || hos_self() != owner) return 0;
    int no = W_OTHER;
    if ((uint32_t)c->x[2] == 0) {
        if (n_jobs == JOBS) empty_list(c);
        Job *j = &job[n_jobs];
        no = refuse(j, c->x[0]);
        if (no < 0) {
            const uint64_t rag = c->x[0];
            j->rag = rag;
            j->s0 = (uint32_t)c->vreg[0][0];
            memcpy(GP(j->xf), GP(c->x[1]), 0x40);
            n_jobs++;
            call2(c, f_837af4a8, G64(rag + 0xe0), c->x[1]);      /* the pose, worked out now as the call itself would */
            return 1;
        }
    }
    why[no]++;
    empty_list(c);
    return 0;
}
ENTRY_HOOK(0x815f7be0) { empty_list(c); return 0; }  /* a ragdoll's state changes */
ENTRY_HOOK(0x81210840) { empty_list(c); return 0; }  /* a jointed weapon's state changes */
/* f_815fac80: collision filter change. Its address also stands in the changed table, for the broad phase's markDirty(ids, n, stride) */
ENTRY_HOOK(0x815fac80) {
    const uint64_t bp = __atomic_load_n(&phase_bp, __ATOMIC_RELAXED);
    /* (asked before in_phase: another thread may have read the changed table just before it was put back) */
    if (!bp || c->x[0] != bp || (G64(bp) != real_vt && G64(bp) != shadow + 0x10)) { empty_list(c); return 0; }
    Job *j = mine;
    const int n = (int)c->x[2], step = (int)c->x[3];
    if (j && n >= 0 && j->n_ids + n <= IDS) {
        for (int i = 0; i < n; i++) G32(j->ids + 4ull * (j->n_ids + i)) = G32(c->x[1] + (int64_t)i * step);
        j->n_ids += n;
        return 1;
    }
    AcquireSRWLockExclusive(&over);                  /* another thread of the game, or no room */
    n_over++;
    a64_lookup(BP_DIRTY)(c);
    ReleaseSRWLockExclusive(&over);
    return 1;
}

static void report(void) {
    char b[300]; int n = 0;
    b[0] = 0;
    for (int i = 0; i < W_N; i++) if (why[i]) n += snprintf(b + n, sizeof b - n, " %s %ld;", why_name[i], why[i]), why[i] = 0;
    hos_log("patch: ragdoll helpers (%d phases): phase 50 %.3f ms, of it the list %.3f; %.1f calls a frame in %.2f lists, %.0f%% run by "
            "helpers; the old way:%s bits set directly %ld", EVERY, ns_phase / 1e6 / EVERY, ns_list / 1e6 / EVERY,
            (double)n_calls / EVERY, (double)n_lists / EVERY, n_calls ? 100.0 * n_helped / n_calls : 0.0, n ? b : " none;", n_over);
    if (check) hos_log("patch: ragdoll check: %ld calls compared, %ld DIFFERENT (since the start)", n_checked, n_differ);
    ns_phase = ns_list = 0; n_calls = n_lists = n_over = 0;
    __atomic_store_n(&n_helped, 0, __ATOMIC_RELAXED);
}

/* from the entry hook of f_817e0b20 (hos_patches.c). 1: the phase has been run */
int hos_ragdoll_phase(Ctx *c) {
    if (__builtin_expect(knob < 0, 0)) knob = read_knob();
    if (!knob) return 0;
    HosThread *me = hos_self();
    for (int i = 0; i < knob; i++) if (helper[i] && me == helper[i]) helper_loop(c);       /* (never returns) */
    if (in_phase) return 0;                          /* the call below */
    if (!owner) { owner = me; start_helpers(); }
    if (me != owner) return 0;
    const int64_t t0 = hos_now_ns();
    phase_fpcr = c->fpcr;
    in_phase = 1;
    AcquireSRWLockExclusive(&lk);
    opened++;
    __atomic_store_n(&open_, 1, __ATOMIC_RELEASE);
    ReleaseSRWLockExclusive(&lk);
    WakeAllConditionVariable(&cv);
    f_817e0b20(c);
    run_list(c);
    __atomic_store_n(&open_, 0, __ATOMIC_RELEASE);
    in_phase = 0;
    ns_phase += hos_now_ns() - t0;
    if (++n_phases % EVERY == 0) report();
    return 1;
}
