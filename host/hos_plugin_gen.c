/* Stand-ins for gen/a64_plugin.c (lifter/addr_hooks.py) when a gen folder was lifted without it: no modules, no plugin
   sites. Weak, so the generated definitions win. */
#include <stdint.h>
#ifndef AFTERGLOW_GAME_LIB   /* (lib mode: the game library's entry file has them, scripts/build_lib.py) */
__attribute__((weak)) const uint32_t hos_plugin_module_count = 0;
__attribute__((weak)) const char *const hos_plugin_module_name[1] = {0};
__attribute__((weak)) const uint64_t hos_plugin_module_base[1] = {0};
__attribute__((weak)) const uint64_t hos_plugin_module_size[1] = {0};
__attribute__((weak)) const uint8_t hos_plugin_module_build_id[1][32] = {{0}};
__attribute__((weak)) const uint32_t hos_site_count = 0;
__attribute__((weak)) const uint64_t hos_site_addr[1] = {0};
__attribute__((weak)) const uint32_t hos_site_word[1] = {0};
__attribute__((weak)) unsigned char hos_site_armed[1];
#endif
