/* dcx_block_serve.c: see dcx_block_serve.h. Header checks and the quantum parse follow the shipped
   files' layout (big-endian DCX/DCS/DCP/DCA, payload at header[0x14]) and the Kraken stream grammar. */
#include "dcx_block_serve.h"
#include <stdlib.h>
#include <string.h>

static unsigned be32(const unsigned char *p) {
    return (unsigned)p[0] << 24 | (unsigned)p[1] << 16 | (unsigned)p[2] << 8 | p[3];
}

typedef struct {
    const unsigned char *dcx;
    size_t len;
    unsigned data, unc;
    size_t p;          /* cursor: the next block's stream header */
    unsigned produced; /* payload bytes decoded so far */
} Walk;

static int walk_open(Walk *w, const unsigned char *dcx, size_t dcx_len) {
    unsigned dcs, dcp;
    memset(w, 0, sizeof *w);
    if (dcx_len < 0x4C || memcmp(dcx, "DCX\0", 4) != 0) return 0;
    dcs = be32(dcx + 0x08);
    dcp = be32(dcx + 0x0C);
    w->data = be32(dcx + 0x14);
    if (dcs > dcx_len - 12 || dcp > dcx_len - 8 || w->data < 0x4C || w->data > dcx_len) return 0;
    if (memcmp(dcx + dcp + 4, "KRAK", 4) != 0) return 0;   /* only the Kraken form */
    w->unc = be32(dcx + dcs + 4);
    if (!w->unc || be32(dcx + dcs + 8) > dcx_len - w->data) return 0;
    w->dcx = dcx;
    w->len = dcx_len;
    w->p = w->data;
    return 1;
}

/* One block: where its stream bytes start, its quantum bytes (past the stream header), its block size. */
static int walk_next(Walk *w, size_t *start, size_t *qlen, size_t *block_len, int *is_raw) {
    unsigned b0, b1, left, csz = 0, qhdr = 0, v;
    if (w->produced >= w->unc) return 0;
    if (w->p + 2 > w->len) return 0;
    b0 = w->dcx[w->p];
    b1 = w->dcx[w->p + 1];
    if ((b0 & 0x0F) != 0x0C || ((b0 >> 4) & 3) != 0) return 0;
    *start = w->p;
    *is_raw = (b0 >> 6) & 1;
    left = w->unc - w->produced;
    if (left > DCX_BLOCK) left = DCX_BLOCK;
    *block_len = left;
    w->p += 2;
    if (*is_raw) {
        csz = left;                            /* no quantum header: the pixels follow at once */
    } else {
        if (w->p + 3 > w->len) return 0;
        v = (unsigned)w->dcx[w->p] << 16 | (unsigned)w->dcx[w->p + 1] << 8 | w->dcx[w->p + 2];
        if ((v & 0x3FFFFu) != 0x3FFFFu) {
            csz = (v & 0x3FFFFu) + 1;
            qhdr = 3 + ((b1 >> 7) ? 3 : 0);    /* checksums add three bytes */
        } else if ((v >> 18) == 1) {
            csz = 0;                           /* memset: one byte of fill */
            qhdr = 4;
        } else {
            return 0;
        }
    }
    w->p += qhdr;
    if (w->p + csz > w->len) return 0;
    *qlen = csz;
    w->p += csz;
    w->produced += left;
    return 1;
}

int dcx_block_source(const unsigned char *dcx, size_t dcx_len, unsigned idx, const unsigned char **src,
                     size_t *len, size_t *block_len, int *is_raw) {
    Walk w;
    size_t start, qlen, blen;
    unsigned i;
    int raw;
    if (!walk_open(&w, dcx, dcx_len)) return 0;
    for (i = 0;; i++) {
        if (!walk_next(&w, &start, &qlen, &blen, &raw)) return 0;
        if (i != idx) continue;
        /* The decoder (ooz Kraken_Decompress) reads a stream from its own header on, so a compressed block is
           the whole slice [start, w.p); an uncompressed block is its pixels, past the 2-byte header. */
        *src = dcx + start + (raw ? 2u : 0u);
        *len = raw ? blen : (w.p - start);
        *block_len = blen;
        *is_raw = raw;
        return 1;
    }
}
