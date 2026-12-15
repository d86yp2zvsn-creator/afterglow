/* pad_glyph.c: keycaps, a stroke font and mouse glyphs in the style of the shipped KG_UI0 cells: face (8,8,8,128),
   a 2 px (209,197,191) outline and ink, a faint shadow outside. Everything is coverage first, colour last. */
#include <math.h>
#include <string.h>
#include "pad_art.h"
#include "pad_glyph.h"

#define N PAD_GLYPH_PX

typedef struct { float sh[N * N], face[N * N], ink[N * N]; } Cov;

static float clamp01(float v) { return v < 0 ? 0 : v > 1 ? 1 : v; }
static void put(float *b, int i, float v) { if (v > b[i]) b[i] = v; }

/* Signed distance from (px,py) to a rounded rectangle, negative inside. */
static float rr_dist(float px, float py, float x0, float y0, float x1, float y1, float r) {
    float qx = fabsf(px - (x0 + x1) * 0.5f) - ((x1 - x0) * 0.5f - r);
    float qy = fabsf(py - (y0 + y1) * 0.5f) - ((y1 - y0) * 0.5f - r);
    float ox = qx > 0 ? qx : 0, oy = qy > 0 ? qy : 0, in = qx > qy ? qx : qy;
    return sqrtf(ox * ox + oy * oy) + (in < 0 ? in : 0) - r;
}

/* A keycap (or a mouse's body): face inside, an outline `line` px wide along the inner edge, shadow outside. */
static void cap(Cov *c, float x0, float y0, float x1, float y1, float r, float line) {
    int i, j;
    for (j = 0; j < N; j++)
        for (i = 0; i < N; i++) {
            float d = rr_dist(i + 0.5f, j + 0.5f, x0, y0, x1, y1, r);
            put(c->face, j * N + i, clamp01(0.5f - d));
            put(c->ink, j * N + i, clamp01(0.5f - d) - clamp01(0.5f - d - line));
            put(c->sh, j * N + i, 0.09f * clamp01(1.0f - d / 2.5f));
        }
}

/* A round-capped stroke from a to b, w px wide; a == b is a dot. */
static void seg(Cov *c, float ax, float ay, float bx, float by, float w) {
    float dx = bx - ax, dy = by - ay, ll = dx * dx + dy * dy;
    int i, j;
    for (j = 0; j < N; j++)
        for (i = 0; i < N; i++) {
            float px = i + 0.5f - ax, py = j + 0.5f - ay, t = ll > 0 ? clamp01((px * dx + py * dy) / ll) : 0;
            float ex = px - t * dx, ey = py - t * dy;
            put(c->ink, j * N + i, clamp01(w * 0.5f + 0.5f - sqrtf(ex * ex + ey * ey)));
        }
}

static void arrow(Cov *c, float ax, float ay, float bx, float by, float head, float w) {
    float dx = bx - ax, dy = by - ay, l = sqrtf(dx * dx + dy * dy);
    dx /= l, dy /= l;
    seg(c, ax, ay, bx, by, w);
    seg(c, bx, by, bx - head * (dx - dy), by - head * (dy + dx), w);
    seg(c, bx, by, bx - head * (dx + dy), by - head * (dy - dx), w);
}

/* ---- The stroke font: x 0..8, y 0..12 (the cap height) with digits 0-9 then a-d, polylines split by spaces ---- */

static const struct { char ch; const char *s; } FONT[] = {
    {'A', "0c408c 1878"}, {'B', "000c 005072745606 0666888a6c0c"}, {'C', "826020020a2c6c8a"},
    {'D', "0c005083895c0c"}, {'E', "80000c8c 0666"}, {'F', "80000c 0666"}, {'G', "826020020a2c6c8a8656"},
    {'H', "000c 808c 0686"}, {'I', "000c"}, {'J', "606a4c2c0a"}, {'K', "000c 8007 358c"}, {'L', "000c8c"},
    {'M', "0c0047808c"}, {'N', "0c008c80"}, {'O', "2060828a6c2c0a0220"}, {'P', "0c006082846606"},
    {'Q', "2060828a6c2c0a0220 598c"}, {'R', "0c006082846606 468c"}, {'S', "82602002042666888a6c2c0a"},
    {'T', "0080 404c"}, {'U', "000a2c6c8a80"}, {'V', "004c80"}, {'W', "002c446c80"}, {'X', "008c 800c"},
    {'Y', "0046 8046 464c"}, {'Z', "00800c8c"},
    {'0', "2060828a6c2c0a0220 2963"}, {'1', "12404c"}, {'2', "02206082840c8c"}, {'3', "01206082846636 66888a6c2c0b"},
    {'4', "6c600888"}, {'5', "80000565878a6c2c0b"}, {'6', "7030030a2c6c8a88662608"}, {'7', "00803c"},
    {'8', "206082846626040220 2666888a6c2c0a0826"}, {'9', "1c5c898260200204266684"},
    {';', "44 4a3d"}, {'=', "1575 1979"}, {',', "4a3d"}, {'-', "1777"}, {'.', "4c"}, {'/', "800c"},
    {'`', "1032"}, {'[', "40000c4c"}, {'\\', "008c"}, {']', "00404c0c"}, {'\'', "4043"}, {'*', "4147 1276 1672"},
    {'+', "434b 0787"},
    {'\1', "4c40 134073"}, {'\2', "404c 194c79"}, {'\3', "8606 330639"}, {'\4', "0686 538659"},   /* up down left right */
};

static const char *glyph(char ch) {
    unsigned k;
    for (k = 0; k < sizeof FONT / sizeof *FONT; k++)
        if (FONT[k].ch == ch) return FONT[k].s;
    return NULL;
}

static int unit(char ch) { return ch <= '9' ? ch - '0' : ch - 'a' + 10; }

/* A glyph's ink extent in x, in font units. */
static void glyph_x(const char *g, int *x0, int *x1) {
    *x0 = 99, *x1 = -1;
    for (; *g; g++) {
        int x;
        if (*g == ' ') continue;
        x = unit(*g++);
        if (x < *x0) *x0 = x;
        if (x > *x1) *x1 = x;
    }
}

/* A label centred on (cx,cy), as large as maxw x maxh allows (cap height 18 px at most, stroke 3 px down to 1.6). */
static int text(Cov *c, const char *s, float cx, float cy, float maxw, float maxh) {
    float wu = 0, u, w = 3, x;
    int n, x0, x1, pass;
    for (n = 0; s[n]; n++) {
        const char *g = glyph(s[n]);
        if (!g) return -1;
        glyph_x(g, &x0, &x1);
        wu += (float)(x1 - x0) + (n ? 3 : 0);
    }
    for (pass = 0, u = 0; pass < 2; pass++) {             /* the stroke widens the ink: size twice, stroke from the first */
        u = (maxh - w) / 12;
        if (wu > 0 && (maxw - w) / wu < u) u = (maxw - w) / wu;
        w = u * 2;
        w = w > 3 ? 3 : w < 1.6f ? 1.6f : w;
    }
    x = cx - wu * u * 0.5f;
    for (; *s; s++) {
        const char *g = glyph(*s);
        float px = 0, py = 0;
        int first = 1;
        glyph_x(g, &x0, &x1);
        for (; *g; g++) {
            float qx, qy;
            if (*g == ' ') { first = 1; continue; }
            qx = x + (float)(unit(g[0]) - x0) * u, qy = cy + (float)(unit(g[1]) - 6) * u;
            g++;
            if (first || g[1] == ' ' || !g[1]) seg(c, qx, qy, first ? qx : px, first ? qy : py, w);   /* dots, ends */
            if (!first) seg(c, px, py, qx, qy, w);
            px = qx, py = qy, first = 0;
        }
        x += (float)(x1 - x0 + 3) * u;
    }
    return 0;
}

/* ---- Keys ---- */

static const char *label(int vk, char tmp[4]) {
    static const struct { unsigned char vk; const char *s; } T[] = {
        {0x05, "M4"}, {0x06, "M5"}, {0x08, "BKSP"}, {0x09, "TAB"}, {0x0D, "ENTER"}, {0x10, "SHIFT"}, {0x11, "CTRL"},
        {0x12, "ALT"}, {0x14, "CAPS"}, {0x1B, "ESC"}, {0x20, "SPACE"}, {0x21, "PGUP"}, {0x22, "PGDN"}, {0x23, "END"},
        {0x24, "HOME"}, {0x25, "\3"}, {0x26, "\1"}, {0x27, "\4"}, {0x28, "\2"}, {0x2D, "INS"}, {0x2E, "DEL"},
        {0x6A, "N*"}, {0x6B, "N+"}, {0x6D, "N-"}, {0x6E, "N."}, {0x6F, "N/"}, {0xA0, "LSHIFT"}, {0xA1, "RSHIFT"},
        {0xA2, "LCTRL"}, {0xA3, "RCTRL"}, {0xA4, "LALT"}, {0xA5, "RALT"}, {0xBA, ";"}, {0xBB, "="}, {0xBC, ","},
        {0xBD, "-"}, {0xBE, "."}, {0xBF, "/"}, {0xC0, "`"}, {0xDB, "["}, {0xDC, "\\"}, {0xDD, "]"}, {0xDE, "'"},
    };
    unsigned k;
    memset(tmp, 0, 4);
    if ((vk >= 'A' && vk <= 'Z') || (vk >= '0' && vk <= '9')) { tmp[0] = (char)vk; return tmp; }
    if (vk >= 0x60 && vk <= 0x69) { tmp[0] = 'N', tmp[1] = (char)('0' + vk - 0x60); return tmp; }
    if (vk >= 0x70 && vk <= 0x7B) {
        tmp[0] = 'F', tmp[1] = (char)(vk - 0x70 >= 9 ? '1' : '1' + vk - 0x70);
        if (vk - 0x70 >= 9) tmp[2] = (char)('0' + vk - 0x70 - 9);
        return tmp;
    }
    for (k = 0; k < sizeof T / sizeof *T; k++)
        if (T[k].vk == vk) return T[k].s;
    return NULL;
}

/* A mouse in the box: buttons split at 42% of its height; 1, 2 or 4 (VK_LBUTTON, RBUTTON, MBUTTON) inks that one. */
static void mouse(Cov *c, float x0, float y0, float x1, float y1, int which) {
    float mx = (x0 + x1) * 0.5f, sy = y0 + (y1 - y0) * 0.42f, line = x1 - x0 >= 20 ? 2 : 1.5f;
    int i, j;
    cap(c, x0, y0, x1, y1, (x1 - x0) * 0.5f, line);
    seg(c, x0, sy, x1, sy, line);
    seg(c, mx, y0, mx, sy, line);
    if (which == 1 || which == 2)
        for (j = 0; j < N; j++)
            for (i = 0; i < N; i++) {
                float px = i + 0.5f, py = j + 0.5f;
                if (py < sy && (which == 1 ? px < mx : px > mx))
                    put(c->ink, j * N + i, clamp01(0.5f - rr_dist(px, py, x0, y0, x1, y1, (x1 - x0) * 0.5f)));
            }
    if (which == 4) seg(c, mx, y0 + (sy - y0) * 0.3f, mx, y0 + (sy - y0) * 0.75f, (x1 - x0) * 0.2f);
}

static int is_mouse(int vk) { return vk == 1 || vk == 2 || vk == 4; }

/* One key in a box: a mouse for its buttons, else a keycap with its label. */
static int key(Cov *c, float x0, float y0, float x1, float y1, int vk) {
    char tmp[4];
    const char *s;
    float w = x1 - x0, h = y1 - y0, pad = w * 0.12f > 4 ? w * 0.12f : 4;
    if (is_mouse(vk)) {
        float mw = w * 0.6f < h * 0.55f ? w * 0.6f : h * 0.55f, cx = (x0 + x1) * 0.5f;
        mouse(c, cx - mw * 0.5f, y0, cx + mw * 0.5f, y1, vk);
        return 0;
    }
    if (!(s = label(vk, tmp))) return -1;
    cap(c, x0, y0, x1, y1, h < 30 ? 4 : 8, h < 30 ? 1.5f : 2);
    return text(c, s, (x0 + x1) * 0.5f, (y0 + y1) * 0.5f, w - 2 * pad, h * 0.5f > 18 ? 18 : h * 0.5f);
}

static int ok(int vk) { char tmp[4]; return is_mouse(vk) || (vk > 0 && vk < 256 && label(vk, tmp)); }

static int draw(Cov *c, int layout, const int *vk) {
    switch (layout) {
    case PAD_GLYPH_ONE:
        if (vk[0] == PAD_GLYPH_WHEEL) {
            mouse(c, 10, 8, 36, 52, 4);
            arrow(c, 48, 22, 48, 8, 5, 2.5f);
            arrow(c, 48, 38, 48, 52, 5, 2.5f);
            return 0;
        }
        if (vk[0] == PAD_GLYPH_MOVE) {
            mouse(c, 22, 17, 38, 43, 0);
            arrow(c, 30, 13, 30, 3, 4, 2.5f);
            arrow(c, 30, 47, 30, 57, 4, 2.5f);
            arrow(c, 17, 30, 4, 30, 4, 2.5f);
            arrow(c, 43, 30, 56, 30, 4, 2.5f);
            return 0;
        }
        if (!ok(vk[0])) return -1;
        if (is_mouse(vk[0])) { mouse(c, 17, 6, 43, 54, vk[0]); return 0; }
        return key(c, 2.5f, 6, 57.5f, 54, vk[0]);
    case PAD_GLYPH_UD:
        if (!ok(vk[0]) || !ok(vk[1])) return -1;
        return key(c, 13, 2, 47, 29, vk[0]) | key(c, 13, 31, 47, 58, vk[1]);
    case PAD_GLYPH_LR:
        if (!ok(vk[0]) || !ok(vk[1])) return -1;
        return key(c, 2, 13, 29, 47, vk[0]) | key(c, 31, 13, 58, 47, vk[1]);
    case PAD_GLYPH_CROSS:
        if (!ok(vk[0]) || !ok(vk[1]) || !ok(vk[2]) || !ok(vk[3])) return -1;
        return key(c, 21, 11.5f, 39, 29.5f, vk[0]) | key(c, 2, 30.5f, 20, 48.5f, vk[1]) |
               key(c, 21, 30.5f, 39, 48.5f, vk[2]) | key(c, 40, 30.5f, 58, 48.5f, vk[3]);
    }
    return -1;
}

int pad_glyph_cell(int layout, const int vk[4], unsigned char rgba[N * N * 4]) {
    static Cov c;   /* 43 KB: not on the stack; callers build cells one at a time */
    static const float SH = 16, FACE = 8, INK[3] = {209, 197, 191};
    int i, k;
    memset(&c, 0, sizeof c);
    if (draw(&c, layout, vk) < 0) return -1;
    for (i = 0; i < N * N; i++) {   /* premultiplied: shadow, then face over it, then ink over both */
        float ai = c.ink[i], af = c.face[i] * (128.0f / 255.0f), as = c.sh[i] * (1 - c.face[i]);
        float a = ai + (af + as * (1 - af)) * (1 - ai);
        for (k = 0; k < 3; k++) {
            float p = INK[k] * ai + (FACE * af + SH * as * (1 - af)) * (1 - ai);
            rgba[i * 4 + k] = (unsigned char)(a > 0 ? p / a + 0.5f : 0);
        }
        rgba[i * 4 + 3] = (unsigned char)(a * 255 + 0.5f);
    }
    return 0;
}

void pad_glyph_bc7(const unsigned char rgba[N * N * 4], unsigned char blocks[PAD_GLYPH_BLOCKS * 16]) {
    unsigned char px[64];
    int bx, by, y;
    for (by = 0; by < N / 4; by++)
        for (bx = 0; bx < N / 4; bx++) {
            for (y = 0; y < 4; y++) memcpy(px + y * 16, rgba + ((by * 4 + y) * N + bx * 4) * 4, 16);
            pad_bc7_encode_block(px, blocks + (by * (N / 4) + bx) * 16);
        }
}
