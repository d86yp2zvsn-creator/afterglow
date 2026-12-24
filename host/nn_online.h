/* The front door without a plugin: afterglow_options.ini online=real (off by default, and off with EDEN_NX2_PLUGIN).
   Keys: online_frontdoor=<ipv4>:<port>, online_ca, online_console, online_pass (file paths; README.md). */
#ifndef HOS_ONLINE_H
#define HOS_ONLINE_H
#include <stddef.h>
#include <stdint.h>

int hos_online_real(void);
/* Where a port-443 connect goes. An address off this PC needs AG_PLUGIN_REAL_NET=1, else the loopback default is used. */
void hos_online_door(uint8_t ip[4], uint16_t *port);
/* The CA file of online_ca, or NULL (also when online is not real). HOS_NPLN_CA wins over it, in nn_ssl.c. */
const char *hos_online_ca_path(void);
/* `DUSKC1 <32 hex>\n` from the online_console file, read on every call; returns its length, 0 = no ticket. */
size_t hos_online_preface(char *out, size_t size);
/* The identity derived from the online_pass file as the launcher does it (tools/launcher/src/online.rs); 0 = none. */
int hos_online_identity(char code[16], char secret[40], char nsa[20]);

/* What the above read, for settings not saved yet (nn_online_check.c). Files by path; 0 = not usable. */
int hos_online_parse_door(const char *s, uint8_t ip[4], uint16_t *port);
int hos_online_door_allowed(const uint8_t ip[4]);
int hos_online_ticket(const char *path, char out[33]);
int hos_online_pass_ok(const char *path);
/* Connects once with these settings ("" = not set) and says in msg what came of it: 1 = a server for this game that takes
   them. Blocks for seconds: call it on a thread of its own. */
int hos_online_check(const char *door, const char *ca, const char *console, const char *pass, char *msg, size_t size);
#endif
