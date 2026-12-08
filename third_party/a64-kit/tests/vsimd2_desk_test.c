#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "vsimd2_helpers.h"

static int fails;
static void expect(const char *what, int ok) {
    if (!ok) { printf("FAIL %s\n", what); fails++; }
}

static void ref_tbl(const uint8_t *t, const uint8_t *x, uint8_t *r, int len, int tbx) {
    for (int i = 0; i < 16; i++) {
        const unsigned k = x[i];
        if (k < (unsigned)(16 * len)) r[i] = t[k];
        else if (!tbx) r[i] = 0;
    }
}
static void ref_ext(const uint8_t *a, const uint8_t *b, uint8_t *r, int imm) {
    for (int i = 0; i < 16; i++) { const int k = i + imm; r[i] = k < 16 ? a[k] : b[k - 16]; }
}
static void ref_perm(const uint8_t *a, const uint8_t *b, uint8_t *r, int width, int op) {
    const int by = width / 8, n = 16 / by, half = n / 2, high = op & 1;
    for (int e = 0; e < n; e++) {
        int src, s;
        if (op < 2) { src = e & 1; s = (e >> 1) + high * half; }
        else if (op < 4) { src = e >= half; s = 2 * (e % half) + high; }
        else { src = e & 1; s = 2 * (e >> 1) + high; }
        memcpy(r + e * by, (src ? b : a) + s * by, by);
    }
}
static uint64_t get(const uint8_t *p, int width) {
    uint64_t v = 0; memcpy(&v, p, width / 8); return v;
}
static void ref_cmp(const uint8_t *a, const uint8_t *b, uint8_t *r, int width, int op) {
    const int by = width / 8, n = 16 / by;
    for (int i = 0; i < n; i++) {
        const uint64_t x = get(a + i * by, width), y = get(b + i * by, width);
        int t;
        if (width == 8) {
            const int8_t sx = (int8_t)x, sy = (int8_t)y;
            if (op == 0) t = sx >= sy; else if (op == 1) t = sx > sy;
            else if (op == 2) t = x == y; else if (op == 3) t = x > y; else t = x >= y;
        } else if (width == 16) {
            const int16_t sx = (int16_t)x, sy = (int16_t)y;
            if (op == 0) t = sx >= sy; else if (op == 1) t = sx > sy;
            else if (op == 2) t = x == y; else if (op == 3) t = x > y; else t = x >= y;
        } else if (width == 32) {
            const int32_t sx = (int32_t)x, sy = (int32_t)y;
            if (op == 0) t = sx >= sy; else if (op == 1) t = sx > sy;
            else if (op == 2) t = x == y; else if (op == 3) t = x > y; else t = x >= y;
        } else {
            if (op == 0) t = (int64_t)x >= (int64_t)y; else if (op == 1) t = (int64_t)x > (int64_t)y;
            else if (op == 2) t = x == y; else if (op == 3) t = x > y; else t = x >= y;
        }
        memset(r + i * by, t ? 0xFF : 0, by);
    }
}
static void ref_bitsel(const uint8_t *d, const uint8_t *a, const uint8_t *m, uint8_t *r, int op) {
    for (int i = 0; i < 16; i++)
        r[i] = op == 0 ? (d[i] & ~m[i]) | (a[i] & m[i]) :
               op == 1 ? (d[i] & m[i]) | (a[i] & ~m[i]) : (d[i] & a[i]) | (~d[i] & m[i]);
}
static uint32_t rnd(uint32_t *s) { *s = *s * 1664525u + 1013904223u; return *s; }

static void test_tbl(void) {
    Ctx c; memset(&c, 0, sizeof c);
    uint8_t tab[64], x[16], d[16], want[16];
    for (int i = 0; i < 64; i++) tab[i] = (uint8_t)(i * 3 + 1);
    for (int i = 0; i < 16; i++) x[i] = (uint8_t)(i < 8 ? i : 0xFF);
    x[0] = 0; x[1] = 15; x[2] = 16; x[3] = 31; x[4] = 32; x[5] = 47; x[6] = 48; x[7] = 63;
    x[8] = 64; x[9] = 127; x[10] = 128; x[11] = 255;
    for (int len = 1; len <= 4; len++) {
        for (int i = 0; i < 16; i++) c.vreg[1 + i / 2][i % 2] = 0;
        for (int i = 0; i < 16 * len && i < 64; i++) ((uint8_t *)c.vreg[1])[i] = tab[i];
        for (int tbx = 0; tbx <= 1; tbx++) {
            memset(d, 0x5A, 16); memcpy(c.vreg[0], d, 16); memcpy(c.vreg[8], x, 16);
            a64_vsimd2_tbl(&c, c.vreg[0], c.vreg[1], c.vreg[8], len, tbx);
            memcpy(d, c.vreg[0], 16); memcpy(want, c.vreg[0], 16);
            ref_tbl(tab, x, want, len, tbx);
            if (memcmp(d, want, 16) != 0) {
                printf("tbl len %d tbx %d:", len, tbx);
                for (int i = 0; i < 16; i++) printf(" %02x/%02x", d[i], want[i]);
                printf("\n");
            }
            expect("tbl/tbx", memcmp(d, want, 16) == 0);
        }
    }
}
static void test_ext(void) {
    Ctx c; memset(&c, 0, sizeof c);
    uint8_t a[16], b[16], d[16], want[16], r[16];
    for (int i = 0; i < 16; i++) a[i] = (uint8_t)(i + 1), b[i] = (uint8_t)(0x80 + i);
    for (int imm = 0; imm < 16; imm++) {
        memcpy(c.vreg[1], a, 16); memcpy(c.vreg[2], b, 16);
        a64_vsimd2_ext(&c, c.vreg[0], c.vreg[1], c.vreg[2], imm);
        ref_ext(a, b, want, imm);
        expect("ext", memcmp(c.vreg[0], want, 16) == 0);
    }
    for (int imm = 0; imm < 8; imm++) {
        memcpy(c.vreg[1], a, 16); memcpy(c.vreg[2], b, 16);
        a64_vsimd2_ext8(&c, c.vreg[0], c.vreg[1], c.vreg[2], imm);
        for (int i = 0; i < 8; i++) { const int k = i + imm; r[i] = k < 8 ? a[k] : b[k - 8]; }
        memset(want, 0, 16); memcpy(want, r, 8);
        expect("ext8", memcmp(c.vreg[0], want, 16) == 0);
    }
}
static void test_perm(void) {
    Ctx c; memset(&c, 0, sizeof c);
    uint32_t s = 1;
    for (int i = 0; i < 16; i++) { ((uint8_t *)c.vreg[1])[i] = (uint8_t)rnd(&s); ((uint8_t *)c.vreg[2])[i] = (uint8_t)rnd(&s); }
    for (int width = 8; width <= 64; width *= 2)
        for (int op = 0; op < 6; op++) {
            uint8_t want[16];
            a64_vsimd2_permute(&c, c.vreg[0], c.vreg[1], c.vreg[2], width, op);
            ref_perm((const uint8_t *)c.vreg[1], (const uint8_t *)c.vreg[2], want, width, op);
            expect("zip/uzp/trn", memcmp(c.vreg[0], want, 16) == 0);
        }
}
static void test_cmp(void) {
    Ctx c; memset(&c, 0, sizeof c);
    uint32_t s = 7;
    for (int i = 0; i < 16; i++) { ((uint8_t *)c.vreg[1])[i] = (uint8_t)rnd(&s); ((uint8_t *)c.vreg[2])[i] = (uint8_t)rnd(&s); }
    for (int width = 8; width <= 64; width *= 2)
        for (int op = 0; op < 5; op++) {
            uint8_t want[16];
            a64_vsimd2_cmp(&c, c.vreg[0], c.vreg[1], c.vreg[2], width, op);
            ref_cmp((const uint8_t *)c.vreg[1], (const uint8_t *)c.vreg[2], want, width, op);
            expect("cmp", memcmp(c.vreg[0], want, 16) == 0);
        }
}
static void test_bitsel(void) {
    Ctx c; memset(&c, 0, sizeof c);
    uint32_t s = 9;
    for (int i = 0; i < 16; i++) {
        ((uint8_t *)c.vreg[0])[i] = (uint8_t)rnd(&s);
        ((uint8_t *)c.vreg[1])[i] = (uint8_t)rnd(&s);
        ((uint8_t *)c.vreg[2])[i] = (uint8_t)rnd(&s);
    }
    for (int op = 0; op < 3; op++) {
        uint8_t want[16];
        ref_bitsel((const uint8_t *)c.vreg[0], (const uint8_t *)c.vreg[1], (const uint8_t *)c.vreg[2], want, op);
        a64_vsimd2_bitsel(&c, c.vreg[0], c.vreg[1], c.vreg[2], op);
        expect("bit/bif/bsl", memcmp(c.vreg[0], want, 16) == 0);
        for (int i = 0; i < 16; i++) ((uint8_t *)c.vreg[0])[i] = (uint8_t)rnd(&s);
    }
}
static void test_alias(void) {
    Ctx c; memset(&c, 0, sizeof c);
    uint8_t a[16], b[16], want[16];
    for (int i = 0; i < 16; i++) a[i] = (uint8_t)(i * 7 + 3), b[i] = (uint8_t)(i * 5 + 9);
    for (int imm = 0; imm < 16; imm++) {
        memcpy(c.vreg[1], a, 16); memcpy(c.vreg[2], b, 16);
        ref_ext(a, a, want, imm); a64_vsimd2_ext(&c, c.vreg[1], c.vreg[1], c.vreg[1], imm);
        expect("ext alias", memcmp(c.vreg[1], want, 16) == 0);
        memcpy(c.vreg[1], a, 16); memcpy(c.vreg[2], b, 16);
        ref_ext(a, b, want, imm); a64_vsimd2_ext(&c, c.vreg[2], c.vreg[1], c.vreg[2], imm);
        expect("ext cross alias", memcmp(c.vreg[2], want, 16) == 0);
        memcpy(c.vreg[1], a, 16); memcpy(c.vreg[2], b, 16);
        ref_ext(a, a, want, imm); a64_vsimd2_ext(&c, c.vreg[0], c.vreg[1], c.vreg[1], imm);
        expect("ext same sources", memcmp(c.vreg[0], want, 16) == 0);
        memcpy(c.vreg[1], a, 16); memcpy(c.vreg[2], b, 16);
        ref_ext(a, b, want, imm); a64_vsimd2_ext(&c, c.vreg[1], c.vreg[1], c.vreg[2], imm);
        expect("ext d=a", memcmp(c.vreg[1], want, 16) == 0);
    }
    for (int op = 0; op < 3; op++) {
        memcpy(c.vreg[1], a, 16); memcpy(c.vreg[2], b, 16);
        ref_bitsel(a, a, a, want, op); a64_vsimd2_bitsel(&c, c.vreg[1], c.vreg[1], c.vreg[1], op);
        expect("bitsel alias", memcmp(c.vreg[1], want, 16) == 0);
        memcpy(c.vreg[1], a, 16); memcpy(c.vreg[2], b, 16);
        ref_bitsel(a, b, a, want, op); a64_vsimd2_bitsel(&c, c.vreg[1], c.vreg[2], c.vreg[1], op);
        expect("bitsel d=m", memcmp(c.vreg[1], want, 16) == 0);
    }
    for (int width = 8; width <= 64; width *= 2)
        for (int op = 0; op < 6; op++) {
            memcpy(c.vreg[1], a, 16); memcpy(c.vreg[2], b, 16);
            ref_perm(a, a, want, width, op); a64_vsimd2_permute(&c, c.vreg[1], c.vreg[1], c.vreg[1], width, op);
            expect("perm alias", memcmp(c.vreg[1], want, 16) == 0);
        }
    for (int width = 8; width <= 64; width *= 2)
        for (int op = 0; op < 5; op++) {
            memcpy(c.vreg[1], a, 16); memcpy(c.vreg[2], b, 16);
            ref_cmp(a, b, want, width, op); a64_vsimd2_cmp(&c, c.vreg[2], c.vreg[1], c.vreg[2], width, op);
            expect("cmp alias", memcmp(c.vreg[2], want, 16) == 0);
        }
}
static uint32_t fbits(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }
static void test_cvt(void) {
    Ctx c; memset(&c, 0, sizeof c); uint64_t dummy = 0;
    const int32_t sv[4] = {0, 1, -1, 2147483647};
    const uint32_t uv[4] = {0, 1, 0x80000000u, 0xFFFFFFFFu};
    const uint32_t fv[4] = {fbits(1.9f), fbits(-1.9f), fbits(0.0f / 0.0f), fbits(3e9f)};
    const uint32_t fzu[4] = {fbits(-3.0f), fbits(4.0e9f), fbits(0.0f / 0.0f), fbits(1.0f)};
    for (int lanes = 2; lanes <= 4; lanes += 2) {
        uint32_t want[4] = {0, 0, 0, 0};
        memcpy(c.vreg[1], sv, 16); a64_vsimd2_cvt(&c, c.vreg[0], c.vreg[1], lanes, 0);
        for (int i = 0; i < lanes; i++) want[i] = (uint32_t)recomp_fixed_to_fp((uint32_t)sv[i], 32, 32, 0, 1, 0, 0);
        if (memcmp(c.vreg[0], want, 16) != 0) {
            printf("scvtf lanes %d:", lanes);
            for (int i = 0; i < 4; i++) printf(" %08x/%08x", ((uint32_t *)c.vreg[0])[i], want[i]);
            printf("\n");
        }
        expect("scvtf", memcmp(c.vreg[0], want, 16) == 0);
        want[0] = want[1] = want[2] = want[3] = 0;
        memcpy(c.vreg[1], uv, 16); a64_vsimd2_cvt(&c, c.vreg[0], c.vreg[1], lanes, 1);
        for (int i = 0; i < lanes; i++) want[i] = (uint32_t)recomp_fixed_to_fp(uv[i], 32, 32, 0, 0, 0, 0);
        expect("ucvtf", memcmp(c.vreg[0], want, 16) == 0);
        want[0] = want[1] = want[2] = want[3] = 0;
        memcpy(c.vreg[1], fv, 16); a64_vsimd2_cvt(&c, c.vreg[0], c.vreg[1], lanes, 2);
        for (int i = 0; i < lanes; i++) want[i] = (uint32_t)recomp_fp_to_int(fv[i], 32, 32, 1, 3, 0, &dummy);
        expect("fcvtzs nan/sat", memcmp(c.vreg[0], want, 16) == 0);
        want[0] = want[1] = want[2] = want[3] = 0; c.fpsr = 0;
        memcpy(c.vreg[1], fzu, 16); a64_vsimd2_cvt(&c, c.vreg[0], c.vreg[1], lanes, 3);
        for (int i = 0; i < lanes; i++) want[i] = (uint32_t)recomp_fp_to_int(fzu[i], 32, 32, 0, 3, 0, &dummy);
        expect("fcvtzu", memcmp(c.vreg[0], want, 16) == 0);
        expect("fcvtzu IOC", (c.fpsr & 1) != 0);
    }
    c.fpcr = 0x00400000;
    for (int lanes = 2; lanes <= 4; lanes += 2) {
        uint32_t want[4] = {0, 0, 0, 0};
        memcpy(c.vreg[1], sv, 16); a64_vsimd2_cvt(&c, c.vreg[0], c.vreg[1], lanes, 0);
        for (int i = 0; i < lanes; i++) want[i] = (uint32_t)recomp_fixed_to_fp((uint32_t)sv[i], 32, 32, 0, 1, c.fpcr, 0);
        expect("scvtf fpcr fallback", memcmp(c.vreg[0], want, 16) == 0);
    }
}
int main(void) {
    test_tbl(); test_ext(); test_perm(); test_cmp(); test_bitsel(); test_alias(); test_cvt();
    printf(fails ? "%d FAILED\n" : "ALL PASSED\n", fails);
    return fails != 0;
}
