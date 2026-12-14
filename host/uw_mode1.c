/* uw_mode1.c: the game's ultrawide UI docs, re-wrapped at run time.  Mode 1 anchors the HUD on the wide canvas
   (UW_CSS_HUD), mode 2 moves its one root into the band (UW_CSS_HUD_M2); both fix the markers in place. */
#include "uw_mode1.h"
#include "dcx_block_serve.h"
#include "gparam_fx.h"
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifndef UW_MODE1_STANDALONE
#include "hos.h"
#include "hos_paths.h"
#include "uw_defaults.h"
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

/* the pure half compiles without the host headers (UW_MODE1_STANDALONE); there the logs go to stdout */
#ifdef UW_MODE1_STANDALONE
#define UW_LOG(...) do { printf(__VA_ARGS__); putchar('\n'); } while (0)
#else
#define UW_LOG(...) hos_log(__VA_ARGS__)
#endif
/* the reason a re-wrap was refused, for the one log line the host writes about it */
#define UW_WHY(...) do { if (why && why_cap) snprintf(why, why_cap, __VA_ARGS__); } while (0)

static const char UW_CSS_HUD[] =
    "/* PU20: mode-1 HUD anchoring for 01_000_fe_worlditem.  1vh = 10.8 px; the doc's design canvas is\n"
    "   177.778vh = 1920 px wide, the mode-1 UI canvas is 100vw = screen width at 1080 high\n"
    "   (2576 at 3440x1440).  Two groups:\n"
    "   right side (designed against the 16:9 right edge):  left: calc(100vw - (177.778vh - ownLeft))\n"
    "   centre     (designed around the 16:9 centre):       left: calc(50vw  - (88.889vh  - ownLeft))\n"
    "   Each keeps its designed distance from that reference, and at 1920 (100vw = 177.778vh, 50vw = 88.889vh)\n"
    "   every rule is exactly the element's own left: a no-op on the desktop layout.  !important beats the\n"
    "   AnimationSystem LEFT track, which is what places them today (PU16). */\n"
    "\n"
    "/* right-side group */\n"
    ".prysm_0_2_9   { left: calc(100vw -  38.797vh) !important; }   /* 070_ItemGetLog (item-get log frame)   */\n"
    ".prysm_0_2_10  { left: calc(100vw -  70.093vh) !important; }   /* 071_Itemget1stExp (first-time popup)  */\n"
    ".prysm_0_2_6_0 { left: calc(100vw -  21.945vh) !important; }   /* 001_PlayerHUD-05_KillNum (kill icons) */\n"
    ".prysm_0_2_6_1 { left: calc(100vw -  27.408vh) !important; }   /* 001_PlayerHUD-10_ExNum (ex counter)   */\n"
    ".prysm_0_2_16  { left: calc(100vw -  46.945vh) !important; }   /* 022_RegionNameS (area name, short)    */\n"
    ".prysm_0_2_17  { left: calc(100vw -  64.549vh) !important; }   /* 021_RegionNameL (area name, long)     */\n"
    "\n"
    "/* centre group */\n"
    ".prysm_0_2_6_10 { left: calc(50vw - 10.926vh) !important; }    /* 001_PlayerHUD-50_DirectionV2 (compass) */\n"
    ".prysm_0_2_8    { left: calc(50vw - 11.389vh) !important; }    /* 051_ResistGauge                        */\n"
    ".prysm_0_2_11   { left: calc(50vw - 10.926vh) !important; }    /* 050_FE_BTGauge_V3                      */\n"
    ".prysm_0_2_2    { left: calc(50vw - 26.019vh) !important; }    /* 202_C-BossHP_V3 (C-boss gauge)         */\n"
    ".prysm_0_2_3    { left: calc(50vw - 52.870vh) !important; }    /* 220_MidBossDuoHP_V4 (duo gauge)        */\n"
    ".prysm_0_2_4    { left: calc(50vw - 18.519vh) !important; }    /* 201_MidBossHP_V3 (mid-boss gauge)      */\n"
    ".prysm_0_2_5    { left: calc(50vw - 26.019vh) !important; }    /* 200_BossHP_V3 (boss gauge)             */\n"
    ".prysm_0_2_6_2 { left: calc(50vw - 87.963vh) !important; }   /* 001_PlayerHUD-70_ActionGuide (Y) Grab  */\n"
    ".prysm_0_2_6_9 { left: calc(50vw - 87.963vh) !important; }   /* PG_PhaseClock                          */\n"
    "/* (U1-2) the three children the two groups leave out, all exact no-ops at 1920: 1 is a 14.815vh box from the\n"
    "   canvas centre, 13 a 177.778vh strip (left 2.685vh inside a root at -2.685vh), 0 the 180.741vh (177.778 + 2.963). */\n"
    ".prysm_0_2_1  { left: calc(50vw -  4.722vh) !important; }\n"
    ".prysm_0_2_13 { left: calc(50vw - 86.204vh) !important; }\n"
    ".prysm_0_2_0  { width: calc(100vw + 2.963vh) !important; }\n";

static const char UW_CSS_HUD_M2[] =
    "/* mode 2: the HUD is one root, .prysm_0_2, whose children keep a fixed 1920-canvas x, so the root alone moves: band origin 50vw - 88.889vh plus its own track -2.685vh = calc(50vw - 91.574vh), inert at 1920; markers are .prysm_0_0. */\n"
    ".prysm_0_2 { left: calc(50vw - 91.574vh) !important; }\n";

static const char UW_CSS_TUTORIAL[] =
    "/* PU16 recipe, folded in unchanged: the tutorial modal's own empty sheet paints the dim as a colour box on\n"
    "   the scene root (whose filter chain has no COLOR_MATRIX), hides the letterboxed SVG dim, and centres the\n"
    "   panel with calc() - a no-op at 1920. */\n"
    "body { width: 100vw; height: 100vh; background-color: rgba(0, 0, 0, 0.5); }\n"
    ".prysm_0_0_0 { display: none; }\n"
    ".prysm_0_1 { left: calc((100vw - 168.519vh) / 2) !important; }\n";

/* (U1-22) the toast is auto-width in both modes: the plate shrinks to the message and the message keeps a
   5.185vh inset on each side, so a wrapped or short line leaves equal background on both sides. */
static const char UW_CSS_TOAST[] =
    ".prysm_0_0_0 { width: auto !important; }\n"
    ".prysm_0_0_0_0, .prysm_0_0_0_0_0_0 { width: 100% !important; }\n"
    ".WarpListDialogContent { margin-left: 0 !important; padding: 0 5.185vh 0 24.074vh !important; }\n"
    ".prysm_0_0_0_1_0, .prysm_0_0_0_1_2 { width: 0 !important; }\n"
    ".prysm_0_0_0_1_1, .prysm_0_0_0_1_1 prysm-text, .prysm_0_0_0_1_1_0 { width: auto !important; position: relative !important; }\n"
    ".prysm_0_0_0_1_1 prysm-text, .prysm_0_0_0_1_1_0 { height: auto !important; }\n"
    ".prysm_0_0_0_1_1 { max-width: 80vh !important; }\n"
    ".prysm_0_0_0_1_1_0 { padding-right: 0.185vh !important; }\n";

/* (U1-22) mode 2: the same auto-width, and the band slide that keeps the toast inside the 16:9 band. */
static const char UW_CSS_TOAST_M2[] =
    ".prysm_0_0   { transform: translateX(20.741vh) !important; }\n"
    ".prysm_0_1   { transform: translateX(20.741vh) !important; width: calc(100vw - 3.704vh) !important; }\n"
    ".prysm_0_0_0 { width: auto !important; }\n"
    ".prysm_0_0_0_0, .prysm_0_0_0_0_0_0 { width: 100% !important; }\n"
    ".WarpListDialogContent { margin-left: 0 !important; padding: 0 5.185vh !important; }\n"
    ".prysm_0_0_0_1_0, .prysm_0_0_0_1_2 { width: 0 !important; }\n"
    ".prysm_0_0_0_1_1, .prysm_0_0_0_1_1 prysm-text, .prysm_0_0_0_1_1_0 { width: auto !important; position: relative !important; }\n"
    ".prysm_0_0_0_1_1 prysm-text, .prysm_0_0_0_1_1_0 { height: auto !important; }\n"
    ".prysm_0_0_0_1_1 { max-width: 80vh !important; }\n"
    ".prysm_0_0_0_1_1_0 { padding-right: 0.185vh !important; }\n"
    ".prysm_0_1_1 { left: 5.185vh !important; width: calc(100vw - 27.778vh) !important; }\n";

/* (U1-4) LogFE: four comps pin right, two sit about the centre; a widened canvas grows right, so
   right = 177.778 - left, centred = 88.889 - left (100vw = 177.778vh at 1920). */
static const char UW_CSS_LOGFE[] =
    ".prysm_0_0 { left: calc(100vw - 66.666vh) !important; }\n"
    ".prysm_0_3 { left: calc(100vw - 50.602vh) !important; }\n"
    ".prysm_0_5 { left: calc(100vw - 6.111vh) !important; }\n"
    ".prysm_0_2 { left: calc(100vw - 24.014vh) !important; }\n"
    ".prysm_0_1 { left: calc(50vw - 47.222vh) !important; }\n"
    ".prysm_0_4 { left: calc(50vw - 83.333vh) !important; }\n";

/* (U1-23) talk (01_061): the caption band is scaled over the whole canvas in mode 1, so the two cutscene
   texts centre and the skip prompt keeps its designed gap to the right edge (no-ops at 1920). */
static const char UW_CSS_TALK[] =
    ".prysm_0_0_0 { left: 5.556vh !important; width: 100vw !important; transform: scaleY(1.125) !important; transform-origin: 0 18.495vh !important; }\n"
    ".prysm_0_0_0_0 { width: 100% !important; }\n"
    ".prysm_0_0_2, .prysm_0_0_3 { left: calc(50vw - 76.389vh) !important; }\n"
    ".prysm_0_0_4_0 { left: calc(50vw - 88.889vh) !important; }\n"
    ".prysm_0_0_4_1 { left: calc(100vw - 48.613vh) !important; }\n";

typedef struct {
    const char *src;     /* the guest path's tail, and the cache's path under <user> */
    const char *sheet;   /* the member the rules go behind: the doc's own small stylesheet */
    const char *css;     /* the rules, added after the sheet's own; a mode's too when its slot is NULL */
    const char *css_m1;  /* NULL: mode 1 gets `css`; "": mode 1 serves the doc as shipped */
    const char *css_m2;  /* NULL: mode 2 gets `css` */
    int mode2;           /* 0: this doc is served in mode 1 only */
    size_t size;         /* the shipped DCX's length ... */
    size_t usize;        /* ... and its DCS payload size: the structural gate */
} UwDoc;

static const UwDoc UW_DOCS[5] = {
    {"menugf/01_000_fe_worlditem.gamefacebnd.dcx", "css\\PinMarker_custom.css", UW_CSS_HUD, NULL, UW_CSS_HUD_M2, 1,
     97973u, 2523357u},
    {"menugf/02_130_tutorial_modal.gamefacebnd.dcx", "css\\Tutorial_Modal.css", UW_CSS_TUTORIAL, NULL, NULL, 0, 7752u,
     156283u},
    /* (U1-22, replaces the U1-3b note) mode 1 now re-wraps the toast too; mode 2 adds the band slide. */
    {"menugf/02_131_tutorial_toast.gamefacebnd.dcx", "css\\Tutorial_Toast.css", UW_CSS_TOAST, NULL, UW_CSS_TOAST_M2, 1,
     4159u, 28085u},
    /* (U1-4) the log front end is widened in mode 1 only: the right-pinned and centred compositions are re-anchored,
       the rest of the doc is unchanged. */
    {"menugf/01_002_logfe.gamefacebnd.dcx", "css\\LogFE_custom.css", UW_CSS_LOGFE, NULL, NULL, 0, 15022u, 268153u},
    /* (U1-23) talk is mode-1 only: its caption band is scaled over the whole canvas, so it has no band form. */
    {"menugf/01_061_talk.gamefacebnd.dcx", "css\\01_061_Talk_css_styles.css", UW_CSS_TALK, NULL, NULL, 0, 4351u, 48591u},
};
#define UW_DOC_N ((unsigned)(sizeof UW_DOCS / sizeof UW_DOCS[0]))

/* ---- The re-wrap (pure: no host headers) ---- */

static unsigned uw_be32(const unsigned char *p) {
    return (unsigned)p[0] << 24 | (unsigned)p[1] << 16 | (unsigned)p[2] << 8 | p[3];
}

static void uw_put_be32(unsigned char *p, unsigned v) {
    p[0] = (unsigned char)(v >> 24);
    p[1] = (unsigned char)(v >> 16);
    p[2] = (unsigned char)(v >> 8);
    p[3] = (unsigned char)v;
}

static unsigned long long uw_le64(const unsigned char *p) {
    unsigned long long v = 0;
    int i;
    for (i = 7; i >= 0; i--) v = v << 8 | p[i];
    return v;
}

static void uw_put_le64(unsigned char *p, unsigned long long v) {
    int i;
    for (i = 0; i < 8; i++) p[i] = (unsigned char)(v >> (i * 8));
}

static unsigned uw_le32(const unsigned char *p) {
    return (unsigned)p[0] | (unsigned)p[1] << 8 | (unsigned)p[2] << 16 | (unsigned)p[3] << 24;
}

/* The member names in the payload are UTF-16LE; the tail of one is `suffix` (ASCII), compared the way the
   packer's endswith did, case aside. */
static int uw_tail_is(const unsigned char *name, size_t nbytes, const char *suffix) {
    const size_t n = strlen(suffix);
    size_t i;
    if (!n || nbytes < n * 2) return 0;
    for (i = 0; i < n; i++) {
        const unsigned char *p = name + (nbytes - n * 2) + i * 2;
        if (p[1] != 0 || tolower((int)p[0]) != tolower((int)(unsigned char)suffix[i])) return 0;
    }
    return 1;
}

/* The one member whose name ends in `suffix`: its entry, payload offset and length. 0 when none or several
   match, or when its entry points past the payload. */
static int uw_member(const unsigned char *pay, size_t usize, const char *suffix, size_t *pent, size_t *poff,
                     size_t *psize) {
    unsigned count, esz, i, hits = 0;
    size_t found_ent = 0, found_off = 0, found_size = 0;
    if (usize < 0x40) return 0;
    count = uw_le32(pay + 0x0c);
    esz = uw_le32(pay + 0x20);
    if (!esz || count > 4096) return 0;
    for (i = 0; i < count; i++) {
        const size_t ent = 0x40 + (size_t)i * esz;
        size_t off, size, no, nlen;
        if (ent > usize || usize - ent < 0x24) return 0;
        size = (size_t)uw_le64(pay + ent + 8);
        off = (size_t)uw_le64(pay + ent + 0x18) & 0x0FFFFFFFu;
        no = uw_le32(pay + ent + 0x20);
        if (!no || (size_t)no + 1 >= usize) continue;
        for (nlen = 0; (size_t)no + nlen + 1 < usize; nlen += 2)
            if (pay[no + nlen] == 0 && pay[no + nlen + 1] == 0) break;
        if (!uw_tail_is(pay + no, nlen, suffix)) continue;
        if (off > usize || size > usize - off) return 0;
        found_ent = ent, found_off = off, found_size = size, hits++;
    }
    if (hits != 1) return 0;
    *pent = found_ent, *poff = found_off, *psize = found_size;
    return 1;
}

/* Payload bytes a marker edit wrote: a block is copied verbatim only when it still matches the shipped bytes, and
   an edit leaves both copies equal, so the ranges are what marks it.  Stack-local: one per re-wrap, reentrant. */
#define UW_TOUCH_MAX 32
typedef struct { size_t off[UW_TOUCH_MAX], len[UW_TOUCH_MAX]; unsigned n; } UwTouched;

static void uw_touch_reset(UwTouched *t) { t->n = 0; }

static void uw_touch_add(UwTouched *t, size_t off, size_t len) {
    if (t->n < UW_TOUCH_MAX) { t->off[t->n] = off; t->len[t->n] = len; t->n++; }
}

static int uw_touched(const UwTouched *t, size_t off, size_t len) {
    unsigned k;
    for (k = 0; k < t->n; k++)
        if (off < t->off[k] + t->len[k] && t->off[k] < off + len) return 1;
    return 0;
}

/* ---- The marker fix: one statement per marker script, replaced in place ---- */

/* style.leftVW is a percent of the picture, so a marker drifts outward with it: scale x about the picture's centre
   by 1920/pw, every replacement no longer than the bytes it replaces, so no member moves and no entry is touched. */
static const char UW_MARKER_FIND[] = "style.leftVW = left";
#define UW_MARKER_TAIL 14

/* (UA19) BiteMarker's statement has only 23 B with its newline and tabs, so the 33-byte expression has no room:
   the `let` above it scales the position and the statement adds the pivot constant back, inside their own bytes. */
static const char UW_MARKER_TIGHT_MEMBER[] = "js\\BiteMarker_custom.js";
static const char UW_MARKER_TIGHT_LET[] = "let left = g_biteMarker.PosVector[0]";

static int uw_marker_fix_on(void);
static int uw_picture_w(void);

/* The replacement for the wide statement and the tight pair: both embed the picture's width. */
static size_t uw_marker_expr_build(UwMarker *mk) {
    const int pw = uw_picture_w();
    double k = 1920.0 / (double)pw, piv = 50.0;
    int budget, prec, n;
    mk->expr_len = mk->tight_let_len = mk->tight_expr_len = 0;
    if (!uw_marker_fix_on() || pw <= 0 || pw == 1920) return 0;
    {   /* (UA19) the same linear map, written as f = k*pos, leftVW = f + pivot*(1-k) */
        const int n1 = snprintf(mk->tight_let, sizeof mk->tight_let, "let f=%.5g*g_biteMarker.PosVector[0]", k);
        const int n2 = snprintf(mk->tight_expr, sizeof mk->tight_expr, "style.leftVW=f+%.5g", piv * (1.0 - k));
        if (n1 > 0 && n2 > 0) { mk->tight_let_len = (size_t)n1; mk->tight_expr_len = (size_t)n2; }
    }
    /* (UA16) Replace from the match only: rewinding to the line start ate the indentation and the `target[0].`
       receiver.  With the newline the budget is 33 B, so "%.4g" (32 B) fits where "%.5g" does not. */
    budget = (int)sizeof UW_MARKER_FIND - 1 + UW_MARKER_TAIL - 1;
    for (prec = 5; prec >= 3; prec--) {
        n = snprintf(mk->expr, sizeof mk->expr, "style.leftVW=%.*g+(left-%.*g)*%.*g", prec, piv, prec, piv, prec, k);
        if (n > 0 && n <= budget) { mk->expr_len = (size_t)n; return mk->expr_len; }
    }
    mk->expr[0] = 0;
    return 0;
}

/* The wide statement, every occurrence: it and the whitespace after it are overwritten in place with the
   replacement and one newline, so the next statement still starts a line of its own. */
static unsigned uw_inplace_marker(UwTouched *t, const UwMarker *mk, unsigned char *pay, size_t usize) {
    const size_t fn = sizeof UW_MARKER_FIND - 1;
    size_t i = 0;
    unsigned hits = 0;
    if (!mk->expr_len) return 0;
    while (i + fn <= usize) {
        size_t we, span;
        if (memcmp(pay + i, UW_MARKER_FIND, fn) != 0) { i++; continue; }
        we = i + fn;
        while (we < usize && (pay[we] == ' ' || pay[we] == '\t' || pay[we] == '\r' || pay[we] == '\n')) we++;
        span = we - i;                     /* the statement and the whitespace after it */
        if (span >= mk->expr_len + 1) {
            memset(pay + i, ' ', span);
            memcpy(pay + i, mk->expr, mk->expr_len);
            pay[i + mk->expr_len] = '\n';
            uw_touch_add(t, i, span);
            hits++;
        }
        i = we;
    }
    return hits;
}

/* One statement replaced in place inside [p, p+n): 1 replaced, 0 no room, -1 not exactly once. */
static int uw_inplace_one(unsigned char *p, size_t n, const char *find, const char *repl, size_t rlen) {
    const size_t fn = strlen(find);
    size_t at = (size_t)-1, i, we, span;
    if (!fn || n < fn) return -1;
    for (i = 0; i + fn <= n; i++) {
        if (memcmp(p + i, find, fn) != 0) continue;
        if (at != (size_t)-1) return -1;   /* more than one: not the statement we measured */
        at = i;
    }
    if (at == (size_t)-1) return -1;
    we = at + fn;
    while (we < n && (p[we] == ' ' || p[we] == '\t' || p[we] == '\r' || p[we] == '\n')) we++;
    span = we - at;
    if (span < rlen + 1) return 0;
    memset(p + at, ' ', span);
    memcpy(p + at, repl, rlen);
    p[at + rlen] = '\n';
    return 1;
}

/* The tight statement's two replacements, in its own member: no member moves, so no entry is touched. */
static unsigned uw_inplace_marker_tight(UwTouched *t, const UwMarker *mk, unsigned char *pay, size_t usize) {
    size_t ent, off, size;
    unsigned hits;
    int a, b;
    if (!mk->tight_let_len || !mk->tight_expr_len) return 0;
    if (!uw_member(pay, usize, UW_MARKER_TIGHT_MEMBER, &ent, &off, &size)) {
        UW_LOG("uw_mode1: tight marker: no single member ends in %s", UW_MARKER_TIGHT_MEMBER);
        return 0;
    }
    a = uw_inplace_one(pay + off, size, UW_MARKER_TIGHT_LET, mk->tight_let, mk->tight_let_len);
    b = uw_inplace_one(pay + off, size, UW_MARKER_FIND, mk->tight_expr, mk->tight_expr_len);
    hits = (unsigned)(a == 1) + (unsigned)(b == 1);
    if (hits) uw_touch_add(t, off, size);   /* the member's bytes: its entry points at a copy, so it is stored */
    if (hits != 2)
        UW_LOG("uw_mode1: tight marker: `%s` %d, `%s` %d (1 replaced, 0 no room, -1 not once)", UW_MARKER_TIGHT_LET,
               a, UW_MARKER_FIND, b);
    return hits;
}

size_t uw_mode1_rewrap(const unsigned char *dcx, size_t dcx_len, const unsigned char *css, size_t css_len,
                       const char *sheet, const UwMarker *mk, unsigned char *out, size_t out_cap, unsigned *written,
                       char *why, size_t why_cap) {
    unsigned dcs, dcp, data, usize, type, nblocks = 0, i, rewrote = 0;
    unsigned char *pay = NULL, *grow = NULL;
    size_t ent = 0, sheet_off = 0, sheet_len = 0, new_usize, o, at;
    UwTouched touched;
    if (written) *written = 0;
    if (why && why_cap) why[0] = 0;
    if (!dcx || !sheet || !out || dcx_len < 0x4C || memcmp(dcx, "DCX\0", 4) != 0) return 0;
    if (!css) css_len = 0;
    if (!css_len && !(mk && mk->expr_len)) {
        UW_WHY("no rules of its own to serve");   /* the doc is left as shipped, not re-wrapped to the same bytes */
        return 0;
    }
    dcs = uw_be32(dcx + 0x08);
    dcp = uw_be32(dcx + 0x0c);
    data = uw_be32(dcx + 0x14);
    if (dcs > dcx_len - 12 || dcp > dcx_len - 8 || data < 0x4C || data > dcx_len) return 0;
    if (memcmp(dcx + dcp + 4, "KRAK", 4) != 0) return 0;          /* only the Kraken form */
    usize = uw_be32(dcx + dcs + 4);
    if (!usize || uw_be32(dcx + dcs + 8) > dcx_len - data) return 0;
    if (usize >= 0x10000000u) return 0;                           /* member offsets are 28-bit */
    if (out_cap < data || (size_t)dcs + 12 > out_cap) return 0;   /* the header copy and the DCS fields */
    if ((dcx[data] & 0x0F) != 0x0C) return 0;                     /* a Kraken stream header */
    type = (unsigned)dcx[data + 1] & 0x7F;
    pay = (unsigned char *)malloc(usize);
    if (!pay) return 0;
    /* Every shipped block has to be one compressed quantum of the size the DCS implies: a stored block is
       not a shape the rewrite copies verbatim. */
    for (i = 0;; i++) {
        const unsigned char *src;
        size_t len = 0, blen = 0;
        int is_raw = 0;
        size_t want = usize - (size_t)i * DCX_BLOCK;
        if (want > DCX_BLOCK) want = DCX_BLOCK;
        if (!dcx_block_source(dcx, dcx_len, i, &src, &len, &blen, &is_raw)) break;
        if (is_raw || blen != want || i > 4096) { free(pay); return 0; }
        if (gparam_fx_ooz_decode(src, len, pay + (size_t)i * DCX_BLOCK, blen) != 0) { free(pay); return 0; }
    }
    nblocks = i;
    if (!nblocks || (size_t)nblocks * DCX_BLOCK < usize || (size_t)(nblocks - 1) * DCX_BLOCK >= usize) {
        free(pay);
        return 0;
    }
    uw_touch_reset(&touched);
    if (mk && mk->expr_len) {   /* in place: no member moves, no entry is touched */
        const unsigned wide = uw_inplace_marker(&touched, mk, pay, usize);
        const unsigned tight = uw_inplace_marker_tight(&touched, mk, pay, usize);
        UW_LOG("uw_mode1: marker fix in place: %u statement(s) `%s`, tight %u of 2", wide, mk->expr, tight);
    }
    if (!uw_member(pay, usize, sheet, &ent, &sheet_off, &sheet_len)) {
        UW_WHY("no single member ends in %s", sheet);
        free(pay);
        return 0;
    }
    if (sheet_len > (size_t)-1 - usize - css_len) { free(pay); return 0; }
    new_usize = usize + sheet_len + css_len;
    if (new_usize > 0xFFFFFFFFu) { free(pay); return 0; }
    grow = (unsigned char *)malloc(new_usize);
    if (!grow) { free(pay); return 0; }
    memcpy(grow, pay, usize);
    memcpy(grow + usize, pay + sheet_off, sheet_len);        /* the sheet's own bytes ... */
    if (css_len) memcpy(grow + usize + sheet_len, css, css_len);   /* ... then the rules */
    {   /* point the entry at the copy: size (two fields) = sheet + rules, offset = the old payload's end */
        const unsigned long long fmt = uw_le64(pay + ent + 0x18) >> 28;
        uw_put_le64(grow + ent + 8, (unsigned long long)(sheet_len + css_len));
        uw_put_le64(grow + ent + 0x10, (unsigned long long)(sheet_len + css_len));
        uw_put_le64(grow + ent + 0x18, (fmt << 28) | (unsigned long long)usize);
    }
    /* Walk the new payload: an unchanged block keeps its shipped quantum, a changed one goes out as the
       file's own decoder type with the raw bytes (the only form that can carry a full 256 KiB block). */
    memcpy(out, dcx, data);
    o = data;
    for (at = 0, i = 0; at < new_usize; at += DCX_BLOCK, i++) {
        size_t n = new_usize - at;
        int same;
        if (n > DCX_BLOCK) n = DCX_BLOCK;
        /* (UA13 kept, U1-3) a block is copied when it still matches 'pay' - which the edits rewrote in place - and
           no edit wrote inside it: both copies carry an edit, so only the recorded ranges tell it from unchanged. */
        same = i < nblocks && at + n <= usize && memcmp(pay + at, grow + at, n) == 0 && !uw_touched(&touched, at, n);
        if (same) {
            const unsigned char *src;
            size_t len = 0, blen = 0;
            int is_raw = 0;
            if (!dcx_block_source(dcx, dcx_len, i, &src, &len, &blen, &is_raw) || is_raw) {
                UW_WHY("block %u cannot be copied", i);
                free(grow); free(pay); return 0;
            }
            if (o + len > out_cap) { free(grow); free(pay); return 0; }
            memcpy(out + o, src, len);
            o += len;
        } else {
            if (o + 2 + n > out_cap) { free(grow); free(pay); return 0; }
            out[o++] = 0xCC;                  /* restart + uncompressed */
            out[o++] = (unsigned char)type;
            memcpy(out + o, grow + at, n);
            o += n;
            rewrote++;
        }
    }
    uw_put_be32(out + 0x04, 0x00011000u);                 /* the packer's version stamp */
    uw_put_be32(out + dcs + 4, (unsigned)new_usize);      /* DCS+4: uncompressed size */
    uw_put_be32(out + dcs + 8, (unsigned)(o - data));     /* DCS+8: stream length */
    {   /* What was just written has to decode back to the payload we meant: the stream mixes shipped quanta with
           stored blocks, and a bookkeeping slip here is a corrupt doc in the game. */
        unsigned char *scratch = (unsigned char *)malloc(DCX_BLOCK);
        int ok = scratch != NULL;
        size_t chk = 0;
        for (i = 0; ok; i++) {
            const unsigned char *src;
            size_t len = 0, blen = 0;
            int is_raw = 0;
            if (i > 8192 || !dcx_block_source(out, o, i, &src, &len, &blen, &is_raw)) break;
            if (chk > new_usize || blen > new_usize - chk) { ok = 0; break; }
            if (is_raw)
                ok = len == blen && memcmp(src, grow + chk, blen) == 0;
            else
                ok = gparam_fx_ooz_decode(src, len, scratch, blen) == 0 && memcmp(scratch, grow + chk, blen) == 0;
            chk += blen;
        }
        free(scratch);
        if (!ok || chk != new_usize) {
            UW_WHY("the re-wrapped stream does not decode back (%zu of %zu B)", chk, new_usize);
            free(grow);
            free(pay);
            return 0;
        }
    }
    free(grow);
    free(pay);
    if (written) *written = rewrote;
    return o;
}

#ifndef UW_MODE1_STANDALONE
/* ---- The host half: the knob, the gate, the cache ---- */

extern const char *hos_romfs_dir, *hos_user_dir;

#define UW_CACHE "uw_mode1"
#define UW_KEY_VERSION 2u   /* 2: the key line carries the cache file's length */

/* mode 2 (HOS_UW_HUD=1): hos_render_pct.c's 0xca1c6cf8 gate widens that canvas; this file owes the doc its mode-2 rules. */
static int uw_mode2_on(void) {
    const char *e = getenv("HOS_UW_HUD");
    return e && atoi(e) != 0 && hos_uw_effective_mode() >= 2;   /* host/uw_defaults.c, Auto included */
}

static int uw_on(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("HOS_UW_MODE1");
        on = e != NULL && atoi(e) != 0;
    }
    return on;
}

/* The mode the port will run: the ini's ultrawide= or HOS_ULTRAWIDE=, as hos_render_pct.c reads it. The rules
   above are the element's own left on a 1920 canvas, so they change nothing until mode 1 is back. */
static int uw_mode1_requested(void) {
    return hos_uw_effective_mode() == 1;   /* host/uw_defaults.c */
}

static unsigned long long uw_hash(unsigned long long h, const void *p, size_t n) {
    const unsigned char *b = (const unsigned char *)p;
    size_t i;
    for (i = 0; i < n; i++) {
        h ^= b[i];
        h *= 1099511628211ull;
    }
    return h;
}

/* A value computed on first use, once: two docs may be re-wrapped at the same time (uw_build's per-doc gate). */
static int uw_lazy(volatile LONG *state, int *v, int (*compute)(void)) {
    if (InterlockedCompareExchange(state, 1, 0) == 0) {
        *v = compute();
        *state = 2;
    } else {
        while (*state != 2) Sleep(0);
    }
    return *v;
}

/* HOS_UW_MARKER_FIX=0 leaves the marker statements as shipped, for an A/B in one build.  Default on, and inert
   without a wide picture: uw_picture_w() is then 0 or 1920 and no replacement is built. */
static int uw_marker_fix_on_compute(void) {
    const char *e = getenv("HOS_UW_MARKER_FIX");
    return !(e && atoi(e) == 0);
}

static int uw_marker_fix_on(void) {
    static volatile LONG state;
    static int v;
    return uw_lazy(&state, &v, uw_marker_fix_on_compute);
}

/* The picture's width, as hos_render_pct.c's picture_w_value() resolves it: HOS_PICTURE_W, else the ultrawide width
   of a 1080-high picture when a mode is on.  0 means the picture is still the authored 1920. */
static int uw_picture_w_compute(void) {
    const char *e = getenv("HOS_PICTURE_W");
    extern float hos_aspect_ratio;
    int v;
    if (e) {
        v = atoi(e);
    } else if (hos_uw_effective_mode() >= 1 && hos_aspect_ratio > (16.0f / 9.0f) * 1.01f) {
        unsigned long long cw = ((unsigned long long)(1080.0 * (double)hos_aspect_ratio + 0.5) + 4u) & ~7ull;
        if (cw > 8192) cw = 8192;
        v = (int)cw;
    } else {
        v = 0;
    }
    return v < 64 || v > 8192 ? 0 : v;
}

static int uw_picture_w(void) {
    static volatile LONG state;
    static int v;
    return uw_lazy(&state, &v, uw_picture_w_compute);
}

/* The cache key: the source's bytes, the rules this mode serves and the three marker expressions. */
static unsigned long long uw_key(const unsigned char *file, size_t len, const UwDoc *doc, const char *css,
                                 const UwMarker *mk) {
    unsigned long long h = 14695981039346656037ull;
    const unsigned long long n = (unsigned long long)len;
    h = uw_hash(h, &n, sizeof n);
    h = uw_hash(h, file, len);
    if (css) h = uw_hash(h, css, strlen(css));
    h = uw_hash(h, doc->sheet, strlen(doc->sheet));
    h = uw_hash(h, mk->expr, mk->expr_len);
    h = uw_hash(h, mk->tight_let, mk->tight_let_len);
    h = uw_hash(h, mk->tight_expr, mk->tight_expr_len);
    return h;
}

static int uw_read_file(const char *path, unsigned char **out, size_t *len) {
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

static int uw_write_file(const char *path, const void *data, size_t len) {
    char tmp[MAX_PATH];
    FILE *f;
    int ok = 0;
    if (snprintf(tmp, sizeof tmp, "%s.%lu.tmp", path, (unsigned long)GetCurrentProcessId()) >= (int)sizeof tmp)
        return 0;
    f = fopen(tmp, "wb");
    if (!f) return 0;
    ok = fwrite(data, 1, len, f) == len;
    if (fclose(f) != 0) ok = 0;
    if (ok && !MoveFileExA(tmp, path, MOVEFILE_REPLACE_EXISTING)) ok = 0;   /* a reader never sees a short file */
    if (!ok) remove(tmp);
    return ok;
}

/* every parent of a path (never the leaf: a directory named after the file cannot be opened "wb") */
static void uw_make_dirs(const char *path) {
    char buf[MAX_PATH];
    size_t i;
    if (snprintf(buf, sizeof buf, "%s", path) >= (int)sizeof buf) return;
    for (i = 1; buf[i]; i++) if (buf[i] == '/' || buf[i] == '\\') buf[i] = '/';
    for (i = strlen(buf); i > 1 && buf[i - 1] != '/'; i--) buf[i - 1] = 0;
    for (i = 1; buf[i]; i++)
        if (buf[i] == '/') {
            buf[i] = 0;
            CreateDirectoryA(buf, NULL);
            buf[i] = '/';
        }
}

/* the length of an existing file: 0 when it cannot be read */
static int uw_file_size(const char *path, size_t *len) {
    FILE *f = fopen(path, "rb");
    long n;
    if (!f) return 0;
    if (fseek(f, 0, SEEK_END) != 0 || (n = ftell(f)) < 0) { fclose(f); return 0; }
    fclose(f);
    *len = (size_t)n;
    return 1;
}

/* is the cache current for this source and these rules? */
static int uw_cache_current(const char *key_path, const char *dst, unsigned long long key, size_t len) {
    char line[128];
    FILE *f = fopen(key_path, "rb");
    unsigned version = 0;
    unsigned long long have_len = 0, have_out = 0, have_key = 0;
    size_t out_len = 0;
    int ok = 0;
    if (!f) return 0;
    if (fgets(line, sizeof line, f) && sscanf(line, "%u %llu %llu %llx", &version, &have_len, &have_out, &have_key) == 4)
        ok = version == UW_KEY_VERSION && have_len == (unsigned long long)len && have_key == key;
    fclose(f);
    return ok && uw_file_size(dst, &out_len) && (unsigned long long)out_len == have_out;
}

static int uw_save_key(const char *key_path, unsigned long long key, size_t len, size_t out_len) {
    char line[128];
    const int n = snprintf(line, sizeof line, "%u %llu %llu %016llx\n", UW_KEY_VERSION, (unsigned long long)len,
                           (unsigned long long)out_len, key);
    return n > 0 && n < (int)sizeof line && uw_write_file(key_path, line, (size_t)n);
}

static int uw_build_once(const UwDoc *doc, const char *css) {
    char src[MAX_PATH], dst[MAX_PATH], key_path[MAX_PATH];
    unsigned char *file = NULL, *out = NULL;
    size_t len = 0, css_len, out_len, cap;
    unsigned long long key;
    unsigned rewrote = 0;
    UwMarker mk;
    int marker, ok = 0;
    char why[192];
    if (!hos_romfs_dir || !hos_user_dir) return 0;
    (void)uw_marker_expr_build(&mk);                   /* the expressions the key below hashes, whatever the doc */
    marker = doc == &UW_DOCS[0] && mk.expr_len != 0;   /* the marker scripts live in the HUD doc */
    css_len = css ? strlen(css) : 0;
    if (!css_len && !marker) {
        hos_log("uw_mode1: %s: no rules for this mode: left as shipped", doc->src);
        return 0;
    }
    if (snprintf(src, sizeof src, "%s/%s", hos_romfs_dir, doc->src) >= (int)sizeof src ||
        snprintf(dst, sizeof dst, "%s/%s/%s", hos_user_dir, UW_CACHE, doc->src) >= (int)sizeof dst ||
        snprintf(key_path, sizeof key_path, "%s.key", dst) >= (int)sizeof key_path) {
        hos_log("uw_mode1: %s: the cache path is too long: left as shipped", doc->src);
        return 0;
    }
    if (!uw_read_file(src, &file, &len)) { hos_log("uw_mode1: %s: cannot be read", src); return 0; }
    if (len != doc->size || len < 0x4C || memcmp(file, "DCX\0", 4) != 0) {
        hos_log("uw_mode1: %s: %zu B, not the shipped file (%zu B): left as shipped", doc->src, len, doc->size);
        free(file);
        return 0;
    }
    {   /* the DCS header has to name the payload these rules were measured on, before anything is rewritten */
        const unsigned dcs = uw_be32(file + 0x08);
        if (dcs > len - 12 || uw_be32(file + dcs + 4) != doc->usize) {
            hos_log("uw_mode1: %s: DCS says %u B uncompressed, not %zu: left as shipped", doc->src,
                    dcs > len - 12 ? 0u : uw_be32(file + dcs + 4), doc->usize);
            free(file);
            return 0;
        }
    }
    key = uw_key(file, len, doc, css, &mk);
    if (uw_cache_current(key_path, dst, key, len)) {
        free(file);
        return 1;                     /* the file and the rules are the ones this cache was built from */
    }
    cap = len + doc->usize + 0x40000;  /* every rewritten block adds two bytes and the payload grows by the rules */
    out = (unsigned char *)malloc(cap);
    out_len = out ? uw_mode1_rewrap(file, len, (const unsigned char *)css, css_len, doc->sheet, marker ? &mk : NULL,
                                    out, cap, &rewrote, why, sizeof why)
                  : 0;
    if (!out_len) {
        hos_log("uw_mode1: %s: cannot be re-wrapped (%s), left as shipped", doc->src, why[0] ? why : "no buffer");
        free(out);
        free(file);
        return 0;
    }
    uw_make_dirs(dst);
    ok = uw_write_file(dst, out, out_len) && uw_save_key(key_path, key, len, out_len);
    if (ok)
        hos_log("uw_mode1: %s: %s + %zu B rules, %zu B -> %zu B, %u block(s) re-wrapped, marker fix %d at pw=%d, "
                "cache %s", doc->src, doc->sheet, css_len, len, out_len, rewrote, marker, uw_picture_w(), dst);
    else
        hos_log("uw_mode1: %s: cannot write the cache (%s)", doc->src, dst);
    free(out);
    free(file);
    return ok;
}

/* one build per doc at most: two first opens must not both build (pad_art.c's pattern) */
static int uw_build(const UwDoc *doc, const char *css) {
    static volatile LONG state[UW_DOC_N];
    static int good[UW_DOC_N];
    const unsigned i = doc >= UW_DOCS && doc < UW_DOCS + UW_DOC_N ? (unsigned)(doc - UW_DOCS) : 0u;
    if (InterlockedCompareExchange(&state[i], 1, 0) != 0) {
        while (state[i] != 2) Sleep(0);
        return good[i];
    }
    good[i] = uw_build_once(doc, css);
    state[i] = 2;
    return good[i];
}

int uw_mode1_override(const char *guest, char *out, size_t cap) {
    static int said;
    const UwDoc *doc = NULL;
    const char *rel;
    unsigned i;
    const int m1 = uw_on() && uw_mode1_requested();
    const int m2 = !m1 && uw_mode2_on();
    if ((!uw_on() && !m2) || !hos_user_dir) return 0;
    if (!m1 && !m2) {
        if (!said++) hos_log("uw_mode1: neither mode 1 nor mode 2 with HOS_UW_HUD is asked for: left as shipped");
        return 0;
    }
    rel = strstr(guest, ":/");                /* "rom:/menugf/..." -> "menugf/..." */
    if (!rel) return 0;
    rel += 2;
    while (*rel == '/') rel++;
    for (i = 0; i < UW_DOC_N; i++)
        if (strcmp(rel, UW_DOCS[i].src) == 0) doc = &UW_DOCS[i];
    if (!doc || (!m1 && !doc->mode2)) return 0;   /* a mode-1-only doc is left as shipped in mode 2 */
    {   /* each mode gets its own set when the doc has one, else the doc's only set */
        const char *css = m2 ? (doc->css_m2 ? doc->css_m2 : doc->css) : (doc->css_m1 ? doc->css_m1 : doc->css);
        const char *what = !css || !*css ? "no rules, shipped"
                          : m2 ? (css == doc->css_m2 ? "band rules" : "edge rules")
                               : (css == doc->css_m1 ? "mode-1 rules" : "edge rules");
        static volatile LONG told;
        const LONG bit = (LONG)(1u << (unsigned)(doc - UW_DOCS));
        if (!(InterlockedOr(&told, bit) & bit)) hos_log("uw_mode1: %s: mode %d, %s", doc->src, m2 ? 2 : 1, what);
        if (!uw_build(doc, css)) return 0;
    }
    if (snprintf(out, cap, "%s/%s/%s", hos_user_dir, UW_CACHE, doc->src) >= (int)cap) return 0;
    return GetFileAttributesA(out) != INVALID_FILE_ATTRIBUTES;
}
#endif /* UW_MODE1_STANDALONE */
