// Draws and dispatches (vk_draw.cpp).
#pragma once

#include <memory>
#include <string>
#include <vector>

#include "vk_internal.h"
#include "vk_state.h"

namespace agvk {
/// Something other than the draw path pushed or bound descriptors in the recording (its next push is whole)
void descriptors_disturbed();

/// A graphics pipeline as afterglow_pipelines.bin keeps it (the precompile's notes): what built it
struct PipeNote {
    uint64_t key, prog, variant;
    uint32_t topo, n, samples, depth_format, has_depth;
    uint32_t color_format[8];
    NvnState s;
};
/// (vk_predict.cpp) The pipelines the notes predict for the kept graphics program variants no note names (key 0: not made yet)
std::vector<std::unique_ptr<PipeNote>> predict_pipelines(const std::vector<std::unique_ptr<PipeNote>>& notes, size_t* programs);
}

#include <functional>

#include "vk_internal.h"
#include "vk_state.h"

namespace agvk {

struct DrawArgs {
    int prim = 0;
    bool indexed = false;
    int itype = 0;            // NVNindexType: byte, short, int
    int count = 0, first = 0, base_vertex = 0, base_instance = 0, instances = 1;
    uint64_t ibuf = 0;
    // indirect: arguments at indirect (stride, up to max), their count at count_addr (or 0)
    uint64_t indirect = 0, count_addr = 0;
    int max = 0, stride = 0;
    // mesh shading (NVN2 task / mesh programs): workgroups, or indirect as above
    bool mesh = false;
    int groups[3] = {0, 1, 1};
    int first_task = 0;   // (afterglow: a direct mesh draw's first task workgroup, NVN's DrawMeshTasks(first, count))
    // (afterglow) indirect mesh records that are {x, y, z} workgroups already (NVN2's MultiDrawMeshTasks3DIndirect):
    // drawn as they are, never converted from {count, first} (RX_VK_MESH_IND_RAW / RX_VK_MESH_ARGS do not apply)
    bool mesh_xyz = false;
};

/// A recording starts (its slot's descriptor pool and upload stream are reset); value: the timeline value it signals
void draw_begin_recording(int slot, VkCommandBuffer cmd, uint64_t value);
void draw_reserve_recordings(int slots);   // (RX_VK_UNITS: the per-recording resources' table sized once, before its threads)
/// The recording's stream still holds [at, at + n) in the mapping at base (a reset starts used over)
bool stream_holds(const uint8_t* base, uint64_t at, uint64_t n);
/// The open render pass ends (before transfers, clears, barriers and the recording's end)
void end_pass(VkCommandBuffer cmd);
/// (RX_VK_GAME_BARRIER_IN_PASS) a barrier of the game's with these bits: true when the open pass goes on and owes it at its end
bool pass_hold_game_barrier(uint32_t bits, uint32_t rec_mode);
void draw(VkCommandBuffer cmd, NvnState& s, const DrawArgs& d);
/// (RX_VK_LOOKAHEAD) the look-ahead: draw_prepare asks for a draw's program and pipeline without recording it (vk_replay.cpp's walk,
/// Mode::Scan, between lookahead_begin and lookahead_end); lookahead_at_wait (vk_replay.cpp) walks at a draw's first wait in a command
/// buffer; lookahead_drop at a submission's end
bool lookahead_on();
void draw_prepare(NvnState& s, const DrawArgs& d);
void lookahead_begin();
void lookahead_end(double ms, int buffers);
void lookahead_drop();
void lookahead_at_wait(const NvnState& s);
std::string lookahead_frame_line();   // (the walks since the last call, for a slow frame's line)
/// Clears of the bound targets, inside the open pass (NOP_CLEAR_COLOR, NOP_CLEAR_DS)
void clear_color_target(VkCommandBuffer cmd, NvnState& s, int index, const float rgba[4], uint32_t mask);
void clear_depth_stencil(VkCommandBuffer cmd, NvnState& s, float depth, bool depth_mask, uint32_t stencil,
                         uint32_t stencil_mask);
void clear_stats(int64_t* clears, int64_t* masked);
/// Passes cut for Vulkan's sake: a clear after draws (clear_after_draws), a draw sampling what its pass wrote (draw_hazards)
void pass_break_stats(int64_t* clear_breaks, int64_t* hazards);
/// indirect: the workgroup counts' GPU address (x, y, z unused)
void dispatch(VkCommandBuffer cmd, NvnState& s, uint32_t x, uint32_t y, uint32_t z, uint64_t indirect);
void dry_mark_written(NvnState& s, bool compute, bool first);   // (afterglow: the parallel replay's dry pass)
void draw_stats(int64_t* draws, int64_t* skipped, int64_t* dispatches, int64_t* pipelines);
void draw_stats2(int64_t* passes, int64_t* mesh, double* pipeline_ms);
void draw_stats3(int64_t* pending_skips, int64_t* waits, double* wait_ms);
/// RX_VK_UI_EDGE_FILL=2: whether the UI composite is widened this frame (a scene is up: vk_replay's log_frame_stats)
void ui_edge_set_live(bool live, int64_t draws);
int64_t draw_kept_waits();   // (RX_VK_PIPE_SKIP_RECENT: waits for draws it kept from being left out, so far)
bool draw_skip_recent_on();   // (the window is on: RX_VK_PIPE_SKIP_RECENT > 0 and RX_VK_PIPE_SKIP not 0)
void draw_skip_report(double frames);   // (afterglow) skips by the line that made them
void pipeline_ahead_report();   // (RX_VK_LOOKAHEAD, RX_VK_PIPE_FAST_FIRST: their counts, when on)
int64_t draw_desc_reused();
/// RX_VK_FLASH_RECORD=<key>,...: the last frames' draws of those programs, written to the log for frames around a flash
void draw_records_log(uint64_t frame_lo, uint64_t frame_hi);
void pass_traces_log(uint64_t frame_lo, uint64_t frame_hi);   // (RX_VK_PASS_TRACE=1)
/// Changes with every uniform update the stream makes (vk_replay.cpp): descriptors bound before may be stale
uint64_t ub_generation();
/// A background thread (shader translation, pipeline builds) reads guest memory from the captures only, never the stream's
/// uniform updates: that list is the replay's, which grows and is pruned while such a thread runs
void ub_thread_off();
/// The pipeline cache (vk_pcache.cpp): made, from the file beside the game, at the first pipeline; each pipeline
/// built into it counts one in pcache_built_since_save
extern VkPipelineCache pcache;
extern std::atomic<int64_t> pcache_built_since_save;
extern std::atomic<bool> pcache_write_failed;   // (the last save did not reach the disk)
void pcache_init();
/// The pipeline cache to disk (vk_pcache.cpp; force: now, on this thread; else its saver thread looks now)
void pipeline_cache_save(bool force);
/// The window closes: the saver thread's last save, waited for RX_VK_PIPECACHE_EXIT_MS at most
void pipeline_cache_exit_save();

/// The stream's uniform updates (UPDATE_UB, vk_replay.cpp) that overlap [addr, addr + n) and may not be in guest
/// memory yet when the GPU reads it: a copy of the range with them applied, at the offset alloc returns in the
/// recording's stream (mapped at base), or UINT64_MAX when none overlaps
uint64_t ub_overlay(uint64_t addr, uint64_t n, uint8_t* base, const std::function<uint64_t(uint64_t)>& alloc);
/// Guest memory as the stream's place sees it: as submitted, the stream's uniform updates before it over it
bool ub_read(uint64_t addr, void* dst, uint64_t n);
/// (RX_VK_UB_STATS) a draw's descriptors: 0 the last draw's kept, 1 a memo's writes replayed, 2 built
void ub_stats_desc(int kind);

} // namespace agvk
