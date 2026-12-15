/* pad_art.c: HOS_PAD_SPLIT=1 or HOS_PAD_ART=1 -- the pad picture and its key guide's shoulder keycaps (LB, LT, RB, RT),
   both derived at run time from the user's own file: geometry only, gated structurally (length, magic, DCS size, no hash). */
#include "hos.h"
#include "hos_paths.h"
#include "gparam_fx.h"
#include "dcx_block_serve.h"
#include "pad_art.h"
#include "pad_kbm.h"
#include "../gpu/vk/vk_api.h"   /* (HOS_PAD_FAMILY_*: which pad the -/+ prompts are drawn for) */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

extern const char *hos_romfs_dir, *hos_user_dir;
extern int hos_pad_family(void);          /* host/pad_sdl.c: the first open controller's family */
extern int hos_pad_family_wait(int ms, int *waited);   /* (IN104) the same, waiting for the window's thread to open it */

#define PAD_SRC "menugf/low/11_ui0.tpf.dcx"   /* the guest path's tail, and the cache's path under <user> */
#define PAD_CACHE "pad_art"
#define PAD_SHIPPED 159693u                   /* the shipped DCX: 2359456 B payload, 159617 B stream */
#define PAD_UNC 2359456u                      /* the sprite atlas, BC7, 1024x2048 */
#define PAD_TEX 0xa0u                         /* where the TPF's texture payload starts */
#define PAD_TEX_W 1024                        /* the sprite atlas it holds */
#define PAD_TEX_H 2048
#define PAD_BLOCK 1u                          /* the badges live in q1, the second 256 KiB block */
#define PAD_KG_TEX 0x2000a0u                  /* the key guide's atlas (512x512 BC7) starts here in the payload, */
#define PAD_KG_W 512                          /* is this wide, and lives in this DCX block */
#define PAD_KG_IDX 8u

/* The four face buttons in atlas pixels: centre and radii, and which letter moves onto which disc. The
   order is IN33/repaint.py's (clear, then paste); adjacent discs overlap, so a later pair wins there. */
typedef struct { double cx, cy, rx, ry; } PadDisc;
static const PadDisc PAD_DISC[4] = {
    {660.5, 182.0, 24.0, 19.5},   /* A */
    {615.0, 214.0, 24.0, 19.5},   /* B */
    {614.0, 149.5, 24.0, 19.5},   /* X */
    {569.0, 182.0, 24.0, 19.5},   /* Y */
};
static const int PAD_SWAP[4][2] = {{0, 1}, {1, 0}, {2, 3}, {3, 2}};   /* A<-B, B<-A, X<-Y, Y<-X */
static const unsigned char PAD_FACE[4] = {100, 100, 100, 255};       /* the discs' grey */

/* ---- Atlas geometry ---- */

/* Linear block (bx, by) -> byte offset in a texture payload `w` pixels wide: UnswizzleTexture's map read
   the other way, for the atlas's parameters (16 B blocks, w/4 a row, bands of 128 rows). */
static unsigned pad_scatter(unsigned v, unsigned mask) {
    unsigned r = 0, m = mask, bit = 1;
    while (m) {
        if (v & bit) r |= m & (~m + 1);
        m &= m - 1;
        bit += bit;
    }
    return r;
}

unsigned pad_block_off(unsigned bx, unsigned by, unsigned w) {
    return ((bx >> 2) << 13) + ((by >> 7) * (w << 9)) + (((by >> 3) & 15u) << 9) +
           (pad_scatter(bx * 16u, 0x14fu) | pad_scatter(by, 0xb0u));
}

/* Python's round(): nearest integer, halves to even (repaint.py rounds the measured centre offsets). */
static int pad_round(double v) {
    double f = (double)(long long)v;
    double d;
    int i;
    if (v < 0 && f != v) f -= 1.0;                       /* floor */
    d = v - f;
    i = (int)f;
    if (d > 0.5) return i + 1;
    if (d < 0.5) return i;
    return (i & 1) ? i + 1 : i;
}

static int pad_inside(double x, double y, const PadDisc *d, double m) {
    double ax = (x - d->cx) / (d->rx - m), ay = (y - d->cy) / (d->ry - m);
    return ax * ax + ay * ay <= 1.0;
}

/* ---- The repaint ---- */

#define PAD_PTS 2048   /* a margin-3 disc ellipse holds under 1100 pixels; the bright glyphs are a fraction */
#define PAD_REFUSE -1

typedef struct { int x, y; unsigned char c[4]; } PadPt;
typedef struct { int first, n, x0, y0, x1, y1; double cx, cy; } PadMask;
typedef struct { size_t off; unsigned char ok, touched; } PadBlk;

/* Linear-block map of a rectangle of blocks, its pixels decoded to RGBA. */
typedef struct {
    unsigned char *px;
    PadBlk *blk;
    int x0, y0, cw, ch, bx0, by0, bw, bh;
} PadCav;

static unsigned char *pad_px(const PadCav *c, int x, int y) {
    int i = x - c->x0, j = y - c->y0;
    if (i < 0 || j < 0 || i >= c->cw || j >= c->ch) return NULL;
    return c->px + ((size_t)j * (size_t)c->cw + (size_t)i) * 4;
}

/* One pixel of the repainted sprite, and the block it lands in. Refuses (-1) when that pixel is not in
   the DCX block this runs on: then the file is not the one the discs were measured on. */
static int pad_write(PadCav *c, int x, int y, const unsigned char *rgba) {
    PadBlk *b;
    unsigned char *p = pad_px(c, x, y);
    if (!p) {
        hos_log("pad_art: badge pixel %d,%d is outside the atlas region", x, y);
        return PAD_REFUSE;
    }
    b = &c->blk[((y >> 2) - c->by0) * c->bw + ((x >> 2) - c->bx0)];
    if (!b->ok) {
        hos_log("pad_art: badge pixel %d,%d is not in the decoded block", x, y);
        return PAD_REFUSE;
    }
    memcpy(p, rgba, 4);
    b->touched = 1;
    return 1;
}

/* Repaint block 1 in place: decode the badge blocks, clear and paste the four letters, re-encode every
   block a write touched. Returns the count, or PAD_REFUSE. */
static int pad_repaint(unsigned char *q1, size_t n) {
    PadCav c;
    PadMask m[4];
    PadPt *pts = NULL;
    unsigned char *canvas = NULL;
    unsigned char px[64];
    int rx0 = PAD_TEX_W, ry0 = PAD_TEX_H, rx1 = -1, ry1 = -1;
    int k, i, j, x, y, yy, done = 0;

    /* the atlas pixels any of the four letters can touch: their discs, and the clear's two-pixel slack */
    for (k = 0; k < 4; k++) {
        int a = (int)(PAD_DISC[k].cx - PAD_DISC[k].rx) - 2, b = (int)(PAD_DISC[k].cx + PAD_DISC[k].rx) + 2;
        int d = (int)(PAD_DISC[k].cy - PAD_DISC[k].ry) - 2, e = (int)(PAD_DISC[k].cy + PAD_DISC[k].ry) + 2;
        if (a < rx0) rx0 = a;
        if (b > rx1) rx1 = b;
        if (d < ry0) ry0 = d;
        if (e > ry1) ry1 = e;
    }
    if (rx0 < 0) rx0 = 0;
    if (ry0 < 0) ry0 = 0;
    if (rx1 > PAD_TEX_W - 1) rx1 = PAD_TEX_W - 1;
    if (ry1 > PAD_TEX_H - 1) ry1 = PAD_TEX_H - 1;
    if (rx1 < rx0 || ry1 < ry0) return PAD_REFUSE;

    c.bx0 = rx0 >> 2; c.by0 = ry0 >> 2;
    c.bw = (rx1 >> 2) - c.bx0 + 1; c.bh = (ry1 >> 2) - c.by0 + 1;
    c.x0 = c.bx0 * 4; c.y0 = c.by0 * 4;
    c.cw = c.bw * 4; c.ch = c.bh * 4;
    canvas = (unsigned char *)calloc((size_t)c.cw * (size_t)c.ch, 4);
    c.blk = (PadBlk *)calloc((size_t)c.bw * (size_t)c.bh, sizeof *c.blk);
    pts = (PadPt *)malloc((size_t)4 * PAD_PTS * sizeof *pts);
    if (!canvas || !c.blk || !pts) goto out;
    c.px = canvas;

    for (j = 0; j < c.bh; j++)
        for (i = 0; i < c.bw; i++) {
            PadBlk *b = &c.blk[j * c.bw + i];
            long long off = (long long)PAD_TEX + (long long)pad_block_off((unsigned)(c.bx0 + i), (unsigned)(c.by0 + j),
                                                                         PAD_TEX_W) - (long long)PAD_BLOCK * DCX_BLOCK;
            unsigned char *dst = canvas + ((size_t)(j * 4) * (size_t)c.cw + (size_t)(i * 4)) * 4;
            if (off < 0 || (size_t)off + 16 > n) continue;        /* this block is not in the DCX block served here */
            b->off = (size_t)off;
            if (pad_bc7_decode_block(q1 + b->off, px)) continue;
            for (yy = 0; yy < 4; yy++) memcpy(dst + (size_t)yy * (size_t)c.cw * 4, px + yy * 16, 16);
            b->ok = 1;
        }

    /* each disc's letter: the bright pixels inside its margin-3 ellipse, their box and its centre */
    for (k = 0; k < 4; k++) {
        const PadDisc *d = &PAD_DISC[k];
        PadMask *s = &m[k];
        s->first = k * PAD_PTS;
        s->n = 0;
        s->x0 = s->y0 = 1 << 30;
        s->x1 = s->y1 = -1;
        for (y = (int)(d->cy - d->ry); y <= (int)(d->cy + d->ry); y++)
            for (x = (int)(d->cx - d->rx); x <= (int)(d->cx + d->rx); x++) {
                const unsigned char *p;
                if (!pad_inside(x, y, d, 3.0)) continue;
                p = pad_px(&c, x, y);
                if (!p) goto out;
                if (p[0] < 110 && p[1] < 110 && p[2] < 110) continue;   /* the letter, not the disc */
                if (s->n == PAD_PTS) goto out;
                pts[s->first + s->n].x = x;
                pts[s->first + s->n].y = y;
                memcpy(pts[s->first + s->n].c, p, 4);
                s->n++;
                if (x < s->x0) s->x0 = x;
                if (x > s->x1) s->x1 = x;
                if (y < s->y0) s->y0 = y;
                if (y > s->y1) s->y1 = y;
            }
        if (s->n < 8) goto out;                                  /* no letter there: not this picture */
        s->cx = (s->x0 + s->x1) / 2.0;
        s->cy = (s->y0 + s->y1) / 2.0;
    }

    for (k = 0; k < 4; k++) {
        const PadDisc *d = &PAD_DISC[PAD_SWAP[k][0]];
        const PadMask *dst = &m[PAD_SWAP[k][0]], *src = &m[PAD_SWAP[k][1]];
        int dx = pad_round(dst->cx - src->cx), dy = pad_round(dst->cy - src->cy);
        for (y = dst->y0 - 2; y <= dst->y1 + 2; y++)              /* clear the old letter */
            for (x = dst->x0 - 2; x <= dst->x1 + 2; x++)
                if (pad_inside(x, y, d, 3.0) && pad_write(&c, x, y, PAD_FACE) < 0) goto out;
        for (i = 0; i < src->n; i++) {                            /* paste the other one */
            const PadPt *p = &pts[src->first + i];
            if (pad_write(&c, p->x + dx, p->y + dy, p->c) < 0) goto out;
        }
    }

    for (j = 0; j < c.bh; j++)
        for (i = 0; i < c.bw; i++) {
            const PadBlk *b = &c.blk[j * c.bw + i];
            if (!b->touched) continue;
            for (yy = 0; yy < 4; yy++)
                memcpy(px + yy * 16, canvas + ((size_t)(j * 4 + yy) * (size_t)c.cw + (size_t)(i * 4)) * 4, 16);
            pad_bc7_encode_block(px, q1 + b->off);
            done++;
        }

out:
    free(pts);
    free(c.blk);
    free(canvas);
    return done ? done : PAD_REFUSE;
}

static int pad_env_on(const char *name) {
    const char *e = getenv(name);
    char *end = NULL;
    long n;
    if (!e || !*e) return 0;
    n = strtol(e, &end, 0);
    return end && !*end && n != 0;
}
/* HOS_PAD_ART decides on its own when set; otherwise the product knob HOS_PAD_SPLIT turns the picture on too. */
static int pad_on(void) {
    static int on = -1;
    if (on < 0) on = getenv("HOS_PAD_ART") ? pad_env_on("HOS_PAD_ART") : pad_env_on("HOS_PAD_SPLIT");
    return on;
}

static unsigned pad_be32(const unsigned char *p) {
    return (unsigned)p[0] << 24 | (unsigned)p[1] << 16 | (unsigned)p[2] << 8 | p[3];
}

static int read_file(const char *path, unsigned char **out, size_t *len) {
    FILE *f = fopen(path, "rb");
    long n;
    unsigned char *b;
    if (!f) return 0;
    if (fseek(f, 0, SEEK_END) != 0 || (n = ftell(f)) <= 0 || fseek(f, 0, SEEK_SET) != 0) { fclose(f); return 0; }
    b = (unsigned char *)malloc((size_t)n);
    if (!b || fread(b, 1, (size_t)n, f) != (size_t)n) { free(b); fclose(f); return 0; }
    fclose(f);
    *out = b;
    *len = (size_t)n;
    return 1;
}

/* every parent of a path (never the leaf: a directory named after the file cannot be opened "wb") */
static void make_dirs(const char *path) {
    char buf[MAX_PATH];
    size_t i;
    snprintf(buf, sizeof buf, "%s", path);
    for (i = 1; buf[i]; i++) if (buf[i] == '/' || buf[i] == '\\') buf[i] = '/';
    for (i = strlen(buf); i > 1 && buf[i - 1] != '/'; i--) buf[i - 1] = 0;   /* cut the file name off */
    for (i = 1; buf[i]; i++)
        if (buf[i] == '/') {
            buf[i] = 0;
            CreateDirectoryA(buf, NULL);
            buf[i] = '/';
        }
}

typedef struct { const unsigned char *p; size_t len; int blocks, labels, kg, erased; } PadDcx;

/* Shoulder labels: the upright L and R become LB and RB, every pixel out of the shipped atlas -- the B is the face
   badge's own B, masked and box-filtered; the labels sit on flat bands, so nothing has to be cleared. */

#define PAD_LABEL_BLK 0u      /* the left shoulder label lives in q0, the right one in q1 (PAD_BLOCK) */
#define PAD_LABEL_W 7         /* the badge B, 14x17, halves to this */
#define PAD_LABEL_H 9
#define PAD_BADGE_B 1         /* PAD_DISC[1] is the shipped B badge */
#define PAD_B_X0 609          /* its ink, measured on the shipped atlas: (609,211)-(622,227) */
#define PAD_B_Y0 211
#define PAD_B_X1 622
#define PAD_B_Y1 227
#define PAD_BAND 100.0        /* the band the labels are painted on, and the ink they are painted in */
#define PAD_INK 15.0

typedef struct { int x, y; } PadLabel;   /* where the B goes: one pixel past the letter's own ink box */
static const PadLabel PAD_LABEL[2] = {
    {186, 42},   /* L (177,42)-(184,50) -> LB */
    {625, 42},   /* R (615,41)-(623,51) -> RB */
};

/* The badge B as a PAD_LABEL_W x PAD_LABEL_H tone map (ink coverage per source box, band grey to ink tone), built
   once from the shipped q1 -- that is what lets q0 paint a B it does not itself hold. */
static int pad_b_tones(unsigned char tones[PAD_LABEL_H][PAD_LABEL_W], const PadDcx *dcx) {
    static int built;                 /* 0 not tried, 1 built, -1 this atlas is not the measured one */
    static unsigned char kept[PAD_LABEL_H][PAD_LABEL_W];
    const unsigned char *src;
    size_t qlen = 0, blen = 0;
    unsigned char *q = NULL, *canvas = NULL;
    unsigned char ink[PAD_LABEL_H][PAD_LABEL_W];
    unsigned char px[64];
    int is_raw = 0, by, i, j, ok = 0;
    int bx0 = PAD_B_X0 >> 2, by0 = PAD_B_Y0 >> 2;
    int bw = (PAD_B_X1 >> 2) - bx0 + 1, bh = (PAD_B_Y1 >> 2) - by0 + 1;
    int sw = PAD_B_X1 - PAD_B_X0 + 1, sh = PAD_B_Y1 - PAD_B_Y0 + 1;
    if (built) { memcpy(tones, kept, sizeof kept); return built > 0; }
    if (!dcx_block_source(dcx->p, dcx->len, PAD_BLOCK, &src, &qlen, &blen, &is_raw) || blen != DCX_BLOCK) goto done;
    q = (unsigned char *)malloc(DCX_BLOCK);
    canvas = (unsigned char *)calloc((size_t)bw * 4u * (size_t)bh * 4u, 4);
    if (!q || !canvas) goto done;
    if (is_raw) memcpy(q, src, DCX_BLOCK);
    else if (gparam_fx_ooz_decode(src, qlen, q, DCX_BLOCK) != 0) goto done;
    for (j = 0; j < bh; j++)
        for (i = 0; i < bw; i++) {
            long long off = (long long)PAD_TEX + (long long)pad_block_off((unsigned)(bx0 + i), (unsigned)(by0 + j),
                                                                         PAD_TEX_W) - (long long)PAD_BLOCK * DCX_BLOCK;
            unsigned char *dst = canvas + ((size_t)(j * 4) * (size_t)(bw * 4) + (size_t)(i * 4)) * 4;
            if (off < 0 || (size_t)off + 16 > DCX_BLOCK) goto done;
            if (pad_bc7_decode_block(q + (size_t)off, px)) goto done;
            for (by = 0; by < 4; by++) memcpy(dst + (size_t)by * (size_t)(bw * 4) * 4, px + by * 16, 16);
        }
    /* ink, source pixel by source pixel: the badge's bright letter, kept inside the disc so its rim cannot join */
    memset(ink, 0, sizeof ink);
    for (j = 0; j < PAD_LABEL_H; j++)
        for (i = 0; i < PAD_LABEL_W; i++) {
            long xa = (long)PAD_B_X0 * PAD_LABEL_W + (long)i * sw;    /* this target pixel's source box, */
            long xb = xa + sw;                                        /* in 1/(W*H) pixel units */
            long ya = (long)PAD_B_Y0 * PAD_LABEL_H + (long)j * sh;
            long yb = ya + sh;
            long tot = 0, got = 0, yn, xn;
            for (yn = ya; yn < yb; ) {
                long y = yn / PAD_LABEL_H, yend = (y + 1) * PAD_LABEL_H, wy;
                if (yend > yb) yend = yb;
                wy = yend - yn;
                for (xn = xa; xn < xb; ) {
                    long x = xn / PAD_LABEL_W, xend = (x + 1) * PAD_LABEL_W, wx, a;
                    if (xend > xb) xend = xb;
                    wx = xend - xn;
                    a = wx * wy;
                    tot += a;
                    if (x >= PAD_B_X0 && x <= PAD_B_X1 && y >= PAD_B_Y0 && y <= PAD_B_Y1 &&
                        pad_inside((int)x, (int)y, &PAD_DISC[PAD_BADGE_B], -3.0)) {
                        const unsigned char *p = canvas + ((size_t)(y - by0 * 4) * (size_t)(bw * 4) +
                                                           (size_t)(x - bx0 * 4)) * 4;
                        if (p[0] >= 110) got += a;          /* the letter is the bright part of the disc */
                    }
                    xn = xend;
                }
                yn = yend;
            }
            ink[j][i] = (unsigned char)(tot ? (got * 255 + tot / 2) / tot : 0);
        }
    for (j = 0; j < PAD_LABEL_H; j++)
        for (i = 0; i < PAD_LABEL_W; i++) {
            double c = (double)ink[j][i] / 255.0;
            kept[j][i] = (unsigned char)(PAD_BAND + (PAD_INK - PAD_BAND) * c + 0.5);
        }
    memcpy(tones, kept, sizeof kept);
    ok = 1;
done:
    free(q);
    free(canvas);
    built = ok ? 1 : -1;
    return ok;
}

/* Paint the shoulder labels that live in this DCX block. Returns the blocks re-encoded, or PAD_REFUSE. */
static int pad_shoulder(unsigned char *q, size_t n, unsigned idx, const PadDcx *dcx) {
    unsigned char tones[PAD_LABEL_H][PAD_LABEL_W];
    unsigned char px[64];
    int k, i, j, bx, by, done = 0;
    if (!pad_b_tones(tones, dcx)) {
        hos_log("pad_art: the badge B is not where it was measured: shoulder labels left as shipped");
        return PAD_REFUSE;
    }
    for (k = 0; k < 2; k++) {
        int x0 = PAD_LABEL[k].x, y0 = PAD_LABEL[k].y;
        int bx0 = x0 >> 2, by0 = y0 >> 2;
        int bx1 = (x0 + PAD_LABEL_W - 1) >> 2, by1 = (y0 + PAD_LABEL_H - 1) >> 2;
        for (by = by0; by <= by1; by++)
            for (bx = bx0; bx <= bx1; bx++) {
                long long off = (long long)PAD_TEX + (long long)pad_block_off((unsigned)bx, (unsigned)by, PAD_TEX_W) -
                                (long long)idx * DCX_BLOCK;
                int changed = 0;
                if (off < 0 || (size_t)off + 16 > n) continue;        /* this block belongs to another quantum */
                if (pad_bc7_decode_block(q + (size_t)off, px)) return PAD_REFUSE;
                for (j = 0; j < PAD_LABEL_H; j++)
                    for (i = 0; i < PAD_LABEL_W; i++) {
                        int x = x0 + i, y = y0 + j;
                        unsigned char *p;
                        if ((x >> 2) != bx || (y >> 2) != by) continue;
                        p = px + ((size_t)(y & 3) * 4u + (size_t)(x & 3)) * 4;
                        if (p[0] == tones[j][i] && p[1] == tones[j][i] && p[2] == tones[j][i]) continue;
                        p[0] = p[1] = p[2] = tones[j][i];
                        p[3] = 255;
                        changed = 1;
                    }
                if (changed) {
                    pad_bc7_encode_block(px, q + (size_t)off);
                    done++;
                }
            }
    }
    return done;
}

/* Shoulder triggers: the baked italic ZL and ZR become LT and RT, so four labels read LB RB LT RT. Nothing drawn
   that the atlas did not hold: the baked letter moves into the Z's slot and the T is stamped from its strokes. */

#define PAD_TRIG_T 4              /* ink is this much darker than its row's face tone */
#define PAD_TRIG_BAND 1.35        /* ... and the rim's rows, this close to it, are not ours to touch */
#define PAD_TRIG_MIN 40           /* a box holding fewer or more dark pixels is not the measured one */
#define PAD_TRIG_MAX 300
#define PAD_TRIG_W 32
#define PAD_TRIG_H 16

typedef struct {
    int x0, y0, x1, y1;           /* the box the baked text is erased from */
    int rim;                      /* 1 when the shoulder's rim line crosses that box */
    double rx0, ry0, rx1, ry1;    /* the rim, as the line through two measured points */
    int ax0, ay0, ax1, ay1;       /* the baked letter: snapped before the erase, then moved to dx,dy */
    int dx, dy;
    int tx, ty;                   /* where the T goes */
} PadTrig;

static const PadTrig PAD_TRIG[2] = {
    /* ZL -> LT: the rim crosses the low corner of the box; the L moves left into the Z's slot, the T takes the L's */
    {171, 25, 192, 36, 1, 171.0, 38.475, 216.0, 27.747, 183, 26, 190, 31, 172, 26, 182, 26},
    /* ZR -> RT: likewise, and the R also moves up off the rim so nothing hangs below the line */
    {605, 25, 630, 37, 1, 596.0, 31.838, 634.0, 40.407, 618, 29, 624, 36, 607, 24, 616, 26},
};

/* the T's strokes are the baked L's own */
static const int PAD_TRIG_BAR[4] = {186, 30, 190, 31};
static const int PAD_TRIG_STEM[4] = {184, 27, 185, 30};

static unsigned char *pad_tpx(const PadCav *c, int x, int y) {
    int i = x - c->x0, j = y - c->y0;
    if (i < 0 || j < 0 || i >= c->cw || j >= c->ch) return NULL;
    return c->px + ((size_t)j * (size_t)c->cw + (size_t)i) * 4;
}

static int pad_tone(const PadCav *c, int x, int y) {
    const unsigned char *p = pad_tpx(c, x, y);
    return p ? p[0] : -1;
}

static void pad_tset(PadCav *c, int x, int y, int v) {
    unsigned char *p = pad_tpx(c, x, y);
    if (!p) return;
    p[0] = p[1] = p[2] = (unsigned char)v;
    p[3] = 255;
    c->blk[((y >> 2) - c->by0) * c->bw + ((x >> 2) - c->bx0)].touched = 1;
}

static double pad_rimy(const PadTrig *t, int x) {
    return t->ry0 + (t->ry1 - t->ry0) * (double)(x - (int)t->rx0) / (t->rx1 - t->rx0);
}

/* A window of blocks of one DCX quantum, decoded onto a canvas: 1 when every block of it decoded.
   tex is where the texture's payload starts in the DCX payload, w how many pixels wide it is. */
static int pad_cav_open(PadCav *c, unsigned char *q, size_t n, unsigned idx, unsigned tex, unsigned w,
                        int x0, int y0, int x1, int y1) {
    unsigned char px[64];
    int i, j, yy;
    c->bx0 = x0 >> 2; c->by0 = y0 >> 2;
    c->bw = (x1 >> 2) - c->bx0 + 1; c->bh = (y1 >> 2) - c->by0 + 1;
    c->x0 = c->bx0 * 4; c->y0 = c->by0 * 4;
    c->cw = c->bw * 4; c->ch = c->bh * 4;
    c->px = (unsigned char *)calloc((size_t)c->cw * (size_t)c->ch, 4);
    c->blk = (PadBlk *)calloc((size_t)c->bw * (size_t)c->bh, sizeof *c->blk);
    if (!c->px || !c->blk) return 0;
    for (j = 0; j < c->bh; j++)
        for (i = 0; i < c->bw; i++) {
            PadBlk *b = &c->blk[j * c->bw + i];
            long long off = (long long)tex + (long long)pad_block_off((unsigned)(c->bx0 + i), (unsigned)(c->by0 + j), w) -
                            (long long)idx * DCX_BLOCK;
            unsigned char *dst = c->px + ((size_t)(j * 4) * (size_t)c->cw + (size_t)(i * 4)) * 4;
            if (off < 0 || (size_t)off + 16 > n) return 0;        /* this block belongs to another quantum */
            b->off = (size_t)off;
            if (pad_bc7_decode_block(q + b->off, px)) return 0;
            for (yy = 0; yy < 4; yy++) memcpy(dst + (size_t)yy * (size_t)c->cw * 4, px + yy * 16, 16);
            b->ok = 1;
        }
    return 1;
}

static void pad_cav_close(PadCav *c) {
    free(c->px);
    free(c->blk);
    memset(c, 0, sizeof *c);
}

/* The T's two strokes, taken from the shipped atlas's own baked L -- which lives in q0, the left label's
   block -- so the right shoulder, served from q1, can stamp them too. Built once, like the badge B. */
static int pad_trig_strokes(unsigned char bar[2][5], unsigned char stem[4][2], const PadDcx *dcx) {
    static int built;
    static unsigned char kb[2][5], ks[4][2];
    const unsigned char *src;
    size_t qlen = 0, blen = 0;
    unsigned char *q = NULL, *canvas = NULL;
    unsigned char px[64];
    int is_raw = 0, by, i, j, ok = 0;
    int x0 = PAD_TRIG_STEM[0], y0 = PAD_TRIG_STEM[1];            /* the box holding both strokes */
    int x1 = PAD_TRIG_BAR[2], y1 = PAD_TRIG_BAR[3];
    int bx0 = x0 >> 2, by0 = y0 >> 2;
    int bw = (x1 >> 2) - bx0 + 1, bh = (y1 >> 2) - by0 + 1;
    if (built) { memcpy(bar, kb, sizeof kb); memcpy(stem, ks, sizeof ks); return built > 0; }
    if (!dcx_block_source(dcx->p, dcx->len, PAD_LABEL_BLK, &src, &qlen, &blen, &is_raw) || blen != DCX_BLOCK) goto done;
    q = (unsigned char *)malloc(DCX_BLOCK);
    canvas = (unsigned char *)calloc((size_t)bw * 4u * (size_t)bh * 4u, 4);
    if (!q || !canvas) goto done;
    if (is_raw) memcpy(q, src, DCX_BLOCK);
    else if (gparam_fx_ooz_decode(src, qlen, q, DCX_BLOCK) != 0) goto done;
    for (j = 0; j < bh; j++)
        for (i = 0; i < bw; i++) {
            long long off = (long long)PAD_TEX + (long long)pad_block_off((unsigned)(bx0 + i), (unsigned)(by0 + j),
                                                                         PAD_TEX_W) - (long long)PAD_LABEL_BLK * DCX_BLOCK;
            unsigned char *dst = canvas + ((size_t)(j * 4) * (size_t)(bw * 4) + (size_t)(i * 4)) * 4;
            if (off < 0 || (size_t)off + 16 > DCX_BLOCK) goto done;
            if (pad_bc7_decode_block(q + (size_t)off, px)) goto done;
            for (by = 0; by < 4; by++) memcpy(dst + (size_t)by * (size_t)(bw * 4) * 4, px + by * 16, 16);
        }
    for (j = 0; j < 2; j++)
        for (i = 0; i < 5; i++)
            kb[j][i] = canvas[((size_t)(PAD_TRIG_BAR[1] - by0 * 4 + j) * (size_t)(bw * 4) +
                               (size_t)(PAD_TRIG_BAR[0] - bx0 * 4 + i)) * 4];
    for (j = 0; j < 4; j++)
        for (i = 0; i < 2; i++)
            ks[j][i] = canvas[((size_t)(PAD_TRIG_STEM[1] - by0 * 4 + j) * (size_t)(bw * 4) +
                               (size_t)(PAD_TRIG_STEM[0] - bx0 * 4 + i)) * 4];
    memcpy(bar, kb, sizeof kb);
    memcpy(stem, ks, sizeof ks);
    ok = 1;
done:
    free(q);
    free(canvas);
    built = ok ? 1 : -1;
    return ok;
}

/* The rim line is nobody's ink but its own: it is the straight run of rows measured through the middle of the box,
   and the rows within PAD_TRIG_BAND of it are left exactly as drawn -- the erase and every stamp keep out. */
static void pad_trig_band(const PadTrig *t, int *btop, int *bbot) {
    int x;
    for (x = t->x0; x <= t->x1; x++) {
        double ry = pad_rimy(t, x);
        btop[x - t->x0] = t->rim ? (int)(ry - PAD_TRIG_BAND) : t->y1 + 1;
        bbot[x - t->x0] = t->rim ? (int)(ry + PAD_TRIG_BAND) : t->y0 - 1;
    }
}

/* Erase the baked text: a row's face tone is the median of its tones above 60 outside the rim's band, and
   every pixel outside that band which is darker by PAD_TRIG_T is set to it. Returns the ink pixels. */
static int pad_trig_erase(PadCav *c, const PadTrig *t, const int *btop, const int *bbot) {
    int face[PAD_TRIG_H], y, x, i, j, ink = 0;
    for (y = t->y0; y <= t->y1; y++) {
        int v[PAD_TRIG_W], got = 0;
        for (x = t->x0; x <= t->x1 && got < PAD_TRIG_W; x++) {
            int q;
            if (y >= btop[x - t->x0] && y <= bbot[x - t->x0]) continue;   /* the rim is not face either */
            q = pad_tone(c, x, y);
            if (q > 60) v[got++] = q;
        }
        for (i = 1; i < got; i++) {                               /* insertion sort: a row is 26 values */
            int k = v[i];
            for (j = i - 1; j >= 0 && v[j] > k; j--) v[j + 1] = v[j];
            v[j + 1] = k;
        }
        face[y - t->y0] = got ? v[(got * 3) / 4] : 100;       /* the face is the row's light end, not its middle */
    }
    for (y = t->y0; y <= t->y1; y++)
        for (x = t->x0; x <= t->x1; x++) {
            int q = pad_tone(c, x, y);
            if (q < 0) return PAD_REFUSE;
            if (y >= btop[x - t->x0] && y <= bbot[x - t->x0]) continue;   /* the rim keeps its rows */
            if (q < face[y - t->y0] - PAD_TRIG_T) { pad_tset(c, x, y, face[y - t->y0]); ink++; }
        }
    return ink;
}

/* Nothing is stamped into the rows the rim occupies: a letter that would reach the line is cut off above it. */
static void pad_tstamp(PadCav *c, const PadTrig *t, const int *btop, int x, int y, int v) {
    int i = x - t->x0;
    if (i >= 0 && i <= t->x1 - t->x0 && y >= btop[i]) return;
    pad_tset(c, x, y, v);
}

/* One shoulder: erase the baked trigger, leave the rim alone, move the letter left and stamp the T.
   Returns the ink pixels erased, or PAD_REFUSE. */
static int pad_trig_side(unsigned char *q, size_t n, unsigned idx, int side, const PadDcx *dcx) {
    const PadTrig *t = &PAD_TRIG[side];
    PadCav c;
    unsigned char art[PAD_TRIG_H][PAD_TRIG_W], bar[2][5], stem[4][2], px[64];
    int btop[PAD_TRIG_W], bbot[PAD_TRIG_W], i, j, yy, ink, done = 0;
    memset(&c, 0, sizeof c);
    if (!pad_trig_strokes(bar, stem, dcx)) {
        hos_log("pad_art: the baked L's strokes are not where they were measured: trigger labels left as shipped");
        return PAD_REFUSE;
    }
    if (!pad_cav_open(&c, q, n, idx, PAD_TEX, PAD_TEX_W, t->x0, t->y0, t->x1, t->y1)) {
        hos_log("pad_art: the %s shoulder's blocks are not in this quantum: left as shipped", side ? "right" : "left");
        goto out;
    }
    for (j = 0; j <= t->ay1 - t->ay0; j++)                        /* the baked letter, before the erase */
        for (i = 0; i <= t->ax1 - t->ax0; i++) {
            int v = pad_tone(&c, t->ax0 + i, t->ay0 + j);
            if (v < 0) goto out;
            art[j][i] = (unsigned char)v;
        }
    pad_trig_band(t, btop, bbot);
    ink = pad_trig_erase(&c, t, btop, bbot);
    if (ink < PAD_TRIG_MIN || ink > PAD_TRIG_MAX) {
        hos_log("pad_art: the %s shoulder's baked trigger is %d ink pixels, not the measured picture: left as shipped",
                side ? "right" : "left", ink);
        goto out;
    }
    for (j = 0; j <= t->ay1 - t->ay0; j++)
        for (i = 0; i <= t->ax1 - t->ax0; i++) pad_tstamp(&c, t, btop, t->dx + i, t->dy + j, art[j][i]);
    for (j = 0; j < 2; j++)
        for (i = 0; i < 5; i++) pad_tstamp(&c, t, btop, t->tx + i, t->ty + j, bar[j][i]);
    for (j = 0; j < 4; j++)
        for (i = 0; i < 2; i++) pad_tstamp(&c, t, btop, t->tx + 2 + i, t->ty + 2 + j, stem[j][i]);
    for (j = 0; j < c.bh; j++)
        for (i = 0; i < c.bw; i++) {
            const PadBlk *b = &c.blk[j * c.bw + i];
            if (!b->touched) continue;
            for (yy = 0; yy < 4; yy++)
                memcpy(px + yy * 16, c.px + ((size_t)(j * 4 + yy) * (size_t)c.cw + (size_t)(i * 4)) * 4, 16);
            pad_bc7_encode_block(px, q + b->off);
            done++;
        }
    hos_log("pad_art: %s shoulder: the baked %s now reads %sT, %d ink pixels erased, %d blocks re-encoded",
            side ? "right" : "left", side ? "ZR" : "ZL", side ? "R" : "L", ink, done);
out:
    pad_cav_close(&c);
    return done ? ink : PAD_REFUSE;
}

static int pad_trig_on(void) {
    static int on = -1;
    /* HOS_PAD_ART_TRIG decides on its own when set; otherwise it follows HOS_PAD_SPLIT (ART alone keeps triggers off). */
    if (on < 0) on = getenv("HOS_PAD_ART_TRIG") ? pad_env_on("HOS_PAD_ART_TRIG") : pad_env_on("HOS_PAD_SPLIT");
    return on;
}

/* ---- The key guide ---- */

/* The same DCX carries the key guide's atlas as its second texture: 512x512, its keycaps baked as L, ZL, R, ZR and
   relabelled LB, LT, RB, RT: the baked letter moves, the T is the font's own L's strokes, the B its own R's bowls. */

#define PAD_KG_INK_R 209    /* the keycaps' ink is (209,197,191), their face (8,8,8,128) */
#define PAD_KG_INK_G 197
#define PAD_KG_INK_B 191
#define PAD_KG_BAR 3        /* the font's strokes: a 3-row bar, and a 3-pixel stem plus its 1-pixel antialiasing */
#define PAD_KG_STEM 4
#define PAD_KG_MW 16        /* the widest glyph either shape needs */
#define PAD_KG_MH 19

typedef struct { int x0, y0, x1, y1; } PadRect;
typedef struct { unsigned char cov[PAD_KG_MH][PAD_KG_MW]; int w, h; } PadKgGlyph;
static const unsigned char PAD_KG_FACE[4] = {8, 8, 8, 128};

typedef struct {
    const char *name, *now;   /* the keycap, and what it reads once repainted */
    int ox, oy;               /* the sprite's corner in the atlas */
    PadRect band;             /* the label's band: every pixel the erase may touch */
    PadRect ink;              /* the baked label's ink, as measured on the shipped atlas */
    int inkn;                 /* ... and its pixel count */
    PadRect copy;             /* the letter with its antialiasing, read before the erase */
    int dx, dy;               /* where the letter moves */
    int ex, ey;               /* where the B or T goes */
    char kind;                /* 'B' or 'T' */
    char tmpl;                /* this sprite's letter is that glyph's shape: read it before it moves */
} PadKg;

/* In this order: the R's bowl is the B's shape and the L's strokes the T's, both before they move. */
static const PadKg PAD_KG[4] = {
    {.name = "R1", .now = "RB", .ox = 64, .oy = 256, .band = {11, 18, 47, 41}, .ink = {23, 21, 37, 38}, .inkn = 128,
     .copy = {23, 20, 38, 38}, .dx = 13, .dy = 20, .ex = 31, .ey = 20, .kind = 'B', .tmpl = 1},
    {.name = "L1", .now = "LB", .ox = 0, .oy = 64, .band = {12, 18, 46, 41}, .ink = {24, 21, 36, 38}, .inkn = 74,
     .copy = {24, 21, 37, 38}, .dx = 14, .dy = 21, .ex = 30, .ey = 20, .kind = 'B', .tmpl = 0},
    {.name = "L2", .now = "LT", .ox = 0, .oy = 128, .band = {14, 20, 45, 40}, .ink = {15, 21, 44, 38}, .inkn = 171,
     .copy = {33, 23, 44, 38}, .dx = 17, .dy = 23, .ex = 31, .ey = 23, .kind = 'T', .tmpl = 1},
    {.name = "R2", .now = "RT", .ox = 64, .oy = 320, .band = {14, 20, 45, 40}, .ink = {15, 21, 44, 38}, .inkn = 200,
     .copy = {32, 23, 44, 38}, .dx = 16, .dy = 23, .ex = 31, .ey = 23, .kind = 'T', .tmpl = 0},
};

/* The ink coverage of one atlas pixel, 0..255: a keycap's glyph is one ink tone over one face tone. */
static int pad_kg_cov(const PadCav *c, int x, int y) {
    const unsigned char *p = pad_px(c, x, y);
    int v;
    if (!p || p[0] <= PAD_KG_FACE[0]) return 0;
    v = (p[0] - PAD_KG_FACE[0]) * 255 / (PAD_KG_INK_R - PAD_KG_FACE[0]);
    return v > 255 ? 255 : v;
}

/* The B: the R's top bar, bowl and middle bar, then the same bowl upside down. The R's leg is not read. */
static void pad_kg_b(PadKgGlyph *g, const PadCav *c, const PadKg *s) {
    int i, j, w = s->copy.x1 - s->copy.x0 + 1, x = s->ox + s->copy.x0, y = s->oy + s->copy.y0;
    for (j = 0; j < 11; j++)
        for (i = 0; i < w; i++) g->cov[j][i] = (unsigned char)pad_kg_cov(c, x + i, y + j);
    for (j = 0; j < 8; j++)
        for (i = 0; i < w; i++) g->cov[11 + j][i] = (unsigned char)pad_kg_cov(c, x + i, y + 8 - j);
    g->w = w;
    g->h = PAD_KG_MH;
}

/* The T: the font's L bottom bar across the top, its stem centred under it, as wide and tall as that L. */
static void pad_kg_t(PadKgGlyph *g, const PadCav *c, const PadKg *s) {
    int i, j, w = s->copy.x1 - s->copy.x0 + 1, h = s->copy.y1 - s->copy.y0 + 1;
    int x = s->ox + s->copy.x0, y = s->oy + s->copy.y0, off = (w - PAD_KG_STEM + 1) / 2;
    memset(g, 0, sizeof *g);
    for (j = 0; j < PAD_KG_BAR; j++)
        for (i = 0; i < w; i++) g->cov[j][i] = (unsigned char)pad_kg_cov(c, x + i, y + h - PAD_KG_BAR + j);
    for (j = 0; j < h - PAD_KG_BAR; j++)
        for (i = 0; i < PAD_KG_STEM; i++)
            g->cov[PAD_KG_BAR + j][off + i] = (unsigned char)pad_kg_cov(c, x + i, y + j);
    g->w = w;
    g->h = h;
}

/* One pixel of a keycap: the face, or the ink at coverage cov (straight alpha, as the shipped AA has it). */
static int pad_kg_put(PadCav *c, int x, int y, const unsigned char *rgba) {
    const unsigned char *p = pad_px(c, x, y);
    if (p && memcmp(p, rgba, 4) == 0) return 1;      /* already that pixel: no block moves for it */
    return pad_write(c, x, y, rgba);
}

static int pad_kg_ink(PadCav *c, int x, int y, int cov) {
    const int ink[3] = {PAD_KG_INK_R, PAD_KG_INK_G, PAD_KG_INK_B};
    unsigned char p[4];
    int i;
    for (i = 0; i < 3; i++) p[i] = (unsigned char)(PAD_KG_FACE[i] + (ink[i] - PAD_KG_FACE[i]) * cov / 255);
    p[3] = (unsigned char)(PAD_KG_FACE[3] + (255 - PAD_KG_FACE[3]) * cov / 255);
    return pad_kg_put(c, x, y, p);
}

/* One keycap: guard that it is the measured picture, erase its band, move the baked letter, stamp the B or
   T that joins it, re-encode every block a write touched. Returns the count, or PAD_REFUSE. */
static int pad_kg_one(unsigned char *q, size_t n, unsigned idx, const PadKg *s, PadKgGlyph *g, int make) {
    PadCav c;
    unsigned char art[PAD_KG_MH][PAD_KG_MW][4], px[64];
    int i, j, yy, ink = 0, clear = 0, blocks = 0;
    int cw = s->copy.x1 - s->copy.x0 + 1, ch = s->copy.y1 - s->copy.y0 + 1;
    int x0 = 1 << 30, y0 = 1 << 30, x1 = -1, y1 = -1;
    memset(&c, 0, sizeof c);
    if (!pad_cav_open(&c, q, n, idx, PAD_KG_TEX, PAD_KG_W, s->ox + s->band.x0, s->oy + s->band.y0,
                      s->ox + s->band.x1, s->oy + s->band.y1)) {
        hos_log("pad_art: key guide %s: its blocks are not in this DCX block: left as shipped", s->name);
        return PAD_REFUSE;
    }
    /* the band holds the measured label and nothing else: no clear pixel of the keycap's edge, and the
       label's ink exactly where it was measured -- a different atlas fails here, before anything moves */
    for (j = s->band.y0; j <= s->band.y1; j++)
        for (i = s->band.x0; i <= s->band.x1; i++) {
            const unsigned char *p = pad_px(&c, s->ox + i, s->oy + j);
            if (!p) continue;
            if (p[3] < 64) clear++;
            if (p[0] < 150 || p[3] < 250) continue;
            ink++;
            if (i < x0) x0 = i;
            if (i > x1) x1 = i;
            if (j < y0) y0 = j;
            if (j > y1) y1 = j;
        }
    if (clear || ink < s->inkn * 4 / 5 || ink > s->inkn * 5 / 4 || x0 != s->ink.x0 || y0 != s->ink.y0 ||
        x1 != s->ink.x1 || y1 != s->ink.y1) {
        hos_log("pad_art: key guide %s: the baked label is not the measured one (%d ink, %d clear pixels): "
                "left as shipped", s->name, ink, clear);
        pad_cav_close(&c);
        return PAD_REFUSE;
    }
    if (make) {
        if (s->kind == 'B') pad_kg_b(g, &c, s);
        else pad_kg_t(g, &c, s);
    }
    for (j = 0; j < ch; j++)                                  /* the letter, before the erase */
        for (i = 0; i < cw; i++) {
            const unsigned char *p = pad_px(&c, s->ox + s->copy.x0 + i, s->oy + s->copy.y0 + j);
            if (!p) { pad_cav_close(&c); return PAD_REFUSE; }
            memcpy(art[j][i], p, 4);
        }
    for (j = s->band.y0; j <= s->band.y1; j++)                 /* erase the band */
        for (i = s->band.x0; i <= s->band.x1; i++)
            if (pad_kg_put(&c, s->ox + i, s->oy + j, PAD_KG_FACE) < 0) goto refuse;
    for (j = 0; j < ch; j++)                                   /* move the letter */
        for (i = 0; i < cw; i++)
            if (pad_kg_put(&c, s->ox + s->dx + i, s->oy + s->dy + j, art[j][i]) < 0) goto refuse;
    for (j = 0; j < g->h; j++)                                 /* and stamp what joins it */
        for (i = 0; i < g->w; i++)
            if (g->cov[j][i] && pad_kg_ink(&c, s->ox + s->ex + i, s->oy + s->ey + j,
                                           g->cov[j][i]) < 0) goto refuse;
    for (j = 0; j < c.bh; j++)                                 /* re-encode what moved */
        for (i = 0; i < c.bw; i++) {
            const PadBlk *b = &c.blk[j * c.bw + i];
            if (!b->touched) continue;
            for (yy = 0; yy < 4; yy++)
                memcpy(px + yy * 16, c.px + ((size_t)(j * 4 + yy) * (size_t)c.cw + (size_t)(i * 4)) * 4, 16);
            pad_bc7_encode_block(px, q + b->off);
            blocks++;
        }
    pad_cav_close(&c);
    if (!blocks) {
        hos_log("pad_art: key guide %s: nothing moved: left as shipped", s->name);
        return PAD_REFUSE;
    }
    hos_log("pad_art: key guide %s: now reads %s, %d blocks re-encoded", s->name, s->now, blocks);
    return blocks;
refuse:
    pad_cav_close(&c);
    return PAD_REFUSE;
}

/* The four keycaps of the key guide's shoulder row. */
static int pad_kg_side(unsigned char *q, size_t n, unsigned idx) {
    PadKgGlyph b, t;
    int k, done = 0, built = 0;
    memset(&b, 0, sizeof b);
    memset(&t, 0, sizeof t);
    for (k = 0; k < 4; k++) {
        const PadKg *s = &PAD_KG[k];
        unsigned need = s->kind == 'B' ? 1u : 2u;
        int e;
        if (!s->tmpl && !(built & (int)need)) {
            hos_log("pad_art: key guide %s: the %c's shape was not read: left as shipped", s->name, s->kind);
            return PAD_REFUSE;
        }
        e = pad_kg_one(q, n, idx, s, s->kind == 'B' ? &b : &t, s->tmpl ? 1 : 0);
        if (e < 0) return PAD_REFUSE;
        if (s->tmpl) built |= (int)need;
        done += e;
    }
    return done;
}

/* ---- The key guide's -/+ prompts ---- */

/* The guide's bare - is a 20x4 bar at x 20..39 rows 28..31, its + that bar with a 4x20 stem at x 28..31 rows 20..39,
   over the (8,8,8,128) face: a pad without those keys reads Nintendo's marks, so only those families are redrawn. */
#define PAD_START_G0 18      /* the mark box: every threshold-ink pixel of the shipped - and + is inside it */
#define PAD_START_G1 41
#define PAD_START_W 24

typedef struct { const char *name; int ox, oy; PadRect ink; int inkn; } PadStartCell;

static const PadStartCell PAD_START[2] = {
    {.name = "-", .ox = 0,   .oy = 0,   .ink = {18, 28, 41, 31}, .inkn = 96},
    {.name = "+", .ox = 128, .oy = 384, .ink = {18, 18, 41, 41}, .inkn = 176},
};
static const unsigned char PAD_START_INK[4] = {PAD_KG_INK_R, PAD_KG_INK_G, PAD_KG_INK_B, 255};

/* HOS_PAD_ART_START=1 adds the prompts to the re-wrap; unset or 0 leaves the file HOS_PAD_ART alone writes. */
static int pad_start_on(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("HOS_PAD_ART_START");
        /* (IN104) unset: the prompts follow HOS_PAD_SPLIT, which already redraws the guide's other keycaps; 0 opts out. */
        on = e ? pad_env_on("HOS_PAD_ART_START") : pad_env_on("HOS_PAD_SPLIT");
    }
    return on;
}

/* The family the prompts are for, in HOS_PAD_TYPE's own numbering: the knob, else the Controls page's saved row,
   and Auto asks the host for the first pad (Xbox when there is none). */
/* (IN104) how long the Auto family may wait for the window's thread to open a pad: HOS_PAD_FAMILY_WAIT, 1500 ms. */
static int pad_family_wait_ms(void) {
    const char *e = getenv("HOS_PAD_FAMILY_WAIT");
    if (!e || !*e) return 1500;
    return atoi(e) > 0 ? atoi(e) : 0;
}

static int pad_fam(void) {
    static int fam = -1;
    int v;
    if (fam >= 0) return fam;
    v = getenv("HOS_PAD_TYPE") ? atoi(getenv("HOS_PAD_TYPE")) : hos_ini_option("controller_type", 0);
    if (v < 0) v = 0;
    if (v > 3) v = 3;
    if (v == 0) {
        int h = hos_pad_family(), waited = 0;
        const int ms = pad_family_wait_ms();
        if (!h && ms > 0) h = hos_pad_family_wait(ms, &waited);   /* (the window's thread opens it, not this one) */
        hos_log("pad_art: family %d (%s, waited %d ms)", h,
                h == HOS_PAD_FAMILY_PLAYSTATION ? "PlayStation" : h == HOS_PAD_FAMILY_SWITCH ? "Switch"
                : h == HOS_PAD_FAMILY_XBOX ? "Xbox" : "none, drawn as Xbox", waited);
        v = h == HOS_PAD_FAMILY_PLAYSTATION || h == HOS_PAD_FAMILY_SWITCH ? h : HOS_PAD_FAMILY_XBOX;
        if (!h) return v;   /* (IN104) not latched: a later atlas build may still find the pad */
    }
    fam = v;
    return fam;
}

/* One rectangle of a mark, in the box's own pixels: the ink, or the face. */
static int pad_start_rect(PadCav *c, int bx, int by, int x0, int y0, int x1, int y1, int ink) {
    int i, j;
    for (j = y0; j <= y1; j++)
        for (i = x0; i <= x1; i++)
            if (pad_kg_put(c, bx + i, by + j, ink ? PAD_START_INK : PAD_KG_FACE) < 0) return PAD_REFUSE;
    return 1;
}

/* A 3 px stroke between two box pixels: the marks' lines are short and steep, so a stamped square reads crisp. */
static int pad_start_line(PadCav *c, int bx, int by, int x0, int y0, int x1, int y1) {
    int dx = abs(x1 - x0), dy = -abs(y1 - y0), sx = x0 < x1 ? 1 : -1, sy = y0 < y1 ? 1 : -1, e = dx + dy;
    for (;;) {
        int e2 = 2 * e;
        if (pad_start_rect(c, bx, by, x0 - 1, y0 - 1, x0 + 1, y0 + 1, 1) < 0) return PAD_REFUSE;
        if (x0 == x1 && y0 == y1) return 1;
        if (e2 >= dy) { e += dy; x0 += sx; }
        if (e2 <= dx) { e += dx; y0 += sy; }
    }
}

/* The outline of a box rectangle, in the mark's 2 px stroke. */
static int pad_start_frame(PadCav *c, int bx, int by, int x0, int y0, int x1, int y1) {
    if (pad_start_rect(c, bx, by, x0, y0, x1, y0 + 1, 1) < 0) return PAD_REFUSE;
    if (pad_start_rect(c, bx, by, x0, y1 - 1, x1, y1, 1) < 0) return PAD_REFUSE;
    if (pad_start_rect(c, bx, by, x0, y0, x0 + 1, y1, 1) < 0) return PAD_REFUSE;
    return pad_start_rect(c, bx, by, x1 - 1, y0, x1, y1, 1);
}

/* Three bars: Xbox's Menu and PlayStation's Options. */
static int pad_start_bars(PadCav *c, int bx, int by) {
    int j;
    for (j = 0; j < 3; j++)
        if (pad_start_rect(c, bx, by, 2, 5 + 5 * j, 21, 7 + 5 * j, 1) < 0) return PAD_REFUSE;
    return 1;
}

/* Two square frames, the near one's face clearing the far one's overlap: Xbox's View. */
static int pad_start_view(PadCav *c, int bx, int by) {
    if (pad_start_frame(c, bx, by, 3, 3, 15, 15) < 0) return PAD_REFUSE;
    if (pad_start_rect(c, bx, by, 11, 11, 19, 19, 0) < 0) return PAD_REFUSE;
    return pad_start_frame(c, bx, by, 9, 9, 21, 21);
}

/* Three strokes fanning up from the bottom: PlayStation's Create. */
static int pad_start_fan(PadCav *c, int bx, int by) {
    if (pad_start_line(c, bx, by, 4, 20, 10, 4) < 0) return PAD_REFUSE;
    if (pad_start_line(c, bx, by, 12, 20, 12, 4) < 0) return PAD_REFUSE;
    return pad_start_line(c, bx, by, 20, 20, 14, 4);
}

/* The mark a family puts in a prompt box: Xbox View (-) and Menu (+), PlayStation Create (-) and Options (+). */
static int pad_start_draw(PadCav *c, int bx, int by, int fam, int plus) {
    if (!plus) return fam == HOS_PAD_FAMILY_PLAYSTATION ? pad_start_fan(c, bx, by) : pad_start_view(c, bx, by);
    return pad_start_bars(c, bx, by);
}

/* One prompt cell: guard it is the shipped mark, clear the box, draw the family's mark, re-encode what moved.
   Returns the blocks re-encoded, or PAD_REFUSE. */
static int pad_start_one(unsigned char *q, size_t n, unsigned idx, const PadStartCell *s, int fam) {
    PadCav c;
    unsigned char px[64];
    const char *mark = fam == HOS_PAD_FAMILY_PLAYSTATION ? (s->name[0] == '+' ? "Options" : "Create")
                                                         : (s->name[0] == '+' ? "Menu" : "View");
    int i, j, yy, ink = 0, clear = 0, blocks = 0;
    int x0 = 1 << 30, y0 = 1 << 30, x1 = -1, y1 = -1;
    int bx = s->ox + PAD_START_G0, by = s->oy + PAD_START_G0;
    memset(&c, 0, sizeof c);
    if (!pad_cav_open(&c, q, n, idx, PAD_KG_TEX, PAD_KG_W, bx, by, bx + PAD_START_W - 1, by + PAD_START_W - 1)) {
        hos_log("pad_art: key guide %s: its blocks are not in this DCX block: left as shipped", s->name);
        pad_cav_close(&c);
        return PAD_REFUSE;
    }
    /* the box holds the measured mark and nothing else: no clear pixel, and its ink exactly where it was measured,
       so a different atlas fails here, before anything moves */
    for (j = PAD_START_G0; j <= PAD_START_G1; j++)
        for (i = PAD_START_G0; i <= PAD_START_G1; i++) {
            const unsigned char *p = pad_px(&c, s->ox + i, s->oy + j);
            if (!p) continue;
            if (p[3] < 64) clear++;
            if (p[0] < 150 || p[3] < 250) continue;
            ink++;
            if (i < x0) x0 = i;
            if (i > x1) x1 = i;
            if (j < y0) y0 = j;
            if (j > y1) y1 = j;
        }
    if (clear || ink < s->inkn * 4 / 5 || ink > s->inkn * 5 / 4 || x0 != s->ink.x0 || y0 != s->ink.y0 ||
        x1 != s->ink.x1 || y1 != s->ink.y1) {
        hos_log("pad_art: key guide %s: the baked mark is not the measured one (%d ink, %d clear pixels): "
                "left as shipped", s->name, ink, clear);
        pad_cav_close(&c);
        return PAD_REFUSE;
    }
    if (pad_start_rect(&c, bx, by, 0, 0, PAD_START_W - 1, PAD_START_W - 1, 0) < 0 ||
        pad_start_draw(&c, bx, by, fam, s->name[0] == '+') < 0) goto refuse;
    for (j = 0; j < c.bh; j++)                                 /* re-encode what moved */
        for (i = 0; i < c.bw; i++) {
            const PadBlk *b = &c.blk[j * c.bw + i];
            if (!b->touched) continue;
            for (yy = 0; yy < 4; yy++)
                memcpy(px + yy * 16, c.px + ((size_t)(j * 4 + yy) * (size_t)c.cw + (size_t)(i * 4)) * 4, 16);
            pad_bc7_encode_block(px, q + b->off);
            blocks++;
        }
    pad_cav_close(&c);
    if (!blocks) {
        hos_log("pad_art: key guide %s: nothing moved: left as shipped", s->name);
        return PAD_REFUSE;
    }
    hos_log("pad_art: key guide %s: now reads %s, %d blocks re-encoded", s->name, mark, blocks);
    return blocks;
refuse:
    pad_cav_close(&c);
    return PAD_REFUSE;
}

/* The guide's two prompts: the family's marks, or the shipped Switch ones. */
static int pad_start(unsigned char *q, size_t n, unsigned idx, int fam) {
    int k, done = 0;
    if (fam == HOS_PAD_FAMILY_SWITCH) {
        hos_log("pad_art: key guide -/+: Switch family, left as shipped");
        return 0;
    }
    for (k = 0; k < 2; k++) {
        int e = pad_start_one(q, n, idx, &PAD_START[k], fam);
        if (e < 0) return PAD_REFUSE;
        done += e;
    }
    return done;
}

/* the block callback: decode the shipped block, repaint what lives in it, re-encode the blocks that moved */
static int pad_block(unsigned idx, unsigned char *dst, size_t n, void *ud) {
    PadDcx *dcx = (PadDcx *)ud;
    const unsigned char *src;
    size_t qlen = 0, blen = 0;
    int is_raw = 0, got = 0, labels, erased = 0;
    if (idx != PAD_BLOCK && idx != PAD_LABEL_BLK && !(idx == PAD_KG_IDX && (pad_trig_on() || pad_start_on())))
        return 0;
    if (!dcx_block_source(dcx->p, dcx->len, idx, &src, &qlen, &blen, &is_raw)) return 0;
    if (blen != n) return 0;
    if (is_raw) {
        memcpy(dst, src, n);
    } else if (gparam_fx_ooz_decode(src, qlen, dst, n) != 0) {
        return 0;
    }
    if (idx == PAD_KG_IDX) {                  /* the guide's keycaps follow the triggers, its -/+ the family */
        int kg = pad_trig_on() ? pad_kg_side(dst, n, idx) : 0;
        int st = pad_start_on() ? pad_start(dst, n, idx, pad_fam()) : 0;
        if (kg > 0) dcx->kg += kg;
        if (st > 0) dcx->kg += st;
        return kg > 0 || st > 0;
    }
    if (idx == PAD_BLOCK) {
        got = pad_repaint(dst, n);            /* the four face badges */
        if (got <= 0) return 0;
    }
    labels = pad_shoulder(dst, n, idx, dcx);
    if (labels < 0) return 0;
    if (pad_trig_on()) {
        int side = idx == PAD_LABEL_BLK ? 0 : 1;          /* q0 holds the left shoulder, q1 the right */
        int e = pad_trig_side(dst, n, idx, side, dcx);
        if (e > 0) erased = e;
    }
    dcx->blocks += got;
    dcx->labels += labels;
    dcx->erased += erased;
    return got + labels + erased > 0;
}

static int pad_build_once(void) {
    char src[MAX_PATH], dst[MAX_PATH], dir[MAX_PATH], tmp[MAX_PATH];
    unsigned char *file = NULL, *out = NULL;
    size_t file_len = 0, out_len, cap;
    FILE *f;
    int ok = 0;
    PadDcx rd;
    if (!hos_romfs_dir || !hos_user_dir) return 0;
    snprintf(src, sizeof src, "%s/%s", hos_romfs_dir, PAD_SRC);
    snprintf(dir, sizeof dir, "%s/%s", hos_user_dir, PAD_CACHE);
    snprintf(dst, sizeof dst, "%s/%s", dir, PAD_SRC);
    if (!read_file(src, &file, &file_len)) { hos_log("pad_art: %s: cannot be read", src); return 0; }
    if (file_len != PAD_SHIPPED || file_len < 0x18 || memcmp(file, "DCX\0", 4) != 0) {
        hos_log("pad_art: %s: %zu B, not the shipped file (%u B): left as shipped", PAD_SRC, file_len, PAD_SHIPPED);
        free(file);
        return 0;
    }
    {   /* the discs were measured on this atlas: its DCS header has to say so before anything is rewritten */
        unsigned dcs = pad_be32(file + 0x08);
        if (dcs > file_len - 12 || pad_be32(file + dcs + 4) != PAD_UNC) {
            hos_log("pad_art: %s: DCS says %u B uncompressed, not %u: left as shipped", PAD_SRC,
                    dcs > file_len - 12 ? 0u : pad_be32(file + dcs + 4), PAD_UNC);
            free(file);
            return 0;
        }
    }
    cap = file_len + 6 * DCX_BLOCK;           /* what a block rewritten raw adds, at most */
    out = (unsigned char *)malloc(cap);
    rd.p = file;
    rd.len = file_len;
    rd.blocks = 0;
    rd.labels = 0;
    rd.kg = 0;
    rd.erased = 0;
    out_len = out ? dcx_rewrap_blocks(file, file_len, out, cap, pad_block, &rd) : 0;
    if (!out_len || !rd.blocks || !rd.labels) {
        hos_log("pad_art: %s: cannot be re-wrapped (%d badge, %d label blocks), left as shipped",
                PAD_SRC, rd.blocks, rd.labels);
        free(out);
        free(file);
        return 0;
    }
    make_dirs(dst);          /* every parent of the file, not just the cache root */
    if (snprintf(tmp, sizeof tmp, "%s.tmp", dst) >= (int)sizeof tmp) {
        hos_log("pad_art: %s: path too long (%s)", PAD_SRC, dst);
    } else if ((f = fopen(tmp, "wb")) != NULL) {
        ok = fwrite(out, 1, out_len, f) == out_len;
        if (fclose(f) != 0) ok = 0;
        if (ok && !MoveFileExA(tmp, dst, MOVEFILE_REPLACE_EXISTING)) ok = 0;   /* rename: a reader never sees a short file */
        if (!ok) remove(tmp);
    }
    if (ok) hos_log("pad_art: %s: %d badge, %d label and %d keycap blocks re-encoded, %d trigger pixels erased, "
                    "%zu B -> %zu B, in %s", PAD_SRC, rd.blocks, rd.labels, rd.kg, rd.erased, file_len, out_len, dst);
    else hos_log("pad_art: %s: write failed (%s)", PAD_SRC, dst);
    free(out);
    free(file);
    return ok;
}
static int pad_build(void) {
    static volatile LONG state;   /* 0 not built, 1 building, 2 built: two first opens must not both build */
    static int good;
    if (!hos_romfs_dir || !hos_user_dir) return 0;
    if (InterlockedCompareExchange(&state, 1, 0) != 0) {
        while (state != 2) Sleep(0);   /* the other opener finishes the build; the file it writes is the one served */
        return good;
    }
    good = pad_build_once();
    state = 2;
    return good;
}

int pad_art_kg_tex(unsigned char tex[PAD_KG_BYTES]) {
    char path[MAX_PATH];
    unsigned char *file = NULL, *q = NULL;
    const unsigned char *src;
    size_t len = 0, qlen = 0, blen = 0;
    const int ours = pad_on() && pad_build();   /* else the shipped file, whose layout the offsets were measured on */
    int raw = 0, ok;
    if (!hos_romfs_dir || !hos_user_dir) return 0;
    snprintf(path, sizeof path, ours ? "%s/" PAD_CACHE "/%s" : "%s/%s", ours ? hos_user_dir : hos_romfs_dir, PAD_SRC);
    if (!read_file(path, &file, &len)) return 0;
    ok = (ours || len == PAD_SHIPPED) && len >= 0x18 && !memcmp(file, "DCX\0", 4) &&
         dcx_block_source(file, len, PAD_KG_IDX, &src, &qlen, &blen, &raw) && blen == DCX_BLOCK &&
         (q = (unsigned char *)malloc(DCX_BLOCK)) != NULL &&
         (raw ? (memcpy(q, src, DCX_BLOCK), 1) : gparam_fx_ooz_decode(src, qlen, q, DCX_BLOCK) == 0);
    if (ok) memcpy(tex, q + (PAD_KG_TEX - PAD_KG_IDX * DCX_BLOCK), DCX_BLOCK - (PAD_KG_TEX - PAD_KG_IDX * DCX_BLOCK));
    free(q);
    free(file);
    return ok;
}

int pad_art_override(const char *guest, char *out, size_t cap) {
    const char *rel;
    if (!(pad_on() || pad_kbm_on()) || !hos_user_dir) return 0;
    rel = strstr(guest, ":/");                /* "rom:/menugf/..." -> "menugf/..." */
    if (!rel) return 0;
    rel += 2;
    while (*rel == '/') rel++;
    if (strcmp(rel, PAD_SRC) != 0) return 0;
    pad_kbm_build();                          /* the atlas opens at boot: the KBM prompts' two sets are made then */
    if (!pad_on() || !pad_build()) return 0;
    snprintf(out, cap, "%s/%s/%s", hos_user_dir, PAD_CACHE, PAD_SRC);
    return GetFileAttributesA(out) != INVALID_FILE_ATTRIBUTES;
}
