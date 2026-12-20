/* Two jobs of phase 78 that MainThread waits for. Both off by default.

   HOS_SOUND_TAIL=1: SoundStep (group 49) may run from phase 78 until 94 instead of only in 78, as one job on column 5. Edits of the
     game's phase table, as in hos_phase_edit.c; two small jobs of column 5 go to column 2. It must end before 96, which frees objects.
     The job reads the characters' table and the local player. Two things change those beside it, and never run at the same time as it:
     phase 83's task in the flow steps for joining and leaving (0x14, 0x16, 0x17; in play it does nothing there), and the one function
     that sets the local player. Its ray casts take the game's own lock of the physics world (byte [world+0xd0] is 1 from the start).
   HOS_SOUND_TAIL=2: the same, with a check: the words it reads of other objects are compared between its start and its end.
   HOS_LUAGC_HELPERS=1|2: phase 78's BehaviorLuaGC (one garbage collection step for each character's own Lua state, in a row) is shared
     with helper threads. The game makes the same call for single characters from its own per-character code (f_81736b74).
     Two entries with the same state, or with states of one family, make the whole list run the old way.
   HOS_LUAGC_HELPERS_CHECK=1: every entry must have run exactly once, and its state must still be the character's at the end. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "hos_worker_util.h"
#include <windows.h>

#ifndef AFTERGLOW_GAME_LIB
void f_81623300(Ctx *A64_NOESC);
void f_818261c0(Ctx *A64_NOESC);
void f_817729a0(Ctx *A64_NOESC);
void f_83b95730(Ctx *A64_NOESC);
#endif

enum { NONE = 999999999, SOUND = 49, SOUND_FROM = 78, SOUND_TO = 94, EVERY = 600, LIMIT_MS = 4000 };
static int sound;                                   /* 0, 1, 2; set only when every cell was as expected */

/* called from hos_phase_edit.c's hook, before the table's only reader */
void hos_tail_cells(void) {
    const char *e = getenv("HOS_SOUND_TAIL");
    const int k = e ? atoi(e) : 0;
    if (k != 1 && k != 2) return;
    HosPhaseEdit ed[2 + SOUND_TO - SOUND_FROM + 2]; int n = 0;
    ed[n++] = (HosPhaseEdit){ 78, 2, SOUND, NONE };
    for (int p = SOUND_FROM; p <= SOUND_TO; p++)
        ed[n++] = (HosPhaseEdit){ (uint8_t)p, 5, p == 82 ? 106 : p == 85 ? 70 : p == 86 ? 76 : p == 87 ? 66 : NONE, SOUND };
    ed[n++] = (HosPhaseEdit){ 86, 2, NONE, 76 };
    ed[n++] = (HosPhaseEdit){ 87, 2, NONE, 66 };
    if (!hos_phase_edit_apply("HOS_SOUND_TAIL", ed, n)) return;
    sound = k;
    hos_log("patch: HOS_SOUND_TAIL=%d (game patch): SoundStep may run from phase 78 to 94, %d cells changed%s", k, n,
            k == 2 ? "; check: what it reads is compared" : "");
}

/* ---- the sound job and what must not run beside it */
static SRWLOCK lk = SRWLOCK_INIT;
static CONDITION_VARIABLE cv = CONDITION_VARIABLE_INIT;
static HosThread *holder, *player;                  /* the thread inside an excluded function / inside the sound job */
static int depth;
static _Thread_local int inside;                    /* the hook below calls the function itself */
static long n_job, n_past, n_held, n_waited, n_gave_up, n_changed;
static long long ns_job, ns_waited;

enum { WORDS = 12 };
static void watched(uint64_t *v) {
    const uint64_t chr = G64(0x85b3cd88), flow = G64(0x85b3cdf8), a = G64(0x85b4d860), b = G64(0x85b6e888);
    const uint64_t w[WORDS] = { chr, chr ? G64(chr + 0x1a8) : 0, chr ? G64(chr + 8) : 0, G64(0x85b3cde0), flow, flow ? G64(flow + 0x3388) : 0,
                                a, a ? G64(a + 0x20) : 0, a ? G64(a + 0x38) : 0, b, G64(0x85b3ce68), G64(0x85b55d30) };
    memcpy(v, w, sizeof w);
}
static int wait_while(HosThread *volatile *who, const char *what) {     /* lk held; 0: gave up */
    const int64_t t0 = hos_now_ns();
    int ok = 1;
    while (*who) {
        hos_cv_sleep(&cv, &lk, 100);
        if (*who && hos_now_ns() - t0 > LIMIT_MS * 1000000LL) {
            ok = 0;
            if (n_gave_up++ < 10) hos_log("patch: sound tail: GAVE UP after 4 s: %s", what);
            break;
        }
    }
    n_waited++; ns_waited += hos_now_ns() - t0;
    return ok;
}

ENTRY_HOOK(0x81623300) {
    if (!sound) return 0;
    if (inside) { inside = 0; return 0; }
    uint64_t before[WORDS], after[WORDS];
    AcquireSRWLockExclusive(&lk);
    if (holder && holder != hos_self()) wait_while((HosThread *volatile *)&holder, "the sound job waits for a join or leave step");
    player = hos_self();
    ReleaseSRWLockExclusive(&lk);
    if (sound == 2) watched(before);
    const int64_t t0 = hos_now_ns();
    inside = 1;
    f_81623300(c);
    inside = 0;
    const int64_t t1 = hos_now_ns();
    if (sound == 2) {
        watched(after);
        for (int i = 0; i < WORDS; i++)
            if (before[i] != after[i] && n_changed++ < 20)
                hos_log("patch: sound tail check: word %d CHANGED while the job ran: %#llx -> %#llx", i, (unsigned long long)before[i],
                        (unsigned long long)after[i]);
    }
    AcquireSRWLockExclusive(&lk);
    player = NULL;
    n_job++; ns_job += t1 - t0;
    if (n_job % EVERY == 0) {
        const long past = __atomic_exchange_n(&n_past, 0, __ATOMIC_RELAXED);
        hos_log("patch: sound tail (%d jobs): %.2f ms each; still running at phase 83 in %ld; excluded steps %ld, waits %ld (%.2f ms in all), "
                "gave up %ld; words changed %ld%s", EVERY, ns_job / 1e6 / EVERY, past, n_held, n_waited, ns_waited / 1e6, n_gave_up, n_changed,
                sound == 2 ? "" : " (not checked)");
        ns_job = ns_waited = 0; n_held = n_waited = 0;
    }
    ReleaseSRWLockExclusive(&lk);
    WakeAllConditionVariable(&cv);
    return 1;
}

/* runs f while the sound job does not */
static int alone(Ctx *c, A64Fn f, const char *what) {
    HosThread *const me = hos_self();
    AcquireSRWLockExclusive(&lk);
    if (player == me) { ReleaseSRWLockExclusive(&lk); return 0; }       /* (from the sound job itself) */
    if (holder == me) depth++;
    else {
        if (holder) wait_while((HosThread *volatile *)&holder, what);
        if (holder) { ReleaseSRWLockExclusive(&lk); return 0; }
        holder = me; depth = 1; n_held++;                               /* (first: no new job starts) */
        if (player) wait_while((HosThread *volatile *)&player, what);
    }
    ReleaseSRWLockExclusive(&lk);
    inside = 1;
    f(c);
    inside = 0;
    AcquireSRWLockExclusive(&lk);
    if (!--depth) holder = NULL;
    ReleaseSRWLockExclusive(&lk);
    WakeAllConditionVariable(&cv);
    return 1;
}
ENTRY_HOOK(0x818261c0) {                            /* phase 83's task: [x0+0xc] is the flow step */
    if (!sound) return 0;
    if (inside) { inside = 0; return 0; }
    const uint32_t step = G32(c->x[0] + 0xc);
    if (step == 0x14 || step == 0x16 || step == 0x17) return alone(c, f_818261c0, "a join or leave step waits for the sound job");
    if (player) __atomic_fetch_add(&n_past, 1, __ATOMIC_RELAXED);
    return 0;
}
ENTRY_HOOK(0x817729a0) {                            /* sets the local player */
    if (!sound) return 0;
    if (inside) { inside = 0; return 0; }
    return alone(c, f_817729a0, "the change of the local player waits for the sound job");
}

/* ---- HOS_LUAGC_HELPERS */
enum { HELPERS = 2, STATES = 256, SPIN_NS = 200000 };
static int lua = -1, lua_check;
static HosThread *helper[HELPERS];
static uint64_t state[STATES]; static uint8_t ran[STATES];
static SRWLOCK llk = SRWLOCK_INIT;
static CONDITION_VARIABLE lcv = CONDITION_VARIABLE_INIT;
static volatile long long ticket;                   /* number of the list << 32 | entries << 16 | next entry */
static volatile int done, lists;
static uint64_t lua_fpcr;
static long lua_n, lua_old, lua_helped, lua_calls, lua_bad;
static long long lua_ns;

static int claim(void) { return hos_ticket_claim(&ticket); }
static void one(Ctx *c, int i) {
    c->x[0] = state[i]; c->x[1] = 5; c->x[2] = 700; c->x[30] = 0;       /* as at 0x817e0cf0 */
    f_83b95730(c);
    if (lua_check) __atomic_fetch_add(&ran[i], 1, __ATOMIC_RELAXED);
    __atomic_fetch_add(&done, 1, __ATOMIC_ACQ_REL);
}
static void helper_loop(Ctx *c) {
    const uint64_t sp = c->x[31] & ~15ULL;
    const int ok = hos_havok_thread_memory_init(c, sp, "AfterglowLuaGc", NULL);
    hos_log("patch: Lua collection helper: running%s", ok ? "" : ", but no Havok memory: it stays idle");
    for (int seen = 0;;) {
        AcquireSRWLockExclusive(&llk);
        while (lists == seen || !ok) hos_cv_sleep(&lcv, &llk, INFINITE);
        seen = lists;
        ReleaseSRWLockExclusive(&llk);
        for (int i; (i = claim()) >= 0;) {
            c->x[31] = sp;
            c->fpcr = lua_fpcr;
            __atomic_fetch_add(&lua_helped, 1, __ATOMIC_RELAXED);
            one(c, i);
        }
    }
}
static uint64_t lua_state(uint64_t chr) {           /* the pointers 0x817e0ccc..0x817e0cec follow */
    uint64_t p = G64(G64(chr + 0x2470) + 0x88);
    if (p) p = G64(p + 0x10);
    if (p) p = G64(p + 0x20);
    return p ? G64(p + 0xd8) : 0;
}
static int collect(uint64_t man) {                  /* the list; -1: run the old way */
    const uint64_t from = G64(man + 0x3028), to = G64(man + 0x3030);
    int n = 0;
    for (uint64_t a = from; a != to; a += 8) {
        const uint64_t p = G64(G64(G64(a) + 0x2470) + 0x88), q = p ? G64(p + 0x10) : 0;
        if (!q || !G64(q + 0x20)) continue;
        const uint64_t s = lua_state(G64(a));
        if (!s || n == STATES) return -1;
        for (int i = 0; i < n; i++) if (state[i] == s || G64(state[i] + 0x10) == G64(s + 0x10)) return -1;
        state[n++] = s;
    }
    return n;
}
ENTRY_HOOK(0x817e0ca0) {
    if (__builtin_expect(lua < 0, 0)) {
        const char *e = getenv("HOS_LUAGC_HELPERS"), *k = getenv("HOS_LUAGC_HELPERS_CHECK");
        int n = e ? atoi(e) : 0;
        if (n < 0 || n > HELPERS) n = 0;
        if (n && hos_vcores_on()) { hos_log("patch: HOS_LUAGC_HELPERS refused: not with HOS_VCORES"); n = 0; }
        lua_check = k && atoi(k) == 1;
        if (n) hos_log("patch: HOS_LUAGC_HELPERS=%d (game patch): the characters' Lua collection with helper threads%s", n,
                       lua_check ? "; check on" : "");
        lua = n;
    }
    if (!lua) return 0;
    HosThread *const me = hos_self();
    for (int i = 0; i < lua; i++) if (me == helper[i]) { helper_loop(c); return 1; }
    const int64_t t0 = hos_now_ns();
    const int n = collect(c->x[0]);
    if (n < 4) { lua_old += n < 0; return 0; }
    if (!helper[0])
        for (int i = 0; i < lua; i++) {
            const uint64_t tt = hos_sys_alloc(0x200, 0x10), stack = hos_sys_alloc(0x100000, 0x1000);
            helper[i] = hos_thread_create(tt, 0x817e0ca0, 0, stack, 0x100000, 16, -2);
            hos_thread_set_name(helper[i], "LuaGcHelper");
        }
    static int started;
    if (!started) { started = 1; for (int i = 0; i < lua; i++) hos_thread_start(helper[i]); }
    const uint64_t man = c->x[0], x30 = c->x[30];
    lua_fpcr = c->fpcr;
    memset(ran, 0, sizeof ran);
    __atomic_store_n(&done, 0, __ATOMIC_RELEASE);
    AcquireSRWLockExclusive(&llk);
    lists++;
    hos_ticket_publish(&ticket, lists, n);
    ReleaseSRWLockExclusive(&llk);
    WakeAllConditionVariable(&lcv);
    for (int i; (i = claim()) >= 0;) one(c, i);
    for (int i = 0; __atomic_load_n(&done, __ATOMIC_ACQUIRE) != n; i++)
        if (i < 20000) __builtin_ia32_pause(); else SwitchToThread();
    if (lua_check) {
        int k = 0;
        for (uint64_t a = G64(man + 0x3028); a != G64(man + 0x3030); a += 8) {
            const uint64_t p = G64(G64(G64(a) + 0x2470) + 0x88), q = p ? G64(p + 0x10) : 0;
            if (!q || !G64(q + 0x20)) continue;
            if ((k >= n || ran[k] != 1 || state[k] != lua_state(G64(a))) && lua_bad++ < 10)
                hos_log("patch: Lua collection check: WRONG: entry %d of %d ran %d times", k, n, k < n ? ran[k] : -1);
            k++;
        }
        if (k != n && lua_bad++ < 10) hos_log("patch: Lua collection check: WRONG: %d characters, %d entries", k, n);
    }
    c->x[30] = x30;
    lua_ns += hos_now_ns() - t0; lua_calls += n;
    if (++lua_n % EVERY == 0) {
        hos_log("patch: Lua collection (%d frames): %.2f ms a frame, %.1f states, %.0f %% by helpers, %ld lists the old way%s%ld", EVERY,
                lua_ns / 1e6 / EVERY, (double)lua_calls / EVERY, lua_calls ? 100.0 * lua_helped / lua_calls : 0.0, lua_old,
                lua_check ? ", WRONG " : ", not checked ", lua_bad);
        lua_ns = 0; lua_calls = lua_helped = lua_old = 0;
    }
    return 1;
}
