/* Pure text helpers for nn::swkbd's host HLE (host/nn_swkbd.c) and its self-test. */
#ifndef SWKBD_TEXT_H
#define SWKBD_TEXT_H
#include <stddef.h>
#include <stdint.h>

#define SWKBD_RESULT_CANCELED 0x29Fu
#define SWKBD_MAX_U16 1024u

/* A nn::swkbd::String is { char16_t *ptr; uint64_t bufSize; } (bufSize in bytes). */
static inline size_t swkbd_u16_cap(uint64_t buf_size) {
    uint64_t cap = buf_size / 2;
    if (cap > SWKBD_MAX_U16) cap = SWKBD_MAX_U16;
    return (size_t)cap;
}

/* One code point at p (not NUL): its byte length, with invalid bytes read one at a time as U+FFFD. */
static inline size_t swkbd_utf8_next(const unsigned char *p, uint32_t *out_cp) {
    uint32_t cp = 0;
    size_t len = 1;
    if (*p < 0x80) {
        cp = *p;
    } else if ((*p & 0xE0) == 0xC0 && p[1] && (p[1] & 0xC0) == 0x80) {
        cp = ((uint32_t)(*p & 0x1F) << 6) | (uint32_t)(p[1] & 0x3F);
        len = 2;
        if (cp < 0x80) cp = 0xFFFD;
    } else if ((*p & 0xF0) == 0xE0 && p[1] && p[2] && (p[1] & 0xC0) == 0x80 && (p[2] & 0xC0) == 0x80) {
        cp = ((uint32_t)(*p & 0x0F) << 12) | ((uint32_t)(p[1] & 0x3F) << 6) | (uint32_t)(p[2] & 0x3F);
        len = 3;
        if (cp < 0x800 || (cp >= 0xD800 && cp <= 0xDFFF)) cp = 0xFFFD;
    } else if ((*p & 0xF8) == 0xF0 && p[1] && p[2] && p[3] && (p[1] & 0xC0) == 0x80 &&
               (p[2] & 0xC0) == 0x80 && (p[3] & 0xC0) == 0x80) {
        cp = ((uint32_t)(*p & 0x07) << 18) | ((uint32_t)(p[1] & 0x3F) << 12) |
             ((uint32_t)(p[2] & 0x3F) << 6) | (uint32_t)(p[3] & 0x3F);
        len = 4;
        if (cp < 0x10000 || cp > 0x10FFFF) cp = 0xFFFD;
    } else {
        cp = 0xFFFD;
    }
    *out_cp = cp;
    return len;
}

/* UTF-8 -> UTF-16LE, NUL terminated, at most cap code units including the NUL. */
static inline size_t swkbd_utf8_to_utf16(const char *s, uint16_t *out, size_t cap) {
    if (!out || cap == 0) return 0;
    size_t o = 0;
    const unsigned char *p = (const unsigned char *)(s ? s : "");
    while (*p) {
        uint32_t cp;
        const size_t len = swkbd_utf8_next(p, &cp);
        if (cp >= 0x10000) {
            if (o + 2 >= cap) break;
            cp -= 0x10000;
            out[o++] = (uint16_t)(0xD800 | (cp >> 10));
            out[o++] = (uint16_t)(0xDC00 | (cp & 0x3FF));
        } else {
            if (o + 1 >= cap) break;
            out[o++] = (uint16_t)cp;
        }
        p += len;
    }
    out[o] = 0;
    return o;
}

/* UTF-16 (at most max_units code units) -> UTF-8, NUL terminated. */
static inline void swkbd_utf16_to_utf8(const uint16_t *w, size_t max_units, char *out, size_t cap) {
    if (!out || cap == 0) return;
    size_t o = 0;
    if (!w) {
        out[0] = 0;
        return;
    }
    for (size_t i = 0; i < max_units && w[i]; i++) {
        uint32_t cp = w[i];
        if (cp >= 0xD800 && cp <= 0xDBFF && i + 1 < max_units && w[i + 1] >= 0xDC00 && w[i + 1] <= 0xDFFF) {
            cp = 0x10000 + ((cp - 0xD800) << 10) + (w[i + 1] - 0xDC00);
            i++;
        } else if (cp >= 0xD800 && cp <= 0xDFFF) {
            cp = 0xFFFD;
        }
        unsigned char b[4];
        size_t n;
        if (cp < 0x80) {
            b[0] = (unsigned char)cp;
            n = 1;
        } else if (cp < 0x800) {
            b[0] = (unsigned char)(0xC0 | (cp >> 6));
            b[1] = (unsigned char)(0x80 | (cp & 0x3F));
            n = 2;
        } else if (cp < 0x10000) {
            b[0] = (unsigned char)(0xE0 | (cp >> 12));
            b[1] = (unsigned char)(0x80 | ((cp >> 6) & 0x3F));
            b[2] = (unsigned char)(0x80 | (cp & 0x3F));
            n = 3;
        } else {
            b[0] = (unsigned char)(0xF0 | (cp >> 18));
            b[1] = (unsigned char)(0x80 | ((cp >> 12) & 0x3F));
            b[2] = (unsigned char)(0x80 | ((cp >> 6) & 0x3F));
            b[3] = (unsigned char)(0x80 | (cp & 0x3F));
            n = 4;
        }
        if (o + n >= cap) break;
        for (size_t k = 0; k < n; k++) out[o++] = (char)b[k];
    }
    out[o] = 0;
}

/* Longest prefix of s within n bytes that ends on a character boundary, as swkbd_utf8_to_utf16 reads them. */
static inline size_t swkbd_utf8_fit(const char *s, size_t n) {
    const unsigned char *p = (const unsigned char *)(s ? s : "");
    size_t i = 0;
    uint32_t cp;
    while (i < n && p[i]) {
        const size_t len = swkbd_utf8_next(p + i, &cp);
        if (i + len > n) break;
        i += len;
    }
    return i;
}

/* UTF-16 code units swkbd_utf8_to_utf16 makes of s (without the NUL). */
static inline size_t swkbd_utf8_units(const char *s) {
    const unsigned char *p = (const unsigned char *)(s ? s : "");
    size_t n = 0;
    uint32_t cp;
    while (*p) {
        p += swkbd_utf8_next(p, &cp);
        n += cp >= 0x10000 ? 2 : 1;
    }
    return n;
}

/* A finish belongs to the request still pending, not to one canceled before it arrived. */
static inline int swkbd_seq_ok(int pending, int seq) {
    return pending != 0 && pending == seq;
}

/* 1 when the grid should cancel: its last counted pad went away. The box never needs a pad; *had remembers a pad. */
static inline int swkbd_pad_drop(int shown_kbd, int pads, int *had) {
    if (shown_kbd) return 0;
    if (pads > 0) *had = 1;
    return *had && pads <= 0;
}

#endif
