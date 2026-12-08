/* dusk_plugin's instruction hooks in the port without the game: the real host/hos_plugin.c (loader, AG_PLUGIN_SWITCHES,
   the site table, hos_site_call) with THIS build's gen/a64_plugin.c (the lift's 14 sites and module build ids: compiled
   in from the work dir, never in git) and the real dusk_plugin.dll. Guest memory = the lifted image (image.bin, read at
   run time) at its base, so dusk_plugin finds the retail words it checks, plus replica objects in the system region.
   The lifted code calls hos_site_call(c, k) at an armed site; here the test calls it with a context set up as the game's
   would be at that instruction, and reads back what the plugin did (registers, guest memory) and what hos_site_call
   returned (1 = carry on at the next instruction).

   Built as a DLL and run by tests/plugin_test/hook_harness.py inside its python (it has a firewall rule, as
   peer_harness.c): the plugin's link is EDEN_NX2_DUSK_SHARE=net://127.0.0.1:<closed port>, its own sockets are kept on
   loopback by the guard. One case per process: dusk_plugin reads each switch once. */
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <windows.h>
#include <math.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "hos.h"
#include "hos_plugin.h"

/* ---- what the host files need from the rest of the host ---- */
#define IMAGE_BASE 0x80000000ULL
#define IMAGE_SPAN 0x0c000000ULL   /* (room for the three modules of the lift; image.bin must fit) */
int hos_trace = 0;
const uint64_t hos_image_base = IMAGE_BASE, hos_image_end = IMAGE_BASE + IMAGE_SPAN;
const uint64_t hos_program_id = 0x0400D1D02399A000ULL;
uint64_t hos_heap_size = 0;
static FILE *s_log;
static CRITICAL_SECTION s_log_lock;

void hos_log(const char *fmt, ...) {
    char line[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    EnterCriticalSection(&s_log_lock);
    if (s_log) { fprintf(s_log, "%s\n", line); fflush(s_log); }
    LeaveCriticalSection(&s_log_lock);
}
HosThread *hos_self(void) { return NULL; }
const char *hos_thread_name(HosThread *t) { (void)t; return "harness"; }
void hos_commit(uint64_t addr, uint64_t size) { (void)addr, (void)size; }
A64Fn a64_lookup(uint64_t addr) { (void)addr; return NULL; }
int nn_ssl_pending(int fd) { (void)fd; return 0; }
int hos_query_region(uint64_t addr, uint64_t *base, uint64_t *size) { (void)addr, (void)base, (void)size; return 0; }
uint64_t hos_ticks(void) { return GetTickCount64() * 19200ULL; }

#define GBASE 0x01000000ULL   /* (guest system region) */
#define GSIZE 0x00100000ULL
static uint64_t s_sys_next = GBASE + 0x80000;
uint64_t hos_sys_alloc(uint64_t size, uint64_t align) {
    uint64_t a = (s_sys_next + align - 1) & ~(align - 1);
    s_sys_next = a + size;
    return a;
}

/* gen/a64_plugin.c */
extern const uint32_t hos_site_count;
extern const uint64_t hos_site_addr[];
extern const uint32_t hos_site_word[];
extern unsigned char hos_site_armed[];
int hos_site_call(Ctx *c, unsigned int k);   /* (hos_plugin.c; lifter/addr_hooks.py declares it in the lifted code) */

/* ---- dusk_plugin's sites (dusk-plugin 7ef4ff2d4e: dusk_replicadelay.h, dusk_rtpath.h, dusk_client.cpp) ---- */
#define R_AT (IMAGE_BASE + 0x5b78f80)   /* R, the render clock (f32) */
#define S_ENTRY (IMAGE_BASE + 0xdb6080) /* FUN_7100db6080 entry (PACIBSP): x0 replica, w3 bit 0 mode B, s0 frame step */
#define S_LOAD1 (IMAGE_BASE + 0xdb6158) /* ldr s1,[x8] */
#define S_LOAD2 (IMAGE_BASE + 0xdb6218) /* ldr s0,[x9] */
#define S_LOAD3 (IMAGE_BASE + 0xdb6798) /* ldr s0,[x8] */
#define S_PATH (IMAGE_BASE + 0xdb69c0)  /* ldr s3,[x19,#0x660] */
/* replica fields: sample ring +0x50 (16 x 0x60: position 3 x f32 at +0, time f32 at +0x2c), head +0x650, count
   +0x654, playback point +0x660 (3 x f32), playback time T +0x6c0 */
#define REP_A (GBASE + 0x10000)
#define REP_B (GBASE + 0x20000)
#define F_AT (GBASE + 0x30000)   /* another clock word, read by a load whose x19 is not the entry's replica */

static uint32_t fbits(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }
static float bitsf(uint32_t u) { float f; memcpy(&f, &u, 4); return f; }
static void put_f(uint64_t g, float f) { G32(g) = fbits(f); }
static float get_f(uint64_t g) { return bitsf(G32(g)); }

static char s_res[16384];
static int s_fails;
static void check(const char *what, int ok, const char *fmt, ...) {
    char d[400];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(d, sizeof d, fmt, ap);
    va_end(ap);
    for (char *p = d; *p; p++) if (*p == '"' || *p == '\\') *p = '\'';
    size_t u = strlen(s_res);
    snprintf(s_res + u, sizeof s_res - u, "%s{\"check\": \"%s\", \"ok\": %s, \"detail\": \"%s\"}", u > 1 ? ", " : "",
             what, ok ? "true" : "false", d);
    if (!ok) s_fails++;
    hos_log("harness: %s %s -- %s", ok ? "ok  " : "FAIL", what, d);
}

static int site_k(uint64_t addr) {
    for (uint32_t k = 0; k < hos_site_count; k++) if (hos_site_addr[k] == addr) return (int)k;
    return -1;
}
static int armed(uint64_t addr) {
    const int k = site_k(addr);
    return k >= 0 && __atomic_load_n(&hos_site_armed[k], __ATOMIC_ACQUIRE);
}
/* as the lifted code at an armed site: hos_site_call(c, k); -1 = not armed (the lifted code runs the instruction) */
static int at_site(uint64_t addr, Ctx *c) {
    const int k = site_k(addr);
    if (k < 0 || !__atomic_load_n(&hos_site_armed[k], __ATOMIC_ACQUIRE)) return -1;
    c->pc = 0;
    return hos_site_call(c, (unsigned)k);
}
static void ctx_reset(Ctx *c) {
    memset(c, 0, sizeof *c);
    c->x[30] = IMAGE_BASE + 0x100;
    c->x[31] = GBASE + 0xf0000;
    for (int i = 0; i < 32; i++) c->vreg[i][0] = 0x5a5a5a5a5a5a5a5aULL, c->vreg[i][1] = 0xa5a5a5a5a5a5a5a5ULL;
}
static uint32_t s_low(const Ctx *c, int i) { return (uint32_t)c->vreg[i][0]; }
static int s_clean(const Ctx *c, int i) { return (c->vreg[i][0] >> 32) == 0 && c->vreg[i][1] == 0; }   /* (ldr s: upper 0) */

/* the replica's 16-sample ring: samples at times t0 + j/30 for j = first..last (<= 16), x = 3 m/s * (t - 1000) */
static float pos_at(double t) { return (float)(3.0 * (t - 1000.0)); }
static void ring(uint64_t rep, int first, int last) {
    const int n = last - first + 1;
    for (int i = 0; i < 16; i++) {
        const uint64_t slot = rep + 0x50 + (uint64_t)i * 0x60;
        memset(GP(slot), 0, 0x60);
        if (i < n) {
            const double t = 1000.0 + (first + i) / 30.0;
            put_f(slot, pos_at(t));
            put_f(slot + 0x2c, (float)t);
        }
    }
    G32(rep + 0x650) = 0;
    G32(rep + 0x654) = (uint32_t)n;
}

/* the three loads of R: the plugin puts a clock in s<dst> (upper bits 0) and the instruction is skipped (return 1) */
static void loads_alone(void) {
    static const struct { uint64_t at; int dst, base; const char *name; } L[] = {
        {S_LOAD1, 1, 8, "0x80db6158 ldr s1,[x8]"}, {S_LOAD2, 0, 9, "0x80db6218 ldr s0,[x9]"},
        {S_LOAD3, 0, 8, "0x80db6798 ldr s0,[x8]"}};
    put_f(R_AT, 1000.0f);
    for (int i = 0; i < 3; i++) {
        Ctx c;
        ctx_reset(&c);
        c.x[19] = REP_A;
        c.x[L[i].base] = R_AT;
        const int r = at_site(L[i].at, &c);
        char what[96];
        snprintf(what, sizeof what, "load %s: R served (delay at retail 66.7 ms), skipped", L[i].name);
        check(what, r == 1 && s_low(&c, L[i].dst) == fbits(1000.0f) && s_clean(&c, L[i].dst),
              "return %d, s%d %.6f (bits %#x), upper %s", r, L[i].dst, bitsf(s_low(&c, L[i].dst)), s_low(&c, L[i].dst),
              s_clean(&c, L[i].dst) ? "0" : "NOT 0");
    }
}

/* REALTIME: the entry sets the frame step to the real-time playback point; that call's loads serve the same clock, a
   load in another replica's call reads its own word; 0xdb69c0 writes the path point and loads it into s3 */
static void realtime(int path_on) {
    /* entry, one frame: R = 1000.0, T = R - 0.05: the step becomes R - T + 0.1 ms */
    Ctx c;
    ctx_reset(&c);
    put_f(R_AT, 1000.0f);
    put_f(REP_A + 0x6c0, 999.95f);
    ring(REP_A, 0, 0);
    c.x[0] = REP_A, c.x[1] = 0, c.x[3] = 1;
    c.vreg[0][0] = fbits(1.0f / 60.0f), c.vreg[0][1] = 0;
    int r = at_site(S_ENTRY, &c);
    const float step = bitsf(s_low(&c, 0)), want = 1000.0f - 999.95f + 0.0001f;
    check("entry 0x80db6080 (mode B): the frame step becomes the real-time point - T (+0.1 ms), carries on", r == 1 &&
          fabsf(step - want) < 0.0005f, "return %d, s0 %.5f (game's %.5f, expected %.5f)", r, step, 1.0f / 60.0f, want);
    /* a load in the same call (x19 = that replica): the entry's clock */
    Ctx l;
    ctx_reset(&l);
    l.x[19] = REP_A, l.x[8] = R_AT;
    put_f(R_AT, 1234.5f);   /* (the word changed: the load must not read it) */
    r = at_site(S_LOAD1, &l);
    check("load 0x80db6158 in the entry's call serves the entry's real-time clock, not the word", r == 1 &&
          fabsf(bitsf(s_low(&l, 1)) - 1000.0f) < 0.11f, "return %d, s1 %.4f (word %.1f)", r, bitsf(s_low(&l, 1)), 1234.5f);
    put_f(R_AT, 1000.0f);
    /* a load whose x19 is another replica: its own word (no entry for it on this thread) */
    ctx_reset(&l);
    l.x[19] = REP_B, l.x[9] = F_AT;
    put_f(F_AT, 777.25f);
    r = at_site(S_LOAD2, &l);
    check("load 0x80db6218 for another replica reads its own word", r == 1 && s_low(&l, 0) == fbits(777.25f) &&
          s_clean(&l, 0), "return %d, s0 %.4f", r, bitsf(s_low(&l, 0)));
    if (!path_on) return;

    /* 30 frames at 30 fps: R advances 1/30 a frame, samples arrive 30 ms late, the game's own point is the position at
       T = R - 66.7 ms; 0xdb69c0 must load into s3 whatever +0x660 holds after the plugin, and the path must move it */
    int frames = 0, rewritten = 0, s3_ok = 0, ret_ok = 0;
    float max_d = 0;
    for (int f = 0; f < 30; f++) {
        const double R = 1000.0 + f / 30.0, T = R - 1.0 / 15.0;
        put_f(R_AT, (float)R);
        put_f(REP_A + 0x6c0, (float)(T - 1.0 / 30.0));
        int last = (int)floor((R - 0.03 - 1000.0) * 30.0), first = last - 15 < 0 ? 0 : last - 15;
        if (last < 0) last = 0;
        ring(REP_A, first, last);
        ctx_reset(&c);
        c.x[0] = REP_A, c.x[3] = 1;
        c.vreg[0][0] = fbits(1.0f / 30.0f), c.vreg[0][1] = 0;
        const int re = at_site(S_ENTRY, &c);
        ctx_reset(&l);
        l.x[19] = REP_A, l.x[8] = R_AT;
        const int rl = at_site(S_LOAD1, &l);
        const float game = pos_at(T);
        put_f(REP_A + 0x660, game), put_f(REP_A + 0x664, 0), put_f(REP_A + 0x668, 0);
        Ctx p;
        ctx_reset(&p);
        p.x[19] = REP_A;
        const int rp = at_site(S_PATH, &p);
        frames++;
        if (re == 1 && rl == 1 && rp == 1) ret_ok++;
        if (s_low(&p, 3) == G32(REP_A + 0x660) && s_clean(&p, 3)) s3_ok++;
        const float now = get_f(REP_A + 0x660), d = fabsf(now - game);
        if (now != game) rewritten++;
        if (d > max_d) max_d = d;
        Sleep(33);
    }
    check("path 0xdb69c0: every frame entry, load and path carry on (return 1)", ret_ok == frames, "%d of %d frames",
          ret_ok, frames);
    check("path 0xdb69c0: s3 = the playback point +0x660 after the plugin (the ldr's value), upper bits 0",
          s3_ok == frames, "%d of %d frames", s3_ok, frames);
    check("path 0xdb69c0: the plugin's own path moved the playback point (REALTIME=3 follower)", rewritten >= 20 &&
          max_d < 1.0f, "rewritten in %d of %d frames, at most %.3f m from the game's own point", rewritten, frames,
          max_d);
}

static void sites_json(char *out, size_t n) {
    size_t u = 0;
    u += snprintf(out + u, n - u, "[");
    for (uint32_t k = 0; k < hos_site_count && u < n; k++)
        u += snprintf(out + u, n - u, "%s{\"addr\": \"%#llx\", \"word\": \"%#010x\", \"armed\": %d}", k ? ", " : "",
                      (unsigned long long)hos_site_addr[k], hos_site_word[k], armed(hos_site_addr[k]));
    if (u < n) snprintf(out + u, n - u, "]");
}

/* image = image.bin of the lift (guest address IMAGE_BASE on); behave: 0 arming only, 1 loads, 2 + entry, 3 + path */
__declspec(dllexport) const char *ag_hook_run(const char *image, const char *logpath, int behave) {
    static char out[24576];
    InitializeCriticalSection(&s_log_lock);
    s_log = fopen(logpath, "w");
    strcpy(s_res, "[");
    const int ucrt_before = GetModuleHandleW(L"ucrtbase.dll") != NULL;
    if (!VirtualAlloc(A64_PTR(GBASE), GSIZE, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE) ||
        !VirtualAlloc(A64_PTR(IMAGE_BASE), IMAGE_SPAN, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE)) {
        snprintf(out, sizeof out, "{\"ok\": false, \"error\": \"guest window not available (error %lu)\"}", GetLastError());
        return out;
    }
    FILE *f = fopen(image, "rb");
    size_t got = 0;
    if (f) {
        got = fread(GP(IMAGE_BASE), 1, IMAGE_SPAN, f);
        const int more = fgetc(f) != EOF;
        fclose(f);
        if (more) got = 0;
    }
    if (!got) {
        snprintf(out, sizeof out, "{\"ok\": false, \"error\": \"image.bin unreadable or larger than %#llx\"}",
                 (unsigned long long)IMAGE_SPAN);
        return out;
    }
    hos_plugin_boot();
    int n = 0;
    for (uint32_t k = 0; k < hos_site_count; k++) n += armed(hos_site_addr[k]);
    if (behave >= 1) loads_alone();
    if (behave >= 2) realtime(behave >= 3);
    char sites[4096];
    sites_json(sites, sizeof sites);
    static const char *const names[] = {"EDEN_NX2_DUSK_REPLICA_DELAY_MS", "EDEN_NX2_DUSK_REPLICA_REALTIME",
                                        "EDEN_NX2_DUSK_REPLICA_DELAY_SCOPE", "EDEN_NX2_DUSK_SMOOTH_SHIFT_MS",
                                        "EDEN_NX2_DUSK_ECHO_LOG", "EDEN_NX2_DUSK_CHR_WATCH"};
    char env[512] = "{";
    for (size_t i = 0; i < sizeof names / sizeof names[0]; i++) {   /* (set or not in the process environment; no values) */
        char v[8];
        const DWORD r = GetEnvironmentVariableA(names[i], v, sizeof v);
        const size_t u = strlen(env);
        snprintf(env + u, sizeof env - u, "%s\"%s\": %s", i ? ", " : "", names[i], r ? "true" : "false");
    }
    strcat(env, "}");
    snprintf(out, sizeof out, "{\"ok\": true, \"image_bytes\": %zu, \"site_count\": %u, \"armed\": %d, \"ucrt_before\": %d, "
             "\"ucrt_after\": %d, \"os_env\": %s, \"sites\": %s, \"checks\": %s]}", got, hos_site_count, n, ucrt_before,
             GetModuleHandleW(L"ucrtbase.dll") != NULL, env, sites, s_res);
    if (s_log) fflush(s_log);
    return out;
}
