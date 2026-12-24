/* Game patches (the owner allows them since 2026-12-05). Each one has its own knob (off by default) and its own lift hook
   file in scripts/hooks/, and says what retail does instead. A patch that puts the game in a state no retail console runs
   is a STAND-IN and is marked as one. With the knob unset, the hooked instruction runs as lifted. */
#include "hos_worker_util.h"
#include <stdlib.h>
#include <string.h>

/* HOS_DLSS_OFF=1 (lift with scripts/hooks/dlss_off.txt: AT main+0x1c122ac): the game boots as a build without DLSS.
   STAND-IN: every retail Switch 2, docked or handheld, starts with DLSS on, and the game's own DLSS network runs there.
   The graphics setup f_81c11d30 sets +0x248 = 1 ("use DLSS") in the 0x404-byte block it hands GX init 8414aa40 (copied to
   GX+0x1f8, so GX+0x440). Nothing else writes that byte, and no setting, service answer or file feeds it. GX init reads it
   twice: into the NVN DLSS helper's config +0x168, which becomes [0x86b2df78+0x48] ("the DLSS slot is there"), and into
   the main render target's flags (0x800100 with it, 0x100 without). The knob skips the store, so the byte keeps the 0 of
   the block's memset. Then the slot query 84918a04 and the network setup 849185f0 answer 0xc at once (GX+0x1f2 = 0), no
   DLSS proc is called, and the upscaler manager 841f25d8 takes its failure branch: scale 1.0, mode 0. That is where it
   already ends today, when our DLSS stub fails the setup (host/nvn_native.c dlss_unavailable), but here it ends there
   with no DLSS state left behind. tests/win/dlss_off.cmd. */
#define DLSS_OFF_SITE 0x81c122acull
#define DLSS_OFF_WORD 0x390923ebu   /* strb w11, [sp, #0x248] (main 1.0.0) */
static int dlss_off = -1;

int hos_dlss_off_at(Ctx *A64_NOESC c) {
    (void)c;
    int on = __atomic_load_n(&dlss_off, __ATOMIC_RELAXED);
    if (__builtin_expect(on < 0, 0)) {
        const char *v = getenv("HOS_DLSS_OFF");
        int want = v && strcmp(v, "1") == 0, was = -1;
        const uint32_t word = want ? G32(DLSS_OFF_SITE) : 0;
        if (want && word != DLSS_OFF_WORD) {
            hos_log("patch: HOS_DLSS_OFF=1 refused: the instruction at %#llx is %08x, not strb w11, [sp, #0x248] "
                    "(%08x): another game version; the game keeps DLSS on", (unsigned long long)DLSS_OFF_SITE, word,
                    DLSS_OFF_WORD);
            want = 0;
        }
        if (__atomic_compare_exchange_n(&dlss_off, &was, want, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED) && want)
            hos_log("patch: HOS_DLSS_OFF=1: the graphics setup's \"use DLSS\" byte left 0 (game patch at %#llx, a "
                    "stand-in: retail starts with DLSS on); no DLSS call follows", (unsigned long long)DLSS_OFF_SITE);
        on = __atomic_load_n(&dlss_off, __ATOMIC_RELAXED);
    }
    return on ? 1 : 0;   /* 1: skip the store; 0: run it */
}

/* Worker-count stand-in knobs (both unset by default; unset or out of range = hooks do nothing):
     HOS_GX_WORKERS=<6..8>      GXWorker threads (retail runs 5). Lanes = workers + 1, the calling thread is a lane.
     HOS_HAVOK_WORKERS=<6..8>   HavokWorkerThread threads (retail runs 5).
   Neither needs HOS_CORES: the GX core-count word is a constant 6 written by the game, so the GX hook writes it itself. */

/* ---- HOS_GX_WORKERS -------------------------------------------------------------------------------------------- */
/* STAND-IN: retail runs 5 GX workers. f_81c11d30 builds GX init's 0x404-byte parameter block with three 5-entry tables
   and the count 5 at +0x3f0. GX init f_8414aa40 (x1 = that block) takes lanes = max(2, min(cores, count + 1)), where
   cores is the word at 0x86b20fc4 (f_84701840 stores the constant 6 there and sets the byte at 0x86b20fbc). The batch
   constructor f_8417afe0 (x1 = params with lanes at +0, x2 = masks, x3 = priority indexes, x4 = a third table that
   nothing reads) starts lanes - 1 threads. */
#define GXW_INIT_FN     0x8414aa40ull
#define GXW_COUNT_SITE  0x8414c60cull
#define GXW_COUNT_WORD  0xb945ea69u    /* ldr w9, [x19, #0x5e8] */
#define GXW_CORES_SITE  0x8414c5f4ull
#define GXW_CORES_WORD  0xb9400508u    /* ldr w8, [x8, #4] */
#define GXW_MASK_SITE   0x8417b1d4ull
#define GXW_MASK_WORD   0xf8797ac4u    /* ldr x4, [x22, x25, lsl #3] */
#define GXW_PRIO_SITE   0x8417b218ull
#define GXW_PRIO_WORD   0xb8797929u    /* ldr w9, [x9, x25, lsl #2] */
#define GXW_CORES_FLAG  0x86b20fbcull  /* byte: the core-count struct is filled */
#define GXW_CORES_ADDR  0x86b20fc4ull  /* u32: core count the GX code reads (retail: 6) */
#define GXW_DESC_COUNT  0x3f0          /* u32 in the parameter block: worker count (retail: 5) */
#define GXW_RETAIL      5
#define GXW_MAX         8

static int gx_workers_want = -1;   /* -1 not read yet, 0 off, 6..8 asked for */
static int gx_workers_set;         /* the lanes hook A put in place, 0 when it did nothing */

static int gx_workers_knob(void) {
    int v = __atomic_load_n(&gx_workers_want, __ATOMIC_RELAXED);
    if (__builtin_expect(v < 0, 0)) {
        const char *e = getenv("HOS_GX_WORKERS");
        int n = e ? atoi(e) : 0, was = -1;
        if (e && (n <= GXW_RETAIL || n > GXW_MAX)) {
            hos_log("patch: HOS_GX_WORKERS=%s refused: accepted values are %d to %d (retail is %d)", e, GXW_RETAIL + 1,
                    GXW_MAX, GXW_RETAIL);
            n = 0;
        }
        __atomic_compare_exchange_n(&gx_workers_want, &was, n, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED);
        v = __atomic_load_n(&gx_workers_want, __ATOMIC_RELAXED);
    }
    return v;
}

/* Hook A: GX init. Raises the worker count in the caller's parameter block and the core count it is clamped by. */
ENTRY_HOOK(0x8414aa40) {
    const int workers = gx_workers_knob();
    if (!workers) return 0;
    const uint64_t desc = c->x[1];
    const uint32_t w_count = G32(GXW_COUNT_SITE), w_cores = G32(GXW_CORES_SITE);
    const uint32_t count = G32(desc + GXW_DESC_COUNT), cores = G32(GXW_CORES_ADDR);
    const unsigned flag = G8(GXW_CORES_FLAG);
    if (w_count != GXW_COUNT_WORD || w_cores != GXW_CORES_WORD || count != GXW_RETAIL || !flag || cores >= 0x10) {
        hos_log("patch: HOS_GX_WORKERS=%d refused: words %08x %08x (want %08x %08x), block count %u (want %d), core "
                "word [%#llx] = %u with flag %u; the game keeps %d GX workers", workers, w_count, w_cores, GXW_COUNT_WORD,
                GXW_CORES_WORD, count, GXW_RETAIL, (unsigned long long)GXW_CORES_ADDR, cores, flag, GXW_RETAIL);
        return 0;
    }
    const uint32_t lanes = (uint32_t)workers + 1;
    G32(desc + GXW_DESC_COUNT) = (uint32_t)workers;           /* (the caller's stack: no GPU mark needed) */
    if (cores < lanes) G32(GXW_CORES_ADDR) = lanes;           /* (stays raised: f_81ddd2c0 and f_80c3a600 read it later) */
    __atomic_store_n(&gx_workers_set, (int)lanes, __ATOMIC_RELAXED);
    hos_log("patch: HOS_GX_WORKERS=%d accepted (game patch, a stand-in: retail has %d): block count %u -> %d, core word "
            "[%#llx] %u -> %u, so GX init takes %u lanes", workers, GXW_RETAIL, count, workers,
            (unsigned long long)GXW_CORES_ADDR, cores, G32(GXW_CORES_ADDR), lanes);
    return 0;
}

/* Hook B: the batch constructor. Gives it tables with one entry per worker; the game's own have 5 and are packed between
   other fields, so entries 5.. would be the neighbours' values. */
ENTRY_HOOK(0x8417afe0) {
    const int lanes = __atomic_load_n(&gx_workers_set, __ATOMIC_RELAXED);
    if (!lanes) return 0;
    const uint32_t got = G32(c->x[1]), w_mask = G32(GXW_MASK_SITE), w_prio = G32(GXW_PRIO_SITE);
    if (got != (uint32_t)lanes || w_mask != GXW_MASK_WORD || w_prio != GXW_PRIO_WORD || !c->x[2] || !c->x[3]) {
        hos_log("patch: HOS_GX_WORKERS tables refused: the batch asks for %u lanes (hook A set %d), words %08x %08x "
                "(want %08x %08x), tables %#llx %#llx; the game's own tables are used", got, lanes, w_mask, w_prio,
                GXW_MASK_WORD, GXW_PRIO_WORD, (unsigned long long)c->x[2], (unsigned long long)c->x[3]);
        return 0;
    }
    /* masks 8 x u64 at +0, priority indexes 8 x u32 at +0x40, third table 8 x u32 at +0x60 */
    const uint64_t t = hos_sys_alloc(0x80, 0x10);
    const uint32_t prio = G32(c->x[3]);   /* (the game's own index for worker 1: 4, below the 7 its assert allows) */
    for (int i = 0; i < GXW_MAX; i++) {
        G64(t + 8 * (uint64_t)i) = 2ull << i;                  /* (the game's pattern: 2, 4, 8, 0x10, 0x20, ...) */
        G32(t + 0x40 + 4 * (uint64_t)i) = prio < 7 ? prio : 4;
        G32(t + 0x60 + 4 * (uint64_t)i) = (uint32_t)i + 1;     /* (1, 2, 3, ...: passed down and never read) */
    }
    hos_log("patch: HOS_GX_WORKERS tables accepted: %d lanes, masks/priorities/third table at %#llx (were %#llx %#llx "
            "%#llx), priority index %u", lanes, (unsigned long long)t, (unsigned long long)c->x[2],
            (unsigned long long)c->x[3], (unsigned long long)c->x[4], prio);
    c->x[2] = t;
    c->x[3] = t + 0x40;
    c->x[4] = t + 0x60;
    return 0;
}

/* ---- HOS_HAVOK_WORKERS ----------------------------------------------------------------------------------------- */
/* STAND-IN: retail runs 5 Havok worker threads. The manager's constructor f_815e1fa0 clamps the hardware thread count to
   6 and stores it in the byte at manager+0x40; f_81dce0c0 passes that byte to f_81cb24e0(x0 = manager + 0x20, w1 = n,
   w2 = flag), which starts max(n, 2) - 1 threads named HavokWorkerThread with masks 2 << i. */
#define HKW_CLAMP_SITE  0x815e2b6cull
#define HKW_CLAMP_WORD  0x528000c9u    /* mov w9, #6 */
#define HKW_CALL_SITE   0x81dce13cull
#define HKW_CALL_WORD   0x39c10281u    /* ldrsb w1, [x20, #0x40] */
#define HKW_RETAIL_N    6              /* n counts the calling thread: 5 workers */
#define HKW_MAX         8

ENTRY_HOOK(0x81cb24e0) {
    static int want = -1;
    int v = __atomic_load_n(&want, __ATOMIC_RELAXED);
    if (__builtin_expect(v < 0, 0)) {
        const char *e = getenv("HOS_HAVOK_WORKERS");
        int n = e ? atoi(e) : 0, was = -1;
        if (e && (n < HKW_RETAIL_N || n > HKW_MAX)) {
            hos_log("patch: HOS_HAVOK_WORKERS=%s refused: accepted values are %d to %d (retail is %d)", e, HKW_RETAIL_N,
                    HKW_MAX, HKW_RETAIL_N - 1);
            n = 0;
        }
        __atomic_compare_exchange_n(&want, &was, n, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED);
        v = __atomic_load_n(&want, __ATOMIC_RELAXED);
    }
    if (!v) return 0;
    const uint32_t n_arg = (uint32_t)c->x[1], w_clamp = G32(HKW_CLAMP_SITE), w_call = G32(HKW_CALL_SITE);
    const unsigned n_byte = G8(c->x[0] + 0x20);   /* (x0 is manager + 0x20, the byte is manager + 0x40) */
    if (w_clamp != HKW_CLAMP_WORD || w_call != HKW_CALL_WORD || n_arg != HKW_RETAIL_N || n_byte != HKW_RETAIL_N) {
        hos_log("patch: HOS_HAVOK_WORKERS=%d refused: words %08x %08x (want %08x %08x), count argument %u and manager "
                "byte %u (want %d and %d); the game keeps its own count", v, w_clamp, w_call, HKW_CLAMP_WORD,
                HKW_CALL_WORD, n_arg, n_byte, HKW_RETAIL_N, HKW_RETAIL_N);
        return 0;
    }
    const uint32_t n = (uint32_t)v + 1;
    c->x[1] = n;
    G8(c->x[0] + 0x20) = (uint8_t)n;
    hos_log("patch: HOS_HAVOK_WORKERS=%d accepted (game patch, a stand-in: retail has %d): count %u -> %u, so %u worker "
            "threads", v, HKW_RETAIL_N - 1, n_arg, n, n - 1);
    return 0;
}

/* ---- (afterglow, test) frame overlap: HOS_DRAW_THREAD=1 runs the draw tasks of the timeline (phase 89 SfxUpdate
   f_81c0e69c, 90 DrawBegin f_81c0dd80, 92 AdhocDraw f_81c0dde0, 93 DrawEnd f_81c0dd98, 95 Flip f_81c0ddb0) on a
   thread of its own, so MainThread goes on to the frame's end and the next frame's update while the frame is drawn.
   MainThread hands off at phase 89 and waits for the draw thread where it next needs the GX machinery (the wait
   hooks below). A stand-in for the console's order: off by default.
     HOS_DRAW_THREAD_SKIP=<bit mask of wait reasons>   leaves waits out (to find which ones cost the window)
     HOS_DRAW_THREAD_FLIP=0    leaves f_81cdd380 (the draw queues' flip) on the draw thread, in AdhocDraw
     HOS_DRAW_THREAD_P53=1     runs the next frame's phase 53 (f_81c15da8, the GX scene's update) at the hand-off
     HOS_DRAW_THREAD_P53=2     the same, and MainThread passes phase 53 as soon as AdhocDraw is done instead of waiting
                               for the whole frame; the full wait moves to phase 84
     HOS_DRAW_THREAD_EARLY=1   the bone and bounds waits end with AdhocDraw; =2: and recording takes the bones from the
                               item's stored copies, not from the live holder
     HOS_DRAW_THREAD_PLAY_ONLY=2   overlap only in the stage phase's STEP_UpdatePhase, not while the match loads, and the scene's group nodes are not edited under the draw
     HOS_DRAW_THREAD_SFX=1     phase 89 (SfxUpdate) goes to the draw thread too, and after it the flip and phase 53. MainThread
                               waits for these three at phase 0. =2: check, see dt_sfx_before
   Known gaps: phase 0 rewrites [S+0xca], which DrawEnd reads; objects made or freed under the draw. */
#include <windows.h>
#include <stdio.h>
void hos_thread_dump(void);
static void dt_call(Ctx *c, uint64_t fn, uint64_t x0, uint64_t x1, uint64_t sp);
enum { DT_LIMITED = 23, DT_LIMITED_LAST = 27, DT_FX_DTOR = 36, DT_N = 37 };   /* (these five never wait longer than DT_LIMIT_S) */
enum { DT_LIMIT_S = 4 };                        /* (longer than any pipeline build seen: 2.4 s) */
static const char *const dt_names[DT_N] = { "GXParallel", "batch 8417be40", "DrawBegin 84152a20", "flush 84152500",
                                            "present 84178820", "delayed delete", "dev 841552c0", "dev 84155620",
                                            "dev 841558c0", "next hand-off", "model instance 80fe1de0", "resource 81b3c320",
                                            "phases 85-88", "scene-tree remove",
                                            "scene register", "scene unregister",
                                            "draw request teardown 84209ee0", "draw request queue grows 8420afc0",
                                            "bone matrices 841b2540", "holder build 81b52518", "sub-mesh destructor 81bf1668",
                                            "flow exit step", "location update 81bc5fa0",
                                            "effect removal 845cf840", "menu portrait 8149e4c0",
                                            "scene group add 844c6258", "scene group remove 844c6360",
                                            "stage step change", "phase 53 (AdhocDraw only)", "phase 84",
                                            "phase 0 (effects only)", "phase 21 (effects only)",
                                            "game flow (effects' inputs only)", "effect made, changed or released (effects only)",
                                            "tree node add 844d2780", "tree node remove 844c6b60",
                                            "effect model destructor" };
static const uint64_t dt_tasks[5] = { 0x81c0e69c, 0x81c0dd80, 0x81c0dde0, 0x81c0dd98, 0x81c0ddb0 };
static int dt_on = -1, dt_skip, dt_flip = 1, dt_p53, dt_sync, dt_first = 1;
static HosThread *dt_thread, *dt_poster;
static uint64_t dt_stack_top, dt_block, dt_adhoc_task;
static SRWLOCK dt_lk = SRWLOCK_INIT;
static CONDITION_VARIABLE dt_req_cv = CONDITION_VARIABLE_INIT, dt_done_cv = CONDITION_VARIABLE_INIT;
static volatile int dt_pending;                 /* 1 from the hand-off until the draw thread has finished the frame */
static volatile int dt_adhoc_busy;              /* 1 from the hand-off until the draw thread's AdhocDraw has returned */
static volatile int dt_sfx_busy;                /* (HOS_DRAW_THREAD_SFX) 1 from the hand-off until effects, flip and phase 53 are done */
static int dt_sfx;                              /* HOS_DRAW_THREAD_SFX: 0, 1, 2 */
static int dt_gate_on;                          /* HOS_DRAW_THREAD_SFX_GATE=1: MainThread waits for the effects at phase 21, not at phase 0 */
static volatile int dt_sfx_inputs;              /* (gate) 1 from the hand-off until the effects have taken their one-shot inputs */
static volatile int dt_stopped;                 /* (=2) a thread stands in one of the waits for the draw thread */
static void dt_stop_here(int gate);
static uint64_t dt_main_fpcr;
static volatile long dt_bonecopy_n;             /* calls of f_8430de14 (DrawEnd's recording jobs copying bones) */
static volatile int dt_step = -1;               /* which task the draw thread is in */
static int dt_handed;                           /* MainThread: this frame's draw tasks went to the draw thread */
static int dt_po = -1;                          /* HOS_DRAW_THREAD_PLAY_ONLY: 0, 1 (default), 2 */
static int dt_in_loop, dt_p53_ran, dt_p53_now, dt_flip_now, dt_dumped;
static long long dt_frames, dt_waits[DT_N], dt_wait_ns[DT_N], dt_work_ns, dt_met[DT_N], dt_task_ns[6];
/* (dt13, counters only) the waits above count every thread. These are MainThread's own, and the draw thread's side of the loop:
   how long it sleeps for the next hand-off, and when AdhocDraw and the whole draw end, counted from the hand-off. */
static long long dt_main_ns[DT_N], dt_idle_ns, dt_adhoc_at_ns, dt_end_at_ns;
static volatile int64_t dt_post_t;
/* (dt13) is the early release right? With HOS_DRAW_THREAD_EARLY the bone and bounds writers stop waiting when AdhocDraw has returned.
   Counted here: how often the draw side still takes a bone holder from a sub-mesh after that (the getter f_81bf3714, on a GX worker or
   the draw thread), how often a writer (f_841b2540, f_81bc5fa0) runs in that stretch, and in how many frames a writer came first and
   a draw-side reader after it. */
static long long dt_late_gets, dt_late_writes, dt_late_frames;
static int dt_early(void);                      /* HOS_DRAW_THREAD_EARLY: 0, 1, 2 */
static volatile int64_t dt_late_get_t, dt_late_write_t;
static int dk_mode(void);                       /* (dt14) HOS_DRAW_THREAD_KEEP: 0, 1, 2 */
static void dk_reset(void), dk_sweep(void), dk_line(void);
static void dt_fxd_line(void);                  /* (dt16) */
static void dt_mine(int why, int64_t ns) { if (hos_self() == dt_poster) __atomic_fetch_add(&dt_main_ns[why], ns, __ATOMIC_RELAXED); }
/* (dt15, counters only) the stretch between two draws. When the draw lane is the long one, MainThread stands in a full wait at the
   draw's end, then runs phases 84 to 88 and the hand-off while the draw thread has nothing to do. Split here, for the frames in which
   MainThread did stand in a full wait: its wake-up, phase 84 up to GraphicsStep (85), up to the RendMan update (87), up to the
   hand-off's entry, the hand-off itself; and for every frame how long the draw thread takes to wake after the hand-off.
   HOS_DRAW_THREAD_SPIN_US=<n> (off by default; timing only): after a draw that MainThread was waiting for, the draw thread spins up to
   n microseconds for the hand-off instead of sleeping at once. */
static volatile int64_t ds_end_t;               /* the draw thread: when it finished the frame */
static volatile int ds_in_wait;                 /* MainThread stands in a full wait */
static int64_t ds_wake_t, ds_t[4];              /* MainThread: out of that wait; 1 GraphicsStep, 2 RendMan update, 3 hand-off entered */
static int ds_wake_why, ds_why, ds_soon;
static long long ds_ns[5], ds_n, ds_dwake_ns, ds_spun;
static void ds_mark(int i) { if (dt_on == 1 && hos_self() == dt_poster) ds_t[i] = hos_now_ns(); }
static int ds_spin(void) {
    static int us = -1;
    if (__builtin_expect(us < 0, 0)) {
        const char *e = getenv("HOS_DRAW_THREAD_SPIN_US");
        int v = e ? atoi(e) : 0;
        if (v < 0) v = 0;
        if (v > 3000) v = 3000;
        if (v) hos_log("patch: HOS_DRAW_THREAD_SPIN_US=%d (timing only): the draw thread spins that long for a hand-off MainThread "
                       "was waiting to make", v);
        us = v;
    }
    return us;
}
static void ds_frame(int64_t post) {            /* MainThread, at the hand-off */
    const int64_t end = ds_end_t, wake = ds_wake_t, in = ds_t[3];
    if (end && wake >= end && in >= wake && post >= in) {
        int64_t t1 = ds_t[1] > wake ? ds_t[1] : wake;
        if (t1 > in) t1 = in;
        int64_t t2 = ds_t[2] > t1 ? ds_t[2] : t1;
        if (t2 > in) t2 = in;
        ds_ns[0] += wake - end;
        ds_ns[1] += t1 - wake;
        ds_ns[2] += t2 - t1;
        ds_ns[3] += in - t2;
        ds_ns[4] += post - in;
        ds_n++;
        ds_why = ds_wake_why;
    }
    ds_wake_t = 0;
    ds_t[1] = ds_t[2] = ds_t[3] = 0;
}
static void ds_line(void) {
    const double n = ds_n ? ds_n * 1e6 : 1;
    hos_log("patch: draw thread (600 frames) between two draws: in %lld frames MainThread stood in a full wait when the draw ended (last "
            "in '%s'); in those, from the draw's end to the hand-off %.3f ms: MainThread wakes after %.3f, phase 84 to GraphicsStep %.3f, "
            "to the RendMan update %.3f, to the hand-off's entry %.3f, the hand-off itself %.3f; the draw thread starts %.3f ms after "
            "the hand-off (every frame); spin %d us, the hand-off came within it %lld times",
            ds_n, ds_n ? dt_names[ds_why] : "-", (ds_ns[0] + ds_ns[1] + ds_ns[2] + ds_ns[3] + ds_ns[4]) / n, ds_ns[0] / n, ds_ns[1] / n,
            ds_ns[2] / n, ds_ns[3] / n, ds_ns[4] / n, __atomic_exchange_n(&ds_dwake_ns, 0, __ATOMIC_RELAXED) / 6e8, ds_spin(),
            __atomic_exchange_n(&ds_spun, 0, __ATOMIC_RELAXED));
    memset(ds_ns, 0, sizeof ds_ns);
    ds_n = 0;
}

static int dt_knob(void) {
    if (__builtin_expect(dt_on < 0, 0)) {
        const char *e = getenv("HOS_DRAW_THREAD"), *s = getenv("HOS_DRAW_THREAD_SKIP"),
                   *f = getenv("HOS_DRAW_THREAD_FLIP"), *p = getenv("HOS_DRAW_THREAD_P53");
        dt_skip = s ? (int)strtol(s, NULL, 0) : 0;
        if (f) dt_flip = atoi(f) != 0;
        dt_p53 = p && (atoi(p) == 1 || atoi(p) == 2) ? atoi(p) : 0;
        const char *pl = getenv("HOS_DRAW_THREAD_PLAY_ONLY");
        dt_po = pl && (atoi(pl) == 0 || atoi(pl) == 2) ? atoi(pl) : 1;
        /* (to bisect a fault) HOS_DRAW_THREAD_SYNC=1: MainThread always waits at phase 96 (almost no overlap);
           =2: at phase 0's FrameBegin (overlap over phases 94-98 only) */
        /* HOS_DRAW_THREAD_FROM=89: SfxUpdate goes to the draw thread too. It reaches middleware (0x8393b898 under
           f_81d494e0) that needs per-thread set-up the draw thread does not have, so the default hands off at 90. */
        dt_first = getenv("HOS_DRAW_THREAD_FROM") && atoi(getenv("HOS_DRAW_THREAD_FROM")) == 89 ? 0 : 1;
        dt_sfx = getenv("HOS_DRAW_THREAD_SFX") ? atoi(getenv("HOS_DRAW_THREAD_SFX")) : 0;
        if (dt_sfx != 1 && dt_sfx != 2) dt_sfx = 0;
        if (dt_sfx) dt_first = 0;
        /* (the flip must be MainThread's, at the hand-off: phase 0 and flow use the queues and frame flags it changes) */
        dt_gate_on = dt_sfx && dt_flip && getenv("HOS_DRAW_THREAD_SFX_GATE") && atoi(getenv("HOS_DRAW_THREAD_SFX_GATE")) == 1;
        dt_sync = getenv("HOS_DRAW_THREAD_SYNC") ? atoi(getenv("HOS_DRAW_THREAD_SYNC")) : 0;
        const int on = e && atoi(e) == 1;
        if (on) hos_log("patch: HOS_DRAW_THREAD=1 (frame overlap, a stand-in): skip mask %#x, flip on MainThread %d, "
                        "phase 53 at the hand-off %d, play only %d, early %s", dt_skip, dt_flip, dt_p53, dt_po,
                        getenv("HOS_DRAW_THREAD_EARLY") ? getenv("HOS_DRAW_THREAD_EARLY") : "0");
        if (on && dt_sfx) hos_log("patch: HOS_DRAW_THREAD_SFX=%d (a stand-in): effects, flip and phase 53 on the draw thread%s",
                                  dt_sfx, dt_sfx == 2 ? "; check: the effects start when MainThread has stopped, shared state compared before that" : "");
        if (!on) dt_gate_on = 0;
        if (on && getenv("HOS_DRAW_THREAD_SFX_GATE")) hos_log("patch: HOS_DRAW_THREAD_SFX_GATE=%s: %s", getenv("HOS_DRAW_THREAD_SFX_GATE"),
            dt_gate_on ? "the next frame's phases 0-20 run beside the effects; the wait is at phase 21" : "off (needs =1, HOS_DRAW_THREAD_SFX and the flip on MainThread)");
        dt_on = on;
    }
    return dt_on;
}

/* MainThread only: wait until the draw thread has finished the frame it was handed */
static void dt_wait_from(int why, int any_thread) {
    if (dt_on != 1 || !dt_pending) return;
    HosThread *me = hos_self();
    if (any_thread ? me == dt_thread : me != dt_poster) return;
    dt_met[why]++;
    if (why < 32 && (dt_skip >> why & 1)) return;
    const int64_t t0 = hos_now_ns();
    if (dt_sfx == 2) dt_stop_here(0);
    if (me == dt_poster) ds_in_wait = 1;
    AcquireSRWLockExclusive(&dt_lk);
    while (dt_pending)
        if ((why >= DT_LIMITED && why <= DT_LIMITED_LAST) || why == DT_FX_DTOR) {                     /* (the caller may hold a lock the draw needs: not traced) */
            hos_cv_sleep(&dt_done_cv, &dt_lk, 100);
            if (dt_pending && hos_now_ns() - t0 > DT_LIMIT_S * 1000000000LL) {
                static volatile long n;
                if (__atomic_fetch_add(&n, 1, __ATOMIC_RELAXED) < 20)
                    hos_log("patch: draw thread: GAVE UP after 4 s at '%s' on thread %s (frame %lld, the draw thread is "
                            "in task %d of 5)", dt_names[why], hos_thread_name(me), dt_frames, dt_step);
                break;
            }
        } else if (!hos_cv_sleep(&dt_done_cv, &dt_lk, 5000) && dt_pending && !dt_dumped) {
            dt_dumped = 1;
            hos_log("patch: draw thread: MainThread has waited 5 s at '%s' (frame %lld, the draw thread is in task %d "
                    "of 5): every thread's state follows", dt_names[why], dt_frames, dt_step);
            hos_thread_dump();
            hos_log_flush();
        }
    ReleaseSRWLockExclusive(&dt_lk);
    dt_waits[why]++;
    dt_wait_ns[why] += hos_now_ns() - t0;
    dt_mine(why, hos_now_ns() - t0);
    if (me == dt_poster) { ds_in_wait = 0; ds_wake_t = hos_now_ns(); ds_wake_why = why; }
}
void hos_dt_wait(int why) { dt_wait_from(why, 0); }

/* wait until the draw thread's AdhocDraw has returned (its recording jobs may still run) */
static void dt_wait_adhoc(int why) {
    dt_met[why]++;
    if (why < 32 && (dt_skip >> why & 1)) return;
    const int64_t t0 = hos_now_ns();
    if (dt_sfx == 2) dt_stop_here(0);
    AcquireSRWLockExclusive(&dt_lk);
    while (dt_adhoc_busy) hos_cv_sleep(&dt_done_cv, &dt_lk, 5000);
    ReleaseSRWLockExclusive(&dt_lk);
    dt_waits[why]++;
    dt_wait_ns[why] += hos_now_ns() - t0;
    dt_mine(why, hos_now_ns() - t0);
}

/* MainThread: wait until the draw thread is done with the effects, the flip and phase 53 (HOS_DRAW_THREAD_SFX) */
static void dt_wait_sfx(void) {
    if (dt_on != 1 || !dt_pending || hos_self() != dt_poster) return;
    dt_met[30]++;
    if (!dt_sfx_busy) return;
    const int64_t t0 = hos_now_ns();
    if (dt_sfx == 2) dt_stop_here(1);
    AcquireSRWLockExclusive(&dt_lk);
    while (dt_sfx_busy)
        if (!hos_cv_sleep(&dt_done_cv, &dt_lk, 5000) && dt_sfx_busy && !dt_dumped) {
            dt_dumped = 1;
            hos_log("patch: draw thread: MainThread has waited 5 s at '%s' (frame %lld, the draw thread is in task %d of 5): "
                    "every thread's state follows", dt_names[30], dt_frames, dt_step);
            hos_thread_dump();
            hos_log_flush();
        }
    ReleaseSRWLockExclusive(&dt_lk);
    dt_waits[30]++;
    dt_wait_ns[30] += hos_now_ns() - t0;
    dt_mine(30, hos_now_ns() - t0);
}

/* HOS_DRAW_THREAD_SFX_GATE=1: any thread but the draw thread and the GX workers waits until the effects, and
   phase 53, are done. why 31: a job of phase 21..88 begins. 32 (MainThread): only until the effects have taken their one-shot inputs,
   which flow writes. 33: somebody makes, changes or releases an effect; the caller may hold a lock the effects need (not traced), so
   that wait gives up after 4 s. */
static void dt_wait_effects(Ctx *c, int why) {
    if (!dt_gate_on || dt_on != 1 || !dt_sfx_busy) return;
    if (why == 32 && (!dt_sfx_inputs || dt_sfx == 2)) return;       /* (check mode: dt_controls keeps the two frames' inputs apart) */
    HosThread *me = hos_self();
    if (me == dt_thread) return;
    const uint64_t w = c->tpidr_el0 ? G64(c->tpidr_el0 + 0x2b8) : 0;
    if (w && G32(w + 0x10) != 0) return;
    const int64_t t0 = hos_now_ns();
    if (dt_sfx == 2) dt_stop_here(why == 31);
    AcquireSRWLockExclusive(&dt_lk);
    while (dt_sfx_busy && (why != 32 || dt_sfx_inputs)) {
        if (hos_cv_sleep(&dt_done_cv, &dt_lk, why == 33 ? 100 : 5000)) continue;
        if (why == 33 && dt_sfx_busy && hos_now_ns() - t0 > DT_LIMIT_S * 1000000000LL) {
            static volatile long n;
            if (__atomic_fetch_add(&n, 1, __ATOMIC_RELAXED) < 20)
                hos_log("patch: draw thread: GAVE UP after 4 s at '%s' on thread %s (frame %lld, the draw thread is in task %d of 5)",
                        dt_names[why], hos_thread_name(me), dt_frames, dt_step);
            break;
        }
        if (why != 33 && dt_sfx_busy && !dt_dumped) {
            dt_dumped = 1;
            hos_log("patch: draw thread: thread %s has waited 5 s at '%s' (frame %lld, the draw thread is in task %d of 5): every "
                    "thread's state follows", hos_thread_name(me), dt_names[why], dt_frames, dt_step);
            hos_thread_dump();
            hos_log_flush();
        }
    }
    ReleaseSRWLockExclusive(&dt_lk);
    __atomic_fetch_add(&dt_met[why], 1, __ATOMIC_RELAXED);
    __atomic_fetch_add(&dt_waits[why], 1, __ATOMIC_RELAXED);
    __atomic_fetch_add(&dt_wait_ns[why], hos_now_ns() - t0, __ATOMIC_RELAXED);
    dt_mine(why, hos_now_ns() - t0);
}
/* a job of the phase scheduler begins (f_84025cb8, x3 = &phase): phases 89-98 belong to the frame whose effects are running */
ENTRY_HOOK(0x84025cb8) {
    if (__builtin_expect(dt_gate_on && dt_sfx_busy, 0)) {
        const uint32_t phase = G32(c->x[3]);
        if (phase >= 21 && phase < 89) dt_wait_effects(c, 31);
    }
    return 0;
}
/* the draw thread: the effects' update has read and cleared its inputs (0x81d49530, 0x845c2988) */
static void dt_inputs_taken(void) {
    AcquireSRWLockExclusive(&dt_lk);
    dt_sfx_inputs = 0;
    ReleaseSRWLockExclusive(&dt_lk);
    WakeAllConditionVariable(&dt_done_cv);
}

/* the stage phase object's step (G = *(0x85b3cdf8), static analysis): [G+0x50] now, [G+0x54] next; two forced jumps the runner
   f_81152560 takes before it runs a step ([+0xa8] with [+0x71] to [+0xac]; [+0xb2] to [+0xb4]) */
enum { STAGE_PLAY = 6, STAGE_SETTLE = 60 };
static int dt_stage_quiet(uint64_t g) {
    if (G32(g + 0x50) != STAGE_PLAY || G32(g + 0x54) != STAGE_PLAY) return 0;
    if (G8(g + 0x71) && G8(g + 0xa8) && G32(g + 0xac) != STAGE_PLAY) return 0;
    return !(G8(g + 0xb2) && G32(g + 0xb4) != STAGE_PLAY);
}
static volatile long dt_bone_stored_n, dt_bone_live_n;   /* EARLY=2: items served from stored copies / left on live bones */

/* close the GX batch if this thread left one open (f_8417bae0 returns at once when none is): a batch can only be
   joined by the thread that began it, so neither thread may hand an open one to the other */
static void dt_join_batch(Ctx *c, uint64_t sp) {
    const uint64_t dev = G64(0x86b18da0);
    if (dev) dt_call(c, 0x8417bae0, dev + 0x660, 0, sp);
}

static void dt_call(Ctx *c, uint64_t fn, uint64_t x0, uint64_t x1, uint64_t sp) {
    A64Fn f = a64_lookup(fn);
    if (!f) { hos_log("patch: draw thread: f_%08llx not found", (unsigned long long)fn); return; }
    c->x[0] = x0;
    c->x[1] = x1;
    c->x[30] = 0;
    if (sp) c->x[31] = sp;
    f(c);
}

/* ---- HOS_DRAW_THREAD_SFX: the effects' update (phase 89, f_81d494e0) on the draw thread. From the hand-off to phase 0 MainThread
   runs only phases 94, 96, 97, 98 and the frame loop outside the phases, and no worker column has a task there. */
/* Shared Havok per-thread scratch memory setup (f_81de0820, 0x81de0988..0x81de09ec), once per helper/draw thread. */
int hos_havok_thread_memory_init(Ctx *c, uint64_t sp, const char *thread_name, const char *log_prefix) {
    const uint64_t router = hos_sys_alloc(0x100, 0x10), name = hos_sys_alloc(0x20, 0x10), man = G64(0x86add3a8);
    const uint32_t slot = G32(0x86adca5c);
    const uint64_t entry = 8ull * *(uint16_t *)GP(0x86add380);
    A64Fn init = man ? a64_lookup(G64(G64(man) + 0x20)) : NULL, get = a64_lookup(0x84929090), set = a64_lookup(0x849290a0),
          tidy = a64_lookup(0x839425a0), table_new = a64_lookup(G64(0x86adca68));
    if (!init || !get || !set || !tidy) {
        if (log_prefix) hos_log("%s: no Havok memory system: effects run without it", log_prefix);
        return 0;
    }
    memset(GP(router), 0, 0x100);
    const size_t nlen = strlen(thread_name);
    memcpy(GP(name), thread_name, nlen < 31 ? nlen + 1 : 31);
    c->x[31] = sp; c->x[30] = 0;
    c->x[0] = man; c->x[1] = router; c->x[2] = name; c->x[3] = 3; init(c);
    c->x[0] = slot; c->x[1] = 0; c->x[30] = 0; c->x[31] = sp; get(c);
    uint64_t table = c->x[0];
    if (!table) {
        if (!table_new) return 0;
        c->x[0] = 0x80; c->x[1] = 1; c->x[30] = 0; c->x[31] = sp; table_new(c);
        table = c->x[0];
        c->x[0] = slot; c->x[1] = table; c->x[30] = 0; c->x[31] = sp; set(c);
    }
    G64(table + entry) = router;
    c->x[0] = 0; c->x[1] = 0; c->x[30] = 0; c->x[31] = sp; tidy(c);
    if (log_prefix)
        hos_log("%s: Havok memory set up (router %#llx, table %#llx)", log_prefix, (unsigned long long)router,
                (unsigned long long)table);
    return 1;
}
static void dt_havok_memory(Ctx *c) {
    hos_havok_thread_memory_init(c, dt_stack_top, "AfterglowDrawThread", "patch: draw thread");
}
/* =2, check: does any other thread change what the effects work on between the hand-off and the gate? The draw thread holds
   the effects back until MainThread stands in a wait (the gate at phase 0, or an earlier one), so everything MainThread and
   the workers do in that time is done and the effects have written nothing. A word that differs from the hand-off was
   written by another thread: there is no allowance for "the effects' own words" (dt4's check had one, learned in 120 frames,
   and counted the effects' rarer writes as faults). The same words are read again after the effects, only to log how many the
   effects write themselves. Not seen: what MainThread READS of the effects in that time. Slow: no overlap with the effects. */
enum { SFX_WORDS = 8192, SFX_NODES = 256 };
typedef struct { uint64_t a, v; } DtWord;
static DtWord dt_w0[SFX_WORDS];
static int dt_n0;
static long dt_sfx_checked, dt_sfx_changed, dt_sfx_own, dt_sfx_early, dt_sfx_full, dt_sfx_late;
static void dt_stop_here(int gate) {                        /* gate 0: another wait than phase 0's */
    AcquireSRWLockExclusive(&dt_lk);
    if (!dt_stopped && !gate) dt_sfx_early++;
    dt_stopped = 1;
    ReleaseSRWLockExclusive(&dt_lk);
    WakeAllConditionVariable(&dt_req_cv);
}
static void dt_watch(uint64_t a, int bytes) {
    if (!a) return;
    for (int k = 0; k < bytes; k += 8) {
        if (dt_n0 == SFX_WORDS) { dt_sfx_full++; return; }
        dt_w0[dt_n0].a = a + k;
        dt_w0[dt_n0++].v = G64(a + k);
    }
}
/* a std::list: end node at `end`, first node in [end + 8]; node: +0 previous, +8 next, +0x10 the object */
static void dt_watch_list(uint64_t end, int from, int bytes) {
    uint64_t p = G64(end + 8);
    for (int i = 0; p && p != end && i < SFX_NODES; i++, p = G64(p + 8)) {
        dt_watch(p, 0x18);
        if (G64(p + 0x10)) dt_watch(G64(p + 0x10) + from, bytes);
    }
}
/* (gate) the effects' inputs that flow writes: [m+0xa8], [m+0xb9] and [[m+0x90]+0x110]. In check mode the effects start after flow:
   they get the values of the hand-off, and flow's go back in after them, as in the game's order. The last two are one-shot: the
   effects read and clear them, and flow adds to what it finds, so flow must find them cleared. */
static struct { uint64_t a, was, next; int bytes, put; } dt_ctl[3];
static long dt_ctl_n;
static uint64_t dt_ctl_get(int i) { const uint64_t a = dt_ctl[i].a; return dt_ctl[i].bytes == 1 ? G8(a) : G32(a); }
static void dt_ctl_set(int i, uint64_t v) { if (dt_ctl[i].bytes == 1) G8(dt_ctl[i].a) = (uint8_t)v; else G32(dt_ctl[i].a) = (uint32_t)v; }
static void dt_controls(int step) {                         /* 0 hand-off, 1 before the effects, 2 after them */
    const uint64_t m = G64(0x85b4d3e0), sys = m ? G64(m + 0x90) : 0;
    if (step == 0) {
        dt_ctl[0].a = m ? m + 0xa8 : 0; dt_ctl[1].a = m ? m + 0xb9 : 0; dt_ctl[2].a = sys ? sys + 0x110 : 0;
        dt_ctl[0].bytes = dt_ctl[2].bytes = 4; dt_ctl[1].bytes = 1;
    }
    for (int i = 0; i < 3; i++) {
        if (!dt_ctl[i].a) continue;
        if (step == 0) { dt_ctl[i].was = dt_ctl_get(i); dt_ctl[i].put = 0; if (i) dt_ctl_set(i, 0); }
        else if (step == 1) {
            dt_ctl[i].next = dt_ctl_get(i);
            dt_ctl[i].put = dt_ctl[i].next != (i ? 0 : dt_ctl[i].was);
            dt_ctl_n += dt_ctl[i].put;
            dt_ctl_set(i, dt_ctl[i].was);
        } else if (dt_ctl[i].put) dt_ctl_set(i, dt_ctl[i].next);
    }
}
static void dt_sfx_before(void) {                           /* on MainThread, at the hand-off */
    const uint64_t m = G64(0x85b4d3e0), env = G64(0x86b1a050), list = G64(0x86b1b730);
    dt_n0 = 0;
    dt_watch(0x85b4d3e0, 8); dt_watch(0x86b1a050, 8); dt_watch(0x86b1b730, 8);
    dt_watch(0x85b18720, 0x20); dt_watch(0x86b1a680, 0x60); dt_watch(0x86b1b3c0, 0x40);
    if (env) { dt_watch(env + 0x14900, 0x10); if (G64(env + 0x14900)) dt_watch(G64(env + 0x14900) + 0x60, 0x30); }
    if (m) {
        dt_watch(m, 0x480);
        dt_watch(G64(m + 0x90), 0x260);
        dt_watch_list(m + 0xc8, 0x80, 0xb8);                /* effect resources: +0xc8.. users, +0x128 count (f_81d49800) */
        /* released handles: [m+0x1f0] of them at [m+0x1b0], the overflow at [m+0x1d0..0x1d8] (f_81d41194, f_81d49380) */
        uint64_t n = (G64(m + 0x1b8) - G64(m + 0x1b0)) / 8, q = G32(m + 0x1f0);
        if (q < n) n = q;
        if (n > SFX_NODES) n = SFX_NODES;
        for (uint64_t i = 0; i < n; i++) {
            dt_watch(G64(m + 0x1b0) + 8 * i, 8);
            if (G64(G64(m + 0x1b0) + 8 * i)) dt_watch(G64(G64(m + 0x1b0) + 8 * i) + 8, 8);      /* (the handle's use count) */
        }
    }
    if (G64(0x85b9ffb8)) dt_watch(G64(0x85b9ffb8) + 0xf8, 8);   /* objects waiting for phase 96's delete */
    dt_watch(G64(0x85b6f930), 0x80);                        /* the LOD manager: a finished effect's model leaves its lists */
    if (list) {                                             /* live effects: list at +0x20, size +0x30; removals +0x118, +0x138 */
        dt_watch(list, 0x158);
        dt_watch_list(list + 0x20, 0, 0x60);
    }
    if (dt_gate_on) dt_controls(0);                     /* (after the copies: it clears two words) */
}
static void dt_sfx_held(void) {                             /* on the draw thread: MainThread has stopped, the effects have not begun */
    if (dt_gate_on) dt_controls(1);
    for (int i = 0; i < dt_n0; i++) {
        const uint64_t v = G64(dt_w0[i].a);
        if (v == dt_w0[i].v) continue;
        if (dt_sfx_changed++ < 20)
            hos_log("patch: effects check: CHANGED by another thread before the effects: [%#llx] %#llx -> %#llx (manager %#llx, live "
                    "effects %#llx)", (unsigned long long)dt_w0[i].a, (unsigned long long)dt_w0[i].v, (unsigned long long)v,
                    (unsigned long long)G64(0x85b4d3e0), (unsigned long long)G64(0x86b1b730));
        dt_w0[i].v = v;
    }
    dt_sfx_checked++;
}
static void dt_sfx_after(void) {
    for (int i = 0; i < dt_n0; i++) dt_sfx_own += G64(dt_w0[i].a) != dt_w0[i].v;
    if (dt_gate_on) dt_controls(2);
}

/* the draw queues' flip, before the update refills them, and the next frame's GX scene update, while nothing is being drawn */
static void dt_flip_p53(Ctx *c, uint64_t block, uint64_t sp) {
    if (dt_flip && !(dt_gate_on && sp)) {    /* (gate: MainThread has done it at the hand-off; the effects use neither the queues
                                                    nor the frame numbers it changes: static analysis) */
        dt_flip_now = 1;
        dt_call(c, 0x81cdd380, G64(0x85b3cd68), 0, sp);
        dt_flip_now = 0;
    }
    if (dt_p53) {
        if (!sp) G32(block + 8) = G32(0x85b0d070);
        dt_p53_now = 1;
        dt_call(c, 0x81c15da8, 0, block, sp);
        dt_p53_now = 0;
        dt_p53_ran = 1;
    }
}

/* the draw thread: its entry is the DrawEnd task's address, so this runs once and never returns */
static void dt_loop(Ctx *c) {
    /* the GX code finds "the current thread's worker object" in thread-local slot 0x2b8 and reads the lane from it
       (f_844f0e1c and sixteen more). The drawing thread is lane 0: the batch object itself. */
    const uint64_t dev = G64(0x86b18da0);
    const uint64_t lane0 = dev ? G64(dev + 0x660) : 0;   /* (the batch's first word points at the lane-0 object) */
    if (lane0 && c->tpidr_el0) G64(c->tpidr_el0 + 0x2b8) = lane0;
    hos_log("patch: draw thread: running (thread pointer %#llx, lane-0 object %#llx, its lane %u)",
            (unsigned long long)c->tpidr_el0, (unsigned long long)lane0, lane0 ? G32(lane0 + 0x10) : 0);
    for (;;) {
        const int64_t idle0 = hos_now_ns();
        if (ds_soon && ds_spin()) {              /* (dt15) MainThread was waiting for this draw: its hand-off is near */
            const int64_t lim = idle0 + ds_spin() * 1000LL;
            while (!dt_pending && hos_now_ns() < lim) __builtin_ia32_pause();
            if (dt_pending) __atomic_fetch_add(&ds_spun, 1, __ATOMIC_RELAXED);
        }
        AcquireSRWLockExclusive(&dt_lk);
        while (!dt_pending) hos_cv_sleep(&dt_req_cv, &dt_lk, INFINITE);
        ReleaseSRWLockExclusive(&dt_lk);
        const int64_t t0 = hos_now_ns();
        __atomic_fetch_add(&ds_dwake_ns, t0 - dt_post_t, __ATOMIC_RELAXED);
        __atomic_fetch_add(&dt_idle_ns, t0 - idle0, __ATOMIC_RELAXED);
        if (!dt_sfx) G32(dt_block + 0x28) = G32(0x85b0d070);   /* (a task block's time step is at +8; SFX: set at the hand-off) */
        /* the batch code asks "is the caller the thread that initialised the job system" ([lane0+0x18], MainThread)
           and takes another begin and join path when it is not. While this thread draws
           it is that thread: the waits keep MainThread off the batch meanwhile. */
        const uint64_t l0 = G64(G64(0x86b18da0) + 0x660), me_tt = hos_thread_guest(hos_self());
        const uint64_t main_tt = G64(l0 + 0x18);
        static int said;
        if (!said) {
            said = 1;
            hos_log("patch: draw thread: lane 0's thread is %#llx (MainThread), this thread is %#llx",
                    (unsigned long long)main_tt, (unsigned long long)me_tt);
        }
        if (!getenv("HOS_DRAW_THREAD_NO_IDENT")) G64(l0 + 0x18) = me_tt;
        const uint64_t fpcr = c->fpcr;
        if (dt_sfx) {
            static int ready;
            if (!ready) { ready = 1; dt_havok_memory(c); }
            c->fpcr = dt_main_fpcr;                      /* (MainThread flushes denormals to zero) */
        }
        for (int i = dt_first; i < 5; i++) {
            dt_step = i;
            if (i == 0 && dt_sfx == 2) {                 /* check: hold the effects until MainThread has stopped */
                AcquireSRWLockExclusive(&dt_lk);
                while (!dt_stopped)
                    if (!hos_cv_sleep(&dt_req_cv, &dt_lk, 2000) && !dt_stopped) { dt_sfx_late++; break; }
                ReleaseSRWLockExclusive(&dt_lk);
                dt_sfx_held();
            }
            const int64_t t1 = hos_now_ns();
            dt_call(c, dt_tasks[i], i == 2 ? dt_adhoc_task : 0, dt_block + 0x20, dt_stack_top);
            if (i == 0 && dt_sfx) {                      /* what the hand-off does without SFX, in the same order */
                dt_join_batch(c, dt_stack_top);
                if (dt_sfx == 2) dt_sfx_after();
                dt_flip_p53(c, dt_block + 0x20, dt_stack_top);
                c->fpcr = fpcr;
                AcquireSRWLockExclusive(&dt_lk);
                dt_sfx_busy = 0;
                dt_sfx_inputs = 0;
                ReleaseSRWLockExclusive(&dt_lk);
                WakeAllConditionVariable(&dt_done_cv);
            }
            dt_task_ns[i] += hos_now_ns() - t1;
            if (i == 2) {                                /* (the jobs that read bones and bounds are AdhocDraw's: static analysis) */
                AcquireSRWLockExclusive(&dt_lk);
                dt_adhoc_busy = 0;
                ReleaseSRWLockExclusive(&dt_lk);
                __atomic_fetch_add(&dt_adhoc_at_ns, hos_now_ns() - dt_post_t, __ATOMIC_RELAXED);
                WakeAllConditionVariable(&dt_done_cv);
            }
        }
        dt_step = 5;
        const int64_t t2 = hos_now_ns();
        dt_join_batch(c, dt_stack_top);
        dt_task_ns[5] += hos_now_ns() - t2;
        dt_step = -1;
        G64(l0 + 0x18) = main_tt;
        dt_work_ns += hos_now_ns() - t0;
        __atomic_fetch_add(&dt_end_at_ns, hos_now_ns() - dt_post_t, __ATOMIC_RELAXED);
        {
            const int64_t wr = __atomic_exchange_n(&dt_late_write_t, 0, __ATOMIC_RELAXED), rd = __atomic_exchange_n(&dt_late_get_t, 0, __ATOMIC_RELAXED);
            if (wr && rd > wr) __atomic_fetch_add(&dt_late_frames, 1, __ATOMIC_RELAXED);
        }
        if (dk_mode() == 2) dk_sweep();
        ds_soon = ds_in_wait;
        ds_end_t = hos_now_ns();
        AcquireSRWLockExclusive(&dt_lk);
        dt_pending = 0;
        ReleaseSRWLockExclusive(&dt_lk);
        WakeAllConditionVariable(&dt_done_cv);
    }
}

/* one of the five draw tasks, entered on some thread: 1 = MainThread skips it (the draw thread runs it) */
static int dt_task(Ctx *c, int i) {
    if (!dt_knob()) return 0;
    HosThread *me = hos_self();
    if (dt_thread && me == dt_thread) {
        if (!dt_in_loop) { dt_in_loop = 1; dt_loop(c); }
        return 0;
    }
    if (!dt_poster) dt_poster = me;
    if (me != dt_poster) return 0;
    if (i == 2) dt_adhoc_task = c->x[0];
    if (i < dt_first) return 0;
    if (i != dt_first) {
        const int skip = dt_handed;
        if (i == 4) dt_handed = 0;
        return skip;
    }
    /* the hand-off (phase 90, or 89) */
    if (!dt_adhoc_task) return 0;                /* (not until AdhocDraw's task object has been seen once) */
    {   /* no overlap outside play: the in-game flow's "step is 0x18" byte. HOS_DRAW_THREAD_PLAY_ONLY=0: always */
        static long long kept;
        static int quiet;                        /* frames in a row in STEP_UpdatePhase */
        const int po = dt_po;
        const uint64_t fl = G64(0x85b3cdf8);
        int in_play = fl && G8(fl + 0x4728) == 1;
        if (po == 2) {
            quiet = in_play && dt_stage_quiet(fl) ? quiet + 1 : 0;
            in_play = quiet > STAGE_SETTLE;
        }
        static int was = -1;
        if (in_play != was) {
            was = in_play;
            hos_log("patch: draw thread: in play %d at frame %lld (%lld frames drawn on MainThread so far)%s", in_play,
                    dt_frames, kept, po ? "" : " (ignored: HOS_DRAW_THREAD_PLAY_ONLY=0)");
        }
        if (po && !in_play) {
            hos_dt_wait(9);
            dt_p53_ran = 0;                      /* (loading frames may have no phase 53: never skip a later one for this) */
            kept++;
            return 0;
        }
    }
    if (!dt_thread) {
        const uint64_t tt = hos_sys_alloc(0x200, 0x10), stack = hos_sys_alloc(0x100000, 0x1000);
        dt_stack_top = (stack + 0x100000) & ~15ULL;
        dt_block = hos_sys_alloc(0x80, 0x10);    /* +0x00 MainThread's task block, +0x20 the draw thread's */
        HosThread *t = hos_thread_create(tt, 0x81c0dd98, 0, stack, 0x100000, 16, -2);
        hos_thread_set_name(t, "DrawThread");
        dt_thread = t;
        hos_thread_start(t);
        hos_log("patch: draw thread started (thread object %#llx, stack %#llx, AdhocDraw's task %#llx)",
                (unsigned long long)tt, (unsigned long long)stack, (unsigned long long)dt_adhoc_task);
    }
    ds_t[3] = hos_now_ns();
    hos_dt_wait(9);                              /* the frame before this one must be drawn */
    {   /* HOS_GX_NO_WAIT_SUBMIT=1: the game's own switches "L:WaitRenderThreadBeforeDraw" (0x85b0f962) and
           "L: Enable WaitForSubmit" (0x85b0f963), both 1 in the image, set to 0: DrawBegin does not wait for the
           render thread to have executed the frame before */
        static int nw = -1;
        if (nw < 0) {
            nw = getenv("HOS_GX_NO_WAIT_SUBMIT") ? atoi(getenv("HOS_GX_NO_WAIT_SUBMIT")) : 0;
            if (nw) hos_log("patch: HOS_GX_NO_WAIT_SUBMIT=%d (a stand-in): switches were %u %u", nw, G8(0x85b0f962), G8(0x85b0f963));
        }
        if (nw & 1) G8(0x85b0f963) = 0;
        if (nw & 2) G8(0x85b0f962) = 0;
    }
    const uint64_t x0 = c->x[0], x1 = c->x[1], x30 = c->x[30];
    dt_join_batch(c, 0);
    if (dt_sfx) {
        G32(dt_block + 0x28) = G32(x1 + 8);      /* this frame's time step, as the game gave it to the task */
        dt_main_fpcr = c->fpcr;
        if (dt_gate_on) {
            dt_flip_now = 1;
            dt_call(c, 0x81cdd380, G64(0x85b3cd68), 0, 0);
            dt_flip_now = 0;
        }
        if (dt_sfx == 2) dt_sfx_before();
    } else dt_flip_p53(c, dt_block, 0);
    c->x[0] = x0; c->x[1] = x1; c->x[30] = x30;
    dt_post_t = hos_now_ns();
    ds_frame(dt_post_t);
    if (dk_mode() && !dt_pending) dk_reset();
    AcquireSRWLockExclusive(&dt_lk);
    dt_pending = 1;
    dt_adhoc_busy = 1;
    dt_sfx_busy = dt_sfx != 0;
    dt_sfx_inputs = dt_gate_on;
    dt_stopped = 0;
    ReleaseSRWLockExclusive(&dt_lk);
    WakeAllConditionVariable(&dt_req_cv);
    dt_handed = 1;
    if (++dt_frames % 600 == 0) {
        char b[2400]; int n = 0;
        b[0] = 0;
        for (int k = 0; k < DT_N; k++)
            if (dt_met[k] && n < 2200) {
                n += snprintf(b + n, sizeof b - n, " %s met %lld waited %lld (%.2f ms each);", dt_names[k], dt_met[k],
                              dt_waits[k], dt_waits[k] ? dt_wait_ns[k] / 1e6 / dt_waits[k] : 0.0);
                dt_met[k] = dt_waits[k] = dt_wait_ns[k] = 0;
            }
        hos_log("patch: draw thread (600 frames): its tasks %.2f ms a frame (Sfx %.2f, DrawBegin %.2f, AdhocDraw %.2f, "
                "DrawEnd %.2f, Flip %.2f, last join %.2f); MainThread:%s", dt_work_ns / 1e6 / 600,
                dt_task_ns[0] / 6e8, dt_task_ns[1] / 6e8, dt_task_ns[2] / 6e8, dt_task_ns[3] / 6e8, dt_task_ns[4] / 6e8,
                dt_task_ns[5] / 6e8, n ? b : " met no wait");
        {   /* (dt13) */
            char m[1600]; int k2 = 0; long long sum = 0;
            m[0] = 0;
            for (int k = 0; k < DT_N; k++) {
                const long long v = __atomic_exchange_n(&dt_main_ns[k], 0, __ATOMIC_RELAXED);
                sum += v;
                if (v >= 6000000 && k2 < 1400) k2 += snprintf(m + k2, sizeof m - k2, " %s %.2f;", dt_names[k], v / 6e8);
            }
            hos_log("patch: draw thread (600 frames) MainThread's own waits %.2f ms a frame:%s the draw thread sleeps %.2f ms a frame for "
                    "the hand-off; from the hand-off AdhocDraw ends after %.2f ms, the draw after %.2f ms", sum / 6e8, k2 ? m : " none;",
                    __atomic_exchange_n(&dt_idle_ns, 0, __ATOMIC_RELAXED) / 6e8, __atomic_exchange_n(&dt_adhoc_at_ns, 0, __ATOMIC_RELAXED) / 6e8,
                    __atomic_exchange_n(&dt_end_at_ns, 0, __ATOMIC_RELAXED) / 6e8);
            hos_log("patch: draw thread (600 frames) after AdhocDraw returned: the draw side took a bone holder %lld times, bone or bounds writers "
                    "ran %lld times, frames with a writer first and a draw-side reader after it: %lld%s",
                    __atomic_exchange_n(&dt_late_gets, 0, __ATOMIC_RELAXED), __atomic_exchange_n(&dt_late_writes, 0, __ATOMIC_RELAXED),
                    __atomic_exchange_n(&dt_late_frames, 0, __ATOMIC_RELAXED), dt_early() ? "" : " (EARLY is off: writers wait for the whole draw)");
            dk_line();
            ds_line();
            dt_fxd_line();
        }
        hos_log("patch: draw thread: f_8430de14 (bone copies while recording) called %ld times in these 600 frames",
                __atomic_exchange_n(&dt_bonecopy_n, 0, __ATOMIC_RELAXED));
        const long stored = __atomic_exchange_n(&dt_bone_stored_n, 0, __ATOMIC_RELAXED),
                   live = __atomic_exchange_n(&dt_bone_live_n, 0, __ATOMIC_RELAXED);
        if (stored || live)
            hos_log("patch: draw thread: bones while recording: %ld items from their stored copies, %ld STILL LIVE", stored, live);
        if (dt_sfx == 2)
            hos_log("patch: effects check: %ld frames compared, %ld words CHANGED by another thread, %ld changed by the effects "
                    "themselves; the last frame watched %d words; %ld frames let go by another wait than phase 0's, %ld after 2 s without one, "
                    "%ld times too many words "
                    "(all since the start)", dt_sfx_checked, dt_sfx_changed, dt_sfx_own, dt_n0, dt_sfx_early, dt_sfx_late, dt_sfx_full);
        if (dt_sfx == 2 && dt_gate_on) hos_log("patch: effects check: %ld times flow wrote an input of the next effects (kept apart, not counted)", dt_ctl_n);
        dt_work_ns = 0;
        memset(dt_task_ns, 0, sizeof dt_task_ns);
    }
    return 1;
}
ENTRY_HOOK(0x81c0e69c) { return dt_task(c, 0); }
ENTRY_HOOK(0x81c0dd80) { return dt_task(c, 1); }
ENTRY_HOOK(0x81c0dde0) { return dt_task(c, 2); }
ENTRY_HOOK(0x81c0dd98) { return dt_task(c, 3); }
ENTRY_HOOK(0x81c0ddb0) { return dt_task(c, 4); }
ENTRY_HOOK(0x81cdd380) {                         /* the flip: already done at the hand-off */
    return dt_on == 1 && dt_flip && !dt_flip_now && dt_thread && hos_self() == dt_thread;
}
ENTRY_HOOK(0x81c15da8) {                         /* phase 53: already done at the last hand-off */
    if (dt_on != 1 || dt_p53_now) return 0;
    if (dt_p53 == 2 && dt_p53_ran && hos_self() == dt_poster) {
        if (dt_adhoc_busy) dt_wait_adhoc(28);    /* (phases 54 on write what AdhocDraw reads; the bone gate is not met
                                                    in every frame) */
        dt_p53_ran = 0;
        return 1;
    }
    hos_dt_wait(1);                              /* (before f_844ed824 takes dev+0x6b0, which the draw thread needs) */
    if (!dt_p53 || hos_self() != dt_poster) return 0;
    if (!dt_p53_ran) return 0;
    dt_p53_ran = 0;
    return 1;
}
ENTRY_HOOK(0x841792c0) {
    /* HOS_GX_P53_INLINE=1: the phase 53 batch (called from 0x84218508, 0.04 ms of work) runs on the caller through the
       game's own serial path instead of waking every GX worker and waiting for them all */
    static int inl = -1;
    if (__builtin_expect(inl < 0, 0)) {
        const char *e = getenv("HOS_GX_P53_INLINE");
        inl = e && atoi(e) == 1;
        if (inl) hos_log("patch: HOS_GX_P53_INLINE=1 (game patch, a stand-in): the phase 53 batch runs inline");
    }
    /* (gate) the effects' first batches after they have taken their inputs: called from f_845c2780 (two) and f_84686300 */
    if (dt_sfx_inputs && (c->x[30] == 0x845c3068 || c->x[30] == 0x845c3334 || c->x[30] == 0x84686380) && hos_self() == dt_thread)
        dt_inputs_taken();
    hos_dt_wait(0);
    if (inl && c->x[30] == 0x8421850c) c->x[2] = (c->x[2] & ~0xffffffffULL) | 1;
    return 0;
}
ENTRY_HOOK(0x8417be40) { hos_dt_wait(1); return 0; }
ENTRY_HOOK(0x84152a20) { hos_dt_wait(2); return 0; }
ENTRY_HOOK(0x84152500) { hos_dt_wait(3); return 0; }
ENTRY_HOOK(0x84178820) { hos_dt_wait(4); return 0; }
ENTRY_HOOK(0x81dd58e0) {
    if (dt_on == 1 && dt_pending) {
        const uint64_t m = G64(0x85b9ffb8);
        if (dt_sync == 1 || (m && G64(m + 0xf8))) hos_dt_wait(5);
    }
    return 0;
}
/* Phase 96 deletes one object from the stack [*(0x85b9ffb8)+0xf8]. The gate above looks at the stack before the phase starts; the
   effects on the draw thread may push an object later (a finished effect's model is destroyed through virtual calls), and the
   phase's own loop would then delete it under the draw. Only that loop's call (return address 0x81dd593c) waits. */
ENTRY_HOOK(0x811f9de0) { if (dt_sfx && c->x[30] == 0x81dd593c) hos_dt_wait(5); return 0; }
ENTRY_HOOK(0x81c0dca0) { if (dt_sfx && !dt_gate_on) dt_wait_sfx(); if (dt_sync == 2) hos_dt_wait(5); return 0; }   /* phase 0 FrameBegin */
ENTRY_HOOK(0x84155620) { hos_dt_wait(7); return 0; }
ENTRY_HOOK(0x841558c0) { hos_dt_wait(8); return 0; }
ENTRY_HOOK(0x80fe1de0) { dt_wait_from(10, 1); return 0; }   /* one model instance built */   /* worker tasks that call straight into GX scene code */
ENTRY_HOOK(0x81b3c320) { dt_wait_from(11, 1); return 0; }
/* MainThread's own draw preparation (phase 85 GraphicsStep, the RendMan update, phase 87 DrawStep): never under the
   draw of the frame before. In play the wait at phase 53 has already happened; during a load phase 53 does not run. */
ENTRY_HOOK(0x81c17f84) { hos_dt_wait(12); ds_mark(1); return 0; }
ENTRY_HOOK(0x81c17ff8) { hos_dt_wait(12); ds_mark(1); return 0; }
ENTRY_HOOK(0x81c180b0) { hos_dt_wait(12); ds_mark(1); return 0; }
ENTRY_HOOK(0x81ce2c60) { hos_dt_wait(12); ds_mark(2); return 0; }
ENTRY_HOOK(0x81ddda00) { hos_dt_wait(12); return 0; }
/* a scene-tree node unlinked and freed (f_844cf920, every remove passes here): not under the draw thread's culling
   walk, which takes no lock. GX workers and the draw thread itself go through. */
ENTRY_HOOK(0x844cf920) {
    if (dt_on != 1 || !dt_pending) return 0;
    const uint64_t w = c->tpidr_el0 ? G64(c->tpidr_el0 + 0x2b8) : 0;
    if (w && G32(w + 0x10) != 0) return 0;
    dt_wait_from(13, 1);
    return 0;
}
/* the pending draw requests ([mgr+0x28..0x30]) are walked by a GX worker job with no lock (f_8420a260): a sub-mesh's
   teardown or rebuild erases entries and frees their object, a push may move the queue. Not under
   the draw; GX workers and the draw thread itself go through. */
static int dt_req_gate(Ctx *c, int why) {
    if (dt_on != 1 || !dt_pending) return 0;
    const uint64_t w = c->tpidr_el0 ? G64(c->tpidr_el0 + 0x2b8) : 0;
    if (w && G32(w + 0x10) != 0) return 0;
    dt_wait_from(why, 1);
    return 0;
}
ENTRY_HOOK(0x84209ee0) { return dt_req_gate(c, 16); }
ENTRY_HOOK(0x8420afc0) { return dt_req_gate(c, 17); }
/* the bone holder's matrices are rewritten in place (f_841b2540, LocationUpdate) while the draw-item jobs copy them
   (f_84308a40): stretched vertices. Its builders and the sub-mesh destructor free what those jobs read. */
/* HOS_DRAW_THREAD_EARLY=1: the bone and bounds waits end when the draw thread's AdhocDraw has returned, not at the
   end of its frame. Only right if DrawEnd's recording jobs copy no bones (f_8430de14: counted in the 600-frame line). */
static int dt_early(void) {
    static int early = -1;
    if (__builtin_expect(early < 0, 0)) {
        const char *e = getenv("HOS_DRAW_THREAD_EARLY");
        early = e && (atoi(e) == 1 || atoi(e) == 2) ? atoi(e) : 0;
    }
    return early;
}
/* (dt14) HOS_DRAW_THREAD_KEEP=1: the location update of the next frame (f_81bc5fa0) does not wait for the draw. Per model M the
   draw of frame N gets a record made before the update's first write: a copy of the bone holder's 0x40 bytes (H = M+0xc0: slot
   pointers, index, count, flags), of the bounds [M+0xa0..0xbf], and of the one ring slot the update will overwrite (the slot after
   the index; with one slot that is the current pose, with two the previous one). The record's pointer for that slot leads to the
   copy, the other pointer stays the model's own (the update does not write that slot). The record is made by whoever comes first,
   the draw-item function f_811fa2d8 taking the holder or the bounds from the sub-mesh (getters f_81bf3714 and f_81bf36a8, told by
   their return address), or the update at its entry; both under one lock, so it never copies a model that is being written. The
   draw side then gets the record in place of the holder and the saved bounds, to the end of the draw. Records live in guest
   memory of our own, dropped at the next hand-off.
   What still waits, now to the END of the draw: a second update of one model under one draw, a model with no record (no room, or
   a slot count that is not 1 or 2), and every other caller of the bone writer f_841b2540.
   Sub-meshes with a holder of their own ([sm+0x148]) are left as they were: the draw reads the live holder, their writers wait.
   =2, the check: every wait stays (to the end of the draw), records are made all the same and compared byte for byte with the
   model at every getter call and at the end of the draw; the draw reads the model. "DIFFERENT" must be 0.
   The check cannot see a draw-side reader that does not come through the two getters at f_811fa2d8. */
#define DK_N 4096
#define DK_ARENA 0x1000000ULL
static volatile uint64_t dk_key[DK_N];          /* model (guest address); 0 = free */
static volatile uint64_t dk_val[DK_N];          /* its record (guest address); 1 = none: the draw reads the model, its writers wait */
static volatile int dk_wr[DK_N], dk_bw[DK_N];   /* location updates / bone writes let through under this draw */
static SRWLOCK dk_lk = SRWLOCK_INIT;
static uint64_t dk_mem, dk_top, dk_gen;
static int dk_used;
static long long dk_made, dk_bytes, dk_none, dk_passed, dk_held, dk_empty, dk_listen, dk_odd, dk_stale, dk_cmp, dk_diff;
static long long dk_by[5], dk_by_live;                    /* (readers outside the getters, below) */
static _Thread_local int dk_cur = -1;           /* the table entry of the location update this thread is in, if it was let through */
static int dk_mode(void) {
    static int m = -1;
    if (__builtin_expect(m < 0, 0)) {           /* (first asked at the first hand-off, on MainThread) */
        const char *e = getenv("HOS_DRAW_THREAD_KEEP");
        int v = e && (atoi(e) == 1 || atoi(e) == 2) ? atoi(e) : 0;
        if (v) {
            dk_mem = hos_region_alloc(DK_ARENA, 0x10000);
            if (dk_mem) memset(GP(dk_mem), 0, DK_ARENA);
            else v = 0;
            hos_log("patch: HOS_DRAW_THREAD_KEEP=%d: %s", v, v == 1 ? "the location update does not wait for the draw (records per model)"
                    : v == 2 ? "check: waits kept to the end of the draw, records compared" : "no memory for the records, off");
        }
        m = v;
    }
    return m;
}
static void dk_reset(void) {
    if (dk_used) memset((void *)dk_key, 0, sizeof dk_key);
    dk_used = 0;
    dk_top = 0;
    dk_gen++;
}
static uint64_t dk_alloc(uint64_t n) {          /* (under dk_lk) */
    const uint64_t a = (dk_top + 15) & ~15ULL;
    if (a + n > DK_ARENA) return 0;
    dk_top = a + n;
    return dk_mem + a;
}
/* record: +0x00 the holder's 0x40 bytes (slot pointers changed as said above), +0x40 bounds, +0x60 model, +0x68 frame stamp,
   +0x70 bytes per slot, +0x74 the copied slot */
static uint64_t dk_make(uint64_t m) {           /* (under dk_lk) */
    const uint64_t h = m + 0xc0;
    const uint32_t idx = G32(h + 0x30), cnt = G32(h + 0x34), bones = G32(h + 0x38);
    if (cnt < 1 || cnt > 2 || idx >= cnt || bones > 0x4000) return 1;
    const uint32_t nxt = (idx + 1) % cnt;
    const uint64_t n = (uint64_t)(bones < 2 ? 2 : bones) * 0x30;   /* (what the builder f_81bc5b40 gives each slot) */
    const uint64_t rec = dk_alloc(0x80);
    if (!rec) return 1;
    memcpy(GP(rec), GP(h), 0x40);
    memcpy(GP(rec + 0x40), GP(m + 0xa0), 0x20);
    G64(rec + 0x60) = m;
    G64(rec + 0x68) = dk_gen;
    G32(rec + 0x70) = (uint32_t)n;
    G32(rec + 0x74) = nxt;
    for (int set = 0; set < 3; set++) {
        const uint64_t p = G64(h + 0x10 * set + 8 * nxt);
        if (!p) continue;
        const uint64_t q = dk_alloc(n);
        if (!q) return 1;
        memcpy(GP(q), GP(p), n);
        G64(rec + 0x10 * set + 8 * nxt) = q;
        dk_bytes += n;
    }
    dk_made++;
    return rec;
}
/* the model's table entry, made if there is none; -1: the table is full */
static int dk_find(uint64_t m) {
    uint32_t i = ((uint32_t)(m >> 4) * 0x9E3779B1u) >> 20;
    int k = 0, e = -1;
    for (; k < DK_N; k++, i = (i + 1) & (DK_N - 1)) {
        const uint64_t key = __atomic_load_n(&dk_key[i], __ATOMIC_ACQUIRE);
        if (key == m) return (int)i;
        if (!key) break;
    }
    AcquireSRWLockExclusive(&dk_lk);
    for (; k < DK_N; k++, i = (i + 1) & (DK_N - 1)) {
        if (dk_key[i] == m) { e = (int)i; break; }
        if (dk_key[i]) continue;
        if (dk_used < DK_N * 3 / 4) {
            const uint64_t rec = dk_make(m);
            if (rec == 1) dk_none++;
            dk_val[i] = rec;
            dk_wr[i] = dk_bw[i] = 0;
            __atomic_store_n(&dk_key[i], m, __ATOMIC_RELEASE);
            dk_used++;
            e = (int)i;
        }
        break;
    }
    ReleaseSRWLockExclusive(&dk_lk);
    return e;
}
static void dk_compare(int e) {
    const uint64_t m = dk_key[e], rec = dk_val[e], h = m + 0xc0;
    if (rec <= 1) return;
    const uint32_t n = G32(rec + 0x70), nxt = G32(rec + 0x74);
    int bad = 0;
    if (memcmp(GP(h + 0x30), GP(rec + 0x30), 0x10)) bad |= 1;                  /* index, count, bone count, flags */
    for (int j = 0; j < 6; j++) {
        const uint64_t p = G64(h + 8 * j), q = G64(rec + 8 * j);
        if ((uint32_t)(j & 1) == nxt && p && q != p) { if (memcmp(GP(p), GP(q), n)) bad |= 2; }   /* the copied slot */
        else if (p != q) bad |= 4;                                               /* a slot pointer */
    }
    if (memcmp(GP(m + 0xa0), GP(rec + 0x40), 0x20)) bad |= 8;                  /* bounds */
    __atomic_fetch_add(&dk_cmp, 1, __ATOMIC_RELAXED);
    if (bad && __atomic_fetch_add(&dk_diff, 1, __ATOMIC_RELAXED) < 8)
        hos_log("patch: HOS_DRAW_THREAD_KEEP=2: DIFFERENT, model %#llx: %s%s%s%s(draw thread in task %d)", (unsigned long long)m,
                bad & 1 ? "index or flags, " : "", bad & 2 ? "bones of the saved slot, " : "", bad & 4 ? "a slot pointer, " : "",
                bad & 8 ? "bounds, " : "", dt_step);
}
static void dk_sweep(void) {
    for (int i = 0; i < DK_N; i++) if (dk_key[i]) dk_compare(i);
}
static void dk_line(void) {
    if (!dk_mode()) return;
    hos_log("patch: draw thread (600 frames) KEEP=%d: %lld model records made (%.0f KB of bones a frame), %lld models without one; location "
            "updates let through under the draw %lld, held to its end %lld, calls that write no pose %lld; of those let through %lld had a "
            "listener ([M+0x118]); "
            "getter calls outside AdhocDraw, DrawEnd and the last join %lld; stale records met %lld; compared %lld, DIFFERENT %lld",
            dk_mode(), __atomic_exchange_n(&dk_made, 0, __ATOMIC_RELAXED), __atomic_exchange_n(&dk_bytes, 0, __ATOMIC_RELAXED) / 1024.0 / 600,
            __atomic_exchange_n(&dk_none, 0, __ATOMIC_RELAXED), __atomic_exchange_n(&dk_passed, 0, __ATOMIC_RELAXED),
            __atomic_exchange_n(&dk_held, 0, __ATOMIC_RELAXED), __atomic_exchange_n(&dk_empty, 0, __ATOMIC_RELAXED),
            __atomic_exchange_n(&dk_listen, 0, __ATOMIC_RELAXED),
            __atomic_exchange_n(&dk_odd, 0, __ATOMIC_RELAXED), __atomic_exchange_n(&dk_stale, 0, __ATOMIC_RELAXED),
            __atomic_exchange_n(&dk_cmp, 0, __ATOMIC_RELAXED), __atomic_exchange_n(&dk_diff, 0, __ATOMIC_RELAXED));    hos_log("patch: draw thread (600 frames) KEEP readers outside the getters: wrapper 8430b058 %lld, wrapper 8430b140 %lld, 84333220 %lld, "
            "84403240 %lld, 844b3120 %lld; of them with a LIVE model holder %lld",
            __atomic_exchange_n(&dk_by[0], 0, __ATOMIC_RELAXED), __atomic_exchange_n(&dk_by[1], 0, __ATOMIC_RELAXED),
            __atomic_exchange_n(&dk_by[2], 0, __ATOMIC_RELAXED), __atomic_exchange_n(&dk_by[3], 0, __ATOMIC_RELAXED),
            __atomic_exchange_n(&dk_by[4], 0, __ATOMIC_RELAXED), __atomic_exchange_n(&dk_by_live, 0, __ATOMIC_RELAXED));
}
static int dk_draw_side(Ctx *c) {
    if (hos_self() == dt_thread) return 1;
    const uint64_t w = c->tpidr_el0 ? G64(c->tpidr_el0 + 0x2b8) : 0;
    return w && G32(w + 0x10) != 0;
}
/* the draw-item function asks a sub-mesh for its holder (which = 0) or its bounds: the table entry of its model, or -1 */
static int dk_ask(Ctx *c) {
    const uint64_t sm = c->x[0];
    if (!sm || G64(sm + 0x148)) return -1;
    const uint64_t m = G64(sm + 0x140);
    if (!m || !dk_draw_side(c)) return -1;
    if (dt_step != 2 && dt_step != 3 && dt_step != 5) __atomic_fetch_add(&dk_odd, 1, __ATOMIC_RELAXED);
    const int e = dk_find(m);
    return e >= 0 && dk_val[e] > 1 ? e : -1;
}
/* the sub-mesh's bounds getter, vtable[0x60]: [x8] = the box, both w set to 1.0 (the mask at 0x84c458d0 selects w) */
ENTRY_HOOK(0x81bf36a8) {
    if (__builtin_expect(dt_on != 1 || !dt_pending, 1)) return 0;
    if (c->x[30] != 0x811fa468 || !dk_mode()) return 0;
    const int e = dk_ask(c);
    if (e < 0) return 0;
    if (dk_mode() == 2) { dk_compare(e); return 0; }
    uint32_t box[8], mask[4];
    const uint32_t one = 0x3f800000u;
    memcpy(box, GP(dk_val[e] + 0x40), 0x20);
    memcpy(mask, GP(0x84c458d0), 0x10);
    memcpy(c->vreg[2], box + 4, 0x10);
    for (int i = 0; i < 4; i++) {
        box[i] = (box[i] & ~mask[i]) | (one & mask[i]);
        box[4 + i] = (box[4 + i] & ~mask[i]) | (one & mask[i]);
    }
    memcpy(GP(c->x[8]), box, 0x20);
    HOS_WRITTEN(GP(c->x[8]), 0x20);
    memcpy(c->vreg[1], box, 0x10);              /* (the registers as the game's getter leaves them) */
    memcpy(c->vreg[0], box + 4, 0x10);
    for (int i = 0; i < 4; i++) memcpy((uint8_t *)c->vreg[3] + 4 * i, &one, 4);
    return 1;
}
/* (counters only) the draw-side readers that do not come through the getters and did not run in the measured match: the two pass-through wrappers of f_84306620 (holder = x3), f_84333220 (holder = x2), and two that take
   it from a stored entry (f_84403240, f_844b3120: entries counted only). "live" = the holder is a model's own (M+0xc0) and that
   model has a record in this draw: the one case HOS_DRAW_THREAD_KEEP=1 does not cover. All five must stay 0, or be read. */
static void dk_bypass(int which, uint64_t h) {
    if (__builtin_expect(dk_mem == 0, 1) || dt_on != 1 || !dt_pending) return;
    __atomic_fetch_add(&dk_by[which], 1, __ATOMIC_RELAXED);
    if (h < 0xc0 || h - dk_mem < DK_ARENA) return;      /* (none, or a record: fine) */
    const uint64_t m = h - 0xc0;
    uint32_t i = ((uint32_t)(m >> 4) * 0x9E3779B1u) >> 20;
    for (int k = 0; k < DK_N; k++, i = (i + 1) & (DK_N - 1)) {
        const uint64_t key = __atomic_load_n(&dk_key[i], __ATOMIC_ACQUIRE);
        if (!key) return;
        if (key == m) {
            if (__atomic_fetch_add(&dk_by_live, 1, __ATOMIC_RELAXED) < 8)
                hos_log("patch: HOS_DRAW_THREAD_KEEP: reader %d took the live holder of model %#llx (draw thread in task %d)", which,
                        (unsigned long long)m, dt_step);
            return;
        }
    }
}
ENTRY_HOOK(0x8430b058) { dk_bypass(0, c->x[3]); return 0; }
ENTRY_HOOK(0x8430b140) { dk_bypass(1, c->x[3]); return 0; }
ENTRY_HOOK(0x84333220) { dk_bypass(2, c->x[2]); return 0; }
ENTRY_HOOK(0x84403240) { dk_bypass(3, 0); return 0; }
ENTRY_HOOK(0x844b3120) { dk_bypass(4, 0); return 0; }
static int dt_bone_gate(Ctx *c, int why) {
    if (!dt_early()) return dt_req_gate(c, why);
    if (dt_on != 1 || hos_self() == dt_thread) return 0;
    if (!dt_adhoc_busy && !dt_pending) return 0;
    const uint64_t w = c->tpidr_el0 ? G64(c->tpidr_el0 + 0x2b8) : 0;
    if (w && G32(w + 0x10) != 0) return 0;
    if (!dt_adhoc_busy) {                           /* (dt13) a writer under the draw, after the early release */
        __atomic_fetch_add(&dt_late_writes, 1, __ATOMIC_RELAXED);
        int64_t none = 0;
        __atomic_compare_exchange_n(&dt_late_write_t, &none, hos_now_ns(), 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED);
        return 0;
    }
    dt_wait_adhoc(why);
    return 0;
}
/* (dt13, counter only) the sub-mesh's bone holder getter, vtable[0x70] */
static int dk_holder(Ctx *c);
static int dt_late_get(Ctx *c);
ENTRY_HOOK(0x81bf3714) {
    if (__builtin_expect(dt_on != 1 || !dt_pending, 1)) return 0;
    if (!dt_adhoc_busy) dt_late_get(c);
    /* (dt14) the draw side's three calls of this getter: the draw-item function f_811fa2d8, the request-queue draw's filler
       f_81bf2710 (sub-mesh vtable[0x20], feeds f_8420be60) and f_81bf2608 (vtable[0x40]) */
    if ((c->x[30] == 0x811fa354 || c->x[30] == 0x81bf2740 || c->x[30] == 0x81bf2630) && dk_mode()) return dk_holder(c);
    return 0;
}
static int dt_late_get(Ctx *c) {
    if (hos_self() != dt_thread) {
        const uint64_t w = c->tpidr_el0 ? G64(c->tpidr_el0 + 0x2b8) : 0;
        if (!w || G32(w + 0x10) == 0) return 0;
    }
    if (!c->x[0] || (!G64(c->x[0] + 0x140) && !G64(c->x[0] + 0x148))) return 0;    /* (no holder) */
    __atomic_fetch_add(&dt_late_gets, 1, __ATOMIC_RELAXED);
    __atomic_store_n(&dt_late_get_t, hos_now_ns(), __ATOMIC_RELAXED);
    return 0;
}
/* (dt14) the same getter, called by the draw-item function f_811fa2d8 (it returns to 0x811fa354): the record in place of the holder */
static int dk_holder(Ctx *c) {
    const int e = dk_ask(c);
    if (e < 0) return 0;
    if (dk_mode() == 2) { dk_compare(e); return 0; }
    c->x[0] = dk_val[e];
    return 1;
}
/* EARLY=2: f_8430de14(x3 item, x7 six destinations, ...) copies the live holder's bones ([item]) to every destination
   that is not 0. AdhocDraw kept the same six blocks at [item+0x100..+0x128], in the same order (f_84308a40,
   0x8430ab94..0x8430acd4). Copy from those, hide the destinations done while the function runs, then put them back. */
static _Thread_local int dt_bone_inside;
static int dt_bones_stored(Ctx *c) {
    const uint64_t item = c->x[3], dst = c->x[7];
    if (!item || !dst) return 0;
    const uint64_t bones = G64(item);
    if (!bones) return 0;
    uint64_t old[6];
    int done = 0, left = 0;
    for (int i = 0; i < 6; i++) {
        old[i] = G64(dst + 8 * i);
        if (old[i]) { if (G64(item + 0x100 + 8 * i)) done |= 1 << i; else left = 1; }
    }
    if (left) __atomic_fetch_add(&dt_bone_live_n, 1, __ATOMIC_RELAXED);
    A64Fn f = done ? a64_lookup(0x8430de14) : NULL;
    if (!f) return 0;
    const size_t n = G32(bones + 0x38) * (size_t)0x30;   /* (the holder is not rebuilt under the draw: gate 19) */
    for (int i = 0; i < 6; i++)
        if (done >> i & 1) {
            memcpy(GP(old[i]), GP(G64(item + 0x100 + 8 * i)), n);
            HOS_WRITTEN(GP(old[i]), n);
            G64(dst + 8 * i) = 0;
        }
    __atomic_fetch_add(&dt_bone_stored_n, 1, __ATOMIC_RELAXED);
    dt_bone_inside = 1;
    f(c);
    for (int i = 0; i < 6; i++) if (done >> i & 1) G64(dst + 8 * i) = old[i];
    return 1;
}
ENTRY_HOOK(0x8430de14) {
    if (__builtin_expect(dt_bone_inside, 0)) { dt_bone_inside = 0; return 0; }   /* (the call made above) */
    if (dt_on == 1) __atomic_fetch_add(&dt_bonecopy_n, 1, __ATOMIC_RELAXED);
    if (__builtin_expect(dk_mem != 0, 0)) {
        const uint64_t it = c->x[3], b = it ? G64(it) : 0;
        if (b && b - dk_mem < DK_ARENA - 0x80 && (!dt_pending || G64(b + 0x68) != dk_gen))
            __atomic_fetch_add(&dk_stale, 1, __ATOMIC_RELAXED);
    }
    if (dt_on == 1 && dt_pending && dt_early() == 2) return dt_bones_stored(c);
    return 0;
}
int (*hos_k3_bones)(Ctx *), (*hos_k3_location)(Ctx *);   /* (a kernel pack sets them: native bodies behind the gates) */
static int gate_841b2540(Ctx *c) {
    if (dk_cur >= 0) {                              /* (dt14) this thread's location update was let through under the draw */
        const int e = dk_cur;
        if ((c->x[30] == 0x81bc61d8 || c->x[30] == 0x81bc6274) && dt_pending && c->x[0] == dk_key[e] + 0xc0) {
            if (__atomic_fetch_add(&dk_bw[e], 1, __ATOMIC_RELAXED) == 0) return 0;
            dk_cur = -1;                            /* a second write of one holder would land on the pose the draw reads */
            __atomic_fetch_add(&dk_held, 1, __ATOMIC_RELAXED);
            return dt_req_gate(c, 18);
        }
    }
    if (dt_on == 1 && dt_pending && dk_mode()) return dt_req_gate(c, 18);   /* (every other bone write: to the end of the draw) */
    return dt_bone_gate(c, 18);
}
ENTRY_HOOK(0x81b52518) { return dt_req_gate(c, 19); }
ENTRY_HOOK(0x81bf1668) { return dt_req_gate(c, 20); }
/* (dt16) HOS_DRAW_THREAD_FX_DTOR=1: the destructors of the effect library's model objects (base vtable 0x859dba48 and its five
   classes) wait for the draw's end when another thread than the draw side runs them. Leave crash:
   a recording job in DrawEnd (f_8462f11c) took such an object from its draw item (vtable slot 0x30) and read [object+0x98]+0x18 with
   [object+0x98] null; only these destructors store null there once the object is built. Who destroyed it is not known, so the
   gate is at the destructors. A limited wait: the caller may hold a lock the draw needs.
   Knob off: nothing waits, the calls under a draw are counted in the 600-frame line all the same ("met"). */
static int dt_fxd = -1;
static long long dt_fxd_n[6], dt_fxd_side;
static void dt_fxd_line(void) {
    long long n = 0;
    for (int i = 0; i < 6; i++) n += dt_fxd_n[i];
    if (!n && !dt_fxd_side) return;
    hos_log("patch: draw thread (600 frames) effect model destructors under a draw, by another thread: type 0x89a %lld, 859db9c0 %lld, "
            "base %lld, type 0x898 %lld, type 0x7d1 %lld, type 0x7d0 %lld (HOS_DRAW_THREAD_FX_DTOR=%d: %s); by the draw side itself %lld",
            dt_fxd_n[0], dt_fxd_n[1], dt_fxd_n[2], dt_fxd_n[3], dt_fxd_n[4], dt_fxd_n[5], dt_fxd, dt_fxd ? "they waited" : "NOT held",
            dt_fxd_side);
    memset(dt_fxd_n, 0, sizeof dt_fxd_n);
    dt_fxd_side = 0;
}
static int dt_fx_dtor(Ctx *c, int k) {
    if (dt_on != 1 || !dt_pending) return 0;
    if (__builtin_expect(dt_fxd < 0, 0)) {
        const char *e = getenv("HOS_DRAW_THREAD_FX_DTOR");
        dt_fxd = e && atoi(e) == 1;
        if (dt_fxd) hos_log("patch: HOS_DRAW_THREAD_FX_DTOR=1: effect model objects are not destroyed under a draw");
    }
    const uint64_t w = c->tpidr_el0 ? G64(c->tpidr_el0 + 0x2b8) : 0;
    if ((w && G32(w + 0x10) != 0) || hos_self() == dt_thread) {
        __atomic_fetch_add(&dt_fxd_side, 1, __ATOMIC_RELAXED);
        return 0;
    }
    __atomic_fetch_add(&dt_fxd_n[k], 1, __ATOMIC_RELAXED);
    if (dt_fxd) dt_wait_from(DT_FX_DTOR, 1);
    return 0;
}
ENTRY_HOOK(0x84888088) { return dt_fx_dtor(c, 0); }
ENTRY_HOOK(0x8488ad38) { return dt_fx_dtor(c, 1); }
ENTRY_HOOK(0x8488c128) { return dt_fx_dtor(c, 2); }
ENTRY_HOOK(0x8488c700) { return dt_fx_dtor(c, 3); }
ENTRY_HOOK(0x8488ff34) { return dt_fx_dtor(c, 4); }
ENTRY_HOOK(0x8489109c) { return dt_fx_dtor(c, 5); }
ENTRY_HOOK(0x841b2540) { return gate_841b2540(c) || (hos_k3_bones && hos_k3_bones(c)); }
static int gate_81bc5fa0(Ctx *c) {                    /* (resets the model bounds the draw reads, then the bones) */
    dk_cur = -1;
    if (dt_on != 1 || !dt_pending || !dk_mode()) return dt_bone_gate(c, 22);
    if (dk_draw_side(c)) return 0;
    if (dk_mode() == 2) return dt_req_gate(c, 22);
    const uint64_t m = c->x[0];
    /* the game's own two early exits (0x81bc5fbc..0x81bc5ff0): the skip byte [M+0x128] is set (the call clears it and returns), or
       the time step [x1+8] is 0.0 (it returns). No pose and no bounds are written, so there is nothing to keep or to wait for. */
    if (m && c->x[1] && (G8(m + 0x128) || G32(c->x[1] + 8) << 1 == 0)) {
        __atomic_fetch_add(&dk_empty, 1, __ATOMIC_RELAXED);
        return 0;
    }
    const int e = m ? dk_find(m) : -1;              /* (the record is made here, before the first write, if the draw has not made it) */
    if (e >= 0 && dk_val[e] > 1 && __atomic_fetch_add(&dk_wr[e], 1, __ATOMIC_RELAXED) == 0) {
        dk_cur = e;
        __atomic_fetch_add(&dk_passed, 1, __ATOMIC_RELAXED);
        if (G64(m + 0x118)) __atomic_fetch_add(&dk_listen, 1, __ATOMIC_RELAXED);
        return 0;
    }
    __atomic_fetch_add(&dk_held, 1, __ATOMIC_RELAXED);
    return dt_req_gate(c, 22);
}
ENTRY_HOOK(0x81bc5fa0) { return gate_81bc5fa0(c) || (hos_k3_location && hos_k3_location(c)); }
/* the flow's exit steps 0x19 / 0x1a run before its "in play" byte is cleared: the draw is finished first */
ENTRY_HOOK(0x8182f6d0) { return dt_req_gate(c, 21); }
ENTRY_HOOK(0x8182f7a0) { return dt_req_gate(c, 21); }
/* (a log, 200 lines) the flow runner's step index [obj+0xc] as it changes: does hub -> match leave step 0x18? */
ENTRY_HOOK(0x81829800) {
    static uint32_t last = ~0u;
    static int lines;
    if (dt_on != 1 || !c->x[0]) return 0;
    dt_wait_effects(c, 32);
    const uint32_t step = G32(c->x[0] + 0xc);
    const uint64_t fl = G64(0x85b3cdf8);
    if (fl && dt_po == 2) {                      /* (this runner calls the stage phase's runner, once a frame) */
        static uint32_t stage = ~0u;
        static int stage_lines;
        const uint32_t now = G32(fl + 0x50);
        if (now != stage && stage_lines < 200) {
            stage_lines++;
            hos_log("patch: stage step %#x -> %#x (flow step %#x, in-play byte %d, frame %lld)", stage, now, step,
                    G8(fl + 0x4728), dt_frames);
            stage = now;
        }
        if (dt_pending && !dt_stage_quiet(fl)) dt_req_gate(c, 27);   /* a step other than play is about to run */
    }
    if (step != last && lines < 200) {
        lines++;
        hos_log("patch: flow step %#x -> %#x (object %#llx, in-play byte %d, frame %lld)", last, step,
                (unsigned long long)c->x[0], fl ? G8(fl + 0x4728) : -1, dt_frames);
        last = step;
    }
    return 0;
}
/* an object registered with the render scene or taken out of it (f_84218620, f_84218b40: a dozen containers written
   with no lock, the same ones phase 92's jobs consume and free): not under the draw. Any thread but the draw
   thread and the GX workers waits; each distinct caller thread is named once in the log. */
static void dt_gate(Ctx *c, int why) {
    if (dt_on != 1) return;
    static const char *seen[12];
    static int nseen;
    const char *name = hos_thread_name(hos_self());
    int k = 0;
    while (k < nseen && seen[k] != name) k++;
    if (k == nseen && nseen < 12) {
        seen[nseen++] = name;
        hos_log("patch: draw thread: '%s' is called on thread %s", dt_names[why], name);
    }
    if (!dt_pending) return;
    const uint64_t w = c->tpidr_el0 ? G64(c->tpidr_el0 + 0x2b8) : 0;
    if (w && G32(w + 0x10) != 0) return;
    dt_wait_from(why, 1);
}
ENTRY_HOOK(0x84218620) { dt_gate(c, 14); return 0; }
ENTRY_HOOK(0x84218b40) { dt_gate(c, 15); return 0; }
/* PLAY_ONLY=2: the stage phase asks for another step ("next" f_81149160, "go to" f_811520a4). That step can run in the same
   call of the runner, so the draw is finished here, before the match starts to load, unload or fade. */
static int dt_stage_gate(Ctx *c) {
    if (dt_on != 1 || dt_po != 2 || !dt_pending || c->x[0] != G64(0x85b3cdf8)) return 0;
    return dt_req_gate(c, 27);
}
ENTRY_HOOK(0x81149160) { return dt_stage_gate(c); }
ENTRY_HOOK(0x811520a4) { return dt_stage_gate(c); }
/* PLAY_ONLY=2: a scene group node's list of children grows (and moves) or loses one: AdhocDraw's culling job f_844e9e40
   walks it with no lock (the crash of run 20261212_204327, static analysis) */
ENTRY_HOOK(0x844c6258) { return dt_po == 2 ? dt_req_gate(c, 25) : 0; }
ENTRY_HOOK(0x844c6360) { return dt_po == 2 ? dt_req_gate(c, 26) : 0; }
/* HOS_DT_TREE_GATE=1 (off by default; guards against an indirect call to a garbage address in f_844d29a0 on a GX
   worker). f_844d29a0 is the culling walk of the scene tree: the one-shot GX job f_844d2300 -> f_844d0320, queued at the start of
   Draw_forScene, calls it on the root [W+0xa8], and it calls itself on every child in the vector [node+0x20..0x28] with no lock
   (the mutex W+0x188 is only held around the entry list). Two functions change that vector from game threads:
     f_844d2780  makes a node and pushes it on its parent's vector, which moves when it is full (f_844d23a0 frees the old one).
                 Only caller f_844c6f00 (an object is put into its cell; from f_81bb2ea4, seen on job worker columns in play).
     f_844c6b60  takes its own node out of the parent's vector (memmove) and frees it.
   (the third, f_844d28e0, runs right after f_844cf920 in f_81ce21c0, which already waits.) With the knob neither runs under the
   draw; GX workers and the draw thread itself go through. Both are cold: 0 of 3224 samples each. The 600-frame line counts the
   waits (why 34 and 35). */
static int dt_tree_gate(Ctx *c, int why) {
    static int on = -1;
    if (__builtin_expect(on < 0, 0)) {
        const char *e = getenv("HOS_DT_TREE_GATE");
        on = e && atoi(e) == 1;
        if (e) hos_log("patch: HOS_DT_TREE_GATE=%s: %s", e, on ? "scene-tree node add and remove wait for the draw" : "off (needs =1)");
    }
    return on ? dt_req_gate(c, why) : 0;
}
ENTRY_HOOK(0x844d2780) { return dt_tree_gate(c, 34); }
ENTRY_HOOK(0x844c6b60) { return dt_tree_gate(c, 35); }
/* the menu's off-screen character picture: makes views, textures and group nodes. It runs on a
   worker column in phase 76 */
ENTRY_HOOK(0x8149e4c0) { return dt_po == 2 || dt_p53 == 2 ? dt_req_gate(c, 24) : 0; }
/* P53=2: effect objects taken out and perhaps destroyed. An empty list: nothing to do, no wait */
ENTRY_HOOK(0x845cf840) {
    if (dt_p53 != 2 || G64(c->x[0] + 8) == G64(c->x[0] + 0x10)) return 0;
    return dt_req_gate(c, 23);
}
/* P53=2: the frame's full wait, in phase 84 (Draw_Pre, a timer), so that every column's tasks of phase 85 on still run
   after the draw, as they do behind the wait at phase 53 */
ENTRY_HOOK(0x81dcd298) { if (dt_p53 == 2) hos_dt_wait(29); return 0; }
/* HOS_DRAW_THREAD_SFX_GATE=1: the calls from outside the effect code that make, change or release an effect.
   All are cold: 0.00 ms a frame in the sample of 13 Dec. The table look-ups beside them (0x81d2xxxx, 0x81d31xxx) change nothing. */
ENTRY_HOOK(0x81d409d4) { dt_wait_effects(c, 33); return 0; }
ENTRY_HOOK(0x81d40a54) { dt_wait_effects(c, 33); return 0; }
ENTRY_HOOK(0x81d40c98) { dt_wait_effects(c, 33); return 0; }
ENTRY_HOOK(0x81d410b0) { dt_wait_effects(c, 33); return 0; }
ENTRY_HOOK(0x81d41194) { dt_wait_effects(c, 33); return 0; }
ENTRY_HOOK(0x81d42cf0) { dt_wait_effects(c, 33); return 0; }
ENTRY_HOOK(0x81d442c0) { dt_wait_effects(c, 33); return 0; }
ENTRY_HOOK(0x81d4a060) { dt_wait_effects(c, 33); return 0; }
ENTRY_HOOK(0x81d4a1c0) { dt_wait_effects(c, 33); return 0; }
ENTRY_HOOK(0x81d4a4e0) { dt_wait_effects(c, 33); return 0; }
ENTRY_HOOK(0x81d4aa00) { dt_wait_effects(c, 33); return 0; }
ENTRY_HOOK(0x81d4aef4) { dt_wait_effects(c, 33); return 0; }
ENTRY_HOOK(0x81d4af80) { dt_wait_effects(c, 33); return 0; }
ENTRY_HOOK(0x81d4aff4) { dt_wait_effects(c, 33); return 0; }
ENTRY_HOOK(0x81d4b080) { dt_wait_effects(c, 33); return 0; }
ENTRY_HOOK(0x81d4b290) { dt_wait_effects(c, 33); return 0; }
ENTRY_HOOK(0x81d4ba88) { dt_wait_effects(c, 33); return 0; }
ENTRY_HOOK(0x81d4bdc0) { dt_wait_effects(c, 33); return 0; }
ENTRY_HOOK(0x81d4be80) { dt_wait_effects(c, 33); return 0; }
ENTRY_HOOK(0x81d4bfa0) { dt_wait_effects(c, 33); return 0; }
ENTRY_HOOK(0x81d4c0c0) { dt_wait_effects(c, 33); return 0; }
ENTRY_HOOK(0x81d4c2c0) { dt_wait_effects(c, 33); return 0; }
ENTRY_HOOK(0x81d4c4a0) { dt_wait_effects(c, 33); return 0; }
ENTRY_HOOK(0x81d4c5b0) { dt_wait_effects(c, 33); return 0; }
ENTRY_HOOK(0x81d4c770) { dt_wait_effects(c, 33); return 0; }
ENTRY_HOOK(0x81d4c920) { dt_wait_effects(c, 33); return 0; }
ENTRY_HOOK(0x81d4dc60) { dt_wait_effects(c, 33); return 0; }
ENTRY_HOOK(0x81d4f914) { dt_wait_effects(c, 33); return 0; }
/* (to bracket a writer) HOS_DRAW_THREAD_WAIT_PHASE=<n>: any thread but the draw thread and the GX workers waits for
   the draw thread at the entry of the character phase n */
void hos_read_ahead_chars(Ctx *c);              /* hos_read_ahead.c (mt8): HOS_READ_AHEAD_CHARS=1, fetches only; x0 = the character manager */
static void dt_phase(Ctx *c, int n) {
    static int want = -1;
    if (n == 28 || n == 35 || n == 43 || n == 50) hos_read_ahead_chars(c);   /* (f_817dc760, 817e0840, 817e0980, 817e0b20; mt8 hooks 31 and 67) */
    if (__builtin_expect(want < 0, 0)) want = getenv("HOS_DRAW_THREAD_WAIT_PHASE") ? atoi(getenv("HOS_DRAW_THREAD_WAIT_PHASE")) : 0;
    if (want != n || dt_on != 1 || !dt_pending) return;
    const uint64_t w = c->tpidr_el0 ? G64(c->tpidr_el0 + 0x2b8) : 0;
    if (w && G32(w + 0x10) != 0) return;
    dt_wait_from(12, 1);
}
ENTRY_HOOK(0x817dc760) { dt_phase(c, 28); return 0; }
ENTRY_HOOK(0x81735a8c) { dt_phase(c, 29); return 0; }
ENTRY_HOOK(0x817364f8) { dt_phase(c, 32); return 0; }
ENTRY_HOOK(0x817dee80) { dt_phase(c, 34); return 0; }
ENTRY_HOOK(0x817e0840) { dt_phase(c, 35); return 0; }
ENTRY_HOOK(0x81736610) { dt_phase(c, 36); return 0; }
ENTRY_HOOK(0x817e08e0) { dt_phase(c, 37); return 0; }
ENTRY_HOOK(0x81736638) { dt_phase(c, 38); return 0; }
ENTRY_HOOK(0x817366ec) { dt_phase(c, 41); return 0; }
ENTRY_HOOK(0x817e0980) { dt_phase(c, 43); return 0; }
int hos_ragdoll_phase(Ctx *c);                  /* hos_ragdoll_split.c */
ENTRY_HOOK(0x817e0b20) { const int r = hos_ragdoll_phase(c); if (!r) dt_phase(c, 50); return r; }
ENTRY_HOOK(0x8173673c) { dt_phase(c, 66); return 0; }
ENTRY_HOOK(0x81736ba4) { dt_phase(c, 73); return 0; }

