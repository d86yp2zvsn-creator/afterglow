/* AG_LIFT_DIRTYSUM: host/rx_backend.c collect_in against a reference, with A64_MARK as lifter/rtgen.py writes it.
   Built and run by tests/test_dirtysum.py, which writes dirtysum_mark.h and dirtysum_collect.h (with and without
   -DA64_DIRTY_SUM). Random stores of 1..16 bytes (some across a page or a group edge), random range sets (adjacent
   ranges, ranges starting / ending inside a group), rounds without clearing in between: each round must return
   exactly the marked pages inside the ranges, once. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define A64_DIRTY_PAGES (1ull << 16)
static uint8_t a64_dirty[A64_DIRTY_PAGES];
static uint8_t a64_dirty_sum[A64_DIRTY_PAGES >> 6];
static uint8_t ref[A64_DIRTY_PAGES];
static uint64_t hos_guest_size(void) { return A64_DIRTY_PAGES << 12; }
#include "dirtysum_mark.h"
#include "dirtysum_collect.h"

static uint64_t rnd_s = 0x9E3779B97F4A7C15ull;
static uint64_t rnd(void) {
    rnd_s ^= rnd_s << 13;
    rnd_s ^= rnd_s >> 7;
    rnd_s ^= rnd_s << 17;
    return rnd_s;
}

static void store(uint64_t a, uint64_t n) {
    A64_MARK(a, n);
    ref[a >> 12] = ref[(a + n - 1) >> 12] = 1;
}

int main(void) {
    static uint8_t seen[A64_DIRTY_PAGES];
    unsigned bad = 0, got = 0;
    for (int round = 0; round < 20000; round++) {
        const int stores = (int)(rnd() % 200);
        for (int i = 0; i < stores; i++) {
            uint64_t a, n = 1 + rnd() % 16;
            switch (rnd() % 4) {
            case 0: a = ((rnd() % (A64_DIRTY_PAGES - 2)) + 1) * 4096 - 1 - rnd() % 8; break;                /* (a page edge) */
            case 1: a = ((rnd() % ((A64_DIRTY_PAGES >> 6) - 1)) + 1) * (4096 * 64) - 1 - rnd() % 8; break;   /* (a group's) */
            default: a = rnd() % ((A64_DIRTY_PAGES << 12) - 32);
            }
            store(a, n);
        }
        uint64_t ranges[16][2], at = (rnd() % 1024) * 4096;
        const int nr = 1 + (int)(rnd() % 16);
        int k = 0;
        for (; k < nr && at < (A64_DIRTY_PAGES << 12); k++) {
            const uint64_t len = (1 + rnd() % 3000) * 4096;
            ranges[k][0] = at;
            ranges[k][1] = at + len < (A64_DIRTY_PAGES << 12) ? at + len : (A64_DIRTY_PAGES << 12);
            at = ranges[k][1] + (rnd() % 3 == 0 ? 0 : (1 + rnd() % 200) * 4096);
        }
        for (int i = 0; i < k; i++) {   /* (in any order) */
            const int j = (int)(rnd() % (uint64_t)k);
            uint64_t t[2] = {ranges[i][0], ranges[i][1]};
            memcpy(ranges[i], ranges[j], sizeof t);
            memcpy(ranges[j], t, sizeof t);
        }
        uint32_t *pages;
        const int64_t n = collect_in((const uint64_t (*)[2])ranges, k, &pages);
        memset(seen, 0, sizeof seen);
        for (int64_t i = 0; i < n; i++)
            if (seen[pages[i]]++ || !ref[pages[i]]) {
                if (bad < 12) printf("extra or twice: page %u\n", pages[i]);
                bad++;
            }
        for (int r = 0; r < k; r++)
            for (uint64_t p = ranges[r][0] >> 12; p < (ranges[r][1] + 4095) >> 12; p++) {
                if (ref[p] && !seen[p]) {
                    if (bad < 12) printf("missed: page %llu, range %d of %d\n", (unsigned long long)p, r, k);
                    bad++;
                }
                ref[p] = 0;
            }
        free(pages);
        got += (unsigned)n;
    }
    printf("pages returned %u, wrong %u\n", got, bad);
    if (!bad) printf("all ok\n");
    return bad != 0;
}
