/* pad_lastdev.h: the device the player used last (host/nn_hid.c), HOS_PAD_KBM=1 or afterglow_options.ini kbm_prompts=1.
   0 unknown, PAD_LASTDEV_KBM, or PAD_LASTDEV_PAD0 + HOS_PAD_FAMILY_*; the generation changes with every switch. */
#ifndef PAD_LASTDEV_H
#define PAD_LASTDEV_H
#include <stdint.h>
#define PAD_LASTDEV_KBM 1
#define PAD_LASTDEV_PAD0 2
int pad_lastdev(void);   /* (HOS_PAD_LASTDEV=kbm|pad forces it, for tests) */
uint32_t pad_lastdev_gen(void);
int pad_kbm_prompts(void);   /* HOS_PAD_KBM, else afterglow_options.ini kbm_prompts */
/* KBM prompts on and the keyboard/mouse used last: the pad's per-call glyph swaps stay off */
static inline int pad_kbm_live(void) { return pad_kbm_prompts() && pad_lastdev() == PAD_LASTDEV_KBM; }
#endif
