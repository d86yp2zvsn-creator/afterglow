#ifndef PAD_KGMAP_H
#define PAD_KGMAP_H
#include <stdint.h>
/* pad_kgmap.h: IN78's icon-id log/remap knobs, inert unless HOS_PAD_KGLOG or (HOS_PAD_SPLIT with HOS_PAD_KGMAP) is
   set. The three pad_kgmap_* calls let pad_kgnm.c (IN79) share the one KGMAP parser. */
int pad_kgmap_log_on(void);
int pad_kgmap_remap_on(void);
uint32_t pad_kgmap_remap(uint32_t id, uint32_t site);
#endif
