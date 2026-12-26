/* pad_ctx.c: A/B swap in menus -- one pad, two contexts (pad_ctx.h): the menu latch comes from the pad getter
   0x84788ae8's ask cycle, the A/B glyph flip from 0x80989414's arg3 bit 0; refused beside IN10. */
#include "pad_ctx.h"
#include "pad_lastdev.h"
#include "hos.h"
#include "hos_paths.h"
#include <stdio.h>
#include <stdlib.h>
#include <windows.h>   /* LONG64 */
#include "../gpu/vk/vk_api.h"

extern volatile LONG64 hos_present_count;

/* the four face buttons: guest HOS_SW_A/B/X/Y (0..3) */
static const signed char pc_label[HOS_SW_Y + 1]  = { HOS_PAD_SOUTH, HOS_PAD_EAST, HOS_PAD_NORTH, HOS_PAD_WEST };
static const signed char pc_switch[HOS_SW_Y + 1] = { HOS_PAD_EAST, HOS_PAD_SOUTH, HOS_PAD_NORTH, HOS_PAD_WEST };

static int pc_state = -1;     /* -1 undecided, 0 off, 1 on */
static int pc_ini_pad;        /* the options file carried a pad_<button> line */
static int pc_ini_read;       /* ... and has been read */

/* the IN22 cycle gate: the frame's asks, and the verdict of the last completed frame */
static const unsigned char pc_cyc[16] = { 13, 12, 0, 1, 3, 2, 14, 15, 5, 4, 11, 10, 7, 6, 9, 8 };
static uint64_t pc_pres = ~0ULL;   /* the present the current run of asks belongs to */
static unsigned pc_pos, pc_asks, pc_ui;   /* progress in the cycle, asks this frame, asks past the cycle */
static volatile LONG pc_menu = 1;         /* the last completed frame: 1 menu/UI, 0 gameplay (boot reads as menu) */
static uint64_t pc_frames, pc_menu_frames;   /* totals for the periodic report */
static uint64_t pc_menus;                    /* latch changes, and the lines printed for them */
static int pc_log = -1;   /* HOS_PAD_SPLIT_LOG=0 quiets the transition and report lines (they are capped anyway) */

static int pc_env_int(const char *name) {
    const char *e = getenv(name);
    if (!e || !*e) return 0;
    char *end = NULL;
    const long n = strtol(e, &end, 0);
    return end && !*end && n != 0;
}
/* HOS_PAD_SPLIT when non-empty, else the ini's menu_ab_swap (default On); the one switch every pad knob reads */
int pad_split_on(void) {
    static int v = -1;
    if (v >= 0) return v;
    const char *e = getenv("HOS_PAD_SPLIT");
    const int want = e && *e ? pc_env_int("HOS_PAD_SPLIT") : hos_ini_option("menu_ab_swap", 1) != 0;
    if (want && (pc_env_int("HOS_PAD_MENU_SWAP") || pc_env_int("HOS_GLYPH_SWAP"))) {
        hos_log("pad_ctx: A/B swap in menus refused: HOS_PAD_MENU_SWAP/HOS_GLYPH_SWAP are set, and this knob owns"
                " both halves (the menu mask and the gameplay glyphs)");
        return v = 0;
    }
    return v = want;
}

static void pc_decide(void) {
    int v = 1;
    {   /* the measurement lines: on unless asked off */
        const char *e = getenv("HOS_PAD_SPLIT_LOG");
        pc_log = !(e && *e == '0');
    }
    if (!pad_split_on()) {
        v = 0;
    } else if (pc_ini_pad) {
        hos_log("pad_ctx: ignoring afterglow_options.ini's legacy pad_a..pad_y lines: A/B swap in menus owns the"
                " four face buttons");
    }
    if (v)
        hos_log("pad_ctx: on: menus A(south) B(east) by the printed label, X(north) Y(west) and gameplay A(east)"
                " B(south) X(north) Y(west) by the Switch position, gameplay glyphs flipped to name the printed button");
    pc_state = v;
}

void pad_ctx_ini_pad(void) { pc_ini_pad = 1; }
void pad_ctx_ini_done(void) {
    pc_ini_read = 1;
    if (pc_state < 0) pc_decide();
}

int pad_ctx_on(void) {
    if (pc_state < 0) {
        if (!pc_ini_read) return 0;   /* (the options file is read at the first pad read, before the first ask) */
        pc_decide();
    }
    return pc_state == 1;
}

/* (IN104) the last completed frame's verdict, for the key-guide remap: 1 menu/UI, 0 gameplay. */
int pad_ctx_menu(void) { return InterlockedCompareExchange(&pc_menu, 0, 0) != 0; }

int pad_ctx_bind(int sw, int fallback) {
    if (!pad_ctx_on() || sw < 0 || sw > HOS_SW_Y) return fallback;
    return (int)(InterlockedCompareExchange(&pc_menu, 0, 0) ? pc_label[sw] : pc_switch[sw]);
}

static void pc_frame_close(void) {
    const int ui = pc_ui != 0;
    pc_frames++;
    if (ui) pc_menu_frames++;
    if (ui != (InterlockedCompareExchange(&pc_menu, 0, 0) != 0)) {
        InterlockedExchange(&pc_menu, ui);
        if (pc_log && pc_menus++ < 400)
            hos_log("pad_ctx: %s frame (asks %u, ui asks %u) present %llu", ui ? "menu" : "gameplay", pc_asks, pc_ui,
                    (unsigned long long)pc_pres);
    }
}

/* the pad getter (host/nn_hid.c ENTRY_HOOK 0x84788ae8 calls this once per ask): one step of the cycle */
void pad_ctx_ask(uint64_t id) {
    if (!pad_ctx_on()) return;
    const uint64_t pres = (uint64_t)InterlockedCompareExchange64(&hos_present_count, 0, 0);
    if (pres != pc_pres) {
        if (pc_pres != ~0ULL) pc_frame_close();
        pc_pres = pres;
        pc_pos = 0;
        pc_asks = 0;
        pc_ui = 0;
    }
    if (id == 13ULL) pc_pos = 1;                       /* the cycle restarts here, in gameplay and in the UI alike */
    else if (pc_pos == 16) pc_ui++;                    /* past the 16: the UI's burst */
    else if (id == pc_cyc[pc_pos]) pc_pos++;
    if (pc_asks == 0 && (pc_frames & 511) == 0 && pc_log)   /* (IN96) pc_asks is unsigned: test before the increment */
        hos_log("pad_ctx: report frames %llu menu frames %llu latch %d present %llu",
                (unsigned long long)pc_frames, (unsigned long long)pc_menu_frames,
                (int)InterlockedCompareExchange(&pc_menu, 0, 0), (unsigned long long)pres);
    pc_asks++;
}

/* the glyph drawer: arg2 picks the style (0, 0xa, 0x14), arg3 bit 0 picks 0xb2fd or 0xb2fe */
ENTRY_HOOK(0x80989414) {
    const uint64_t var = c->x[2] & 0xff, sel = c->x[3] & 1;
    const uint64_t off = var == 1 ? 0xaULL : var == 2 ? 0x14ULL : 0;
    static uint64_t seen[64];
    static int n_seen, live;
    if (pad_ctx_on()) {
        const int menu = InterlockedCompareExchange(&pc_menu, 0, 0) != 0;
        if (!live) {
            live = 1;
            hos_log("pad_ctx: glyph hook live (lr %#llx x1 %#llx var %llu sel %llu %s)", (unsigned long long)c->x[30],
                    (unsigned long long)c->x[1], (unsigned long long)var, (unsigned long long)sel,
                    menu ? "menu frame, not flipped" : "gameplay frame, flipping");
        }
        if (pc_log) {   /* (measurement) one line per new call site and style: what this hook is asked for at all */
            const uint64_t key = (c->x[30] & 0xffffffULL) | ((c->x[1] & 0xffffULL) << 24) | (var << 40) | (sel << 48);
            int i, dup = 0;
            for (i = 0; i < n_seen; i++)
                if (seen[i] == key) { dup = 1; break; }
            if (!dup && n_seen < 64) {
                seen[n_seen++] = key;
                hos_log("pad_ctx glyph: lr %#llx x1 %#llx var %llu sel %llu id %#llx present %llu",
                        (unsigned long long)c->x[30], (unsigned long long)c->x[1], (unsigned long long)var,
                        (unsigned long long)sel, (unsigned long long)((sel ? 0xb2feULL : 0xb2fdULL) + off),
                        (unsigned long long)InterlockedCompareExchange64(&hos_present_count, 0, 0));
            }
        }
        if (!menu && !pad_kbm_live()) c->x[3] ^= 1;
    }
    return 0;
}

ENTRY_HOOK(0x84788ae8) {
    if (pad_ctx_on()) pad_ctx_ask(c->x[1]);
    return 0;
}
