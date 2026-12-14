/* pad_ctx.h: HOS_PAD_SPLIT=1 -- menus map the face buttons to the printed Xbox labels, gameplay to the Switch
   positions, and a gameplay glyph is flipped to name the printed button. Off by default; see pad_ctx_bind(). */
#ifndef PAD_CTX_H
#define PAD_CTX_H

int pad_ctx_on(void);                        /* 1: the knob is on and nothing refused it (an ini pad_a..pad_y, the IN10 knobs) */
int pad_ctx_menu(void);                      /* (IN104) the last completed frame: 1 menu/UI, 0 gameplay (boot reads as menu) */
int pad_ctx_bind(int sw, int fallback);      /* the physical position button sw reads in this frame's context */
void pad_ctx_ini_pad(void);                  /* nn_hid.c: the options file carried a pad_a/pad_b/pad_x/pad_y line */
void pad_ctx_ini_done(void);                 /* nn_hid.c: the options file has been read; decides on/off and logs it */

#endif
