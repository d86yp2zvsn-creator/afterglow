/* host/hos_patches.c's HOS_DLSS_OFF hook without the game (tests/win/dlss_off.py runs it with the knob set or not). Maps the
   lift's guest image read-only, as the game sees it, or one page with a given word at the site (another game version), then
   runs the AT splice twice the way the lift does: the hook first, and the store `strb w11, [sp, #0x248]` only when it does not
   answer 1. Prints the hook's answer and the block byte after each run.
   dlss_off_test image <image.bin> <image base>  |  dlss_off_test word <hex> */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include "hos.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int hos_dlss_off_at(Ctx *A64_NOESC c);
#define SITE 0x81c122acull

void hos_log(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    printf("log: ");
    vprintf(fmt, ap);
    printf("\n");
    va_end(ap);
}

static int map_image(const char *path, uint64_t base) {
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    _fseeki64(f, 0, SEEK_END);
    size_t size = (size_t)_ftelli64(f);
    _fseeki64(f, 0, SEEK_SET);
    uint8_t *want = (uint8_t *)A64_PTR(base);
    uint8_t *at = VirtualAlloc(want, size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    size_t got = at == want ? fread(at, 1, size, f) : 0;
    fclose(f);
    DWORD old;
    return got == size && SITE >= base && SITE + 4 <= base + size && VirtualProtect(at, size, PAGE_READONLY, &old);
}

static int map_word(uint32_t word) {
    uint8_t *want = (uint8_t *)A64_PTR(SITE & ~0xffffull);   /* (a reservation starts on 64 KB) */
    uint8_t *at = VirtualAlloc(want, 0x10000, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (at != want) return 0;
    memcpy(at + (SITE & 0xffff), &word, 4);
    return 1;
}

int main(int argc, char **argv) {
    int ok = argc == 4 && !strcmp(argv[1], "image") ? map_image(argv[2], strtoull(argv[3], NULL, 0))
           : argc == 3 && !strcmp(argv[1], "word") ? map_word((uint32_t)strtoul(argv[2], NULL, 16)) : -1;
    if (ok <= 0) {
        fprintf(stderr, ok < 0 ? "usage: dlss_off_test image <image.bin> <base> | word <hex>\n" : "mapping failed\n");
        return 2;
    }
    printf("site word %08x\n", G32(SITE));
    for (int run = 1; run <= 2; run++) {
        static Ctx c;
        uint8_t block[0x404];
        memset(block, 0, sizeof block);   /* (f_81c11d30's memset of the block) */
        c.x[11] = 1;                      /* mov w11, #1 */
        const int hk = hos_dlss_off_at(&c);
        if (hk != 1) block[0x248] = (uint8_t)c.x[11];
        printf("run %d: hook %d, block +0x248 = %u\n", run, hk, block[0x248]);
    }
    return 0;
}
