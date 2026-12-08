/* (afterglow) nvnDeviceGetInteger's answers, as the Switch 2's own NVN driver gives them.

   Where the values come from. The driver is part of the game's sdk module: nvnDeviceGetInteger looks the id up in two
   tables of its own (constants), and for a few ids reads the device's capability block, which device initialize fills
   from three places: constants of the driver, NvRm's chip table (the console's chip, the one entry the NVN2 path
   accepts) and the GPU characteristics the kernel reports. Static reading of the game's image, 2026-12-05 (H8); notes in
   dusk-recomp notes/afterglow/NVN_DEVINFO.md. The emulator (Lichii) runs this same driver code, so it gives these answers
   too, except where they depend on what its kernel side reports (marked "kernel" below).

   The old table (from the first drop, no source given) matched the driver on every constant except the ids changed
   below; the ones it got wrong are the Switch 1 (Maxwell) numbers: texture size limits, scratch factors and shader code
   versions.

   Sources per id, for every id the driver does not answer from its constant tables, and for every id changed here:
     0x17 SHADER_SCRATCH_MEMORY_SCALE_FACTOR_MINIMUM: the SM count (kernel: bits of the TPC masks x 2 SMs per TPC from the
          chip table). The console: 12 (public chip figures: 1536 CUDA cores, 6 TPCs); the emulator: 4 (its TPC mask
          is 3). Knob HOS_NVN_SM_COUNT, see below.
     0x18 SHADER_SCRATCH_MEMORY_SCALE_FACTOR_RECOMMENDED: the SM count x 48 (chip table: warps per SM). The console 576,
          the emulator 192. Knob HOS_NVN_SM_COUNT. The game asks for it (it sizes its shader scratch memory).
     0x2B L2_SIZE: the L2 size from the kernel, in whole KB. Not in the image; 262144 is what the emulator reports.
     0x30 GLSLC_MAX_SUPPORTED_GPU_CODE_MINOR_VERSION: 17 (constant; was 20).
     0x31 GLSLC_MIN_SUPPORTED_GPU_CODE_MINOR_VERSION: 0 (constant; was 5).
     0x37 SHADER_SCRATCH_MEMORY_COMPUTE_SCALE_FACTOR_MINIMUM: 2 SMs per TPC x 48 warps per SM = 96 (chip table; was 128).
     0x3A MEMORY_POOL_PAGE_SIZE: the larger of 65536 and a page size NvRm reads from the kernel only when compression is
          on. Not determined; 65536 kept. The game asks for it.
     0x3D MAX_TEXTURE_SIZE 32768, 0x3E MAX_BUFFER_TEXTURE_SIZE 268435456, 0x3F MAX_3D_TEXTURE_SIZE 16384,
     0x40 MAX_CUBE_MAP_TEXTURE_SIZE 32768, 0x41 MAX_RECTANGLE_TEXTURE_SIZE 32768: constants of device initialize
          (were 16384, 134217728, 2048, 16384, 16384). The game asks for 0x3D.
     0x62: 32 (chip table; was 0).
     0x7D: 8, from the SM version (2 / 4 / 8 / 16 for SM 8.6 / 8.7 / 8.8 / 8.9; 1 for 7.3 / 7.5; else 0). The console's
          is 8.8, the only one the NVN2 path accepts (was 0).
     0x87: 1 and 0x99: 2 (constants of device initialize; were 0).
     0x9A: whether one device sub-object exists (kernel / runtime). Not determined; 0 kept.
     0x9F: 17 (constant; was 20).
     0xB1 and every id above it: 0 (the driver's tables end at 0xB0; was 32768 for 0xB1, and a die() above 0xBF).
   The game's own calls (static: its call sites of the proc) ask for 0x03 0x04 0x06 0x0A-0x0E 0x18 0x19 0x1A 0x35 0x38
   0x39 0x3A 0x3D 0x85 0x92 0x95; of those only 0x3D changes, and 0x18 with the knob. Run 20261205_155755Z asked all 19
   and 11 more from callers the static pass did not reach: 0x00 0x01 0x0F-0x16 0x4E (0x13-0x16 every frame on the render
   threads); none of the 11 changes.

   HOS_NVN_SM_COUNT=<1..128> answers 0x17 / 0x18 for that many SMs (12 = the console, 4 = the emulator). Unset keeps the
   old answers 2 / 256 (Switch 1's two SMs x 128): a larger factor makes the game allocate more shader scratch memory, a
   change of memory use no run has shown yet, so it stays off by default. */
#pragma once
#include <stdlib.h>

enum { NVN_DEVINFO_COUNT = 0xC0, NVN_DEVINFO_WARPS_PER_SM = 48, NVN_DEVINFO_SM_MAX = 128 };

static const int nvn_devinfo_table[NVN_DEVINFO_COUNT] = {
    [0x00] = 231, [0x01] = 30, [0x02] = 14, [0x03] = 65536, [0x04] = 256, [0x05] = 8, [0x06] = 32, [0x07] = 4,
    [0x08] = 16, [0x09] = 32, [0x0A] = 16, [0x0B] = 4, [0x0C] = 4, [0x0D] = 4, [0x0E] = 32, [0x0F] = 32, [0x10] = 32,
    [0x11] = 256, [0x12] = 256, [0x13] = 4, [0x14] = 8, [0x15] = 512, [0x16] = 256, [0x17] = 2, [0x18] = 256,
    [0x19] = 4096, [0x1A] = 16384, [0x1B] = 16, [0x1C] = 1024, [0x1D] = 1024, [0x1E] = 64, [0x1F] = 1024,
    [0x20] = 2147483647, [0x21] = 65535, [0x22] = 65535, [0x23] = 8, [0x24] = 1048576, [0x25] = 4096, [0x26] = 16,
    [0x27] = 4096, [0x28] = 1, [0x29] = 1, [0x2A] = 1, [0x2B] = 262144, [0x2C] = 16, [0x2D] = 2048, [0x2E] = 201,
    [0x2F] = 201, [0x30] = 17, [0x31] = 0, [0x32] = 1, [0x33] = 8, [0x34] = 8, [0x35] = 4, [0x36] = 32, [0x37] = 96,
    [0x38] = 32, [0x39] = 128, [0x3A] = 65536, [0x3B] = 1, [0x3C] = 4, [0x3D] = 32768, [0x3E] = 268435456,
    [0x3F] = 16384, [0x40] = 32768, [0x41] = 32768, [0x42] = 1, [0x43] = 1, [0x44] = 1, [0x45] = 1, [0x46] = 5,
    [0x47] = 1, [0x48] = 1, [0x49] = 1, [0x4A] = 1, [0x4B] = 1, [0x4C] = 1, [0x4D] = 16, [0x4E] = 2048, [0x4F] = 32,
    [0x50] = 4096, [0x51] = 65536, [0x52] = 65536, [0x53] = 256, [0x54] = 16384, [0x55] = 262144, [0x56] = 4096,
    [0x57] = 1, [0x58] = 4, [0x59] = 2, [0x5A] = 0, [0x5B] = 4096, [0x5C] = 16384, [0x5D] = 4096, [0x5E] = 128,
    [0x5F] = 32, [0x60] = 65535, [0x61] = 1, [0x62] = 32, [0x63] = 256, [0x64] = 16, [0x65] = 65535, [0x66] = 65535,
    [0x67] = 256, [0x68] = 1, [0x69] = 16, [0x6A] = 16, [0x6B] = 16, [0x6C] = 1, [0x6D] = 1, [0x6E] = 1, [0x6F] = 256,
    [0x70] = 0, [0x71] = 16, [0x72] = 8, [0x73] = 16, [0x74] = 32, [0x75] = 31, [0x76] = 536870912, [0x77] = 16777216,
    [0x78] = 16777216, [0x79] = 1073741824, [0x7A] = 32, [0x7B] = 1, [0x7C] = 64, [0x7D] = 8, [0x7E] = 1,
    [0x7F] = 2147483647, [0x80] = 32, [0x81] = 32, [0x82] = 4194303, [0x83] = 512, [0x84] = 256, [0x85] = 32,
    [0x86] = 16383, [0x87] = 1, [0x88] = 8, [0x89] = 0, [0x8A] = 0, [0x8B] = 4, [0x8C] = 256, [0x8D] = 16, [0x8E] = 0,
    [0x8F] = 1, [0x90] = 31, [0x91] = 0, [0x92] = 64, [0x93] = 1, [0x94] = 58368, [0x95] = 24576, [0x96] = 0,
    [0x97] = 256, [0x98] = 262144, [0x99] = 2, [0x9A] = 0, [0x9B] = 0, [0x9C] = 201, [0x9D] = 14, [0x9E] = 201,
    [0x9F] = 17, [0xA0] = 163840, [0xA1] = 8, [0xA2] = 4, [0xA3] = 256, [0xA4] = 256, [0xA5] = 4, [0xA6] = 65536,
    [0xA7] = 201, [0xA8] = 5, [0xA9] = 1, [0xAA] = 0, [0xAB] = 63, [0xAC] = 1, [0xAD] = 0, [0xAE] = 1, [0xAF] = 0,
    [0xB0] = 4096,
    /* 0xB1..0xBF: 0, as every id past the driver's tables */
};

/* HOS_NVN_SM_COUNT's value from its text: 0 (keep the table) unless 1..128 */
static inline int nvn_devinfo_sm_text(const char *v) {
    if (!v || !*v) return 0;
    const int n = atoi(v);
    return n >= 1 && n <= NVN_DEVINFO_SM_MAX ? n : 0;
}

/* the answer for an id, with sm_count SMs (0 = the table's 0x17 / 0x18) */
static inline int nvn_devinfo_value(unsigned id, int sm_count) {
    if (sm_count > 0 && id == 0x17) return sm_count;
    if (sm_count > 0 && id == 0x18) return sm_count * NVN_DEVINFO_WARPS_PER_SM;
    return id < NVN_DEVINFO_COUNT ? nvn_devinfo_table[id] : 0;
}

/* nvnDeviceGetInteger's answer, the knob read once */
static inline int nvn_devinfo_get(unsigned id) {
    static int sm = -1;
    if (sm < 0) sm = nvn_devinfo_sm_text(getenv("HOS_NVN_SM_COUNT"));
    return nvn_devinfo_value(id, sm);
}

/* HOS_NVN_DEVINFO_LOG=1: which calls nvnDeviceGetInteger logs. The game asks some ids hundreds of thousands of times
   (run 20261205_155755Z: 0x13-0x16 about 1.66M calls, a 1.68M-line game.log), so each id is logged once, at its first
   call, with its answer (an id's answer does not change during a run), and at most NVN_DEVINFO_LOG_CAP lines in all.
   Ids from 0x100 up share one place: only the first of them is logged. Safe with several threads calling at once; the
   common case (an id already logged) is one relaxed byte load. */
enum { NVN_DEVINFO_LOG_CAP = 64, NVN_DEVINFO_LOG_IDS = 0x101 };
typedef struct { unsigned char seen[NVN_DEVINFO_LOG_IDS]; unsigned lines; } NvnDevinfoLog;

/* 1 = log this call, 2 = log it as the last line (the cap is reached), 0 = do not log it */
static inline int nvn_devinfo_log_pick(NvnDevinfoLog *s, unsigned id) {
    const unsigned slot = id < NVN_DEVINFO_LOG_IDS - 1 ? id : NVN_DEVINFO_LOG_IDS - 1;
    if (__atomic_load_n(&s->seen[slot], __ATOMIC_RELAXED) || __atomic_exchange_n(&s->seen[slot], 1, __ATOMIC_RELAXED))
        return 0;
    const unsigned n = __atomic_add_fetch(&s->lines, 1, __ATOMIC_RELAXED);
    return n < NVN_DEVINFO_LOG_CAP ? 1 : n == NVN_DEVINFO_LOG_CAP ? 2 : 0;
}
