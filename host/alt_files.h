/* alt_files.h: the files this port re-wraps and serves in place of the game's own. nn_fs.c asks this
   after its own overlay and gparam_fx hooks; alt_files.c tries each feature, and the first match wins. */
#ifndef ALT_FILES_H
#define ALT_FILES_H
#include <stddef.h>

int hos_alt_file(const char *guest, char *out, size_t cap);
#endif
