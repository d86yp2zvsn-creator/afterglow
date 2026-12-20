#include "hos_game_api.h"

const AfterglowGameApi *afterglow_game_api_ptr;
#ifdef AFTERGLOW_GAME_LIB
/* Host-side helpers' a64.h inline functions mark through these (see build.py --lib: generate host_gen/a64.h). */
uint8_t *afterglow_host_a64_dirty;
uint8_t *afterglow_host_a64_dirty_sum;
#endif

void afterglow_host_set_api(const AfterglowGameApi *api) {
    afterglow_game_api_ptr = api;
#ifdef AFTERGLOW_GAME_LIB
    afterglow_host_a64_dirty = api ? api->p_a64_dirty : 0;
    afterglow_host_a64_dirty_sum = api ? api->p_a64_dirty_sum : 0;
#endif
}
