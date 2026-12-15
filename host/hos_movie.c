/* HOS_MOVIE_PROBE=1 logs movie timings. HOS_MOVIE_CATCHUP=<0..64> (default 1): 1 = time-based catch-up (up to 32
   frames per present, only while the film is behind wall-clock time), >=2 = explicit cap, 0 = off. */
#include <stdio.h>
#include <stdlib.h>
#include "hos.h"

static int on = -1;
static int k_max = -1;   /* HOS_MOVIE_CATCHUP: the most frames the movie's own loop may skip per present */

static int probe_on(void) {
    if (on < 0) {
        const char *e = getenv("HOS_MOVIE_PROBE");
        on = (e && *e && *e != '0') ? 1 : 0;
        if (on) hos_log("[MOVIE] HOS_MOVIE_PROBE=1: log only, the hooks return 0");
    }
    return on;
}
static int catchup_on(void) {
    if (k_max < 0) {
        const char *e = getenv("HOS_MOVIE_CATCHUP");
        const int v = (e && *e) ? atoi(e) : 1;
        k_max = (v == 1) ? 32 : v;   /* 1 = time-based: lag_frames gates each skip, so 32 is just a ceiling */
        if (k_max < 0) k_max = 0;
        if (k_max > 64) k_max = 64;
        if (k_max && probe_on())
            hos_log("[MOVIE] HOS_MOVIE_CATCHUP=%d: at most %d extra movie frame(s) per present%s", v, k_max,
                    v == 1 ? " (time-based: while lag_frames >= 1.0)" : "");
    }
    return k_max > 0;
}
int hos_movie_catchup_enabled(void) { return catchup_on(); }
static int movie_on(void) { return probe_on() || catchup_on(); }

/* the movie is stepped from one thread (the present loop) and the copy runs inside that same call */
typedef struct {
    uint64_t steps, copies, nocopy, lines, present, presents;   /* present: copies so far in the current present */
    uint32_t fn0, frame0;                                       /* FrameNum when the timeline started, frame count */
    uint64_t obj, bink, obj_prev, bink_prev;                    /* this present, and the one the line reports */
    int64_t t0, t_prev, dt_ns, t_copy, t_prev_copy;             /* the timeline start, the previous step, the copies */
    int64_t sum_dt, max_dt, sum_dec, dec_prev, sum_iter, sum_tail;
    uint64_t iter_n, tail_n;
    double fps;
    int pending;                /* a step that has not reached its copy yet */
    int snd_seen, guard_seen;
    int armed, skips;           /* this present: may skip, frames skipped so far */
    uint64_t skip_total;
} Probe;
static _Thread_local Probe P;

static double ms(int64_t ns) { return (double)ns / 1e6; }

/* frames the movie is behind the wall clock: the frame it should show now, less the one it shows */
static double lag_frames(int64_t now, uint32_t fn) {
    if (!P.fps || !P.t0) return 0.0;
    const double want = (double)P.fn0 + (double)(now - P.t0) * 1e-9 * P.fps;
    return want - (double)fn;
}

/* one present, reported at the next step's entry, when its skips and its tail are final */
static void movie_line(uint64_t obj, uint64_t bink, int64_t now, int64_t dt, int64_t dec, int sk) {
    const uint32_t frames = G32(bink + 8), fn = G32(bink + 16), idx = G32(bink + 12);
    const uint32_t rate = G32(bink + 20), div = G32(bink + 24);
    const double fps = div ? (double)rate / (double)div : 0.0;
    const double ptime = fps > 0.0 ? (double)fn / fps : 0.0;
    const double wall = (double)(now - P.t0) / 1e9;
    const double tgt = fps > 0.0 ? wall * fps : 0.0;
    const uint64_t snd = G64(bink + 744);
    hos_log("[MOVIE %llu] dt=%.2fms dec=%.2fms fn=%u/%u idx=%u rate=%u/%u ptime=%.3fs wall=%.3fs tgt=%.1ff "
            "drift=%+.1ff sk=%d st=%u bink=%#llx",
            (unsigned long long)P.presents, ms(dt), ms(dec), fn, frames, idx, rate, div, ptime, wall, tgt,
            tgt - (double)fn, sk, obj ? (unsigned)G8(obj + 80) : 0u, (unsigned long long)bink);
    if (!P.snd_seen && snd) {
        P.snd_seen = 1;
        hos_log("[MOVIE] Bink sound backend %#llx at bink+744 (fn=%u)", (unsigned long long)snd, fn);
    }
}

/* movie vtbl+80, x0 = the movie object: one present per call */
ENTRY_HOOK(0x848f4bbc) {
    if (!movie_on()) return 0;
    const uint64_t obj = c->x[0];
    if (!obj) return 0;
    const uint64_t bink = G64(obj + 64);
    const int64_t now = hos_now_ns();
    P.dt_ns = P.t_prev ? now - P.t_prev : 0;
    P.t_prev = now;
    if (P.t_copy) {   /* the last copy to this step: the present's own work after its final decode */
        P.sum_tail += now - P.t_copy;
        P.tail_n++;
        P.t_copy = 0;
    }
    P.t_prev_copy = 0;
    if (P.obj_prev && obj != P.obj_prev) {   /* another movie: the previous object's memory may be gone */
        P.obj_prev = 0;
        P.bink_prev = 0;
        P.dec_prev = 0;
        P.t_copy = 0;
        P.skips = 0;
    }
    if (probe_on() && P.presents && P.bink_prev && obj == P.obj_prev && bink == P.bink_prev &&
        (P.presents <= 40 || P.presents % 20 == 0) && P.lines < 800) {
        P.lines++;
        movie_line(P.obj_prev, P.bink_prev, now, P.dt_ns, P.dec_prev, P.skips);
    }
    if (P.pending) {   /* state wrong, the decode wait timed out, or the loop stopped before its copy: no frame */
        P.nocopy++;
        if (probe_on() && (P.nocopy <= 20 || P.nocopy % 100 == 0))
            hos_log("[MOVIE] step %llu reached no copy (state=%u fn=%u)", (unsigned long long)P.steps,
                    (unsigned)G8(obj + 80), bink ? G32(bink + 16) : 0u);
        P.dec_prev = 0;
        P.pending = 0;
    }
    const uint32_t fn = bink ? G32(bink + 16) : 0;
    const uint32_t rate = bink ? G32(bink + 20) : 0, div = bink ? G32(bink + 24) : 0;
    const unsigned st = (unsigned)G8(obj + 80);
    if (!P.t0 || obj != P.obj || fn < P.fn0 || st != 1) {   /* first step, another movie, a restart or a pause */
        P.t0 = now;
        P.fn0 = fn;
    }
    P.fps = div ? (double)rate / (double)div : 0.0;
    P.obj = obj;
    P.bink = bink;
    P.skips = 0;
    P.present = 0;
    P.presents++;
    P.sum_dt += P.dt_ns;
    if (P.dt_ns > P.max_dt) P.max_dt = P.dt_ns;
    P.armed = (st == 1 && bink && P.fps > 0.0 && catchup_on()) ? 1 : 0;
    if (probe_on() && P.presents == 1) {
        hos_log("[MOVIE] first step: obj=%#llx bink=%#llx frames=%u fn=%u rate=%u/%u thread=%s", (unsigned long long)obj,
                (unsigned long long)bink, bink ? G32(bink + 8) : 0u, fn, rate, div, hos_thread_name(hos_self()));
    }
    if (probe_on() && bink && !P.guard_seen) {   /* the library's own skip answer is gated on +468 (a Bink sound track) */
        P.guard_seen = 1;
        hos_log("[MOVIE] bink guards: +28=%u +64=%u +240=%u +452=%u +468=%u +1844=%u", (unsigned)G32(bink + 28),
                (unsigned)G32(bink + 64), (unsigned)G32(bink + 240), (unsigned)G32(bink + 452),
                (unsigned)G32(bink + 468), (unsigned)G32(bink + 1844));
    }
    if (probe_on() && P.presents % 600 == 0)
        hos_log("[MOVIE sum] presents=%llu copies=%llu steps=%llu nocopy=%llu skips=%llu mean_dt=%.2fms max_dt=%.2fms "
                "mean_dec=%.2fms mean_iter=%.2fms mean_tail=%.2fms wall=%.1fs",
                (unsigned long long)P.presents, (unsigned long long)P.copies, (unsigned long long)P.steps,
                (unsigned long long)P.nocopy, (unsigned long long)P.skip_total, ms(P.sum_dt / (int64_t)P.presents),
                ms(P.max_dt), ms(P.sum_dec / (int64_t)P.presents),
                ms(P.iter_n ? P.sum_iter / (int64_t)P.iter_n : 0), ms(P.tail_n ? P.sum_tail / (int64_t)P.tail_n : 0),
                (double)(now - P.t0) / 1e9);
    P.obj_prev = obj;
    P.bink_prev = bink;
    P.steps++;
    P.pending = bink != 0;
    return 0;
}

/* the copy alone, x0 = BINK*: step entry to the first copy is the decode wait and the slot handover, copy to copy
   inside one present is one skipped frame's decode and handover */
ENTRY_HOOK(0x848f7874) {
    if (!probe_on()) return 0;   /* the copy counters and the decode/iter timings are probe data only */
    const uint64_t bink = c->x[0];
    if (!bink) return 0;
    const int64_t now = hos_now_ns();
    const int64_t dec = P.pending ? now - P.t_prev : 0;
    if (!P.present) P.dec_prev = dec;
    if (P.t_prev_copy) {
        P.sum_iter += now - P.t_prev_copy;
        P.iter_n++;
    }
    P.t_prev_copy = now;
    P.t_copy = now;
    P.pending = 0;
    P.copies++;
    P.present++;
    P.sum_dec += dec;
    return 0;
}

/* Bink's own "drop a frame?" question, called only from the movie step's catch-up loop (code_056_1.c:40863): no Bink
   sound track (+468 == 0) means it answers 0, so while behind the wall clock answer 1 for k frames per present. */
ENTRY_HOOK(0x802dfb00) {
    if (!catchup_on()) return 0;
    if (!P.armed || !P.bink || c->x[0] != P.bink) return 0;
    if (P.skips >= k_max) return 0;
    /* the library returns 0 here for +468 == 0 (no Bink sound track) and for +64 == 0, and this title has both 0
       (see the guards line: +28=0 +64=0 +452=0 +468=0), so mirroring those tests would answer 0 forever. */
    if (G32(P.bink + 12) + 2 >= G32(P.bink + 8)) return 0;   /* (as the library does: no skip near the last frame) */
    if (lag_frames(hos_now_ns(), G32(P.bink + 16)) < 1.0) return 0;
    P.skips++;
    P.skip_total++;
    RET(1);
    return 1;
}
