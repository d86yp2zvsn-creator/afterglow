/* alt_files.c: see alt_files.h. The features are weak so that a tree without one of them still links
   (and so that adding a feature is one line here plus its own file). */
#include "alt_files.h"

int pad_art_override(const char *guest, char *out, size_t cap) __attribute__((weak));
int uw_mode1_override(const char *guest, char *out, size_t cap) __attribute__((weak));

int hos_alt_file(const char *guest, char *out, size_t cap) {
    if (pad_art_override && pad_art_override(guest, out, cap)) return 1;     /* HOS_PAD_ART=1  (pad_art.c) */
    if (uw_mode1_override && uw_mode1_override(guest, out, cap)) return 1;   /* HOS_UW_MODE1=1 (POPUP) */
    return 0;
}
