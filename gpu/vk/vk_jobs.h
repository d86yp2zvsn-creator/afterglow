// Background work of the back end (vk_jobs.cpp): shader translation and pipeline builds run on a few worker threads
// at below-normal priority while the replay goes on, after totk-pc-recomp's vk_pipeline.c background builds. A draw
// whose program or pipeline is not ready yet is left out of its frame, or waits for it (vk_draw.cpp decides).
#pragma once

#include <atomic>
#include <cstdint>
#include <functional>

namespace agvk {

/// Queues fn for a worker (urgent: ahead of the others, for work a draw waits on)
void jobs_push(std::function<void()> fn, bool urgent = false);
/// Queues fn for the one thread that runs such jobs one at a time, in order
void jobs_push_serial(std::function<void()> fn);
/// Waits until flag is set by a job (which calls jobs_notify after setting it)
void jobs_wait(const std::atomic<bool>& flag);
/// Waits until flag is set or any job is done (at most a few ms): a waiter with other work to hand out as jobs finish
void jobs_wait_any(const std::atomic<bool>& flag);
void jobs_notify();
int jobs_pending();
/// At each present (vk_replay.cpp): RX_VK_PRECOMPILE_WORKERS' extra workers end at its present, with a line on what they did
void jobs_presented(int64_t presents);
/// RX_VK_PRECOMPILE_WORKERS' count (0: not set): also the threads of the passes before the game (vk_draw.cpp)
unsigned jobs_boot_workers();

} // namespace agvk
