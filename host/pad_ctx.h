/* pad_ctx.h: A/B swap in menus (menu_ab_swap=1, or HOS_PAD_SPLIT): menus map A/B to the printed Xbox labels, gameplay
   to the Switch positions, and a gameplay glyph is flipped to name the printed button. See pad_ctx_bind(). */
#ifndef PAD_CTX_H
#define PAD_CTX_H

int pad_split_on(void);                      /* HOS_PAD_SPLIT, else the ini's menu_ab_swap (default On); what every pad knob reads */
int pad_ctx_on(void);                        /* 1: pad_split_on() and nothing refused it (the IN10 knobs) */
int pad_ctx_menu(void);                      /* (IN104) the last completed frame: 1 menu/UI, 0 gameplay (boot reads as menu) */
int pad_ctx_bind(int sw, int fallback);      /* the physical position button sw reads in this frame's context */
void pad_ctx_ini_pad(void);                  /* nn_hid.c: the options file carried a legacy pad_a..pad_y line */
void pad_ctx_ini_done(void);                 /* nn_hid.c: the options file has been read; decides on/off and logs it */

#endif
