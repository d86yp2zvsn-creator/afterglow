#pragma once
#include <cstdint>

// (afterglow, desk) Pure decision rules for RX_VK_GAME_BARRIER_IN_PASS: when a game barrier inside an open render pass
// can be held to the pass's end, and when a subsequent draw in that pass must flush the held barrier first.
namespace agvk::pbar {

/// True when a game barrier with `bits` in recording mode `rec_mode` may be held to the end of the current render pass.
/// Only graphics modes (0, 3) with barrier bit 0 (and optionally bit 4), no prior storage draw in the pass, and no active
/// dump/probe may hold the barrier.
inline bool can_hold_game_barrier(bool enabled, bool pass_open, uint32_t bits, uint32_t rec_mode,
                                  bool pass_storage, bool dump_or_probe) {
    if (!enabled || !pass_open) return false;
    if ((rec_mode != 0 && rec_mode != 3) || (bits & ~0x11u) || !(bits & 1u) || pass_storage || dump_or_probe)
        return false;
    return true;
}

/// Bitmask of render targets written by a draw: color slots 0..7 plus bit 8 for depth or stencil writes.
inline uint16_t depth_stencil_write_bit(bool has_depth, bool depth_write, bool stencil_test,
                                        uint8_t stencil_mask0, uint8_t stencil_mask1) {
    return (has_depth && (depth_write || (stencil_test && (stencil_mask0 || stencil_mask1)))) ? (uint16_t)(1u << 8) : 0;
}

/// True when a draw that samples target slot `slot` (0..8) conflicts with prior writes in `pass_written`.
/// Without a held barrier, a self-write+sample of the same slot is left in-pass; with a held barrier, it must flush.
inline bool sample_conflicts(uint16_t pass_written, uint16_t draw_writes, int slot, bool held_barrier) {
    if (slot < 0 || slot > 8) return false;
    if (!((pass_written >> slot) & 1u)) return false;
    return held_barrier || !((draw_writes >> slot) & 1u);
}

/// True when a held barrier in the current pass must be flushed before a draw that uses storage resources.
inline bool storage_draw_flushes_held(bool held_barrier, bool program_uses_storage) {
    return held_barrier && program_uses_storage;
}

} // namespace agvk::pbar
