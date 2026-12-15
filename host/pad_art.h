/* pad_art.h: the Controller Settings pad picture with Xbox face positions, behind HOS_PAD_ART=1. */
#ifndef PAD_ART_H
#define PAD_ART_H
#include <stddef.h>

/* nn_fs.c asks this for every file the game opens (alt_files.c). Nonzero with a path in out when the
   file is the pad atlas and HOS_PAD_ART=1: the re-wrapped copy is then served in place of the game's. */
int pad_art_override(const char *guest, char *out, size_t cap);

/* host/pad_bc7.cpp: one BC7 block, decoded (the vendored third_party/bc7decomp) and encoded (the
   renderer's rx::bc7_encode). pad_art.c repaints the atlas one block at a time through these. */
int pad_bc7_decode_block(const unsigned char block[16], unsigned char rgba[64]);
void pad_bc7_encode_block(const unsigned char rgba[64], unsigned char block[16]);

/* The key guide's atlas (SB_UI0_KG_0, 512x512 BC7) as served: pad_art's repaint when on, else the shipped one. Its last
   0xa0 B (the next DCX block, no KG cell) stay as they were. 1 when read. */
#define PAD_KG_BYTES 0x40000u
int pad_art_kg_tex(unsigned char tex[PAD_KG_BYTES]);
/* Linear BC7 block (bx, by) -> its byte offset in a block-linear texture w pixels wide. */
unsigned pad_block_off(unsigned bx, unsigned by, unsigned w);
#endif
