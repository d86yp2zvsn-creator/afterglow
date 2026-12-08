/* host/nvn_native.c's answers against the Switch 2 NVN driver's own (H8's driver-answer audit, 2026-12-05; notes in
   dusk-recomp notes/afterglow/NVN_DRIVER_ANSWERS.md). The driver (the game's sdk module) ran on the CPU alone (unicorn:
   no game, no OS, no GPU) with a stand-in device; the values below are its answers. tests\win\nvn_driver_answers.cmd
   builds this with nvn_native.c and nvn_layout.c (a fake hos_hostcall / hos_log, the rest of the host unresolved and
   never called) and runs it:
   - every NVN proc of the game's that answers a size, alignment, class, handle, count or state (a static scan of its
     code's loads of each proc slot, 66 procs) has a function of its own in our table, not the "not implemented" stub;
   - texture builder and texture: storage size / alignment of default-kind textures, storage class and raw storage class
     of the builder (nvnTextureBuilderGetRawStorageClass, added by the audit) and of the texture made from it, and the
     texture getters the game calls most (width, height, depth, levels, format, target, flags);
   - handles (texture, image, separate texture / sampler, texel fetch), texture view levels, colour state blend enable,
     command memory used after AddCommandMemory.
   Run it with HOS_NVN_STORAGE_CLASS unset (the default, the driver's classes) or driver-nocomp. */
#include "hos.h"
#include "rx_nvn.h"
#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#include <stdlib.h>
#include <windows.h>

static struct { const char *name; void (*fn)(Ctx *, void *); void *user; } calls[1024];
static int ncalls;
uint64_t hos_hostcall(const char *name, void (*fn)(Ctx *, void *), void *user) {
    calls[ncalls].name = name, calls[ncalls].fn = fn, calls[ncalls].user = user;
    return 0x6000000ull + 16ull * (uint64_t)ncalls++;
}
void hos_log(const char *fmt, ...) {
    char line[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    printf("  log: %s\n", line);
}
/* the renderer's side of texture initialize / finalize: nothing to do here */
void rx_nvn_texture_created(const nvn_tex *t) { (void)t; }
void rx_nvn_texture_released(const nvn_tex *t) { (void)t; }

uint64_t nvn_native_proc(const char *name);
static int fails, checks;
static void check(int ok, const char *what) {
    checks++;
    printf("%s %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) fails++;
}
static int idx(uint64_t a) { return a ? (int)((a - 0x6000000ull) / 16) : -1; }
static Ctx c;
#define CALL(name, ...) do { const uint64_t _a = nvn_native_proc(name); const uint64_t _v[] = {__VA_ARGS__}; \
        for (int _i = 0; _i < (int)(sizeof _v / sizeof _v[0]); _i++) c.x[_i] = _v[_i]; \
        calls[idx(_a)].fn(&c, calls[idx(_a)].user); } while (0)

/* the game's procs that answer something it decides with (static scan of its proc-slot loads, 2026-12-05) */
static const char *const game_answer_procs[] = {
    "nvnDeviceGetProcAddress", "nvnDeviceGetTextureHandle", "nvnDeviceGetImageHandle", "nvnDeviceInstallDebugCallback",
    "nvnDeviceGetTimestampInNanoseconds", "nvnDeviceFinalizeCommandHandle", "nvnDeviceGetSeparateTextureHandle",
    "nvnDeviceGetSeparateSamplerHandle", "nvnQueueBuilderSetCommandMemorySize", "nvnQueueBuilderSetComputeMemorySize",
    "nvnQueueBuilderSetControlMemorySize", "nvnQueueBuilderSetQueuePriority", "nvnQueueBuilderSetPrimaryQueue",
    "nvnWindowFinalize", "nvnWindowAcquireTexture", "nvnTexturePoolFinalize", "nvnSamplerPoolFinalize",
    "nvnBufferGetAddress", "nvnBufferGetMemoryPool", "nvnBufferGetMemoryOffset", "nvnBufferGetSize",
    "nvnTextureBuilderSetSize2D", "nvnTextureBuilderGetStorageSize", "nvnTextureBuilderGetStorageAlignment",
    "nvnTextureBuilderSetPackagedTextureLayout", "nvnTextureBuilderSetStride", "nvnTextureBuilderGetStorageClass",
    "nvnTextureViewGetLevels", "nvnTextureGetFlags", "nvnTextureGetTarget", "nvnTextureGetWidth", "nvnTextureGetHeight",
    "nvnTextureGetDepth", "nvnTextureGetLevels", "nvnTextureGetFormat", "nvnTextureGetStride",
    "nvnTextureWriteTexelsStrided", "nvnTextureReadTexelsStrided", "nvnTextureFlushTexels", "nvnTextureInvalidateTexels",
    "nvnTextureGetRawStorageClass", "nvnSamplerBuilderSetMinMagFilter", "nvnSamplerBuilderSetCompare",
    "nvnSamplerBuilderSetMaxAnisotropy", "nvnColorStateGetBlendEnable", "nvnPolygonStateSetPolygonOffsetEnables",
    "nvnVertexStreamStateSetStride", "nvnCommandBufferGetCommandMemoryUsed", "nvnCommandBufferGetControlMemoryUsed",
    "nvnCommandBufferSetPatchSize", "nvnCommandBufferMultiDrawElementsIndirectCount", "nvnCommandBufferSetStencilValueMask",
    "nvnCommandBufferSetPolygonOffsetClamp", "nvnCommandBufferReportCounter", "nvnCommandBufferResetCounter",
    "nvnCommandBufferSetShaderScratchMemory", "nvnCommandBufferSetCopyRowStride", "nvnCommandBufferSetCopyImageStride",
    "nvnSyncWait", "nvnQueueWaitSync", "nvnEventGetValue", "nvnCommandBufferWaitEvent", "nvnMemoryPoolGetFlags",
    "nvnMemoryPoolGetBufferAddress", "nvnMemoryPoolGetSize", "nvnDeviceGetInteger",
};

static uint8_t *h;   /* host view of the guest area */
static const uint64_t g = 0x10040000ull;
enum { A_B = 0, A_T = 0x400, A_V = 0x800, A_OUT = 0x900, A_CS = 0xa00, A_CMD = 0x1000 };   /* offsets in the guest area */
_Static_assert(sizeof(nvn_tex_builder) <= 0x400 && sizeof(nvn_tex) <= 0x400 && sizeof(nvn_view) <= 0x100, "objects fit");
_Static_assert(sizeof(nvn_cmd) <= 0x8000, "command buffer fits");

static void build(int target, unsigned w, unsigned hh, unsigned d, unsigned levels, int fmt, int flags) {
    memset(h + A_B, 0, 0x400);
    CALL("nvnTextureBuilderSetDefaults", g + A_B);
    CALL("nvnTextureBuilderSetDevice", g + A_B, 0x8bad0000);
    CALL("nvnTextureBuilderSetFlags", g + A_B, (uint64_t)flags);
    CALL("nvnTextureBuilderSetTarget", g + A_B, (uint64_t)target);
    CALL("nvnTextureBuilderSetSize3D", g + A_B, w, hh, d);
    CALL("nvnTextureBuilderSetLevels", g + A_B, levels);
    CALL("nvnTextureBuilderSetFormat", g + A_B, (uint64_t)fmt);
}
static uint64_t ret(const char *name, uint64_t a0) { CALL(name, a0); return c.x[0]; }

int main(void) {
    char what[256];
    h = (uint8_t *)VirtualAlloc((void *)(A64_HOST_BASE + g), 0x10000, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    check(h == (uint8_t *)GP(g), "guest area mapped");
    if (!h) return 1;
    const char *knob = getenv("HOS_NVN_STORAGE_CLASS");
    const int nocomp = knob && !strcmp(knob, "driver-nocomp");
    if (knob && strcmp(knob, "driver") && !nocomp) {
        printf("HOS_NVN_STORAGE_CLASS=%s: run this test with the knob unset, driver or driver-nocomp\n", knob);
        return 1;
    }

    /* 1. every proc the game decides with is ours, not the "not implemented" stub (which registers with its name as
          the user value; ours register with none) */
    int missing = 0;
    for (size_t i = 0; i < sizeof game_answer_procs / sizeof *game_answer_procs; i++) {
        const uint64_t a = nvn_native_proc(game_answer_procs[i]);
        if (idx(a) < 0 || calls[idx(a)].user) {
            printf("  not implemented: %s\n", game_answer_procs[i]);
            missing++;
        }
    }
    snprintf(what, sizeof what, "the game's %d answer procs all have functions of their own (%d missing)",
             (int)(sizeof game_answer_procs / sizeof *game_answer_procs), missing);
    check(missing == 0, what);
    const uint64_t raw_b = nvn_native_proc("nvnTextureBuilderGetRawStorageClass");
    check(idx(raw_b) >= 0 && !calls[idx(raw_b)].user, "nvnTextureBuilderGetRawStorageClass is in the table (added by the audit)");

    /* 2. textures: the driver's answers (default kind, so compression does not change size or alignment) */
    static const struct { int target; unsigned w, h, d, levels; int fmt, flags; uint64_t size, align; unsigned cls, cls_nocomp;
                          int raw; const char *name; } tex[] = {
        {1, 256, 256, 1, 1, 0x25, 0x0, 0x40000, 0x200, 0x100, 0x100, 2, "2D 256x256 RGBA8 (the game's reference texture)"},
        {1, 960, 540, 1, 6, 0x29, 0x0, 0x6b7000, 0x200, 0x100, 0x100, 2, "2D 960x540 RGBA16F, 6 levels"},
        {1, 1024, 1024, 1, 11, 0x4d, 0x0, 0x155e00, 0x200, 0x100, 0x100, 2, "2D 1024x1024 BC7, 11 levels"},
        {1, 1920, 1080, 1, 1, 0x25, 0x8, 0, 0, 0x108, 0x100, 2, "2D 1920x1080 RGBA8 COMPRESSIBLE"},
        {1, 1920, 1080, 1, 1, 0x36, 0x88, 0, 0, 0x10d, 0x104, 5, "2D 1920x1080 DEPTH32F_STENCIL8, flags 0x88"},
        {4, 64, 64, 6, 4, 0x25, 0x88, 0, 0, 0x108, 0x100, 2, "2D array 64x64x6 RGBA8, 4 levels, flags 0x88"},
        {1, 1920, 1080, 1, 1, 0xa, 0xa8, 0, 0, 0x108, 0x100, 2, "2D 1920x1080 R32F, flags 0xa8"},
    };
    /* (no storage: Initialize gives the texture no address, and nothing here reads one) */
    for (size_t i = 0; i < sizeof tex / sizeof *tex; i++) {
        build(tex[i].target, tex[i].w, tex[i].h, tex[i].d, tex[i].levels, tex[i].fmt, tex[i].flags);
        const unsigned want_cls = nocomp ? tex[i].cls_nocomp : tex[i].cls;
        const uint64_t cls = ret("nvnTextureBuilderGetStorageClass", g + A_B) & 0xffffffff;
        const uint64_t raw = ret("nvnTextureBuilderGetRawStorageClass", g + A_B) & 0xffffffff;
        snprintf(what, sizeof what, "%s: builder class %#x (got %#llx), raw class %d (got %llu)", tex[i].name, want_cls,
                 (unsigned long long)cls, tex[i].raw, (unsigned long long)raw);
        check(cls == want_cls && raw == (uint64_t)tex[i].raw, what);
        if (tex[i].size) {
            const uint64_t sz = ret("nvnTextureBuilderGetStorageSize", g + A_B), al = ret("nvnTextureBuilderGetStorageAlignment", g + A_B);
            snprintf(what, sizeof what, "%s: storage size %#llx alignment %#llx (got %#llx / %#llx)", tex[i].name,
                     (unsigned long long)tex[i].size, (unsigned long long)tex[i].align, (unsigned long long)sz,
                     (unsigned long long)al);
            check(sz == tex[i].size && al == tex[i].align, what);
        }
        CALL("nvnTextureBuilderSetStorage", g + A_B, 0, 0);
        memset(h + A_T, 0, 0x400);
        CALL("nvnTextureInitialize", g + A_T, g + A_B);
        const uint64_t tw = ret("nvnTextureGetWidth", g + A_T), th = ret("nvnTextureGetHeight", g + A_T),
                       td = ret("nvnTextureGetDepth", g + A_T), tl = ret("nvnTextureGetLevels", g + A_T),
                       tf = ret("nvnTextureGetFormat", g + A_T), tt = ret("nvnTextureGetTarget", g + A_T),
                       tfl = ret("nvnTextureGetFlags", g + A_T);
        snprintf(what, sizeof what, "%s: texture getters give the builder's values back (the driver's do)", tex[i].name);
        check((tw & 0xffffffff) == tex[i].w && (th & 0xffffffff) == tex[i].h && (td & 0xffffffff) == tex[i].d &&
              (tl & 0xffffffff) == tex[i].levels && (tf & 0xffffffff) == (uint64_t)tex[i].fmt &&
              (tt & 0xffffffff) == (uint64_t)tex[i].target && (tfl & 0xffffffff) == (uint64_t)tex[i].flags, what);
        const uint64_t tc = ret("nvnTextureGetStorageClass", g + A_T) & 0xffffffff, tr = ret("nvnTextureGetRawStorageClass", g + A_T) & 0xffffffff;
        snprintf(what, sizeof what, "%s: the texture's class and raw class equal its builder's", tex[i].name);
        check(tc == cls && tr == raw, what);
        CALL("nvnTextureFinalize", g + A_T);
    }

    /* 3. handles: the driver's encodings */
    CALL("nvnDeviceGetTextureHandle", 0x8bad0000, 0x1234, 0x56);
    check(c.x[0] == (0x1234ull | 0x56ull << 20), "texture handle = texture id | sampler id << 20");
    CALL("nvnDeviceGetImageHandle", 0x8bad0000, 77);
    check(c.x[0] == 77, "image handle = image id");
    CALL("nvnDeviceGetSeparateTextureHandle", 0x8bad0000, 0x4321);
    check(c.x[0] == 0x4321, "separate texture handle = texture id");
    CALL("nvnDeviceGetSeparateSamplerHandle", 0x8bad0000, 0x9a);
    check(c.x[0] == 0x9aull << 20, "separate sampler handle = sampler id << 20");
    CALL("nvnDeviceGetTexelFetchHandle", 0x8bad0000, 0x777);
    check(c.x[0] == 0x777, "texel fetch handle = texture id");

    /* 4. texture view levels: false with nothing set; true and the values once set */
    memset(h + A_V, 0, 0x100);
    CALL("nvnTextureViewSetDefaults", g + A_V);
    *(int32_t *)(h + A_OUT) = -1, *(int32_t *)(h + A_OUT + 4) = -1;
    CALL("nvnTextureViewGetLevels", g + A_V, g + A_OUT, g + A_OUT + 4);
    check((c.x[0] & 0xff) == 0 && *(int32_t *)(h + A_OUT) == 0 && *(int32_t *)(h + A_OUT + 4) == 0,
          "texture view levels unset: false, 0 / 0");
    CALL("nvnTextureViewSetLevels", g + A_V, 2, 3);
    CALL("nvnTextureViewGetLevels", g + A_V, g + A_OUT, g + A_OUT + 4);
    check((c.x[0] & 0xff) == 1 && *(int32_t *)(h + A_OUT) == 2 && *(int32_t *)(h + A_OUT + 4) == 3,
          "texture view levels 2 / 3: true, 2 / 3");

    /* 5. colour state blend enable: off by default, one bit per target */
    memset(h + A_CS, 0, 0x100);
    CALL("nvnColorStateSetDefaults", g + A_CS);
    int off = 1;
    for (int i = 0; i < 8; i++) { CALL("nvnColorStateGetBlendEnable", g + A_CS, (uint64_t)i); off &= (c.x[0] & 0xff) == 0; }
    CALL("nvnColorStateSetBlendEnable", g + A_CS, 3, 1);
    int only3 = 1;
    for (int i = 0; i < 8; i++) { CALL("nvnColorStateGetBlendEnable", g + A_CS, (uint64_t)i); only3 &= (c.x[0] & 0xff) == (i == 3); }
    check(off && only3, "colour state: blend off by default; enabling target 3 sets only 3");

    /* 6. command memory used: 0 right after AddCommandMemory (the driver: write pointer - start of that memory) */
    nvn_cmd *o = (nvn_cmd *)(h + A_CMD);
    memset(o, 0, sizeof *o);
    o->hw_used = 1234;
    CALL("nvnCommandBufferAddCommandMemory", g + A_CMD, 0, 0, 0x10000);
    CALL("nvnCommandBufferGetCommandMemoryUsed", g + A_CMD);
    check(c.x[0] == 0, "command memory used: 0 after AddCommandMemory");

    printf("%d of %d checks passed\n", checks - fails, checks);
    return fails ? 1 : 0;
}
