/* The Lichii plugin ABI (lichii_plugin.h, unchanged from the emulator) in Afterglow: EDEN_NX2_PLUGIN=<dll> loads one
   plugin as Lichii does (host/hos_plugin.c; unset = nothing loaded). Its instruction hooks are the PLUGIN sites a lift
   with a hook file made (lifter/addr_hooks.py); its socket hook is called from host/nn_socket.c. */
#ifndef HOS_PLUGIN_H
#define HOS_PLUGIN_H
#include <stddef.h>
#include <stdint.h>
#include "lichii_plugin.h"

void hos_plugin_boot(void);      /* hos_main.c, before guest code: load, on_module_load per module, arm the sites */
int hos_plugin_socket_on(void);  /* a plugin with on_socket is loaded */
/* how nn_socket.c routes a guest address after the plugin's verdict: HOS_NET_FORCE = 127.0.0.1 and 443 -> the front door
   port (default), HOS_NET_CLAMP = AG_PLUGIN_NET=1: the plugin's address, 127.x kept, any other address 127.0.0.1, 443 ->
   the front door port (not on bind), HOS_NET_REAL = AG_PLUGIN_NET=1 + AG_PLUGIN_REAL_NET=1 (the owner's knob): as the
   plugin returned it */
enum { HOS_NET_FORCE, HOS_NET_CLAMP, HOS_NET_REAL };
int hos_plugin_net_mode(void);
int hos_frontdoor_port(void);   /* nn_socket.c: HOS_FRONTDOOR_PORT, default 18443 */
uint32_t hos_loopback_ip(void);  /* nn_socket.c: HOS_LOOPBACK_IP (network order), default 127.0.0.1 */
int hos_loopback_ip_on(void);    /* HOS_LOOPBACK_IP is set to a valid 127.x address */
/* host/hos_plugin_guard.c: the plugin's own Winsock calls kept on loopback (import table wrappers). snapshot = the modules
   that are not the plugin's; guard = wrap the plugin and modules loaded since; returns the slots wrapped (-1: not
   available) and names them in where */
void hos_plugin_guard_snapshot(void);
int hos_plugin_guard(void *plugin_module, char *where, size_t where_n);
/* on_socket: ip (4 bytes) and port (host order) in and out, either may be NULL; prologue (LICHII_SOCKET_PROLOGUE_MAX
   bytes) and its size out, NULL for none. Returns LICHII_SOCKET_CONTINUE / DROP / REFUSE. */
int hos_plugin_socket(uint32_t op, uint64_t socket, int stream, uint8_t *ip, uint16_t *port, uint8_t *prologue,
                      uint32_t *prologue_size);
/* nn_socket.c: sends what a CONNECT prologue still owes on the guest socket fd (before the guest's first byte, also
   ahead of a TLS handshake); 0 = nothing owed, -1 = failed (errno as the send left it) */
int nn_socket_prologue(int fd);
#endif
