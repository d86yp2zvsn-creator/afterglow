// RX_LIVE_KNOBS=<file>: NAME=VALUE lines that change these knobs while the game runs, for A/B tests in one session.
// Read every 30 presents; a removed line keeps its last value. Unset: the environment's values, no file reads.
#pragma once

#include <cstdint>

namespace agvk {
enum LiveKnob {
    LIVE_SLOT0_ZERO_TSC,
    LIVE_SAMPLER_CACHE,
    LIVE_SSBO_WIDE,
    LIVE_WAIT_GPU,
    LIVE_INVALIDATE_WAIT,
    LIVE_BATCH,   // (-1: not set, the driver's default)
    LIVE_COUNT
};
int live_knob(LiveKnob k);
bool live_knob_poll(int64_t present);   // (at a present, one thread at a time; true: a value changed)
} // namespace agvk
