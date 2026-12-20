// Desk test for gpu/vk/pass_barrier_policy.h (RX_VK_GAME_BARRIER_IN_PASS).
#include <cstdint>
#include <cstdio>

#include "pass_barrier_policy.h"

static int fails;
#define CHECK(x)                                                       \
    do {                                                               \
        if (!(x)) {                                                    \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #x);   \
            fails++;                                                   \
        }                                                              \
    } while (0)

int main() {
    using namespace agvk::pbar;

    // 1. Holding policy: graphics modes (0, 3) with bits 0x01 or 0x11 only; compute modes (1, 4), storage, dump/probe refused.
    CHECK(can_hold_game_barrier(true, true, 0x01, 0, false, false));
    CHECK(can_hold_game_barrier(true, true, 0x11, 3, false, false));
    CHECK(!can_hold_game_barrier(false, true, 0x01, 0, false, false));
    CHECK(!can_hold_game_barrier(true, false, 0x01, 0, false, false));
    CHECK(!can_hold_game_barrier(true, true, 0x01, 1, false, false));   // compute mode 1
    CHECK(!can_hold_game_barrier(true, true, 0x01, 4, false, false));   // compute mode 4
    CHECK(!can_hold_game_barrier(true, true, 0x21, 0, false, false));   // extra barrier bit
    CHECK(!can_hold_game_barrier(true, true, 0x10, 0, false, false));   // missing bit 0
    CHECK(!can_hold_game_barrier(true, true, 0x01, 0, true, false));    // prior storage draw in pass
    CHECK(!can_hold_game_barrier(true, true, 0x01, 0, false, true));    // dump/probe active

    // 2. Sampled target after prior write: conflicts with or without held barrier.
    CHECK(sample_conflicts(1u << 0, 0, 0, false));
    CHECK(sample_conflicts(1u << 0, 0, 0, true));
    CHECK(!sample_conflicts(1u << 1, 0, 0, true));

    // 3. Self-write + sample: allowed without held barrier, must flush WITH held barrier.
    CHECK(!sample_conflicts(1u << 0, 1u << 0, 0, false));
    CHECK(sample_conflicts(1u << 0, 1u << 0, 0, true));

    // 4. Storage draw after held barrier must flush.
    CHECK(storage_draw_flushes_held(true, true));
    CHECK(!storage_draw_flushes_held(false, true));
    CHECK(!storage_draw_flushes_held(true, false));

    // 5. Stencil-only write sets bit 8 so a subsequent depth/stencil sample flushes the held barrier.
    const uint16_t dw = depth_stencil_write_bit(true, true, false, 0, 0);
    const uint16_t sw_front = depth_stencil_write_bit(true, false, true, 0xff, 0);
    const uint16_t sw_back = depth_stencil_write_bit(true, false, true, 0, 0x01);
    const uint16_t sw_disabled = depth_stencil_write_bit(true, false, false, 0xff, 0xff);
    const uint16_t sw_masked = depth_stencil_write_bit(true, false, true, 0, 0);
    const uint16_t no_depth = depth_stencil_write_bit(false, true, true, 0xff, 0xff);
    CHECK(dw == (1u << 8));
    CHECK(sw_front == (1u << 8));
    CHECK(sw_back == (1u << 8));
    CHECK(sw_disabled == 0);
    CHECK(sw_masked == 0);
    CHECK(no_depth == 0);
    CHECK(sample_conflicts(sw_front, 0, 8, true));

    if (fails) return 1;
    std::printf("ok: pass_barrier_policy_test\n");
    return 0;
}
