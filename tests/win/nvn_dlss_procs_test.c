/* host/nvn_native.c's DLSS procs and its init-failure lines without the game (tests\win\nvn_dlss_procs.cmd builds and
   runs it): links that one object with a fake hos_hostcall / hos_log (everything else unresolved and never called) and
   calls the procs' functions the way the game does.
   - nvn_dlss_procs_test (HOS_DLSS_STANDIN unset): the "not available" stub (sizes 0, Initialize false, call-site lines) and
     the Buffer / Event / Window Initialize answers of 0 with their lines;
   - nvn_dlss_procs_test standin (HOS_DLSS_STANDIN=1): the stand-in in the order of the game's network setup 0x849185f0
     and its per-frame Evaluate 0x849122f4: sizes in the game's order, Initialize true, the NOP_COPY_T2T record of an
     Evaluate (linear + NVN_COPY_FLAGS_AG_DLSS_STANDIN), and what it refuses. */
#include "hos.h"
#include "rx_nvn.h"
#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#include <windows.h>

static struct { const char *name; void (*fn)(Ctx *, void *); void *user; } calls[64];
static int ncalls;
uint64_t hos_hostcall(const char *name, void (*fn)(Ctx *, void *), void *user) {
    calls[ncalls].name = name, calls[ncalls].fn = fn, calls[ncalls].user = user;
    return 0x6000000ull + 16ull * (uint64_t)ncalls++;
}
static char logbuf[1 << 17];
void hos_log(const char *fmt, ...) {
    char line[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    printf("  log: %s\n", line);
    strncat(logbuf, line, sizeof logbuf - strlen(logbuf) - 2);
    strcat(logbuf, "\n");
}
uint64_t nvn_native_proc(const char *name);
static int fails;
static void check(int ok, const char *what) {
    printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok) fails++;
}
static int idx(uint64_t a) { return a ? (int)((a - 0x6000000ull) / 16) : -1; }
static int count(const char *s) {
    int n = 0;
    for (const char *p = logbuf; (p = strstr(p, s)); p++) n++;
    return n;
}
#define CALL(name, ...) do { const uint64_t _a = nvn_native_proc(name); const uint64_t _v[] = {__VA_ARGS__}; \
        for (int _i = 0; _i < (int)(sizeof _v / sizeof _v[0]); _i++) c.x[_i] = _v[_i]; \
        calls[idx(_a)].fn(&c, calls[idx(_a)].user); } while (0)
static Ctx c;
/* HOS_DLSS_STANDIN=1 (run as "test_dlss standin" with the knob set) */
static int standin(void) {
    const uint64_t g = 0x10020000ull;
    uint8_t *h = (uint8_t *)VirtualAlloc((void *)(A64_HOST_BASE + g), 0x20000, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    check(h == (uint8_t *)GP(g), "stand-in: guest area mapped");
    const uint64_t b = g, out6 = g + 0x800, net = g + 0x1000, tin = g + 0x2000, tout = g + 0x2400, prm = g + 0x3000,
                   cmd = g + 0x4000, b2 = g + 0x5000, tbad = g + 0x6000;
    const uint64_t ai = nvn_native_proc("nvnDlssNetworkInitialize"), ae = nvn_native_proc("nvnCommandBufferEvaluateDlss"),
                   aj = nvn_native_proc("nvnDlssParametersSetJitterOffset"), ap = nvn_native_proc("nvnDlssParametersSetMotionVectors"),
                   ao = nvn_native_proc("nvnDlssNetworkBuilderGetOptimalSettings");
    check(calls[idx(ai)].fn != calls[idx(ae)].fn && calls[idx(ai)].fn != calls[idx(ao)].fn,
          "stand-in: Initialize, Evaluate and GetOptimalSettings have their own functions");
    check(calls[idx(aj)].fn == calls[idx(ap)].fn && calls[idx(aj)].fn != calls[idx(ai)].fn,
          "stand-in: the setters it does not use share one function");
    check(count("DLSS not available") == 0, "stand-in: no \"DLSS not available\"");
    c.x[30] = 0x849186b0;
    /* a builder the game did not set to defaults: ignored, logged */
    memset(h + 0x5000, 0x77, 0x100);
    CALL("nvnDlssNetworkBuilderSetOutputResolution", b2, 1920, 1080);
    check(*(uint32_t *)(h + 0x5004) == 0x77777777 && count("SetOutputResolution on 0x10025000, no builder set to defaults") == 1,
          "stand-in: a setter on a builder without SetDefaults writes nothing, one line");
    /* the game's network setup 0x849185f0 */
    CALL("nvnDlssNetworkBuilderSetDefaults", b);
    CALL("nvnDlssNetworkBuilderSetDevice", b, 0x8bad0000);
    CALL("nvnDlssNetworkBuilderSetOutputResolution", b, 1920, 1080);
    CALL("nvnDlssNetworkBuilderSetMethod", b, 1);
    CALL("nvnDlssNetworkBuilderSetPreset", b, 4);
    for (int i = 0; i < 8; i++) ((int32_t *)(h + 0x800))[i] = 0x55555555;
    c.x[30] = 0x849187d4;
    CALL("nvnDlssNetworkBuilderGetOptimalSettings", b, out6, out6 + 4, out6 + 8, out6 + 12, out6 + 16, out6 + 20, out6 + 24);
    const int32_t *v = (const int32_t *)(h + 0x800);
    printf("  sizes %d %d / %d %d / %d %d\n", v[0], v[1], v[2], v[3], v[4], v[5]);
    check(v[0] == 1109 && v[1] == 624 && v[2] == 1101 && v[3] == 616 && v[4] == 1117 && v[5] == 632,
          "stand-in: 1920x1080 method 1: optimal 1109x624, min 1101x616, max 1117x632 (x1..x6, the game's order)");
    check(v[6] == 0x55555555 && v[7] == 0x55555555, "stand-in: x7 not written");
    check(count("GetOptimalSettings for output 1920x1080 (SetOutputResolution), method 1, preset 4: render 1109x624 (min 1101x616, max 1117x632; lr 0x849187d4)") == 1,
          "stand-in: one line with output, method, preset and the sizes");
    CALL("nvnDlssNetworkBuilderGetOptimalSettings", b, out6, out6 + 4, 0, 0, out6 + 16, out6 + 20, 0);
    check(count("GetOptimalSettings for output") == 1, "stand-in: the same settings again: no new line; null outputs skipped");
    CALL("nvnDlssNetworkBuilderSetTextureIDs", b, 0x8bad1000, g + 0x900, 32);
    CALL("nvnDlssNetworkBuilderSetMaxEvaluationEntries", b, 2);
    CALL("nvnDlssNetworkBuilderSetFlags", b, 0x100000a3);
    CALL("nvnDlssNetworkBuilderGetStorageSize", b);
    check(c.x[0] == 0x1000, "stand-in: GetStorageSize 0x1000");
    CALL("nvnDlssNetworkBuilderSetStorage", b, 0x8bad2000, 0x1000);
    c.x[30] = 0x849189d0;
    CALL("nvnDlssNetworkInitialize", net, b);
    check(c.x[0] == 1, "stand-in: NetworkInitialize answers true");
    check(count("network 0x10021000 set up: output 1920x1080, render 1109x624, method 1, preset 4, 32 texture ids, 2 evaluation entries, flags 0x100000a3, storage 0x1000 bytes") == 1,
          "stand-in: the set-up line");
    CALL("nvnDlssNetworkInitialize", net + 0x400, b2);
    check(c.x[0] == 0 && count("no builder set to defaults (lr 0x849189d0): answered false") == 1,
          "stand-in: NetworkInitialize with no builder: false, logged");
    CALL("nvnDlssNetworkBuilderSetDefaults", b2);
    CALL("nvnDlssNetworkInitialize", net + 0x400, b2);
    check(c.x[0] == 0 && count("no render size for this output") == 1, "stand-in: a builder without an output size: false, logged");
    CALL("nvnDlssNetworkBuilderGetOptimalSettings", b2, out6, out6 + 4, out6 + 8, out6 + 12, out6 + 16, out6 + 20, 0);
    check(v[0] == 0 && v[1] == 0 && v[2] == 0 && v[5] == 0, "stand-in: and its sizes are 0 (the game's failure exit)");
    /* textures (as nvnTextureInitialize leaves them) and the per-frame Evaluate 0x849122f4 */
    nvn_tex *ti = (nvn_tex *)(h + 0x2000), *to = (nvn_tex *)(h + 0x2400);
    ti->magic = to->magic = NVN_MAGIC('T', 'E', 'X', 0), ti->serial = 11, to->serial = 12;
    ti->d.width = 1117, ti->d.height = 632, ti->d.format = 0x2d, to->d.width = 1920, to->d.height = 1080, to->d.format = 0x25;
    c.x[30] = 0x849123f4;
    CALL("nvnDlssParametersSetDefaults", prm);
    CALL("nvnDlssParametersSetInputColor", prm, tin, 0);
    CALL("nvnDlssParametersSetInputSubrectangleSize", prm, 1108, 624);
    CALL("nvnDlssParametersSetInputColorSubrectangleBase", prm, 2, 3);
    CALL("nvnDlssParametersSetJitterOffset", prm);
    CALL("nvnDlssParametersSetOutputColor", prm, tout, 0);
    CALL("nvnDlssParametersSetOutputSubrectangleBase", prm, 0, 0);
    CALL("nvnDlssParametersSetMotionVectors", prm, tbad, 0);
    CALL("nvnDlssParametersSetHistoryReset", prm, 1);
    check(count("nvnDlssParametersSetJitterOffset called") == 1 && count("nvnDlssParametersSetMotionVectors called") == 1,
          "stand-in: the unused setters: one line each");
    nvn_cmd *o = (nvn_cmd *)(h + 0x4000);
    memset(o, 0, sizeof *o);
    c.x[30] = 0x84912628;
    CALL("nvnCommandBufferEvaluateDlss", cmd, net, prm);
    check(c.x[0] == 0 && o->seg && o->cur - o->seg == (ptrdiff_t)((8 + sizeof(nvn_p_copy_tt) + 7) & ~7ull),
          "stand-in: Evaluate records one record");
    if (o->seg) {
        nvn_op_hdr hd;
        memcpy(&hd, o->seg, sizeof hd);
        const nvn_p_copy_tt *r = (const nvn_p_copy_tt *)(o->seg + 8);
        check(hd.op == NOP_COPY_T2T, "stand-in: a NOP_COPY_T2T");
        check(r->src && r->src->d.width == 1117 && r->src->serial == 11 && r->dst && r->dst->d.width == 1920 && !r->has_sv && !r->has_dv,
              "stand-in: from the input colour to the output colour, no views");
        check(r->sr.xoffset == 2 && r->sr.yoffset == 3 && r->sr.width == 1108 && r->sr.height == 624 && r->sr.depth == 1 && r->sr.zoffset == 0,
              "stand-in: the source rectangle = the input base + size");
        check(r->dr.xoffset == 0 && r->dr.yoffset == 0 && r->dr.width == 1920 && r->dr.height == 1080 && r->dr.depth == 1,
              "stand-in: the destination rectangle = the output base + the network's output size");
        check(r->flags == (NVN_COPY_FLAGS_LINEAR_FILTER_BIT | NVN_COPY_FLAGS_AG_DLSS_STANDIN), "stand-in: flags linear + the stand-in bit");
    }
    check(count("EvaluateDlss on network 0x10021000: 1108x624 at 2,3 of 1117x632 format 0x2d -> 1920x1080 at 0,0 of 1920x1080 format 0x25, recorded as a linear-filtered copy (lr 0x84912628)") == 1,
          "stand-in: the first Evaluate logged");
    CALL("nvnCommandBufferEvaluateDlss", cmd, net, prm);
    check(count("EvaluateDlss on network") == 1 && o->cur - o->seg == 2 * (ptrdiff_t)((8 + sizeof(nvn_p_copy_tt) + 7) & ~7ull),
          "stand-in: the second: recorded, not logged");
    const ptrdiff_t used = o->cur - o->seg;
    CALL("nvnDlssParametersSetInputSubrectangleSize", prm, 1116, 624);
    CALL("nvnCommandBufferEvaluateDlss", cmd, net, prm);
    check(o->cur - o->seg == used && count("the input rectangle is outside its texture (lr 0x84912628): nothing recorded") == 1,
          "stand-in: an input rectangle outside its texture: nothing recorded, logged");
    CALL("nvnDlssParametersSetInputSubrectangleSize", prm, 1108, 624);
    CALL("nvnDlssParametersSetInputColor", prm, tbad, 0);
    CALL("nvnCommandBufferEvaluateDlss", cmd, net, prm);
    check(o->cur - o->seg == used && count("the input colour is no texture") == 1, "stand-in: an uninitialized input texture: nothing recorded");
    CALL("nvnDlssParametersSetInputColor", prm, tin, 0);
    CALL("nvnCommandBufferEvaluateDlss", cmd, net + 0x400, prm);
    check(o->cur - o->seg == used && count("no network set up") == 1, "stand-in: a network not set up: nothing recorded");
    CALL("nvnDlssNetworkFinalize", net);
    CALL("nvnCommandBufferEvaluateDlss", cmd, net, prm);
    check(o->cur - o->seg == used && count("no network set up") == 2, "stand-in: after Finalize: nothing recorded");
    CALL("nvnDlssNetworkBuilderGetOptimalSettings", b, out6, out6 + 4, out6 + 8, out6 + 12, out6 + 16, out6 + 20, 0);
    check(count("GetOptimalSettings for output") == 3, "stand-in: other settings (b2 then b again): logged again (3 lines in all)");
    printf("%s (%d failed)\n", fails ? "FAILED" : "ALL OK", fails);
    return fails != 0;
}
int main(int argc, char **argv) {
    if (argc > 1 && !strcmp(argv[1], "standin")) return standin();
    /* a guest page for the out-arguments */
    const uint64_t g = 0x10000000ull;
    uint8_t *h = (uint8_t *)VirtualAlloc((void *)(A64_HOST_BASE + g), 4096, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    check(h == (uint8_t *)GP(g), "guest page mapped");
    check(nvn_native_proc(NULL) == 0, "NULL name -> 0");
    const uint64_t a = nvn_native_proc("nvnDlssNetworkInitialize");
    check(a != 0 && calls[idx(a)].user && strcmp((const char *)calls[idx(a)].user, "nvnDlssNetworkInitialize") == 0,
          "nvnDlssNetworkInitialize resolves to a stub (not 0)");
    check(nvn_native_proc("nvnDlssNetworkInitialize") == a, "the same address on a second request");
    const uint64_t e = nvn_native_proc("nvnCommandBufferEvaluateDlss");
    const uint64_t o = nvn_native_proc("nvnDlssNetworkBuilderGetOptimalSettings");
    const uint64_t s = nvn_native_proc("nvnDlssNetworkBuilderGetStorageSize");
    const uint64_t m = nvn_native_proc("nvnCommandBufferNoSuchProcForTest");
    const uint64_t u = nvn_native_proc("nvnFooInitialize");
    const uint64_t d = nvn_native_proc("nvnDeviceGetProcAddress");
    check(e && o && s && m && u && d, "all names resolve to nonzero addresses");
    check(calls[idx(d)].user == NULL, "an implemented proc keeps its own function (user NULL)");
    check(calls[idx(a)].fn == calls[idx(e)].fn && calls[idx(a)].fn == calls[idx(o)].fn, "every DLSS name shares the DLSS stub");
    check(calls[idx(m)].fn == calls[idx(u)].fn && calls[idx(m)].fn != calls[idx(a)].fn,
          "a non-DLSS unknown name keeps the unimplemented() thunk");

    c.x[0] = 0x123456789ull, c.x[30] = 0x849189cc;
    calls[idx(a)].fn(&c, calls[idx(a)].user);
    check(c.x[0] == 0, "NetworkInitialize answers false (was: x0 = its first argument under the skip)");
    c.x[0] = 0x123456789ull;
    calls[idx(s)].fn(&c, calls[idx(s)].user);
    check(c.x[0] == 0, "GetStorageSize answers 0");
    c.x[0] = 0x123456789ull;
    calls[idx(e)].fn(&c, calls[idx(e)].user);
    check(c.x[0] == 0, "EvaluateDlss answers 0");
    for (int i = 0; i < 8; i++) ((int32_t *)h)[i] = 0x55555555;
    c.x[0] = 0x123456789ull;
    for (int i = 1; i <= 7; i++) c.x[i] = g + 4 * (uint64_t)i;
    calls[idx(o)].fn(&c, calls[idx(o)].user);
    int zero = 1;
    for (int i = 1; i <= 6; i++) zero &= ((int32_t *)h)[i] == 0;
    check(zero, "GetOptimalSettings writes 0 to its six int outputs");
    check(((int32_t *)h)[7] == 0x55555555 && ((int32_t *)h)[0] == 0x55555555, "and nothing next to them (x7, x0)");
    c.x[2] = 0;
    calls[idx(o)].fn(&c, calls[idx(o)].user);
    check(1, "a null output pointer is skipped");
    check(count("DLSS not available") == 1, "\"DLSS not available\" logged once for all DLSS calls");
    check(count("first call: nvnDlssNetworkInitialize") == 1, "the log names the first DLSS proc called");
    check(count("DLSS call site: ") == 4, "one call-site line per distinct (proc, lr): 4 so far (GetOptimalSettings twice from one lr)");
    check(count("DLSS call site: nvnDlssNetworkInitialize from lr 0x849189cc (x0 0x123456789") == 1,
          "the call-site line names the proc, the lr and x0");
    check(count("nvnDlssNetworkBuilderGetOptimalSettings from lr 0x849189cc") == 1 && count("its six int outputs 0") == 1,
          "GetOptimalSettings' line says its outputs were zeroed");
    c.x[30] = 0x84918000;
    calls[idx(a)].fn(&c, calls[idx(a)].user);
    check(count("DLSS call site: nvnDlssNetworkInitialize from lr 0x84918000") == 1, "the same proc from another lr: a new line");
    calls[idx(a)].fn(&c, calls[idx(a)].user);
    check(count("DLSS call site: ") == 5, "and only once");
    for (uint64_t k = 0; k < 200; k++) {
        c.x[30] = 0x90000000ull + 4 * k;
        calls[idx(e)].fn(&c, calls[idx(e)].user);
    }
    check(count("DLSS call site: ") == 128, "at most 128 call-site lines");
    check(count("DLSS call sites: more than 128, the rest not logged") == 1, "then one line that the rest are not logged");
    check(count("DLSS not available") == 1, "\"DLSS not available\" still once");
    c.x[0] = 7;
    calls[idx(m)].fn(&c, calls[idx(m)].user);
    check(c.x[0] == 0 && count("nvnCommandBufferNoSuchProcForTest is not implemented") == 1,
          "an unimplemented non-DLSS proc: logged by name, answered 0 (unchanged)");
    calls[idx(u)].fn(&c, calls[idx(u)].user);
    check(c.x[0] == 1, "an unimplemented initializer still answers 1 (unchanged)");

    /* init answers 0, logged: a second guest area for the objects and builders */
    const uint64_t g2 = 0x10010000ull;
    uint8_t *h2 = (uint8_t *)VirtualAlloc((void *)(A64_HOST_BASE + g2), 0x10000, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    check(h2 == (uint8_t *)GP(g2), "second guest area mapped");
    const uint64_t ev = g2, evb = g2 + 0x1000, buf = g2 + 0x2000, bufb = g2 + 0x3000, notpool = g2 + 0x4000,
                   win = g2 + 0x5000, winb = g2 + 0x6000, texs = g2 + 0x7000;
    c.x[30] = 0x84100000;
    CALL("nvnEventBuilderSetDefaults", evb);
    CALL("nvnEventBuilderSetStorage", evb, 0, 0x40);
    CALL("nvnEventInitialize", ev, evb);
    check(c.x[0] == 0 && count("nvn: nvnEventInitialize: no memory pool (offset 0x40) (lr 0x84100000): answered 0 (not created)") == 1,
          "an event without a pool: answered 0, one line with the reason and the lr");
    for (int i = 0; i < 10; i++) CALL("nvnEventInitialize", ev, evb);
    check(count("nvnEventInitialize: no memory pool") == 8, "at most 8 lines of a kind");
    check(count("nvnEventInitialize: no memory pool (offset 0x40) (lr 0x84100000): answered 0 (not created); the next of this kind are not logged") == 1,
          "the 8th says the rest are not logged");
    CALL("nvnBufferBuilderSetDefaults", bufb);
    CALL("nvnBufferBuilderSetStorage", bufb, 0, 0x100, 0x200);
    CALL("nvnBufferInitialize", buf, bufb);
    check(c.x[0] == 0 && count("nvnBufferInitialize: no memory pool (offset 0x100, size 0x200)") == 1,
          "a buffer without a pool: answered 0, logged (its own count)");
    CALL("nvnBufferBuilderSetStorage", bufb, notpool, 0x100, 0x200);
    CALL("nvnBufferInitialize", buf, bufb);
    check(c.x[0] == 0 && count("nvnBufferInitialize: pool 0x10014000 is no memory pool (magic 00000000)") == 1,
          "a buffer on something that is no pool: answered 0, logged");
    CALL("nvnWindowBuilderSetTextures", winb, 1, texs);
    CALL("nvnWindowInitialize", win, winb);
    check(c.x[0] == 0 && count("nvnWindowInitialize: 1 textures, 1 active (2-4 asked)") == 1,
          "a window of one texture: answered 0, logged");
    check(count("answered 0 (not created)") == 11, "11 init lines in all (8 events, 2 buffers, 1 window)");
    printf("%s (%d failed)\n", fails ? "FAILED" : "ALL OK", fails);
    return fails != 0;
}
