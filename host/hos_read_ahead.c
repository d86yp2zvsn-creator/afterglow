/* HOS_READ_AHEAD_CHARS=N (default 0: off), a sum: 1 = MainThread's per-character jobs (phases 28, 31, 35, 43, 50, 67) fetch the data
   of all their characters into the cache when they start; 2 = f_80ed2720 does so for its list (GA DEV, static analysis).
   Nothing is computed ahead and nothing is written. Phases 31 and 67 are hooked here; the other four jobs have their hooks in
   hos_patches.c: one call of hos_read_ahead_chars(c) there (phases 28, 35, 43, 50) covers them. */
#include <stdlib.h>
#if defined(__x86_64__) || defined(_M_X64)
#include <xmmintrin.h>
#endif
#include "hos.h"

static int ra_on(int bit) {
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("HOS_READ_AHEAD_CHARS");
        on = e ? atoi(e) & 3 : 0;
        if (on) hos_log("read ahead: HOS_READ_AHEAD_CHARS=%d", on);
    }
    return on & bit;
}
/* (a fetch never faults: the address may be anything) */
#if defined(__x86_64__) || defined(_M_X64)
static inline void ahead(uint64_t a) { _mm_prefetch((const char *)A64_PTR(a), _MM_HINT_T0); }
#else
static inline void ahead(uint64_t a) { __builtin_prefetch((const void *)A64_PTR(a), 0, 3); }
#endif
/* May a word be read at a (and up to 0x4000 above it)? Inside the guest's window, from the image up: there a read cannot fail
   (hos_standins.c: reserved pages are committed on first touch). Every pointer followed below passes this first. */
static inline int ra_ptr(uint64_t a) { return a >= hos_image_base && a < HOS_SPACE_END - 0x4000 && !(a & 7); }

/* The character manager (x0 of the six jobs): three vectors of pointers at +0x3028, +0x3048, +0x3068 (begin, end). The first holds
   characters: [chr+0x20] is the argument of every job's call, [chr+0x2470] the block of its modules (f_81735b60 reads both for every
   one). Read here: only the vectors, and of the first vector's characters those two words and five of the block. The rest is fetched. */
enum { RA_MOST = 256 };
static void ra_chars(const Ctx *c) {
    static const uint16_t line[] = {0, 0x34, 0x62, 0x80, 0xd8, 0x1a2, 0x240, 0x290, 0x2b8, 0x1536, 0x2470};   /* the offsets sampled */
    const uint64_t man = c->x[0];
    if (!ra_ptr(man)) return;
    for (int v = 0; v < 3; v++) {
        const uint64_t b = G64(man + 0x3028 + 0x20 * v), e = G64(man + 0x3030 + 0x20 * v);
        if (!ra_ptr(b) || e <= b || e - b > 8 * RA_MOST) continue;
        const uint32_t n = (uint32_t)((e - b) >> 3);
        for (uint32_t i = 0; i < n; i++) {
            const uint64_t o = G64(b + 8ull * i);
            for (unsigned l = 0; l < (v == 1 ? 3 : sizeof line / sizeof *line); l++) ahead(o + line[l]);
        }
        if (v) continue;
        for (uint32_t i = 0; i < n; i++) {
            const uint64_t o = G64(b + 8ull * i);
            if (!ra_ptr(o)) continue;
            const uint64_t arg = G64(o + 0x20), own = G64(o + 0x18), m = G64(o + 0x2470);
            ahead(arg + 0x80), ahead(arg + 0xc0), ahead(own), ahead(own + 0x30);
            if (!ra_ptr(m)) continue;
            ahead(m), ahead(m + 0xc0), ahead(m + 0x100), ahead(m + 0x200), ahead(m + 0x8c0);
        }
        for (uint32_t i = 0; i < n; i++) {
            const uint64_t o = G64(b + 8ull * i), m = ra_ptr(o) ? G64(o + 0x2470) : 0;
            if (!ra_ptr(m)) continue;
            const uint64_t m0 = G64(m), m18 = G64(m + 0x18), m100 = G64(m + 0x100), m210 = G64(m + 0x210), m220 = G64(m + 0x220);
            ahead(m0 + 0x100), ahead(m0 + 0x14c0), ahead(m18 + 0x280), ahead(m100), ahead(m210 + 0x40), ahead(m220);
        }
    }
}
void hos_read_ahead_chars(Ctx *c) { if (ra_on(1)) ra_chars(c); }
ENTRY_HOOK(0x817e06e0) { hos_read_ahead_chars(c); return 0; }
ENTRY_HOOK(0x817e0c00) { hos_read_ahead_chars(c); return 0; }

/* f_80ed2720(x0, x1 = character): a list of up to 16 entries of 0x20 bytes at [x0+8], their count at +0x218; an entry of kind
   1..3 (+0x14) goes [entry+0x18] -> +0x2470 -> one of three modules (offsets in the table at 0x84c48580). Every word read here
   the function reads itself; this does it for all entries at once instead of one after the other. */
ENTRY_HOOK(0x80ed2720) {
    if (!ra_on(2)) return 0;
    if (!ra_ptr(ARG(0)) || !ra_ptr(ARG(1))) return 0;
    const uint64_t mine = G64(ARG(1) + 0x2470);
    if (!ra_ptr(mine) || !G64(mine + 0x210)) return 0;
    const uint64_t list = G64(ARG(0) + 8);
    uint64_t n = ra_ptr(list) ? G64(list + 0x218) : 0, mod[16];
    if (n > 16) n = 16;
    for (uint64_t i = 0; i < n; i++) {
        const uint64_t e = list + 0x20 * i, chr = G64(e + 0x18);
        mod[i] = (uint8_t)(G8(e + 0x14) - 1) <= 2 && ra_ptr(chr) ? chr + 0x2470 : 0;
        if (mod[i]) ahead(mod[i]);
    }
    for (uint64_t i = 0; i < n; i++) {
        if (!mod[i]) continue;
        const uint64_t m = G64(mod[i]);
        mod[i] = ra_ptr(m) ? m + 8 * G64(0x84c48580ull + 8 * (uint8_t)(G8(list + 0x20 * i + 0x14) - 1)) : 0;
        if (mod[i]) ahead(mod[i]);
    }
    for (uint64_t i = 0; i < n; i++) {
        if (mod[i] && ra_ptr(mod[i])) ahead(G64(mod[i])), ahead(G64(mod[i]) + 0x18);
    }
    return 0;
}
