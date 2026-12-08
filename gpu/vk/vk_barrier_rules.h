/* Barrier decisions that are pure functions of the path and the knobs (no GPU): desk-tested. */
#pragma once

#include <cstdlib>

namespace agvk::brules {

// (RX_VK_EVENT_SIGNAL_NO_BARRIER: unset / "0" off; nonzero on, as the other knobs)
inline bool event_signal_no_barrier_on(const char* value) {
    return value && std::atoi(value) != 0;
}

// The barrier is needed for the GPU's write only (RX_VK_EVENT_GPU); the CPU's at record time has no GPU command
// after it, and NVN's signal orders no later work. [event_gpu][knob]: false only for the CPU write with the knob.
inline constexpr bool kEventSignalNeedsBarrier[2][2] = {
    {true, false},
    {true, true},
};

inline bool event_signal_needs_barrier(bool event_gpu, bool no_barrier_on) {
    return kEventSignalNeedsBarrier[event_gpu ? 1 : 0][no_barrier_on ? 1 : 0];
}

} // namespace agvk::brules
