/* pad_kbm.h: the key guide's KG_UI0 cells drawn as the bound keys (HOS_PAD_KBM=1 or kbm_prompts=1). */
#ifndef PAD_KBM_H
#define PAD_KBM_H

int pad_kbm_on(void);
/* Both sets of SB_UI0_KG_0 (the pad art as served, and the keys), once; pad_art_override calls it when the atlas opens. */
int pad_kbm_build(void);
/* Copies one set's cells (kbm 0 the pad art, else the keys) into the 512x512 BC7 block-linear texture at tex_base.
   The number of 16 B blocks written, or -1 before the build. One caller thread: a key set marked dirty is redrawn here. */
int pad_kbm_apply(unsigned char *tex_base, int kbm);
/* A key bind changed (hos_bind): the key set's changed cells are redrawn on the next pad_kbm_apply. */
void pad_kbm_rebind(void);
/* A rebind is waiting for the next pad_kbm_apply. */
int pad_kbm_dirty(void);
#endif
