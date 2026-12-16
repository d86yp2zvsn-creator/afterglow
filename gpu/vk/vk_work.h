// (afterglow) Every Vulkan command that does GPU work, or orders it, counts in work_epoch. full_barrier (vk_texture.cpp) leaves out a
// barrier recorded right after another one on the same command buffer with nothing in between: the second orders nothing the first
// did not. Include this header AFTER the file's other includes: it turns the calls below into a count and the call (a header
// included after it that names one of them with a '(' after it would be changed too).
#pragma once

#include <atomic>

#include "vk_loader.h"

namespace agvk {
extern std::atomic<uint64_t> work_epoch;   // (vk_texture.cpp)
// (RX_VK_BARRIER_FASTPATH=1) This thread's own work count: the thread recording a barrier is the one comparing counts
// (last_barrier_cmd is thread_local), and it saves an atomic RMW on every command that does GPU work. Off: the shared one.
extern thread_local uint64_t work_epoch_tl;
extern bool barrier_fastpath_on;   // (vk_texture.cpp: RX_VK_BARRIER_FASTPATH)
// (RX_VK_UNITS_BARRIER_DEDUPE=1) A unit's command buffer is one thread's from its begin to its end, so that thread's own count says
// whether anything was recorded into it since its last barrier: back-to-back barriers are left out in units as on the replay thread
extern thread_local bool tl_unit;          // (vk_internal.h has it too)
extern bool unit_barrier_dedupe_on;        // (vk_texture.cpp)
inline bool own_work_count() { return barrier_fastpath_on || (unit_barrier_dedupe_on && tl_unit); }
inline uint64_t work_epoch_now() {
    return own_work_count() ? work_epoch_tl : work_epoch.load(std::memory_order_relaxed);
}
inline void note_work() {
    if (own_work_count()) {
        ++work_epoch_tl;   // (this thread's own: see the comment above)
        return;
    }
    // (an add, not a load and a store: a thread preempted between the two would store a stale count over another thread's, which could
    // make the count equal the one a barrier was recorded at with work recorded since, and the next barrier is left out for it)
    work_epoch.fetch_add(1, std::memory_order_relaxed);
}
} // namespace agvk

// (RX_VK_BARRIER_DIAG=1) Every vkCmdPipelineBarrier2 the renderer records, all sites: the profiler's barrier call count.
// (its own block so that the fastpath's edit of note_work above does not touch it)
namespace agvk {
extern std::atomic<int64_t> st_pipeline_barrier_calls;   // (vk_texture.cpp)
extern bool barrier_diag_on;                             // (vk_texture.cpp: RX_VK_BARRIER_DIAG)
inline void note_pipeline_barrier() {
    if (barrier_diag_on) st_pipeline_barrier_calls.fetch_add(1, std::memory_order_relaxed);
}
} // namespace agvk

#define vkCmdPipelineBarrier2(...) (::agvk::note_work(), ::agvk::note_pipeline_barrier(), ::vkx::vkCmdPipelineBarrier2(__VA_ARGS__))
#define vkCmdBeginRendering(...) (::agvk::note_work(), ::vkx::vkCmdBeginRendering(__VA_ARGS__))
#define vkCmdEndRendering(...) (::agvk::note_work(), ::vkx::vkCmdEndRendering(__VA_ARGS__))
#define vkCmdDraw(...) (::agvk::note_work(), ::vkx::vkCmdDraw(__VA_ARGS__))
#define vkCmdDrawIndexed(...) (::agvk::note_work(), ::vkx::vkCmdDrawIndexed(__VA_ARGS__))
#define vkCmdDrawIndirect(...) (::agvk::note_work(), ::vkx::vkCmdDrawIndirect(__VA_ARGS__))
#define vkCmdDrawIndexedIndirect(...) (::agvk::note_work(), ::vkx::vkCmdDrawIndexedIndirect(__VA_ARGS__))
#define vkCmdDrawIndirectCount(...) (::agvk::note_work(), ::vkx::vkCmdDrawIndirectCount(__VA_ARGS__))
#define vkCmdDrawIndexedIndirectCount(...) (::agvk::note_work(), ::vkx::vkCmdDrawIndexedIndirectCount(__VA_ARGS__))
#define vkCmdDrawMeshTasksEXT(...) (::agvk::note_work(), ::vkx::vkCmdDrawMeshTasksEXT(__VA_ARGS__))
#define vkCmdDrawMeshTasksIndirectEXT(...) (::agvk::note_work(), ::vkx::vkCmdDrawMeshTasksIndirectEXT(__VA_ARGS__))
#define vkCmdDrawMeshTasksIndirectCountEXT(...) (::agvk::note_work(), ::vkx::vkCmdDrawMeshTasksIndirectCountEXT(__VA_ARGS__))
#define vkCmdDispatch(...) (::agvk::note_work(), ::vkx::vkCmdDispatch(__VA_ARGS__))
#define vkCmdDispatchIndirect(...) (::agvk::note_work(), ::vkx::vkCmdDispatchIndirect(__VA_ARGS__))
#define vkCmdCopyBuffer(...) (::agvk::note_work(), ::vkx::vkCmdCopyBuffer(__VA_ARGS__))
#define vkCmdCopyBufferToImage(...) (::agvk::note_work(), ::vkx::vkCmdCopyBufferToImage(__VA_ARGS__))
#define vkCmdCopyImageToBuffer(...) (::agvk::note_work(), ::vkx::vkCmdCopyImageToBuffer(__VA_ARGS__))
#define vkCmdCopyImage(...) (::agvk::note_work(), ::vkx::vkCmdCopyImage(__VA_ARGS__))
#define vkCmdBlitImage(...) (::agvk::note_work(), ::vkx::vkCmdBlitImage(__VA_ARGS__))
#define vkCmdResolveImage(...) (::agvk::note_work(), ::vkx::vkCmdResolveImage(__VA_ARGS__))
#define vkCmdClearColorImage(...) (::agvk::note_work(), ::vkx::vkCmdClearColorImage(__VA_ARGS__))
#define vkCmdClearDepthStencilImage(...) (::agvk::note_work(), ::vkx::vkCmdClearDepthStencilImage(__VA_ARGS__))
#define vkCmdClearAttachments(...) (::agvk::note_work(), ::vkx::vkCmdClearAttachments(__VA_ARGS__))
#define vkCmdFillBuffer(...) (::agvk::note_work(), ::vkx::vkCmdFillBuffer(__VA_ARGS__))
#define vkCmdUpdateBuffer(...) (::agvk::note_work(), ::vkx::vkCmdUpdateBuffer(__VA_ARGS__))
#define vkCmdBeginQuery(...) (::agvk::note_work(), ::vkx::vkCmdBeginQuery(__VA_ARGS__))
#define vkCmdEndQuery(...) (::agvk::note_work(), ::vkx::vkCmdEndQuery(__VA_ARGS__))
