#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "vsimd3_helpers.h"

static int fails;
static void expect(const char *what, int ok) { if (!ok) { printf("FAIL %s\n", what); fails++; } }
static uint32_t rnd(uint32_t *s) { *s = *s * 1664525u + 1013904223u; return *s; }

static uint64_t get(const uint8_t *p, int width) { uint64_t v = 0; memcpy(&v, p, width / 8); return v; }
static void put(uint8_t *p, int width, uint64_t v) { memcpy(p, &v, width / 8); }

static void test_bit(void) {
    Ctx c; memset(&c, 0, sizeof c);
    uint32_t s = 3;
    for (int i = 0; i < 16; i++) { ((uint8_t *)c.vreg[1])[i] = (uint8_t)rnd(&s); ((uint8_t *)c.vreg[2])[i] = (uint8_t)rnd(&s); }
    uint8_t aa[16], bb[16];
    memcpy(aa, c.vreg[1], 16); memcpy(bb, c.vreg[2], 16);
    for (int op = 0; op < 5; op++) {
        uint8_t want[16];
        memcpy(c.vreg[1], aa, 16); memcpy(c.vreg[2], bb, 16);
        a64_vsimd3_bit(&c, c.vreg[0], c.vreg[1], c.vreg[2], op);
        for (int i = 0; i < 16; i++) {
            const uint8_t a = aa[i], b = bb[i];
            want[i] = op == 0 ? a & b : op == 1 ? a | b : op == 2 ? a ^ b : op == 3 ? a & ~b : a | ~b;
        }
        expect("bitwise", memcmp(c.vreg[0], want, 16) == 0);
        memcpy(c.vreg[1], aa, 16); memcpy(c.vreg[2], bb, 16);
        a64_vsimd3_bit(&c, c.vreg[1], c.vreg[1], c.vreg[2], op);
        expect("bitwise alias", memcmp(c.vreg[1], want, 16) == 0);
        memcpy(c.vreg[1], aa, 16); memcpy(c.vreg[2], bb, 16);
        a64_vsimd3_bit(&c, c.vreg[2], c.vreg[1], c.vreg[2], op);
        expect("bitwise d=b", memcmp(c.vreg[2], want, 16) == 0);
    }
    a64_vsimd3_not(&c, c.vreg[0], c.vreg[1]);
    for (int i = 0; i < 16; i++) expect("not", ((uint8_t *)c.vreg[0])[i] == (uint8_t)~((uint8_t *)c.vreg[1])[i]);
}
static void test_fabs(void) {
    Ctx c; memset(&c, 0, sizeof c);
    uint32_t s = 5;
    for (int i = 0; i < 16; i++) ((uint8_t *)c.vreg[1])[i] = (uint8_t)rnd(&s);
    for (int lanes = 2; lanes <= 4; lanes += 2)
        for (int neg = 0; neg <= 1; neg++) {
            uint32_t want[4] = {0, 0, 0, 0};
            a64_vsimd3_fabs(&c, c.vreg[0], c.vreg[1], lanes, neg);
            for (int i = 0; i < lanes; i++) {
                const uint32_t a = ((uint32_t *)c.vreg[1])[i];
                want[i] = neg ? a ^ 0x80000000u : a & ~0x80000000u;
            }
            expect("fabs/fneg", memcmp(c.vreg[0], want, 16) == 0);
            a64_vsimd3_fabs(&c, c.vreg[1], c.vreg[1], lanes, neg);
            expect("fabs alias", memcmp(c.vreg[1], want, 16) == 0);
        }
}
static void test_iabs(void) {
    Ctx c; memset(&c, 0, sizeof c);
    uint32_t s = 7;
    for (int width = 8; width <= 32; width *= 2)
        for (int neg = 0; neg <= 1; neg++) {
            const int by = width / 8, n = 16 / by;
            uint8_t want[16];
            for (int i = 0; i < n; i++) {
                uint64_t v = ((uint64_t)rnd(&s) << 32) | rnd(&s);
                if (i == 0) v = width == 8 ? 0x80 : width == 16 ? 0x8000 : 0x80000000u;
                put((uint8_t *)c.vreg[1] + i * by, width, v);
                const uint64_t mask = width == 64 ? ~0ull : ((1ull << width) - 1), sign = 1ull << (width - 1);
                const uint64_t x = v & mask;
                const uint64_t r = neg ? (0 - x) & mask : ((x & sign) ? (0 - x) & mask : x);
                put(want + i * by, width, r);
            }
            a64_vsimd3_iabs(&c, c.vreg[0], c.vreg[1], width, neg);
            expect("abs/neg", memcmp(c.vreg[0], want, 16) == 0);
        }
}
static void test_iminmax(void) {
    Ctx c; memset(&c, 0, sizeof c);
    uint32_t s = 11;
    for (int width = 8; width <= 32; width *= 2)
        for (int sgn = 0; sgn <= 1; sgn++)
            for (int max = 0; max <= 1; max++) {
                const int by = width / 8, n = 16 / by;
                uint8_t want[16];
                for (int i = 0; i < n; i++) {
                    const uint64_t x = ((uint64_t)rnd(&s) << 32) | rnd(&s), y = ((uint64_t)rnd(&s) << 32) | rnd(&s);
                    put((uint8_t *)c.vreg[1] + i * by, width, x);
                    put((uint8_t *)c.vreg[2] + i * by, width, y);
                    const uint64_t mask = width == 64 ? ~0ull : ((1ull << width) - 1);
                    const uint64_t xv = x & mask, yv = y & mask;
                    int take;
                    if (sgn && width == 8) { const int8_t a = (int8_t)xv, b = (int8_t)yv; take = max ? a > b : a < b; }
                    else if (sgn && width == 16) { const int16_t a = (int16_t)xv, b = (int16_t)yv; take = max ? a > b : a < b; }
                    else if (sgn) { const int32_t a = (int32_t)xv, b = (int32_t)yv; take = max ? a > b : a < b; }
                    else take = max ? xv > yv : xv < yv;
                    memcpy(want + i * by, take ? &x : &y, by);
                }
                a64_vsimd3_iminmax(&c, c.vreg[0], c.vreg[1], c.vreg[2], width, sgn, max);
                expect("min/max", memcmp(c.vreg[0], want, 16) == 0);
                memcpy(c.vreg[2], c.vreg[0], 16);
                a64_vsimd3_iminmax(&c, c.vreg[2], c.vreg[1], c.vreg[2], width, sgn, max);
                expect("min/max alias", memcmp(c.vreg[2], want, 16) == 0);
            }
}
int main(void) {
    test_bit(); test_fabs(); test_iabs(); test_iminmax();
    printf(fails ? "%d FAILED\n" : "ALL PASSED\n", fails);
    return fails != 0;
}
