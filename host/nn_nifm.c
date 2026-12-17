#include "hos.h"
#include "hos_plugin.h"
#include "nn_online.h"
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#else
#include <netinet/in.h>
#endif
#include <stdlib.h>
#include <string.h>

/* nifm under HOS_FORCE_ONLINE=1 reports a connected network on 127.0.0.1; without it the game stays offline. */
int hos_force_online(void) {
    static int v = -1;
    if (v < 0) {
        const char *e = getenv("HOS_FORCE_ONLINE");
        v = (e && *e) ? (*e == '1') : (hos_online_real() || hos_local_online_active());
    }
    return v;
}

HLE(_ZN2nn4nifm18IsNetworkAvailableEv) { HLE_RETURN(hos_force_online() ? 1 : 0); }
HLE(_ZN2nn4nifm22IsNetworkRequestOnHoldEv) { HLE_RETURN(0); }
HLE(_ZN2nn4nifm20SubmitNetworkRequestEv) { HLE_RETURN(0); }
HLE(_ZN2nn4nifm31HandleNetworkRequestErrorResultEv) { HLE_RETURN(0); }
HLE(_ZN2nn4nifm26GetCurrentPrimaryIpAddressEPNS_6socket6InAddrE) {
    if (hos_force_online()) {
        uint64_t out = ARG(0);
        uint32_t ip = hos_loopback_ip();   /* (127.0.0.1, or this game's HOS_LOOPBACK_IP) */
        if (hos_plugin_socket_on()) {   /* (EDEN_NX2_PLUGIN: the console's own address as the plugin reports it) */
            uint16_t port = 0;
            hos_plugin_socket(LICHII_SOCKET_OWN_ADDRESS, 0, 0, (uint8_t *)&ip, &port, NULL, NULL);
        }
        if (out) *(uint32_t *)GP(out) = ip;
        HLE_RETURN(0);
    }
    HLE_RETURN(0x2307c);
}
HLE(_ZN2nn4nifm22GetCurrentProxySettingEPNS0_12ProxySettingE) {
    if (hos_force_online()) {
        uint64_t out = ARG(0);
        if (out) {
            /* sizeof(nn::nifm::ProxySetting) is 0xAA; writing more zeroes the caller's stack */
            memset(GP(out), 0, 0xAA);
        }
        HLE_RETURN(0);
    }
    HLE_RETURN(0x2307c);
}
