// GPU profile (diagnostics): RX_VK_PASS_TIMING=1 (RX_VK_GPU_PROFILE=1 is the same) times the GPU's work with timestamps: every render
// pass, compute dispatch, barrier, texture/buffer copy, mirror sync, write-back and uniform write of the recordings' command buffers,
// and of their upload command buffers, each a pair of timestamps labelled by what it was. Every 600 presents it logs, per frame: the
// kinds of span with their totals, and the labels that took the most GPU time.
// RX_VK_PASS_TIMING=2: also the runs of consecutive draws of one program inside the passes ("prog" lines: GPU ms by program key).
// (afterglow) RX_VK_GPU_PASSES=<s>: the same timer (level 1 unless RX_VK_PASS_TIMING says 2), its report every <s> seconds as
// "vk: GPU passes:" lines (scripts/win/gpu_passes_read.py): per frame each label's GPU ms, its share of the frame's timed total, how
// often it ran and its mean place in the frame (spans counted from the last present), and the window present (its scale pass and
// blit into the swapchain, present_image's own command buffer) as a third kind. Labels carry the shape: a pass its size, every
// attachment's format, depth, samples, mip level, draws and clears; a dispatch its groups; a texture copy / clear its formats, sizes
// and how (copy, resolve, blit). The results are read when a slot comes round again (after the wait the ring makes anyway): never
// a wait of its own. With the timer on, the replay records serially (no segment workers, no look-ahead): read GPU ms, not fps.
// A timestamp waits for the GPU to finish what came before it, so profiled spans add up to more than an unprofiled frame (the
// passes are ordered by full barriers anyway; the overlap that narrower barriers would allow is not measured here).
#pragma once

#include <cstdarg>
#include <cstdio>
#include <string>

#include "vk_internal.h"

namespace agvk {

bool gprof_on();
/// RX_VK_GPU_PASSES: the report's interval in seconds (0: off, the 600-present report of RX_VK_PASS_TIMING)
double gprof_every_s();
/// A recording begins in slot (its earlier work is done: its timings are collected first); the upload command buffer is the
/// recording's other one (submitted ahead of cmd, only when it has work)
void gprof_begin_recording(int slot, VkCommandBuffer cmd, VkCommandBuffer upload);
/// The recording is going to the GPU (upload_sent: with its upload command buffer)
void gprof_submitted(int slot, bool upload_sent);
/// A timed span begins in cmd (one at a time a command buffer: false when one is open already, or cmd is not a profiled one);
/// gprof_end closes it (its label: what it was; items: draws, copies...; bytes: copied)
bool gprof_begin(VkCommandBuffer cmd);
void gprof_end(VkCommandBuffer cmd, const std::string& label, int items = 1, uint64_t bytes = 0);
/// A draw of program key into the open pass (RX_VK_PASS_TIMING=2): the run of draws of one program is timed
void gprof_run(VkCommandBuffer cmd, uint64_t key);
/// The game's queue (NVNqueue) whose commands are recorded from here on: the report's split by queue
void gprof_queue(uint64_t queue);
/// The slot's work completed: its spans are added to the totals
void gprof_collect(int slot);
/// Every 120 presents (frames of them): every 600, the report (RX_VK_GPU_PASSES: nothing, gprof_present reports)
void gprof_report(int frames);
/// A present was recorded (the replay's do_present, after its recording): the place in the frame starts again; RX_VK_GPU_PASSES:
/// the report when its interval has passed
void gprof_present();
/// A format's short name for labels ("rgba16f", "d32s8", ...; others "f<number>")
const char* gprof_format(VkFormat f);
/// The window present (present_image's ring of frames, its own command buffer): a span in slot's command buffer (begin, then end
/// with its label), its result read by gprof_window_collect after that frame's fence (the next use of the slot)
void gprof_window_begin(int slot, VkCommandBuffer cmd);
void gprof_window_end(int slot, VkCommandBuffer cmd, const char* label);
void gprof_window_collect(int slot);

/// A span of a scope: closed by the destructor with its label (items and bytes set while it is open; set() formats a label of its
/// own while it is open)
struct GprofSpan {
    VkCommandBuffer cmd;
    const char* label;
    int items = 1;
    uint64_t bytes = 0;
    bool on = false;
    char buf[192];
    GprofSpan(VkCommandBuffer c, const char* l) : cmd(c), label(l) {
        if (gprof_on()) on = gprof_begin(c);
    }
    ~GprofSpan() {
        if (on) gprof_end(cmd, label, items, bytes);
    }
#if defined(__clang__) || defined(__GNUC__)
    __attribute__((format(printf, 2, 3)))
#endif
    void set(const char* fmt, ...) {
        if (!on) return;
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(buf, sizeof buf, fmt, ap);
        va_end(ap);
        label = buf;
    }
    GprofSpan(const GprofSpan&) = delete;
    GprofSpan& operator=(const GprofSpan&) = delete;
};

} // namespace agvk
