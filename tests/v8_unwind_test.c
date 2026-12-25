/* Host-only test of V8 exception unwinding: host/hos_setjmp.c (recomp_v8_push, hos_v8_unwind) with the wraps the
   lifter emits around JSEntry's trampoline call and InterpreterEntryTrampoline's dispatch (lifter/v8entry.py,
   a64_lift.py), and around the calls inside builtins that their handler tables name (lifter/v8catch.py,
   a64_lift.py v8_catch_wrap). Built and run by tests/test_v8_unwind.py. */
#include "hos.h"
#include <windows.h>   /* (host/posix/windows.h off Windows: SIZE_T, VirtualQuery) */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int logs;
static char logged[4][1000];   /* (the last lines, logged[logs % 4]) */
void hos_log(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(logged[logs % 4], sizeof logged[0], fmt, ap);
    va_end(ap);
    printf("%s\n", logged[logs % 4]);
    logs++;
}
static char self_thread;
HosThread *hos_self(void) { return (HosThread *)&self_thread; }
const char *hos_thread_name(HosThread *t) { (void)t; return "test"; }
#ifndef _WIN32
SIZE_T VirtualQuery(const void *a, MEMORY_BASIC_INFORMATION *m, SIZE_T n) { (void)a, (void)m, (void)n; return 0; }
#endif
void hos_setjmp_return(Ctx *c, uint64_t target);
void a64_ijump_hook(Ctx *c, uint64_t target);

#define RESUME 0x80025dd8ULL
#define IEAB 0x80028e40ULL      /* (InterpreterEnterAtBytecode) */
#define IET_RET 0x800284f8ULL   /* (InterpreterEntryTrampoline's return from its dispatch BLR) */
#define TOP 0x10000000ULL
#define SENTINEL 0xeULL
static uint64_t saved[4096], handler_sp[16], caught, ifp[600];
static int level, plan[16], jl_start[16];
static int in, icatch, irecatch, imid, isj, icaught;   /* (interpreted frames, catcher (-1 JSEntry, -2 none), ...) */
#define SLOT(a) saved[(TOP - (a)) / 16 % 4096]

static void fail(const char *what) {
    printf("FAIL: %s\n", what);
    exit(1);
}

static void jsentry_exit(Ctx *c) {   /* (sp at fp - 32: the markers, then fp / lr) */
    c->x[31] += 32;
    const uint64_t fp = c->x[31];
    c->x[29] = SLOT(fp);
    c->x[31] = fp + 16;
}

static void handler_entry(Ctx *c) {   /* (the lifted handler entry: the exception stored, x0 = the sentinel, exit) */
    caught = c->x[0];
    c->x[0] = SENTINEL;
    jsentry_exit(c);
}

static void jsentry(Ctx *c);
static void iet(Ctx *c, int l);
static void centry_throw(Ctx *c, int frames);
static void builtin(Ctx *c, int l);

static void throw_to(Ctx *c, int frames, int target) {   /* CEntry's BR to the interpreted frame target's handler */
    if (target < 0) {
        centry_throw(c, frames);
        return;
    }
    if (frames) {
        throw_to(c, frames - 1, target);
        fail("returned below the throw");
    }
    c->x[0] = 0xbad1;
    c->x[29] = ifp[target];
    c->x[31] = ifp[target] - 32;
    a64_ijump_hook(c, IEAB);
    fail("the interpreter unwind returned");
}

static int catcher(void) { return icatch >= jl_start[level] ? icatch : -1; }   /* (past a JSEntry: its handler first) */

static void ieab(Ctx *c) {   /* InterpreterEnterAtBytecode in the catching frame: the catch block, then Return */
    if (icatch < 0 || c->x[29] != ifp[icatch] || c->x[31] != ifp[icatch] - 32) fail("handler frame");
    if (++icaught <= irecatch) {   /* (another try / catch in the same frame: thrown from below it or in it) */
        if (icatch < in - 1) {
            iet(c, icatch + 1);
            fail("a re-throw returned");
        }
        throw_to(c, 3, icatch);
    }
    c->x[0] = 0x300 + (uint64_t)icaught;
}

static void bytecode(Ctx *c, int l) {   /* calls the next function (through a nested JSEntry at imid); the last throws */
    if (l == in - 1) {
        if (icatch == -2) {
            c->x[0] = 0x200;
            return;
        }
        if (isj) recomp_sj_push(c, 0x5000, 0, 0, 0);
        throw_to(c, 4, catcher());
        fail("the throw returned");
    }
    if (l + 1 == imid) {
        level++;
        jsentry(c);
        level--;
        if (c->x[0] == SENTINEL) throw_to(c, 2, catcher());   /* (the C++ caller rethrows) */
    } else
        iet(c, l + 1);
    c->x[0] += 1;
}

static void iet(Ctx *c, int l) {   /* the lifted InterpreterEntryTrampoline: frame, the wrapped dispatch, leave */
    c->x[31] -= 16;
    SLOT(c->x[31]) = c->x[29];
    c->x[29] = c->x[31];
    ifp[l] = c->x[29];
    c->x[31] -= 32;
    c->x[30] = IET_RET;
    { void **_v8 = recomp_v8_push(c, IEAB, c->x[31], c->x[29]); if (recomp_sj_setjmp(_v8) == 0) { bytecode(c, l); } else { ieab(c); } recomp_v8_pop(_v8); }
    const uint64_t fp = c->x[29];
    if (fp != ifp[l]) fail("fp after the dispatch");
    c->x[29] = SLOT(fp);
    c->x[31] = fp + 16;
}

static void centry_throw(Ctx *c, int frames) {   /* host frames below JSEntry's, then CEntry's BR to the handler */
    if (frames) {
        centry_throw(c, frames - 1);
        fail("returned below the throw");
    }
    c->x[0] = 0xbad0 + level;
    c->x[31] = handler_sp[level];
    c->x[29] = 0;
    a64_ijump_hook(c, RESUME);
    fail("the unwind returned");
}

static void trampoline(Ctx *c) {
    const int l = level;
    switch (plan[l]) {
    case 0: c->x[0] = 0x100 + l; return;   /* returns */
    case 1: centry_throw(c, 5); return;    /* throws */
    case 2: case 3:                         /* calls a nested JSEntry, then returns (2) or throws (3) */
        level++;
        jsentry(c);
        level--;
        if (c->x[0] != (plan[l + 1] == 0 || plan[l + 1] == 2 ? 0x100 + (uint64_t)l + 1 : SENTINEL)) fail("nested result");
        if (plan[l] == 2) c->x[0] = 0x100 + l;
        else centry_throw(c, 3);
        return;
    case 4:                                 /* a setjmp owner's slot left open below, then throws */
        recomp_sj_push(c, 0x5000, 0, 0, 0);
        centry_throw(c, 2);
        return;
    case 5:                                 /* interpreted frames */
        iet(c, jl_start[l]);
        return;
    case 6:                                 /* a guest longjmp to a setjmp owner below JSEntry (BR x30 to 0x6000) */
        c->x[0] = 1;
        a64_ijump_hook(c, 0x6000);
        fail("the longjmp returned");
    case 7:                                 /* builtins with a try / catch */
        builtin(c, 0);
        return;
    }
}

/* Builtins that catch (TurboFan / Torque code: lifter/v8catch.py): each calls the next through a wrapped call whose
   handler table entry names a label in the builtin; the innermost one's callee throws through CEntry, which sends
   the exception to the catching builtin's label with its fp and sp = fp + 16 - stack slots * 8 (or, none catching,
   to JSEntry's handler). */
#define BSLOTS 64                                 /* (stack slots of a builtin frame, bytes) */
#define BH(k) (0x80100000ULL + 0x40ULL * (k))     /* (builtin k's handler label) */
static uint64_t bfp[600];
static int bn, bcatch, bdistinct, bmid, bsj;      /* (frames, catcher (-1: none, JSEntry's), handler per frame?, ...) */

static uint64_t bhandler(int l) { return BH(bdistinct ? l : 0); }   /* (one builtin recursing: one label, fp decides) */

static void bthrow(Ctx *c, int frames) {   /* CEntry's BR to the catching builtin's handler (host frames below) */
    if (frames) {
        bthrow(c, frames - 1);
        fail("returned below the throw");
    }
    if (bcatch < 0) {
        centry_throw(c, 0);
        return;
    }
    c->x[0] = 0xe000 + (uint64_t)bcatch;
    c->x[29] = bfp[bcatch];
    c->x[31] = bfp[bcatch] + 16 - BSLOTS;
    c->x[30] = 0xdead;   /* (CEntry's: the handler must not rely on it) */
    a64_ijump_hook(c, bhandler(bcatch));
    fail("the builtin unwind returned");
}

static void bcallee(Ctx *c, int l) {   /* what builtin l calls: the next builtin, or the throw */
    if (l + 1 < bn) {
        builtin(c, l + 1);
        return;
    }
    if (bmid) {   /* (a nested JSEntry whose JS throws uncaught: its handler returns the sentinel; then a rethrow) */
        level++;
        jsentry(c);
        level--;
        if (c->x[0] != SENTINEL) fail("nested JSEntry's result");
    }
    if (bsj) recomp_sj_push(c, 0x5000, 0, 0, 0);
    bthrow(c, 3);
}

static void builtin(Ctx *c, int l) {   /* the lifted builtin: frame, the wrapped call (a64_lift.py v8_catch_wrap) */
    c->x[31] -= 16;
    SLOT(c->x[31]) = c->x[29];
    c->x[29] = c->x[31];
    bfp[l] = c->x[29];
    c->x[31] += 16 - BSLOTS;
    c->x[30] = 0x80200000ULL + (uint64_t)l;
    { void **_v8 = recomp_v8_push(c, bhandler(l), c->x[31], c->x[29]); if (recomp_sj_setjmp(_v8) == 0) { bcallee(c, l); recomp_v8_pop(_v8); } else { recomp_v8_pop(_v8); goto L_handler; } }
    c->x[0] += 1;   /* (the call returned: the builtin goes on) */
    goto L_leave;
L_handler:
    if (c->x[29] != bfp[l] || c->x[31] != bfp[l] + 16 - BSLOTS || c->x[0] != 0xe000 + (uint64_t)l) fail("builtin handler frame");
    c->x[0] = 0x400 + (uint64_t)l;   /* (the catch block) */
L_leave:;
    const uint64_t fp = c->x[29];
    if (fp != bfp[l]) fail("fp after the call");
    c->x[29] = SLOT(fp);   /* (the epilogue: fp and lr from the frame) */
    c->x[30] = 0x80200000ULL + (uint64_t)l;
    c->x[31] = fp + 16;
}

static void jsentry(Ctx *c) {   /* the shape of the lifted JSEntry: push fp / lr, fp = sp, markers, handler, the call */
    c->x[31] -= 16;
    SLOT(c->x[31]) = c->x[29];
    c->x[29] = c->x[31];
    c->x[31] -= 48;
    handler_sp[level] = c->x[29] - 32;
    c->x[30] = RESUME + 0x30;
    { void **_v8 = recomp_v8_push(c, RESUME, c->x[31], c->x[29]); if (recomp_sj_setjmp(_v8) == 0) { trampoline(c); recomp_v8_pop(_v8); } else { recomp_v8_pop(_v8); handler_entry(c); return; } }
    c->x[31] += 16;
    jsentry_exit(c);
}

static void rounds(const char *name, uint64_t want) {
    static Ctx ctx;
    static void **probe0;
    Ctx *c = &ctx;
    c->x[31] = TOP - 0x100;
    c->x[29] = 0x1234;
    level = 0;
    caught = 0;
    for (int round = 0; round < 100; round++) {
        icaught = 0;
        jsentry(c);
        void **probe = recomp_v8_push(c, RESUME, 0, 0);   /* (the same slot every time unless one was left behind) */
        recomp_v8_pop(probe);
        if (!probe0) probe0 = probe;
        if (probe != probe0) fail("a v8 slot left behind");
        if (c->x[31] != TOP - 0x100 || c->x[29] != 0x1234) fail("frame not restored");
        if (c->x[0] != want) {
            printf("%s: x0 %#llx, want %#llx\n", name, (unsigned long long)c->x[0], (unsigned long long)want);
            fail("result");
        }
    }
    hos_setjmp_return(c, 0x5000);   /* (a setjmp slot of a skipped frame must be gone: a longjmp to it would crash) */
    if (logs) fail("logged");
    printf("ok %s (caught %#llx)\n", name, (unsigned long long)caught);
}

static void longjmp_out(void) {   /* the owner's slot gets the longjmp, and the v8 slots above it go with their frames */
    static Ctx ctx;
    Ctx *c = &ctx;
    void **probe0 = recomp_v8_push(c, RESUME, 0, 0);
    recomp_v8_pop(probe0);
    for (int round = 0; round < 100; round++) {
        memset(plan, 0, sizeof plan);
        plan[0] = round & 1 ? 6 : 2, plan[1] = 6;
        level = 0;
        c->x[31] = TOP - 0x100, c->x[29] = 0x1234;
        volatile int back = 0;
        { void **_sj = recomp_sj_push(c, 0x6000, 0, 0, 0); if (recomp_sj_setjmp(_sj) == 0) jsentry(c); else back = 1; recomp_sj_pop(_sj); }
        if (!back) fail("not back at the owner");
        void **probe = recomp_v8_push(c, RESUME, 0, 0);
        recomp_v8_pop(probe);
        if (probe != probe0) fail("v8 slots left behind by a longjmp");
    }
    if (logs != 4) fail("logged");   /* (the first four longjmps log a line) */
    logs = 0;
    printf("ok guest longjmp out of JS code to a setjmp owner\n");
}

static void run(const char *name, const int *p, int n, uint64_t want) {
    memset(plan, 0, sizeof plan);
    memcpy(plan, p, n * sizeof *p);
    in = 0;
    rounds(name, want);
}

static void brun(const char *name, int n, int catch_at, int distinct, int mid, int sj) {
    memset(plan, 0, sizeof plan);
    plan[0] = 7;
    plan[1] = 1;   /* (the nested JSEntry of bmid throws) */
    in = 0, bn = n, bcatch = catch_at, bdistinct = distinct, bmid = mid, bsj = sj;
    rounds(name, catch_at < 0 ? SENTINEL : 0x400 + 2 * (uint64_t)catch_at);
}

static void irun(const char *name, int n, int catch_at, int recatch, int mid, int sj) {
    memset(plan, 0, sizeof plan);
    plan[0] = plan[1] = 5;
    jl_start[0] = 0;
    jl_start[1] = mid;
    in = n, icatch = catch_at, irecatch = recatch, imid = mid, isj = sj;
    rounds(name, catch_at == -2 ? 0x200 + (uint64_t)n - 1 : catch_at < 0 ? SENTINEL
                                                         : 0x300 + (uint64_t)recatch + 1 + (uint64_t)catch_at);
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    run("returns", (int[]){0}, 1, 0x100);
    run("throws", (int[]){1}, 1, SENTINEL);
    run("nested returns, outer returns", (int[]){2, 0}, 2, 0x100);
    run("nested throws, outer returns", (int[]){2, 1}, 2, 0x100);
    run("nested returns, outer throws", (int[]){3, 0}, 2, SENTINEL);
    run("nested throws, outer throws", (int[]){3, 1}, 2, SENTINEL);
    run("three deep, innermost throws", (int[]){2, 2, 1}, 3, 0x100);
    run("setjmp slot below the throw", (int[]){4}, 1, SENTINEL);
    run("setjmp slot below a nested throw", (int[]){2, 4}, 2, 0x100);
    irun("interpreted, returns", 3, -2, 0, 0, 0);
    irun("interpreted, caught in the throwing frame", 1, 0, 0, 0, 0);
    irun("interpreted, caught in an outer frame", 4, 1, 0, 0, 0);
    irun("interpreted, caught 3 times in the same frame, thrown in it", 1, 0, 2, 0, 0);
    irun("interpreted, caught 4 times in the same frame, thrown below it", 4, 1, 3, 0, 0);
    irun("interpreted, uncaught (JSEntry's handler)", 4, -1, 0, 0, 0);
    irun("interpreted, caught above a nested JSEntry", 5, 1, 0, 3, 0);
    irun("interpreted, caught below a nested JSEntry", 5, 3, 0, 3, 0);
    irun("interpreted, caught 3 times above a nested JSEntry", 5, 0, 2, 3, 0);
    irun("interpreted, uncaught through a nested JSEntry", 5, -1, 0, 3, 0);
    irun("interpreted, setjmp slot below the catch", 3, 0, 0, 0, 1);
    irun("interpreted, 300 deep, caught at the top", 300, 0, 0, 0, 0);
    irun("interpreted, 300 deep, caught at the bottom", 300, 299, 1, 0, 0);
    irun("interpreted, 300 deep, uncaught", 300, -1, 0, 0, 1);
    brun("builtin, caught in the calling builtin", 1, 0, 0, 0, 0);
    brun("builtins, caught 3 frames out, one label (recursion: fp decides)", 5, 1, 0, 0, 0);
    brun("builtins, caught at the innermost, one label", 5, 4, 0, 0, 0);
    brun("builtins, caught at the outermost, a label each", 5, 0, 1, 0, 0);
    brun("builtins, uncaught (JSEntry's handler)", 5, -1, 1, 0, 0);
    brun("builtins, setjmp slot below the catch", 3, 1, 1, 0, 1);
    brun("builtins, rethrow after a nested JSEntry's uncaught exception", 4, 2, 1, 1, 0);
    brun("builtins, 40 labels, caught at the 31st (past the 16 resume addresses of before)", 40, 30, 1, 0, 0);
    brun("builtins, 300 deep, a label each, caught at the top", 300, 0, 1, 0, 1);
    {   /* (resume addresses: every one pushed is a target, others are not, also after 300 of them) */
        static Ctx ctx;
        for (int k = 0; k < 300; k++) {
            void **v = recomp_v8_push(&ctx, BH(k), 0, 0);
            recomp_v8_pop(v);
        }
        for (int k = 300; k < 2000; k++) a64_ijump_hook(&ctx, BH(k));   /* (not one: returns) */
        a64_ijump_hook(&ctx, 0x80200000ULL);
        if (logs) fail("logged");
        printf("ok resume set: 300 builtin labels, 1700 other addresses pass\n");
    }
    hos_setjmp_report(1e9);   /* (HOS_SETJMP_STATS=1: counts from here on) */
    logs = 0;
    longjmp_out();
    hos_setjmp_report(2e9);
    if (!getenv("HOS_SETJMP_STATS")) {
        if (logs) fail("setjmp stats logged with HOS_SETJMP_STATS unset");
    } else {
        if (logs != 2) fail("setjmp stats: not two lines");
        if (!strstr(logged[0], "owners called 100 (50/s), longjmps 100 (50/s); v8 slots pushed 251 (") ||
            !strstr(logged[0], "unwound 0 (0/s)") || !strstr(logged[1], ": 0x6000 test: 50, 50, 1;"))
            fail("setjmp stats");
        static Ctx ctx;   /* (70 more owners: 62 fit beside 0x5000 and 0x6000) */
        for (uint64_t k = 0; k < 70; k++) {
            void **b = recomp_sj_push(&ctx, 0x7000 + 4 * k, 0, 0, 0);
            recomp_sj_pop(b);
        }
        logs = 0;
        hos_setjmp_report(1e9);
        if (logs != 2 || !strstr(logged[0], "owners called 70 (70/s)") ||
            !strstr(logged[0], "past the 64-owner table: called 8, longjmps 0"))
            fail("setjmp stats, a full table");
        printf("ok setjmp stats\n");
    }
    logs = 0;
    run("throws after the longjmps", (int[]){1}, 1, SENTINEL);
    printf("all ok\n");
    return 0;
}
