/* pad_glyph.h: keyboard and mouse art for the key guide's 60x60 KG_UI0 cells (11_ui0's SB_UI0_KG_0), drawn in code. */
#ifndef PAD_GLYPH_H
#define PAD_GLYPH_H

#define PAD_GLYPH_PX 60
#define PAD_GLYPH_BLOCKS 225                  /* 15x15 BC7 blocks, row-major */

enum { PAD_GLYPH_ONE, PAD_GLYPH_UD, PAD_GLYPH_LR, PAD_GLYPH_CROSS };
#define PAD_GLYPH_WHEEL 0x100                 /* not key codes: the wheel and mouse movement, PAD_GLYPH_ONE only */
#define PAD_GLYPH_MOVE 0x101

/* One cell as straight-alpha RGBA. vk holds Windows key codes: ONE uses vk[0], UD up and down, LR left and right,
   CROSS up, left, down and right. Returns 0, or -1 with nothing drawn when a code has no glyph (the cell stays as is). */
int pad_glyph_cell(int layout, const int vk[4], unsigned char rgba[PAD_GLYPH_PX * PAD_GLYPH_PX * 4]);

/* The cell as BC7 blocks, through pad_bc7_encode_block. */
void pad_glyph_bc7(const unsigned char rgba[PAD_GLYPH_PX * PAD_GLYPH_PX * 4], unsigned char blocks[PAD_GLYPH_BLOCKS * 16]);
#endif
