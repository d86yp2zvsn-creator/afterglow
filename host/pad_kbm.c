/* pad_kbm.c: two BC7 sets of the key guide's 33 KG_UI0 cells (SB_UI0_KG_0, 11_ui0.tpf): the pad art as pad_art serves
   it, and the keyboard and mouse keys bound to the same buttons (pad_glyph.c). The guest's texture gets either. */
#include "pad_art.h"
#include "pad_glyph.h"
#include "pad_kbm.h"
#include "../gpu/vk/vk_api.h"
#include <string.h>
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

void hos_log(const char *fmt, ...);
int hos_binding(int set, int button, int slot);      /* host/nn_hid.c */
int pad_kbm_prompts(void) __attribute__((weak));     /* host/nn_hid.c: HOS_PAD_KBM or kbm_prompts; absent, off */

#define NCELL 33
/* Each cell at (x, y) * 64 px; its layout and the buttons it shows (ONE b[0]; UD up, down; LR left, right; CROSS up,
   left, down, right). Keys bypass pad_ctx_bind, so one table serves menus and gameplay. */
static const struct { const char *name; unsigned char x, y, layout; signed char b[4]; } CELL[NCELL] = {
    {"Back", 0, 0, PAD_GLYPH_ONE, {HOS_SW_MINUS}}, {"L1", 0, 1, PAD_GLYPH_ONE, {HOS_SW_L}},
    {"L2", 0, 2, PAD_GLYPH_ONE, {HOS_SW_ZL}}, {"L3", 0, 3, PAD_GLYPH_ONE, {HOS_SW_LS}},
    {"LS", 0, 4, PAD_GLYPH_CROSS, {HOS_KEY_MOVE_UP, HOS_KEY_MOVE_LEFT, HOS_KEY_MOVE_DOWN, HOS_KEY_MOVE_RIGHT}},
    {"LS_D", 0, 5, PAD_GLYPH_ONE, {HOS_KEY_MOVE_DOWN}}, {"LS_LR", 0, 6, PAD_GLYPH_LR, {HOS_KEY_MOVE_LEFT, HOS_KEY_MOVE_RIGHT}},
    {"LS_L", 0, 7, PAD_GLYPH_ONE, {HOS_KEY_MOVE_LEFT}}, {"LS_R", 1, 0, PAD_GLYPH_ONE, {HOS_KEY_MOVE_RIGHT}},
    {"LS_UD", 2, 0, PAD_GLYPH_UD, {HOS_KEY_MOVE_UP, HOS_KEY_MOVE_DOWN}}, {"LS_U", 3, 0, PAD_GLYPH_ONE, {HOS_KEY_MOVE_UP}},
    {"L_D", 4, 0, PAD_GLYPH_ONE, {HOS_SW_DOWN}}, {"L_LR", 5, 0, PAD_GLYPH_LR, {HOS_SW_LEFT, HOS_SW_RIGHT}},
    {"L_L", 6, 0, PAD_GLYPH_ONE, {HOS_SW_LEFT}}, {"L_R", 7, 0, PAD_GLYPH_ONE, {HOS_SW_RIGHT}},
    {"L_UDLR", 1, 1, PAD_GLYPH_CROSS, {HOS_SW_UP, HOS_SW_LEFT, HOS_SW_DOWN, HOS_SW_RIGHT}},
    {"L_UD", 1, 2, PAD_GLYPH_UD, {HOS_SW_UP, HOS_SW_DOWN}}, {"L_U", 1, 3, PAD_GLYPH_ONE, {HOS_SW_UP}},
    {"R1", 1, 4, PAD_GLYPH_ONE, {HOS_SW_R}}, {"R2", 1, 5, PAD_GLYPH_ONE, {HOS_SW_ZR}},
    {"R3", 1, 6, PAD_GLYPH_ONE, {HOS_SW_RS}},
    {"RS", 1, 7, PAD_GLYPH_ONE, {-1}},   /* the mouse moves the camera (as the stick, or natively): the mouse glyph */
    {"RS_D", 2, 1, PAD_GLYPH_ONE, {HOS_KEY_CAM_DOWN}}, {"RS_LR", 3, 1, PAD_GLYPH_LR, {HOS_KEY_CAM_LEFT, HOS_KEY_CAM_RIGHT}},
    {"RS_L", 4, 1, PAD_GLYPH_ONE, {HOS_KEY_CAM_LEFT}}, {"RS_R", 5, 1, PAD_GLYPH_ONE, {HOS_KEY_CAM_RIGHT}},
    {"RS_UD", 6, 1, PAD_GLYPH_UD, {HOS_KEY_CAM_UP, HOS_KEY_CAM_DOWN}}, {"RS_U", 7, 1, PAD_GLYPH_ONE, {HOS_KEY_CAM_UP}},
    {"R_D", 2, 2, PAD_GLYPH_ONE, {HOS_SW_B}}, {"R_L", 2, 3, PAD_GLYPH_ONE, {HOS_SW_Y}},
    {"R_R", 2, 4, PAD_GLYPH_ONE, {HOS_SW_A}}, {"R_U", 2, 5, PAD_GLYPH_ONE, {HOS_SW_X}},
    {"Start", 2, 6, PAD_GLYPH_ONE, {HOS_SW_PLUS}},
};

static unsigned char pad_set[PAD_KG_BYTES], kbm_set[PAD_KG_BYTES];
static int cell_vk[NCELL][4], cell_keys[NCELL];   /* what each key cell was drawn from; 1 keys, 0 the pad art */
static volatile LONG state, dirty;                /* state: 0 not built, 1 building, 2 built, 3 failed */

int pad_kbm_on(void) { return pad_kbm_prompts && pad_kbm_prompts(); }

static unsigned cell_off(int c, int i) {   /* block i of cell c's 15x15, row-major */
    return pad_block_off(CELL[c].x * 16u + (unsigned)(i % 15), CELL[c].y * 16u + (unsigned)(i / 15), 512);
}

/* The key set's cells whose binds changed since they were drawn (all of them the first time): how many were redrawn. */
static int redraw(int first) {
    static unsigned char rgba[PAD_GLYPH_PX * PAD_GLYPH_PX * 4], blocks[PAD_GLYPH_BLOCKS * 16];
    int c, i, n = 0;
    for (c = 0; c < NCELL; c++) {
        const int nb = CELL[c].layout == PAD_GLYPH_ONE ? 1 : CELL[c].layout == PAD_GLYPH_CROSS ? 4 : 2;
        int vk[4] = {0};
        for (i = 0; i < nb; i++) {   /* the first slot, or the second when the first is empty */
            vk[i] = CELL[c].b[i] < 0 ? PAD_GLYPH_MOVE : hos_binding(HOS_BIND_KEY, CELL[c].b[i], 0);
            if (!vk[i]) vk[i] = hos_binding(HOS_BIND_KEY, CELL[c].b[i], 1);
        }
        if (!first && !memcmp(vk, cell_vk[c], sizeof vk)) continue;
        memcpy(cell_vk[c], vk, sizeof vk);
        cell_keys[c] = pad_glyph_cell(CELL[c].layout, vk, rgba) == 0;   /* a key with no glyph keeps the pad art */
        if (cell_keys[c]) pad_glyph_bc7(rgba, blocks);
        for (i = 0; i < PAD_GLYPH_BLOCKS; i++)
            memcpy(kbm_set + cell_off(c, i), cell_keys[c] ? blocks + i * 16 : pad_set + cell_off(c, i), 16);
        n++;
    }
    return n;
}

int pad_kbm_build(void) {
    int c, keys = 0;
    if (!pad_kbm_on() || InterlockedCompareExchange(&state, 1, 0) != 0) return state == 2;
    if (!pad_art_kg_tex(pad_set)) {
        hos_log("pad_kbm: the key guide's atlas cannot be read: KBM prompts off");
        state = 3;
        return 0;
    }
    memcpy(kbm_set, pad_set, sizeof kbm_set);
    redraw(1);
    for (c = 0; c < NCELL; c++) keys += cell_keys[c];
    hos_log("pad_kbm: %d of %d key guide cells drawn as keys", keys, NCELL);
    InterlockedExchange(&state, 2);
    return 1;
}

int pad_kbm_apply(unsigned char *tex_base, int kbm) {
    const unsigned char *set = kbm ? kbm_set : pad_set;
    int c, i;
    if (state != 2) return -1;
    if (kbm && InterlockedExchange(&dirty, 0)) redraw(0);
    for (c = 0; c < NCELL; c++)
        for (i = 0; i < PAD_GLYPH_BLOCKS; i++) memcpy(tex_base + cell_off(c, i), set + cell_off(c, i), 16);
    return NCELL * PAD_GLYPH_BLOCKS;
}

void pad_kbm_rebind(void) { InterlockedExchange(&dirty, 1); }

int pad_kbm_dirty(void) { return dirty != 0; }
