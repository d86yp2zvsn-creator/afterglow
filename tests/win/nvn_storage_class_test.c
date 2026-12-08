/* host/nvn_storage_class.h without the game: the texture storage classes and raw storage classes against the answers of
   the game's own NVN driver and its GA10F memory-kind chooser (run on the CPU alone, 2026-12-05), the default (driver)
   and the old answers (HOS_NVN_STORAGE_CLASS=old), and the knob's values.

   Build and run from the repo root (tests\win\nvn_storage_class.cmd does both):
     clang --target=x86_64-pc-windows-msvc -fms-extensions -D_CRT_SECURE_NO_WARNINGS -O2 -g0 -Ihost
       tests/win/nvn_storage_class_test.c -fuse-ld=lld -o <folder>\nvn_storage_class_test.exe
     <folder>\nvn_storage_class_test.exe
   Prints PASS / FAIL per check and exits 0 only when all pass. Builds on Linux too (cc -Ihost ...). */
#include "nvn_storage_class.h"
#include <stdio.h>

static int failed, checks;
static void check(int ok, const char *what) {
    checks++;
    if (!ok) failed++;
    printf("%s %s\n", ok ? "PASS" : "FAIL", what);
}

enum { T2D = 1, T2DMS = 5, TBUF = 0xA };

int main(void) {
    char what[200];

    /* the knob */
    check(nvn_sc_mode_of(NULL) == NVN_SC_DRIVER, "knob unset: the driver's answers (the default)");
    check(nvn_sc_mode_of("driver") == NVN_SC_DRIVER, "knob driver");
    check(nvn_sc_mode_of("driver-nocomp") == NVN_SC_DRIVER_NOCOMP, "knob driver-nocomp");
    check(nvn_sc_mode_of("old") == NVN_SC_OLD && nvn_sc_mode_of("0") == NVN_SC_OLD && nvn_sc_mode_of("off") == NVN_SC_OLD,
          "knob old / 0 / off: the old answers");
    check(nvn_sc_mode_of("1") == NVN_SC_DRIVER && nvn_sc_mode_of("") == NVN_SC_DRIVER, "knob other value: the default");

    /* the driver's answers (compression on), from the unicorn runs */
    static const struct { int target, format, flags; unsigned cls; const char *name; } drv[] = {
        {T2D, 0x25, 0x0, 0x100, "reference: 2D RGBA8, no flags"},
        {TBUF, 0x25, 0x0, 0x100, "buffer texture"},
        {TBUF, 0x25, 0x8, 0x100, "buffer texture, compressible flag"},
        {T2D, 0x25, 0x10, 0x100, "LINEAR"},
        {T2D, 0x25, 0x40, 0x100, "LINEAR_RENDER_TARGET"},
        {T2D, 0x25, 0x50, 0x100, "flags 0x50"},
        {T2D, 0x25, 0x58, 0x100, "linear and compressible flag"},
        {T2D, 0x29, 0x0, 0x100, "format 0x29, no flags"},
        {T2D, 0x29, 0x88, 0x108, "format 0x29 render target, flags 0x88"},
        {T2D, 0x29, 0xA8, 0x108, "format 0x29 render target, flags 0xa8"},
        {T2D, 0x0A, 0x88, 0x108, "R32F render target"},
        {T2D, 0x05, 0xA8, 0x108, "format 0x5 render target"},
        {T2D, 0x25, 0x88, 0x108, "RGBA8 render target"},
        {T2DMS, 0x25, 0x8, 0x108, "RGBA8 multisample, compressible"},
        {T2D, 0x31, 0x0, 0x102, "STENCIL8"},
        {T2D, 0x31, 0x88, 0x10A, "STENCIL8 compressible"},
        {T2D, 0x32, 0x0, 0x101, "DEPTH16"},
        {T2D, 0x32, 0x88, 0x10B, "DEPTH16 compressible"},
        {T2D, 0x33, 0x0, 0x103, "DEPTH24"},
        {T2D, 0x33, 0x8, 0x10C, "DEPTH24 compressible"},
        {T2D, 0x34, 0x0, 0x100, "DEPTH32F (generic memory)"},
        {T2D, 0x34, 0xA8, 0x109, "DEPTH32F compressible"},
        {T2D, 0x35, 0x0, 0x103, "DEPTH24_STENCIL8"},
        {T2D, 0x35, 0x88, 0x10C, "DEPTH24_STENCIL8 compressible"},
        {T2D, 0x36, 0x0, 0x104, "format 0x36 (DEPTH32F_STENCIL8)"},
        {T2D, 0x36, 0xA8, 0x10D, "format 0x36 compressible, flags 0xa8"},
        {T2D, 0x41, 0x8, 0x100, "DXT1 with the compressible flag (block format)"},
        {T2D, 0x44, 0x0, 0x100, "DXT5"},
        {T2D, 0x4D, 0x8, 0x100, "BC7 with the compressible flag"},
        {T2D, 0x79, 0x8, 0x100, "ASTC 4x4 with the compressible flag"},
        {T2D, 0x9D, 0x8, 0x100, "format 0x9d (8-byte blocks)"},
        {T2D, 0xA1, 0x8, 0x108, "format 0xa1 compressible (not a block format)"},
        {T2D, 0x00, 0x8, 0x100, "format 0 (not accepted)"},
        {T2D, 0x19, 0x8, 0x100, "format 0x19 (not accepted by the driver)"},
        {T2D, 0x60, 0x8, 0x100, "format 0x60 (not accepted by the driver)"},
        {T2D, 0xA3, 0x8, 0x100, "format 0xa3 (past the driver's table)"},
    };
    for (size_t i = 0; i < sizeof drv / sizeof *drv; i++) {
        unsigned got = nvn_sc_driver_class(drv[i].target, drv[i].format, drv[i].flags, 1);
        snprintf(what, sizeof what, "driver: %s = %#x (got %#x)", drv[i].name, drv[i].cls, got);
        check(got == drv[i].cls, what);
    }

    /* compression off: colour back to 0x100, depth / stencil keep their kinds */
    check(nvn_sc_driver_class(T2D, 0x25, 0x88, 0) == 0x100, "driver-nocomp: RGBA8 render target = 0x100");
    check(nvn_sc_driver_class(T2D, 0x32, 0x88, 0) == 0x101, "driver-nocomp: DEPTH16 target = 0x101");
    check(nvn_sc_driver_class(T2D, 0x34, 0x88, 0) == 0x100, "driver-nocomp: DEPTH32F target = 0x100");
    check(nvn_sc_driver_class(T2D, 0x36, 0xA8, 0) == 0x104, "driver-nocomp: format 0x36 target = 0x104");

    /* no flag bit but COMPRESSIBLE (0x8) and the two linear bits changes the class (all 32 tried on the driver) */
    int other_ok = 1;
    for (int bit = 0; bit < 32; bit++) {
        const int fl = (int)(1u << bit);
        if (fl == 0x8 || fl == 0x10 || fl == 0x40) continue;
        if (nvn_sc_driver_class(T2D, 0x25, fl, 1) != 0x100 || nvn_sc_driver_class(T2D, 0x36, fl, 1) != 0x104) other_ok = 0;
    }
    check(other_ok, "driver: other flag bits leave RGBA8 at 0x100 and format 0x36 at 0x104");

    /* the classes over every accepted format, flags 0 / 0x8, compression on: the driver gave 11 */
    unsigned seen[16] = {0};
    int nseen = 0, stable = 1;
    for (int f = 0; f < 0x110; f++)
        for (int fl = 0; fl <= 8; fl += 8) {
            if (!nvn_sc_valid_format(f)) continue;
            unsigned c = nvn_sc_driver_class(T2D, f, fl, 1), c2 = nvn_sc_driver_class(T2DMS, f, fl, 1);
            if (c != c2) stable = 0;
            int k;
            for (k = 0; k < nseen && seen[k] != c; k++) {}
            if (k == nseen && nseen < 16) seen[nseen++] = c;
        }
    snprintf(what, sizeof what, "driver: 11 distinct classes over the accepted formats (got %d)", nseen);
    check(nseen == 11, what);
    check(stable, "driver: target 2D and 2D multisample give the same class");

    /* raw storage classes */
    static const struct { int format, flags, raw; const char *name; } raw[] = {
        {0x25, 0x0, 2, "RGBA8"}, {0x25, 0x10, 1, "RGBA8 LINEAR"}, {0x25, 0x40, 1, "RGBA8 LINEAR_RENDER_TARGET"},
        {0x31, 0x0, 3, "STENCIL8"}, {0x32, 0x8, 3, "DEPTH16"}, {0x33, 0x0, 4, "DEPTH24"}, {0x34, 0x0, 2, "DEPTH32F"},
        {0x35, 0x88, 4, "DEPTH24_STENCIL8"}, {0x36, 0x0, 5, "format 0x36"}, {0x4D, 0x0, 2, "BC7"},
        {0x00, 0x0, 0, "format 0"}, {0x00, 0x10, 1, "format 0 LINEAR"}, {0x19, 0x0, 2, "format 0x19"},
    };
    for (size_t i = 0; i < sizeof raw / sizeof *raw; i++) {
        int got = nvn_sc_driver_raw_class(raw[i].format, raw[i].flags);
        snprintf(what, sizeof what, "driver raw class: %s = %d (got %d)", raw[i].name, raw[i].raw, got);
        check(got == raw[i].raw, what);
    }

    /* the answers of the mode this test runs in (unset: the default; HOS_NVN_STORAGE_CLASS=old: the old answers) */
    const int m = nvn_sc_mode();
    if (m == NVN_SC_OLD) {
        check(nvn_sc_class(TBUF, 0x25, 0) == 0 && nvn_sc_class(T2D, 0x25, 0x88) == 1 && nvn_sc_class(T2D, 0x36, 0) == 1,
              "knob old: class 0 for buffer textures, 1 for the rest");
        check(nvn_sc_raw_class(0x36, 0) == 1 && nvn_sc_raw_class(0x25, 0x10) == 1, "knob old: raw class 1");
    } else {
        const int comp = m == NVN_SC_DRIVER;
        check(nvn_sc_class(T2D, 0x25, 0) == 0x100 && nvn_sc_class(TBUF, 0x25, 0) == 0x100 &&
              nvn_sc_class(T2D, 0x25, 0x88) == (comp ? 0x108u : 0x100u) && nvn_sc_class(T2D, 0x36, 0) == 0x104,
              m == NVN_SC_DRIVER ? "default (driver): the driver's classes" : "knob driver-nocomp: the driver's classes");
        check(nvn_sc_raw_class(0x36, 0) == 5 && nvn_sc_raw_class(0x25, 0x10) == 1, "driver modes: the driver's raw classes");
    }

    printf("%d of %d checks passed\n", checks - failed, checks);
    return failed ? 1 : 0;
}
