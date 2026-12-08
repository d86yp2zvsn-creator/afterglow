/* (afterglow) Texture storage classes as the Switch 2's own NVN driver gives them: nvnTextureBuilderGetStorageClass,
   nvnTextureGetStorageClass and nvnTextureGetRawStorageClass. Knob HOS_NVN_STORAGE_CLASS:
     driver          (the default since 2026-12-05) the driver's answers, with texture compression on (the GPU's own
                     choice; see "Not in the image")
     driver-nocomp   the same with compression off
     old             the answers before: class 0 for buffer textures and 1 for the rest, raw class always 1 (the way back;
                     0 and off mean the same). Any other value: the default.
   Run evidence (H1, run 20261205_164921Z, driver): no pool allocation failed and the match load reached phase I and drew
   it, where the old answers crashed at the same point (run 20261205_164306Z: pool A full). The game's own pools came out
   with classes 0x108 / 0x10B / 0x10C as predicted; the second class test moved 415 compressible colour targets (806 MB)
   and 47 depth / stencil targets (198.5 MB) out of pool A, which held 958 MB live with 1.1 GB free at the load.

   Why it matters. The game picks the memory pool of a texture by its storage class (its texture pool, f_8490807c):
   the class of a plain 2D 256x256 RGBA8 texture it makes at start-up (the reference) -> its shared pool A (created not
   compressible); class 0x100 -> pool B; any other class -> a pool of its own of exactly the texture's storage size and
   alignment (created compressible, no CPU access), freed with the texture. A second test (f_84920420) uses a pool the
   caller passes when that pool's class equals the texture's, so a class must also come out the same for the same kind of
   texture on every call. The old answers put every texture in pool A and gave each buffer texture a pool of its own.

   Where the answers come from (H8, 2026-12-05; notes in dusk-recomp notes/afterglow/NVN_STORAGE_CLASS.md). The driver
   (the game's sdk module) and the GPU memory-kind chooser it calls (nvrm_gpu, the same module: its hardware class for
   the console's Ampere GPU, GA10F) were run on the CPU alone (unicorn, no game, no OS, no GPU) for 10,500 builder states
   (every format the driver accepts x 14 flag sets x 2D / 2D multisample / buffer targets x 0-8 samples), and for the
   render targets, depth targets, streamed textures, linear and buffer textures of the game's own traces:
   - linear textures (flags 0x10 LINEAR or 0x40 LINEAR_RENDER_TARGET), buffer textures and formats the driver does not
     accept: class 0x100, no kind asked.
   - otherwise the driver asks for a memory kind; class 0x100 when that is the device's default kind (6, generic
     memory), else 0x100 | kind. (0x300 | kind on a device with a flag bit that the game's device flags 0x500 do not set.)
   - the GA10F kinds: colour formats and DEPTH32F 6 (compressible: 8, DEPTH32F 9); STENCIL8 2 (0xA); DEPTH16 1 (0xB);
     DEPTH24 and DEPTH24_STENCIL8 3 (0xC); DEPTH32F_STENCIL8 4 (0xD).
   - compressible = flag 0x8 (COMPRESSIBLE), compression on, and not a block-compressed format (BC, ASTC, 0x9D-0xA0).
   - no other flag bit (all 32 tried), no texture size and no sample count changes the class.
   So the reference itself is class 0x100, the same as linear and buffer textures, and the game's first test catches
   them all: everything not compressible (streamed BC / ASTC textures, linear and buffer textures, render targets without
   flag 0x8) stays in pool A, pool B is not used by this pick, and only compressible colour targets (0x108) and depth /
   stencil targets (0x101-0x104, 0x109-0x10D) get pools of their own.
   Raw storage class (both texture and builder): 1 linear, 3 STENCIL8 / DEPTH16, 4 DEPTH24 / DEPTH24_STENCIL8,
   5 DEPTH32F_STENCIL8, 0 format 0, 2 every other format.

   Not in the image (from the console's kernel): whether texture compression is on (assumed on: the dedicated pools the
   game makes for other classes are compressible ones; driver-nocomp for off: then colour targets are 0x100 too), and
   one GPU byte that picks kind 8 or 9 for compressible colour (8 assumed; with 9 compressible colour shares DEPTH32F's
   class 0x109, which changes nothing in the pick). The kind chooser was taken to accept every kind it picks itself. */
#ifndef NVN_STORAGE_CLASS_H
#define NVN_STORAGE_CLASS_H
#include <stdlib.h>
#include <string.h>

enum { NVN_SC_OLD = 0, NVN_SC_DRIVER = 1, NVN_SC_DRIVER_NOCOMP = 2 };

static inline int nvn_sc_mode_of(const char *e) {
    if (!e) return NVN_SC_DRIVER;
    if (!strcmp(e, "driver-nocomp")) return NVN_SC_DRIVER_NOCOMP;
    if (!strcmp(e, "old") || !strcmp(e, "0") || !strcmp(e, "off")) return NVN_SC_OLD;
    return NVN_SC_DRIVER;
}
static inline int nvn_sc_mode(void) {
    static int m = -1;
    if (m < 0) m = nvn_sc_mode_of(getenv("HOS_NVN_STORAGE_CLASS"));
    return m;
}

/* formats the driver accepts (its format table) */
static inline int nvn_sc_valid_format(int f) { return (f >= 0x01 && f <= 0x18) || (f >= 0x22 && f <= 0x50) || (f >= 0x6D && f <= 0xA2); }
/* block-compressed formats: never compressible */
static inline int nvn_sc_block_format(int f) { return (f >= 0x41 && f <= 0x50) || (f >= 0x79 && f <= 0x94) || (f >= 0x9D && f <= 0xA0); }
static inline int nvn_sc_linear(int target, int flags) { return target == 0xA /* BUFFER */ || (flags & 0x50) != 0; }

/* the memory kind the GA10F chooser gives; 6 = the device's default (generic memory) */
static inline unsigned nvn_sc_kind(int format, int flags, int compression) {
    const int comp = (flags & 0x8) && compression && !nvn_sc_block_format(format);
    switch (format) {
    case 0x31: return comp ? 0x0A : 0x02;              /* STENCIL8 */
    case 0x32: return comp ? 0x0B : 0x01;              /* DEPTH16 */
    case 0x33: case 0x35: return comp ? 0x0C : 0x03;   /* DEPTH24, DEPTH24_STENCIL8 */
    case 0x34: return comp ? 0x09 : 0x06;              /* DEPTH32F */
    case 0x36: return comp ? 0x0D : 0x04;              /* DEPTH32F_STENCIL8 */
    default: return comp ? 0x08 : 0x06;
    }
}
static inline unsigned nvn_sc_driver_class(int target, int format, int flags, int compression) {
    if (nvn_sc_linear(target, flags) || !nvn_sc_valid_format(format)) return 0x100;
    const unsigned kind = nvn_sc_kind(format, flags, compression);
    return kind == 6 ? 0x100 : 0x100 | kind;
}
static inline int nvn_sc_driver_raw_class(int format, int flags) {
    if (flags & 0x50) return 1;
    switch (format) {
    case 0: return 0;
    case 0x31: case 0x32: return 3;
    case 0x33: case 0x35: return 4;
    case 0x36: return 5;
    default: return 2;
    }
}

/* the answers for the current mode */
static inline unsigned nvn_sc_class(int target, int format, int flags) {
    const int m = nvn_sc_mode();
    if (m == NVN_SC_OLD) return target == 0xA ? 0 : 1;
    return nvn_sc_driver_class(target, format, flags, m == NVN_SC_DRIVER);
}
static inline int nvn_sc_raw_class(int format, int flags) {
    return nvn_sc_mode() == NVN_SC_OLD ? 1 : nvn_sc_driver_raw_class(format, flags);
}
#endif
