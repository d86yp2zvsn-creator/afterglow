// RX_VK_INLINE_LATER: a draw starts with its PLAIN pipeline at once; a lowest-priority thread of its own makes a second one whose
// shaders have the guest pointer loads inlined (what RX_VK_GLOBAL_INLINE makes the translator write), and passes that begin in a
// later frame use it. The inlined words are derived from the plain ones, so the program cache and its stamp stay as they are.
//   RX_VK_INLINE_LATER=1      fragment and compute stages; =2: every stage. 0 or not set: off
//   RX_VK_INLINE_LATER_MAX    the most load sites a stage may have (64)
//   RX_VK_PIPE_WAIT_MS        a frame that waited longer than this for programs and pipelines is logged (0: never)
// (the names do not start with RX_VK_GLOBAL_INLINE: the cache stamp takes translator knobs by prefix)
#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <vector>

#include "vk_internal.h"

namespace agvk {

int inline_later_mode();   // (0 off)

/// The second pipeline of an entry
struct InlineLater {
    std::atomic<int> state{0};          // 0 not asked for, 1 queued or being made, 2 made, 3 none (nothing to inline, or it failed)
    std::atomic<uint64_t> from{0};      // the frame number passes may use it from (0: not yet)
    VkPipeline pipeline = VK_NULL_HANDLE;   // (written before from, by the thread that presents after the maker handed it over)
    /// For a pass that began at frame number `epoch` (inline_later_epoch())
    VkPipeline pick(VkPipeline plain, uint64_t epoch) const {
        const uint64_t f = from.load(std::memory_order_acquire);
        return f && f <= epoch ? pipeline : plain;
    }
};

/// A module was made from these words (remembers its inlined twin, when it has one) / is destroyed
void inline_later_note(VkShaderModule plain, const uint32_t* words, size_t n);
void inline_later_forget(VkShaderModule plain);
bool inline_later_has(VkShaderModule plain);
/// The twin's module, the caller's to destroy; null: none
VkShaderModule inline_later_module(VkShaderModule plain);

/// Queues make() for the entry, once. Entries and what make holds must live as long as the run
void inline_later_ask(InlineLater& e, uint64_t key, bool any, std::function<VkPipeline()> make);
uint64_t inline_later_epoch();
/// At each present, on the presenting thread: what was made since the last one is good from the next pass on; the log lines
void inline_later_presented(int64_t presents);

/// A draw or dispatch waited this long for `what` of program key
void pipe_wait_note(const char* what, uint64_t key, double ms);

} // namespace agvk
