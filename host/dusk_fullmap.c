/* (afterglow) HOS_DUSK_FULLMAP: The Duskbloods' two hidden full-map missions (SinglePlayMissionParam rows 8000 and 8020,
   the map with 8 players) listed in Battle Remembrance > Tutorials, by editing the BCAT regulation nn_bcat.c serves:
   Bot Match as the tester launcher makes it (both with 7 CPU players), or with keep_cpus 0 the emulator's
   EDEN_NX2_DUSK_FULLMAP form (duskbloods_full_map.cpp, the same 38 bytes: 8000's CPU slots emptied).

   The regulation (network test 1.0) is a 16-byte IV + AES-256-CBC(DCX(ZSTD)(BND4 of PARAM files)). The key is read
   from the loaded game (main's .rodata) when the file is opened, and is never stored, logged or kept: a key that does
   not decrypt the file leaves the regulation as it is. Every file keeps its size; only the mission rows change.

   The game decodes the regulation with bufferless ZSTD_decompressContinue into one 256 KiB buffer that it refills from
   its start on each read: blocks of at most 64 KiB and a window of 128 KiB (windowLog 17). Other frames decode to
   garbage params there, and the game crashed at the title screen. Built only with zstd (HOS_HAVE_ZSTD). */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "dusk_fullmap.h"

#ifdef HOS_HAVE_ZSTD
#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <zstd.h>

enum {
    SOLO = 8000, CPU = 8020, FULL_MAP = 10000000, TUTORIALS = 1000,
    F_TAB = 0x08, F_MAP = 0x10, F_SHOW_FLAG = 0x5c, F_PLAYERS = 0xd8, ROW_SIZE = 252,   /* SINGLE_PLAY_MISSION_PARAM_ST */
    DCX_HEAD = 0x4c, WINDOW_LOG = 17, BLOCK = 64 * 1024,
};

static uint32_t le32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
static uint64_t le64(const uint8_t *p) { return le32(p) | (uint64_t)le32(p + 4) << 32; }
static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }
static void put_le32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v, p[1] = (uint8_t)(v >> 8), p[2] = (uint8_t)(v >> 16), p[3] = (uint8_t)(v >> 24); }
static void put_be32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)(v >> 24), p[1] = (uint8_t)(v >> 16), p[2] = (uint8_t)(v >> 8), p[3] = (uint8_t)v; }

static int aes(const uint8_t key[32], const uint8_t iv[16], const uint8_t *in, uint8_t *out, size_t n, int encrypt) {
    EVP_CIPHER_CTX *ctx = EVP_CIPHER_CTX_new();
    int done = 0;
    const int ok = ctx && n % 16 == 0 && n <= 0x7fffffff && EVP_CipherInit_ex(ctx, EVP_aes_256_cbc(), NULL, key, iv, encrypt) == 1 &&
                   EVP_CIPHER_CTX_set_padding(ctx, 0) == 1 && EVP_CipherUpdate(ctx, out, &done, in, (int)n) == 1 && (size_t)done == n;
    EVP_CIPHER_CTX_free(ctx);
    return ok;
}

/* offset and size of a file in a BND4 with ids and UTF-16 names (format 0x74), by its name after the last separator */
static const char *bnd4_file(const uint8_t *d, size_t n, const char *want, size_t *off, size_t *size) {
    if (n < 0x40 || memcmp(d, "BND4", 4)) return "the regulation is not a BND4 bundle";
    const uint32_t count = le32(d + 0x0c);
    if (le64(d + 0x20) != 0x24 || d[0x31] != 0x74 || d[0x30] == 0) return "unexpected BND4 layout";
    for (uint32_t i = 0; i < count; i++) {
        const size_t e = 0x40 + (size_t)i * 0x24;
        if (e + 0x24 > n) return "BND4 entries out of range";
        const uint64_t sz = le64(d + e + 8), at = le32(d + e + 24);
        size_t name = le32(d + e + 32);
        char s[160];
        size_t k = 0, last = 0;
        for (; name + 1 < n && k + 1 < sizeof s; name += 2) {
            const unsigned c = d[name] | d[name + 1] << 8;
            if (!c) break;
            s[k++] = c == '\\' || c == '/' ? '/' : c < 0x80 ? (char)c : '?';
            if (c == '\\' || c == '/') last = k;
        }
        s[k] = 0;
        if (!strcmp(s + last, want)) {
            if (at + sz > n) return "BND4 entry out of range";
            *off = at, *size = (size_t)sz;
            return NULL;
        }
    }
    return "SinglePlayMissionParam not found";
}

static const char *edit_missions(uint8_t *bnd, size_t n, int keep_cpus) {
    size_t off, size;
    const char *err = bnd4_file(bnd, n, "SinglePlayMissionParam.param", &off, &size);
    if (err) return err;
    const uint8_t *p = bnd + off;
    static const char type[] = "SINGLE_PLAY_MISSION_PARAM_ST";
    int typed = 0;
    for (size_t i = 0; i + sizeof type - 1 <= size && !typed; i++) typed = !memcmp(p + i, type, sizeof type - 1);
    if (!typed || size < 0x40) return "SinglePlayMissionParam has an unexpected layout";
    const unsigned rows = p[0x0a] | p[0x0b] << 8;
    uint64_t lo = UINT64_MAX, lo2 = UINT64_MAX, at[2] = {0, 0};
    for (unsigned i = 0; i < rows; i++) {
        const size_t r = 0x40 + (size_t)i * 24;
        if (r + 16 > size) return "SinglePlayMissionParam rows out of range";
        const int32_t id = (int32_t)le32(p + r);
        const uint64_t data = le64(p + r + 8);
        if (data < lo) lo2 = lo, lo = data;
        else if (data < lo2 && data != lo) lo2 = data;
        if (id == SOLO) at[0] = data;
        if (id == CPU) at[1] = data;
    }
    if (lo2 == UINT64_MAX || lo2 - lo != ROW_SIZE || !at[0] || !at[1]) return "this regulation has no full-map missions (another game version?)";
    for (int m = 0; m < 2; m++) {
        if (at[m] + ROW_SIZE > size || (int32_t)le32(p + at[m] + F_MAP) != FULL_MAP) return "a full-map mission is not on the full map";
        put_le32(bnd + off + at[m] + F_TAB, TUTORIALS);
        put_le32(bnd + off + at[m] + F_SHOW_FLAG, (uint32_t)-1);
    }
    if (!keep_cpus)   /* (mission 8000 played alone: slot 0 is the player, the 7 CPU slots emptied) */
        for (int slot = 1; slot < 8; slot++) put_le32(bnd + off + at[0] + F_PLAYERS + slot * 4, (uint32_t)-1);
    return NULL;
}

static size_t zstd_blocks(const uint8_t *f, size_t n) {
    if (n < 6) return 0;
    const unsigned fhd = f[4], single = fhd >> 5 & 1;
    static const size_t dict[4] = {0, 1, 2, 4};
    const size_t sizes[4] = {single ? 1u : 0u, 2, 4, 8};
    size_t pos = 5 + (single ? 0 : 1) + dict[fhd & 3] + sizes[fhd >> 6], count = 0;
    while (pos + 3 <= n) {
        const uint32_t h = f[pos] | f[pos + 1] << 8 | f[pos + 2] << 16;
        count++;
        pos += 3 + ((h >> 1 & 3) == 1 ? 1 : h >> 3);
        if (h & 1) return count;
    }
    return 0;
}

/* the frame the game's decoder takes: 64 KiB flushes, windowLog 17, no content size, no checksum; checked by decoding */
static const char *compress_for_game(const uint8_t *raw, size_t n, uint8_t **out, size_t *outn) {
    ZSTD_CCtx *c = ZSTD_createCCtx();
    const size_t cap = ZSTD_compressBound(n) + 4096;
    uint8_t *o = (uint8_t *)malloc(cap);
    if (!c || !o) { ZSTD_freeCCtx(c), free(o); return "out of memory"; }
    ZSTD_CCtx_setParameter(c, ZSTD_c_compressionLevel, 19);
    ZSTD_CCtx_setParameter(c, ZSTD_c_windowLog, WINDOW_LOG);
    ZSTD_CCtx_setParameter(c, ZSTD_c_contentSizeFlag, 0);
    ZSTD_CCtx_setParameter(c, ZSTD_c_checksumFlag, 0);
    ZSTD_outBuffer ob = {o, cap, 0};
    int ok = 1;
    for (size_t at = 0; at < n && ok; at += BLOCK) {
        ZSTD_inBuffer ib = {raw + at, n - at < BLOCK ? n - at : BLOCK, 0};
        size_t left;
        do ok = !ZSTD_isError(left = ZSTD_compressStream2(c, &ob, &ib, ZSTD_e_flush)); while (ok && left);
    }
    ZSTD_inBuffer none = {NULL, 0, 0};
    size_t left;
    if (ok) do ok = !ZSTD_isError(left = ZSTD_compressStream2(c, &ob, &none, ZSTD_e_end)); while (ok && left);
    ZSTD_freeCCtx(c);
    const char *err = !ok ? "zstd compression failed" : NULL;
    if (!err && zstd_blocks(o, ob.pos) < (n + BLOCK - 1) / BLOCK + 1) err = "could not keep the zstd blocks at 64 KiB";
    if (!err) {   /* (window descriptor, byte 5: frames without a content size are never single-segment) */
        const uint64_t base = 1ull << (10 + (o[5] >> 3)), window = base + base / 8 * (o[5] & 7);
        if (o[4] >> 5 & 1 || window > 1ull << WINDOW_LOG) err = "zstd window too large for the game";
    }
    if (!err) {
        uint8_t *check = (uint8_t *)malloc(n ? n : 1);
        const size_t got = check ? ZSTD_decompress(check, n, o, ob.pos) : 0;
        if (!check || ZSTD_isError(got) || got != n || memcmp(check, raw, n)) err = "the rebuilt regulation does not decompress to the edited data";
        free(check);
    }
    if (err) { free(o); return err; }
    *out = o, *outn = ob.pos;
    return NULL;
}

/* (the key: 32 bytes; the result: malloc'd) */
static const char *build(const uint8_t key[32], const uint8_t *src, size_t n, int keep_cpus, uint8_t **out, size_t *outn) {
    if (n < 16 + DCX_HEAD || (n - 16) % 16) return "the regulation has an unexpected size";
    uint8_t *plain = (uint8_t *)malloc(n - 16), *raw = NULL, *body = NULL, *res = NULL;
    const char *err = NULL;
    size_t body_n = 0;
    if (!plain) return "out of memory";
    if (!aes(key, src, src + 16, plain, n - 16, 0)) err = "AES failed";
    else if (memcmp(plain, "DCX\0", 4) || memcmp(plain + 0x28, "ZSTD", 4)) err = "the key from the game does not decrypt it (another game version?)";
    const uint32_t raw_n = err ? 0 : be32(plain + 0x1c), packed = err ? 0 : be32(plain + 0x20);
    if (!err && (DCX_HEAD + (size_t)packed > n - 16 || raw_n > 64u << 20)) err = "DCX sizes out of range";
    if (!err && !(raw = (uint8_t *)malloc(raw_n ? raw_n : 1))) err = "out of memory";
    if (!err) {
        const size_t got = ZSTD_decompress(raw, raw_n, plain + DCX_HEAD, packed);
        if (ZSTD_isError(got) || got != raw_n) err = "could not decompress the regulation";
    }
    if (!err) err = edit_missions(raw, raw_n, keep_cpus);
    if (!err) err = compress_for_game(raw, raw_n, &body, &body_n);
    if (!err) {
        const size_t dcx_n = (DCX_HEAD + body_n + 15) / 16 * 16;
        uint8_t *dcx = (uint8_t *)calloc(1, dcx_n);
        res = (uint8_t *)malloc(16 + dcx_n);
        if (!dcx || !res) err = "out of memory";
        else {
            memcpy(dcx, plain, DCX_HEAD);
            put_be32(dcx + 0x1c, raw_n), put_be32(dcx + 0x20, (uint32_t)body_n);
            memcpy(dcx + DCX_HEAD, body, body_n);
            memcpy(res, src, 16);
            if (!aes(key, src, dcx, res + 16, dcx_n, 1)) err = "AES failed";
            else *out = res, *outn = 16 + dcx_n, res = NULL;
        }
        free(dcx);
    }
    free(res), free(body), free(raw), free(plain);
    return err;
}

const char *dusk_fullmap_build(const uint8_t key[32], const uint8_t *src, size_t n, int keep_cpus, uint8_t **out, size_t *outn) {
    uint8_t k[32];   /* (a copy, wiped after use: the key is never kept) */
    memcpy(k, key, 32);
    const char *err = build(k, src, n, keep_cpus, out, outn);
    OPENSSL_cleanse(k, sizeof k);
    return err;
}
#else
const char *dusk_fullmap_build(const uint8_t key[32], const uint8_t *src, size_t n, int keep_cpus, uint8_t **out, size_t *outn) {
    (void)key, (void)src, (void)n, (void)keep_cpus, (void)out, (void)outn;
    return "this build has no zstd (HOS_HAVE_ZSTD)";
}
#endif
