/* HOS_IK_ONE_BATCH: phase 34's foot IK, hand IK and last pose step as one batch. Off by default.

   The game (f_83b0ed20) calls four "scene modifiers" in a row; each makes one task for each character and waits for all of them:
     f_81c6e380 physics poses + a world step (untouched), f_81c6ee80 foot IK, f_81c6f800 hand IK, f_81206ea0 the characters' own Lua
     step after the pose. The last one makes a task for every character, the IK ones only for characters that have that IK.
   =1: the two IK calls do nothing and each task of the last one runs its character's foot IK, hand IK and Lua step, in that order.
     One wake-up and one wait instead of three. A frame runs the old way when the list is not these modifiers, when a hand is tied to a
     bone of ANOTHER character (hand IK then reads that character's finished pose), or when the batch would not go to the workers.
   =2: the old order, with the check for what =1 relies on: nothing but a character's own tasks may change its pose or its hands
     between its foot IK and its Lua step, and the IK may not move any body of the physics world ("CHANGED" must be 0). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "hos.h"
#include <windows.h>

#ifndef AFTERGLOW_GAME_LIB
void f_83b0ed20(Ctx *A64_NOESC);
void f_81c6ee80(Ctx *A64_NOESC);
void f_81c6f800(Ctx *A64_NOESC);
void f_81c6f2c0(Ctx *A64_NOESC);
void f_81c6fea0(Ctx *A64_NOESC);
#endif

enum { CHARS = 256, EVERY = 600, HANDS = 4 };
enum { OLD_LIST, OLD_FEW, OLD_QUEUE, OLD_HANDS, OLD_N };
static const char *const old_why[OLD_N] = { "list", "few", "queue", "hands" };
typedef struct {
    uint64_t chr, self, ctx, out;                   /* [scene characters][i]; its hkbCharacter, hkbContext, generator output */
    uint64_t foot, hand;                            /* the IK objects, or 0 */
    uint64_t hash;                                  /* =2: pose and hands after the character's own last task */
    volatile long ran, hand_done;
} One;
static One one[CHARS];
static int n_one;
static uint64_t scene, foot_mod, hand_mod;
static uint32_t dt_bits;
static int knob = -1;
static volatile int state;                          /* 0, 1: one batch, 2: the check; only while its thread is in f_83b0ed20 */
static HosThread *owner;
static volatile long busy;
static _Thread_local int inside;                    /* the hook below calls the function itself */
static long n_call, n_new, n_old[OLD_N], n_task, n_wrong, n_changed, n_tied, n_bodies;
static long long ns_call;
static volatile long long ns_longest;

static uint32_t s0(Ctx *c) { return (uint32_t)c->vreg[0][0]; }
static int is_mod(uint64_t m, uint32_t f) { return m && G64(G64(m) + 0x20) == f; }
static One *find(uint64_t ctx) {
    for (int i = 0; i < n_one; i++) if (one[i].ctx == ctx) return &one[i];
    return NULL;
}

/* a hand whose target is a bone of another character: what f_83a4bff4 looks up (0x83a4c5f4..0x83a4c6a0, f_83b0bbc0) */
static int tied(const One *o) {
    if (!o->hand) return 0;
    if (!G8(o->hand + 0x28)) return 1;              /* (not set up yet: the number of hands is not known) */
    const uint64_t h = G64(o->out);
    const int hands = (int)G32(o->hand + 0x20), tracks = h ? (int)G32(h + 4) : 0;
    if (hands > HANDS) return 1;
    for (int i = 0; i < hands && 6 + i < tracks; i++) {
        const uint64_t t = h + 0x20ull * i;
        float on; memcpy(&on, GP(t + 0xdc), 4);
        if ((G8(t + 0xe0) & 1) || !(on > 0)) continue;
        const uint64_t tie = G64(h + (int64_t)(int32_t)G32(t + 0xd4) + 0x30);
        if (!tie || G64(tie + 0x20)) continue;      /* (none, or a body of the world) */
        const uint64_t other = G64(tie + 0x28);
        if (other && other != o->self && other != G64(o->ctx)) return 1;
    }
    return 0;
}

/* ---- the check's hashes */
static uint64_t mix(uint64_t h, uint64_t a, uint32_t bytes) {
    for (uint32_t i = 0; i + 8 <= bytes; i += 8) { h ^= G64(a + i); h *= 0x9e3779b97f4a7c15ull; h ^= h >> 29; }
    return h;
}
static uint64_t of_char(const One *o) {
    const uint64_t t = G64(o->out);
    uint64_t h = 1;
    if (t) { const uint32_t n = G32(t); h = mix(h, t, n < 0x40000 ? n : 0x40000); }
    if (o->hand) {
        const uint32_t n = G32(o->hand + 0x20);
        h = mix(h, o->hand + 0x18, 0x18);
        if (n && n <= HANDS) h = mix(h, G64(o->hand + 0x18), n * 0x100);
    }
    return h;
}
static uint64_t of_bodies(void) {                   /* what f_83b26de0 (body -> transform) reads: transform and id of every body */
    uint64_t p = G64(0x85b548e8);
    if (p) p = G64(p + 8);
    if (p) p = G64(p);
    if (p) p = G64(p + 0x68);
    const uint64_t world = p ? G64(p + 0x30) : 0;
    if (!world) return 0;
    const uint64_t a = G64(world + 0x28);
    const uint32_t n = G32(world + 0x30);
    uint64_t h = n;
    for (uint32_t i = 0; a && i < n; i++) if (G8(a + 0xb0ull * i + 0x44) & 3) h = mix(h, a + 0xb0ull * i, 0x40) ^ G32(a + 0xb0ull * i + 0x70);
    n_bodies = (long)n;
    return h;
}
static void compare(One *o, const char *when) {
    const uint64_t h = of_char(o);
    if (h != o->hash && __atomic_fetch_add(&n_changed, 1, __ATOMIC_RELAXED) < 20)
        hos_log("patch: IK batch check: character %d of %d CHANGED by something else than its own task, %s", (int)(o - one), n_one, when);
}

static int look(Ctx *c) {                           /* fills one[]; 0: this call runs the old way */
    const uint64_t list = c->x[1];
    const int mods = (int)(uint32_t)c->x[2];
    scene = c->x[0]; dt_bits = s0(c);
    foot_mod = hand_mod = 0;
    for (int i = 0; i + 2 < mods; i++)
        if (is_mod(G64(list + 8 * i), 0x81c6ee80) && is_mod(G64(list + 8 * i + 8), 0x81c6f800) && is_mod(G64(list + 8 * i + 16), 0x81206ea0)) {
            foot_mod = G64(list + 8 * i); hand_mod = G64(list + 8 * i + 8);
        }
    if (!foot_mod || !G8(0x85a59174)) { n_old[OLD_LIST]++; return 0; }
    const int n = (int)G32(scene + 0x18);
    if (n < 2 || n > CHARS) { n_old[OLD_FEW]++; return 0; }
    const uint64_t q = G64(0x85b3cde0);             /* the same conditions as at 0x81207120 */
    if (!G64(0x85b3ce38) || !q || !G64(q + 0x20) || !G64(q + 0x28) || !G64(q + 0x30) || G32(q + 0x38) != 1) { n_old[OLD_QUEUE]++; return 0; }
    const uint64_t a = G64(scene + 0x10);
    n_one = n;
    int any = 0;
    for (int i = 0; i < n; i++) {
        One *const o = &one[i];
        o->chr = G64(a + 8 * i);
        o->self = G64(o->chr); o->ctx = G64(o->chr + 0x10); o->out = G64(o->chr + 8);
        o->foot = G64(o->self + 0x68); o->hand = G64(o->self + 0x70);
        o->ran = o->hand_done = 0;
        for (int k = 0; k < i; k++) if (one[k].ctx == o->ctx) { n_old[OLD_LIST]++; return 0; }
        any |= tied(o);
    }
    n_tied += any;
    if (any && knob == 1) { n_old[OLD_HANDS]++; return 0; }
    return 1;
}

ENTRY_HOOK(0x83b0ed20) {
    if (__builtin_expect(knob < 0, 0)) {
        const char *e = getenv("HOS_IK_ONE_BATCH");
        const int k = e ? atoi(e) : 0;
        knob = k == 1 || k == 2 ? k : 0;
        if (knob) hos_log("patch: HOS_IK_ONE_BATCH=%d (game patch): %s", knob, knob == 1 ? "foot IK, hand IK and the last pose step in one batch"
                          : "the game's order, with the check");
    }
    if (!knob) return 0;
    if (inside) { inside = 0; return 0; }
    if (__atomic_exchange_n(&busy, 1, __ATOMIC_ACQUIRE)) return 0;      /* (another thread is in here: the old way) */
    const int on = look(c);
    if (on) { owner = hos_self(); __atomic_store_n(&state, knob, __ATOMIC_RELEASE); }
    const int64_t t0 = hos_now_ns();
    inside = 1;
    f_83b0ed20(c);
    inside = 0;
    ns_call += hos_now_ns() - t0;
    if (on) {
        __atomic_store_n(&state, 0, __ATOMIC_RELEASE);
        n_new++;
        for (int i = 0; i < n_one; i++)
            if (one[i].ran != 1 && n_wrong++ < 20) hos_log("patch: IK batch: WRONG: character %d of %d ran %ld times", i, n_one, one[i].ran);
    }
    if (++n_call % EVERY == 0) {
        char old[120]; int l = 0; old[0] = 0;
        for (int i = 0; i < OLD_N; i++) l += snprintf(old + l, sizeof old - l, " %s %ld", old_why[i], n_old[i]);
        hos_log("patch: IK batch (%d calls, =%d): %.3f ms a call; longest character %.3f ms; %ld calls %s, old way:%s; %.1f characters; "
                "tied hands %ld; WRONG %ld; CHANGED %ld%s", EVERY, knob, ns_call / 1e6 / EVERY, ns_longest / 1e6, n_new,
                knob == 1 ? "in one batch" : "checked", old, n_new ? (double)n_task / n_new : 0.0, n_tied, n_wrong, n_changed,
                knob == 1 ? " (not checked)" : "");
        if (knob == 2) hos_log("patch: IK batch check: %ld bodies in the world", n_bodies);
        ns_call = 0; ns_longest = 0; n_new = n_task = n_tied = 0; memset(n_old, 0, sizeof n_old);
    }
    __atomic_store_n(&busy, 0, __ATOMIC_RELEASE);
    return 1;
}

static uint64_t world_before;
ENTRY_HOOK(0x81c6ee80) {                            /* foot IK, all characters */
    const int s = state;
    if (__builtin_expect(!s, 1) || hos_self() != owner || c->x[0] != foot_mod) return 0;
    if (s == 1) return 1;
    for (int i = 0; i < n_one; i++) one[i].hash = of_char(&one[i]);
    world_before = of_bodies();
    return 0;
}
ENTRY_HOOK(0x81c6f800) {                            /* hand IK, all characters */
    const int s = state;
    if (__builtin_expect(!s, 1) || hos_self() != owner) return 0;
    if (inside) { inside = 0; return 0; }
    if (c->x[0] != hand_mod) return 0;
    if (s == 1) {
        int n = 0;
        for (int i = 0; i < n_one; i++) n += one[i].hand != 0;
        G32(hand_mod + 0x220) = (uint32_t)n;        /* as at 0x81c6fbe8 */
        return 1;
    }
    for (int i = 0; i < n_one; i++) compare(&one[i], "before hand IK");
    inside = 1;
    f_81c6f800(c);
    inside = 0;
    for (int i = 0; i < n_one; i++) if (!one[i].hand_done) one[i].hash = of_char(&one[i]);      /* (a single one runs without a task) */
    if (of_bodies() != world_before && n_changed++ < 20) hos_log("patch: IK batch check: a body of the world CHANGED during foot or hand IK");
    return 1;
}
ENTRY_HOOK(0x81c6f2c0) {                            /* foot IK, one character: =2 only */
    if (__builtin_expect(state != 2, 1)) return 0;
    if (inside) { inside = 0; return 0; }
    One *const o = find(G64(c->x[0] + 0x10));
    if (!o) return 0;
    inside = 1;
    f_81c6f2c0(c);
    inside = 0;
    o->hash = of_char(o);
    return 1;
}
ENTRY_HOOK(0x81c6fea0) {                            /* hand IK, one character: =2 only */
    if (__builtin_expect(state != 2, 1)) return 0;
    if (inside) { inside = 0; return 0; }
    One *const o = find(G64(c->x[0] + 0x10));
    if (!o) return 0;
    inside = 1;
    f_81c6fea0(c);
    inside = 0;
    o->hash = of_char(o);
    o->hand_done = 1;
    return 1;
}
ENTRY_HOOK(0x81207540) {                            /* the last step, one character */
    const int s = state;
    if (__builtin_expect(!s, 1)) return 0;
    One *const o = find(G64(c->x[0] + 8));
    if (!o) return 0;
    __atomic_fetch_add(&o->ran, 1, __ATOMIC_RELAXED);
    __atomic_fetch_add(&n_task, 1, __ATOMIC_RELAXED);
    if (s == 2) { compare(o, "before the last step"); return 0; }
    const int64_t t0 = hos_now_ns();
    const uint64_t x0 = c->x[0], sp = c->x[31], x30 = c->x[30], item = (sp & ~15ULL) - 0x40;
    c->x[31] = item;
    if (o->foot) {                                  /* the task f_81c6ee80 makes */
        const uint64_t w = G64(o->self + 0xb8);
        G64(item) = 0x8575f608; G64(item + 8) = o->foot; G64(item + 0x10) = o->ctx;
        G32(item + 0x18) = dt_bits; G32(item + 0x1c) = w ? G32(w + 0x98) : 0xbf800000u;
        G64(item + 0x20) = o->out;
        c->x[0] = item; c->x[30] = 0;
        f_81c6f2c0(c);
    }
    if (o->hand) {                                  /* the task f_81c6f800 makes */
        G64(item) = 0x8575f688; G64(item + 8) = o->hand; G64(item + 0x10) = o->ctx; G64(item + 0x18) = o->out;
        G64(item + 0x20) = scene; G32(item + 0x28) = dt_bits;
        c->x[0] = item; c->x[30] = 0;
        f_81c6fea0(c);
    }
    c->x[0] = x0; c->x[31] = sp; c->x[30] = x30;
    const long long ns = hos_now_ns() - t0;
    long long was = ns_longest;
    while (ns > was && !__atomic_compare_exchange_n(&ns_longest, &was, ns, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {}
    return 0;
}
