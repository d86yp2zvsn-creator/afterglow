// The NVN replay on Vulkan: the game's recorded command buffers (host/nvn_native.c, records in rx_nvn.h) at each
// submit, recorded into a Vulkan command buffer and submitted with the next value of a timeline semaphore (the NVN
// fences); and the window presents.
//
// Each recording has two command buffers: the replay's, and one submitted right before it that texture uploads and
// new images' layout changes go to (vk_texture.cpp), so no pass has to end for them. The stream's memory writes
// happen on the GPU timeline: guest memory is shared with the GPU, so a CPU write at replay time would reach draws
// recorded before it. Uniform updates (UPDATE_UB) are written at the end of their recording, and the draws after
// one bind a copy of the range with it in (ub_overlay), so a pass need not end for them either.
//
// Without a window (HOS_HEADLESS) presents render into an image of their own; RX_VK_SHOTS=<dir> writes every
// RX_VK_SHOT_EVERY-th one (default 300) there as a PNG.
#ifdef AFTERGLOW_VK_PGO_FLUSH
extern "C" int __llvm_profile_write_file(void);
#endif
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <functional>
#include <thread>
#include <shared_mutex>
#include <string>
#include <map>
#include <unordered_map>
#include <unordered_set>

#include "vk_barrier_rules.h"
#include "mirror2_policy.h"
#include "vk_draw.h"
#include "vk_dump.h"
#include "vk_gprof.h"
#include "vk_held_submits.h"
#include "vk_framegen.h"
#include "vk_live.h"
#include "vk_menu.h"
#include "vk_jobs.h"
#include "vk_shader.h"
#include "vk_state.h"
#include "vk_texture.h"
#include "readback_ring.h"
#include "vk_xfer.h"
#include "vk_present_rect.h"

#include "vk_internal.h"
#include "vk_work.h"   // (after the others: counts the commands that do GPU work, for full_barrier)

namespace agvk {
extern std::atomic<bool> movie_networks_slow;   // (vk_draw.cpp: the movie networks left out, issue 109)
int64_t presents_now;   // (the presents so far, for SlowWatch)
void sampler_registrations_changed();   // (vk_bank.cpp)
void hang_watch_start();   // (EvilOOT, vk_hangdump.cpp: RX_VK_HANG_DUMP)
struct CondNote { int64_t present; uint64_t addr, x, y; int mode; bool on; };   // (the last render conditions, for a dark frame)
CondNote cond_ring[1 << 15];
uint32_t cond_ring_at = 0;
// (RX_VK_OCC_STEP: report words a render condition read; they keep the fixed count so no condition flips)
// shortcut: direct-mapped, an evicted word steps again; use a real set if the log's skip count looks wrong
static uint64_t occ_cond_words[1 << 16];
static uint64_t& occ_cond_slot(uint64_t addr) { return occ_cond_words[(addr >> 4) & ((1 << 16) - 1)]; }
// (RX_VK_EXIT_IDLE: set once the window is closing, read by submit_q)
static std::atomic<bool> exit_idle{false};

// (RX_VK_SUBMIT_DIAG=1) every vkQueueSubmit2 timed, the submit-coalescing gate's measurement (DESIGN_submit_coalesce.md 2.3).
// Off, the wrapper is one flag test and the call itself; no clock is read and nothing is counted.
bool submit_diag = getenv("RX_VK_SUBMIT_DIAG") && atoi(getenv("RX_VK_SUBMIT_DIAG")) != 0;

thread_local StateGens* cur_state_gens = nullptr;
thread_local const NvnState* cur_state_gens_of = nullptr;

namespace {
constexpr int kSdHist = 11;   // (a call's time in us: < 2, 5, 10, 20, 50, 100, 200, 500, 1000, 2000, or more)
const int kSdEdgeUs[kSdHist - 1] = {2, 5, 10, 20, 50, 100, 200, 500, 1000, 2000};
const char* const kSdWhy[SUBMIT_WHY_COUNT] = {"recording", "chunk", "segment", "present copy", "framegen",
                                             "swap present", "batch flush", "readback", "sparse", "other"};
static_assert(sizeof kSdWhy / sizeof kSdWhy[0] == SUBMIT_WHY_COUNT, "a name for every submit reason");
struct SubmitDiag {
    std::mutex mu;   // (the replay's threads submit too; paid only with the knob on)
    int64_t n = 0, ns = 0, max_ns = 0, cbs = 0;
    int64_t calls[SUBMIT_WHY_COUNT] = {}, call_ns[SUBMIT_WHY_COUNT] = {};
    int64_t hist[kSdHist] = {};
};
SubmitDiag sd;
} // namespace

VkResult submit_diag_call(VkQueue queue, uint32_t count, const VkSubmitInfo2* si, VkFence fence, int why) {
    int64_t cbs = 0;
    for (uint32_t i = 0; si && i < count; i++) cbs += si[i].commandBufferInfoCount;
    const int64_t t0 = prof_now();
    const VkResult res = vkQueueSubmit2(queue, count, si, fence);
    const int64_t dt = prof_now() - t0;
    int b = 0;
    while (b < kSdHist - 1 && dt >= (int64_t)kSdEdgeUs[b] * 1000) b++;
    if (why < 0 || why >= SUBMIT_WHY_COUNT) why = SUBMIT_WHY_OTHER;
    std::lock_guard lk(sd.mu);
    sd.n++, sd.ns += dt, sd.cbs += cbs;
    if (dt > sd.max_ns) sd.max_ns = dt;
    sd.calls[why]++, sd.call_ns[why] += dt, sd.hist[b]++;
    return res;
}

void submit_diag_report() {   // (as the frame's other lines: every 120 presents)
    if (!submit_diag) return;
    int64_t n, ns, max_ns, cbs, calls[SUBMIT_WHY_COUNT], call_ns[SUBMIT_WHY_COUNT], hist[kSdHist];
    {
        std::lock_guard lk(sd.mu);
        n = sd.n, ns = sd.ns, max_ns = sd.max_ns, cbs = sd.cbs;
        std::memcpy(calls, sd.calls, sizeof calls), std::memcpy(call_ns, sd.call_ns, sizeof call_ns);
        std::memcpy(hist, sd.hist, sizeof hist);
        sd.n = sd.ns = sd.max_ns = sd.cbs = 0;
        std::memset(sd.calls, 0, sizeof sd.calls), std::memset(sd.call_ns, 0, sizeof sd.call_ns);
        std::memset(sd.hist, 0, sizeof sd.hist);
    }
    if (!n) return;
    logf("vk: submit diag: %.1f calls and %.1f command buffers a frame; %.2f cbs a call, %.2f us a call (max %.1f); "
         "%.3f ms a frame (every site; PROF_QSUBMIT above is the replay's own)", n / 120.0, cbs / 120.0, (double)cbs / n,
         ns / (double)n / 1000.0, max_ns / 1000.0, ns / 120.0 / 1e6);
    char h[400];
    int hn = 0;
    for (int i = 0; i < kSdHist; i++) {
        char label[16];
        if (i < kSdHist - 1) snprintf(label, sizeof label, "<%d", kSdEdgeUs[i]);
        else snprintf(label, sizeof label, ">%d", kSdEdgeUs[kSdHist - 2]);
        hn += snprintf(h + hn, sizeof h - hn, "%s%s %.1f%%", i ? " | " : "", label, 100.0 * hist[i] / n);
    }
    logf("vk: submit diag: a call (us): %s", h);
    char r[600];
    int rn = 0;
    for (int i = 0; i < SUBMIT_WHY_COUNT; i++)
        if (calls[i])
            rn += snprintf(r + rn, sizeof r - rn, "%s%s %.1f (%.3f ms)", rn ? ", " : "", kSdWhy[i], calls[i] / 120.0,
                           call_ns[i] / 120.0 / 1e6);
    logf("vk: submit diag: by reason, calls a frame: %s", rn ? r : "none");
}

namespace {

// ---- submissions: a timeline semaphore; value n = the n-th submit done ----
VkSemaphore timeline = VK_NULL_HANDLE;
// ---- (afterglow) recordings by number: a second timeline, signalled at the end of every recording with its number, and the
// recording each submission was finished in. The timeline above is signalled only as far as no older submission is stopped
// at a wait, and every NVN queue's submissions share its numbers: a fence taken on one queue waited for the other queues'
// stopped work too, and a wait for it forced that work past the waits it stopped at (OoT's presentation work run ahead of
// the scene work it waits for: a frame of the fog, haze and sun shafts of the frame before). NVN's fences are per queue: a
// wait for one is a wait for that queue's work, here for the recordings it was finished in. RX_VK_PER_QUEUE_FENCES=0: as
// before ----
VkSemaphore rec_timeline = VK_NULL_HANDLE;
uint64_t rec_seq = 0;                       // (the recordings submitted so far; replay_mu)
std::vector<uint64_t> rec_open_values;      // (the submissions finished in the recording being made; replay_mu)
std::mutex rec_map_mu;
std::map<uint64_t, uint64_t> value_rec;     // submission value (or a recording's own) -> the recording that finished it
std::unordered_map<uint64_t, uint64_t> q_last;   // queue -> its last submission's value (sync_order_mu)
std::map<uint64_t, uint64_t> value_queue;   // a submission's value -> its queue (sync_order_mu)
std::atomic<uint64_t> pushed{0};
std::atomic<uint64_t> q_values{0};   // the fence values handed out (a submit or a present takes one each)
std::mutex replay_mu;   // one replay at a time (the game submits from several threads)
// (RX_VK_BATCH: see queue_flush_locked)
VkSemaphore batch_tl = VK_NULL_HANDLE;
uint64_t batch_flushed = 0, batch_sent = 0;   // (dev.present_mu; sent: the last batch the queue took)
// (held with a lock of their own: an append never waits behind a queue submit, vk_held_submits.h)
HeldSubmits<VkCommandBufferSubmitInfo> pend;
std::vector<VkCommandBufferSubmitInfo> flush_cbs;   // (the batch being sent; dev.present_mu)
int64_t st_flushes, st_batched_cbs;
enum { FR_OTHER, FR_POLL, FR_WAIT, FR_SLOT, FR_PRESENT, FR_CAP, FR_VALUE, FR_WORKER, FR_COUNT };
int64_t st_reason[FR_COUNT];
int flush_reason = FR_OTHER;
thread_local bool on_submit_worker = false;   // (RX_VK_SUBMIT_WORKER: see submit_worker_main)
int64_t st_worker_flushes, st_worker_cbs, st_worker_ns;   // (dev.present_mu)

struct Recording {
    VkCommandPool pool = VK_NULL_HANDLE;
    VkCommandPool upload_pool = VK_NULL_HANDLE;   // (its own: a parallel replay's threads record uploads into it while the
                                                  // replay thread records cmd, and a pool is one thread's at a time)
    VkCommandBuffer cmd = VK_NULL_HANDLE, upload = VK_NULL_HANDLE;
    uint64_t value = 0;   // the timeline value its submit signals (reusable once reached)
    int slot = 0;         // its index: the draw path keeps a descriptor pool and stream per recording
    // (its slot comes round again once its own submit is done: a fence of its own. The timeline is signalled as far
    // as no older submission is unfinished (submit_job), and a slot waiting on its value could wait on the replay)
    VkFence fence = VK_NULL_HANDLE;
    bool submitted = false;
    uint64_t batch = 0;   // (RX_VK_BATCH: the batch it went out in, waited for on batch_tl; 0: its own fence)
};
// (24: the event waits cut a frame's command buffers into pieces, each with recordings of its own, and with 16 the
// replay waited ~1.5 ms a frame for a slot the GPU still had)
constexpr int kRecordings = 48;   // (test: 24 before; with RX_VK_BATCH the ring came round to held submits once a frame)
Recording recordings[kRecordings];
int recording_index = 0;

/// (a recording slot's last submit done: before it is used again)
void recording_wait(Recording& r) {
    if (!r.submitted) return;
    if (r.batch) {
        {
            std::lock_guard lk(dev.present_mu);
            if (batch_flushed < r.batch) flush_reason = FR_SLOT, queue_flush_locked();
        }
        VkSemaphoreWaitInfo wi{VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO};
        wi.semaphoreCount = 1;
        wi.pSemaphores = &batch_tl;
        wi.pValues = &r.batch;
        vkWaitSemaphores(dev.device, &wi, UINT64_MAX);
        r.batch = 0;
        r.submitted = false;
        return;
    }
    vkWaitForFences(dev.device, 1, &r.fence, VK_TRUE, UINT64_MAX);
    vkResetFences(dev.device, 1, &r.fence);
    r.submitted = false;
}

// (RX_VK_REPLAYED_ATOMIC, on by default, 0: off) the timeline's highest value anyone read: the GPU alone raises it, so this is never ahead of it
bool replayed_atomic() {
    static const bool on = !getenv("RX_VK_REPLAYED_ATOMIC") || atoi(getenv("RX_VK_REPLAYED_ATOMIC")) != 0;
    return on;
}
std::atomic<uint64_t> completed_seen{0};
uint64_t completed() {
    uint64_t v = 0;
    vkGetSemaphoreCounterValue(dev.device, timeline, &v);
    if (replayed_atomic())
        for (uint64_t was = completed_seen.load(std::memory_order_relaxed);
             was < v && !completed_seen.compare_exchange_weak(was, v, std::memory_order_release, std::memory_order_relaxed);) {}
    return v;
}
// ---- (test) RX_VK_BATCH=1: the replay's submits held and sent as one vkQueueSubmit2 ----
// On amdgpu every command submission pays for all imported host memory (userptr) again; the replay made ~6 a frame.
// Held submits go out at the next point that needs the GPU's results or the queue's order: a wait, a readback, a
// present, a sparse bind, another submit (queue_flush_locked under dev.present_mu).
// (afterglow) on by default with Mesa's RADV, where it was measured (issue 413: a Radeon 8060S on Bazzite, ~10 -> 30-50 fps, the
// replay's queue submit ~70 -> ~6 ms a frame); elsewhere as before. RX_VK_BATCH=0 / 1: off / on on any driver
std::atomic<bool>& batch_state() {
    static std::atomic<bool> on = [] {
        bool radv = false;
        VkPhysicalDeviceDriverProperties dp{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES};
        VkPhysicalDeviceProperties2 p2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
        p2.pNext = &dp;
        if (dev.physical) vkGetPhysicalDeviceProperties2(dev.physical, &p2), radv = dp.driverID == VK_DRIVER_ID_MESA_RADV;
        const char* e = getenv("RX_VK_BATCH");
        const char* w = getenv("RX_VK_SUBMIT_WORKER");
        const bool worker = w && atoi(w) != 0;
        const bool v = worker || (e ? atoi(e) != 0 : radv);
        logf("vk: batched submits %s (%s%s)", v ? "on" : "off", worker ? "RX_VK_SUBMIT_WORKER" : "RX_VK_BATCH",
             !worker && !e && radv ? ", on with RADV" : "");
        return v;
    }();
    return on;
}
bool batch_on() { return batch_state().load(std::memory_order_relaxed) && batch_tl != VK_NULL_HANDLE; }
// (afterglow, test) RX_VK_SUBMIT_WORKER=1: the batch path on any driver, its held submits sent by a thread of their own as soon
// as there are any (THREADS.md 19, P6b). Recording stays on the submitting thread; only vkQueueSubmit2 moves
bool submit_worker_on() {
    static const bool on = getenv("RX_VK_SUBMIT_WORKER") && atoi(getenv("RX_VK_SUBMIT_WORKER")) != 0;
    return on && batch_on();
}
} // namespace
void queue_flush_locked() {   // (dev.present_mu held, from the take to the submit: batches reach the queue in order)
    HeldSubmits<VkCommandBufferSubmitInfo>::Taken t;
    if (!pend.take(flush_cbs, t)) {
        flush_reason = FR_OTHER;
        return;
    }
    const uint64_t batch = t.batch;
    VkSemaphoreSubmitInfo sig[3]{{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO}, {VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO},
                                 {VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO}};
    uint32_t n = 0;
    if (t.any_signal) {
        sig[n].semaphore = timeline, sig[n].value = t.signal, sig[n].stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        n++;
    }
    if (t.rec) {   // (the recordings' timeline too: wait_recorded waits on it, and held submits carried no signal of it)
        sig[n].semaphore = rec_timeline, sig[n].value = t.rec, sig[n].stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        n++;
    }
    sig[n].semaphore = batch_tl, sig[n].value = batch, sig[n].stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    n++;
    VkSubmitInfo2 si{VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
    si.commandBufferInfoCount = (uint32_t)flush_cbs.size();
    si.pCommandBufferInfos = flush_cbs.data();
    si.signalSemaphoreInfoCount = n;
    si.pSignalSemaphoreInfos = sig;
    VkResult res;
    if (on_submit_worker) {   // (the worker's time on a line of its own, not in the submitting thread's queue submit)
        const auto t0 = std::chrono::steady_clock::now();
        res = queue_submit2(dev.queue, 1, &si, VK_NULL_HANDLE, SUBMIT_WHY_BATCH);
        st_worker_ns += std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count();
        st_worker_flushes++, st_worker_cbs += (int64_t)flush_cbs.size();
    } else {
        PROF(PROF_QSUBMIT);
        res = queue_submit2(dev.queue, 1, &si, VK_NULL_HANDLE, SUBMIT_WHY_BATCH);
    }
    static int failures;
    if (res != VK_SUCCESS && failures++ < 8) logf("vk: batched submit %llu failed (%d)", (unsigned long long)batch, (int)res);
    if (res == VK_SUCCESS) batch_sent = batch;
    else if (res == VK_ERROR_DEVICE_LOST) checkpoints_report();   // (a lost device ends every wait by itself)
    else {
        // (its slots are marked submitted and wait for batch on batch_tl: signalled from the host, so the ring moves on. The GPU
        // timeline values it carried stay unsignalled, as after a failed direct submit)
        const bool ok = release_failed_batch(
            batch, batch_sent,
            [](uint64_t v) {
                VkSemaphoreWaitInfo wi{VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO};
                wi.semaphoreCount = 1, wi.pSemaphores = &batch_tl, wi.pValues = &v;
                return vkWaitSemaphores(dev.device, &wi, 2000000000ull) == VK_SUCCESS;
            },
            [](uint64_t v) {
                VkSemaphoreSignalInfo ssi{VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO};
                ssi.semaphore = batch_tl, ssi.value = v;
                return vkSignalSemaphore && vkSignalSemaphore(dev.device, &ssi) == VK_SUCCESS;
            });
        static int said;   // (once each)
        if (!(said & (ok ? 1 : 2))) {
            said |= ok ? 1 : 2;
            logf("vk: batched submit %llu failed (%d): its recording slots %s", (unsigned long long)batch, (int)res,
                 ok ? "released from the host" : "NOT released (the GPU did not reach the batch before it)");
        }
    }
    batch_flushed = batch;
    st_flushes++, st_batched_cbs += (int64_t)flush_cbs.size();
    st_reason[flush_reason]++;
    flush_reason = FR_OTHER;
}
void queue_flush() {
    std::lock_guard lk(dev.present_mu);
    queue_flush_locked();
}
namespace {
void queue_flush_for(int why) {
    std::lock_guard lk(dev.present_mu);
    if (!pend.size()) return;
    flush_reason = why;
    queue_flush_locked();
}
// (the worker: on the core the host keeps free of the game's threads, so a busy game core does not hold it back.
// RX_VK_SUBMIT_WORKER_US=<us>: it waits that long after the first held submit, to send more at once; default 0. The wait
// rounds up to the system timer, 1 ms in the game (timeBeginPeriod), and a sync point or RX_VK_BATCH_MAX may send them first)
void submit_worker_main() {
    SetThreadDescription(GetCurrentThread(), L"agvk submit");
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
    if (host->reserved_cpus) {
        if (const uint64_t m = host->reserved_cpus()) {
            SetThreadAffinityMask(GetCurrentThread(), (DWORD_PTR)m);
            logf("vk: the submit worker runs on logical processors %#llx, kept from the game's threads", (unsigned long long)m);
        }
    }
    on_submit_worker = true;
    static const int64_t gather_us = getenv("RX_VK_SUBMIT_WORKER_US") ? std::max(0LL, atoll(getenv("RX_VK_SUBMIT_WORKER_US"))) : 0;
    for (;;) {
        const bool more = pend.wait_work(gather_us);
        {
            std::lock_guard qk(dev.present_mu);
            flush_reason = FR_WORKER;
            queue_flush_locked();   // (nothing, when a sync point took them first)
        }
        if (!more) break;
    }
    pend.ended();
}
/// (a held submit appended to an empty list: the worker wakes, started at the first one)
void submit_worker_wake() {
    if (!pend.wake()) return;
    std::thread(submit_worker_main).detach();
    logf("vk: submit worker started (RX_VK_SUBMIT_WORKER)");
}
/// (RX_VK_EXIT_IDLE: the worker sends what it holds and ends, before the device is waited idle; bounded)
void submit_worker_stop(uint64_t timeout_ns) {
    if (!pend.stop(std::chrono::nanoseconds(timeout_ns))) logf("vk: the submit worker did not end in time");
}
// (RX_VK_BATCH_POLL_US=<us>: a progress poll sends held submits only once the oldest has waited that long; 0: always.
// Default 2000: the game polls many times a frame, and each poll that flushed was a whole command submission, the cost
// batching is there to avoid. RX 7800 XT, RADV, Kokiri: 525 -> 67 poll flushes per 120 presents, 38 -> 42.5 fps; issues
// 413, 528)
void queue_flush_poll() {
    static const int64_t us = getenv("RX_VK_BATCH_POLL_US") ? atoll(getenv("RX_VK_BATCH_POLL_US")) : 2000;
    std::lock_guard lk(dev.present_mu);
    if (!pend.held_for(us)) return;
    flush_reason = FR_POLL;
    queue_flush_locked();
}
} // namespace
namespace {
void wait_value(uint64_t v) {
    if (tl_unit) throw UnitAbandon{};   // (RX_VK_UNITS: the replay cannot go on while this thread translates)
    queue_flush_for(FR_VALUE);
    VkSemaphoreWaitInfo wi{VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO};
    wi.semaphoreCount = 1;
    wi.pSemaphores = &timeline;
    wi.pValues = &v;
    vkWaitSemaphores(dev.device, &wi, UINT64_MAX);
}
} // namespace
uint64_t vk_timeline_completed() { return timeline ? completed() : 0; }
uint64_t vk_timeline_completed_seen() { return completed_seen.load(std::memory_order_acquire); }
void vk_timeline_wait(uint64_t v) {   // (at most 250 ms: a submission held back behind the caller's thread goes on without it)
    if (!timeline || completed() >= v) return;
    if (tl_unit) throw UnitAbandon{};
    queue_flush_for(FR_VALUE);
    VkSemaphoreWaitInfo wi{VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO};
    wi.semaphoreCount = 1;
    wi.pSemaphores = &timeline;
    wi.pValues = &v;
    if (vkWaitSemaphores(dev.device, &wi, 250000000ull) == VK_TIMEOUT) {
        static std::atomic<int> logged{0};
        if (logged++ < 8) logf("vk: a capture's wait for write-back %llu timed out (done %llu)", (unsigned long long)v, (unsigned long long)completed());
    }
}
namespace {

int64_t st_wait_ns;   // (time the replay waited for a recording slot: the GPU behind)

// GPU time: a timestamp at the start and the end of every command buffer submitted (a recording's, a parallel replay's
// segment's, a unit's), read once it is done. A frame's is the time covered by any of them (the union): a start can be
// stamped while the command buffer before still runs, and with many short ones a sum would count that twice.
constexpr int kTsSlots = kRecordings + 256;   // (the units' slots follow the recordings': units_init)
VkQueryPool ts_pool = VK_NULL_HANDLE;
std::once_flag ts_once;
bool ts_pending[kTsSlots];   // (a unit's: units_mu)
int64_t st_gpu_max_ns;
std::mutex gpu_spans_mu;
std::vector<std::pair<uint64_t, uint64_t>> gpu_spans;   // (since the last report)
void gpu_time_collect(Recording& r) {
    if (!ts_pool || !ts_pending[r.slot]) return;
    ts_pending[r.slot] = false;
    uint64_t t[2] = {0, 0};
    if (vkGetQueryPoolResults(dev.device, ts_pool, 2 * r.slot, 2, sizeof t, t, 8, VK_QUERY_RESULT_64_BIT) != VK_SUCCESS)
        return;
    if (t[1] <= t[0]) return;
    std::lock_guard lk(gpu_spans_mu);
    if (gpu_spans.size() < 1000000) gpu_spans.push_back({t[0], t[1]});
}
/// The spans since the last call: the time they cover and their sum (ns)
void gpu_time_take(int64_t* covered, int64_t* summed) {
    std::vector<std::pair<uint64_t, uint64_t>> v;
    {
        std::lock_guard lk(gpu_spans_mu);
        v.swap(gpu_spans);
    }
    std::sort(v.begin(), v.end());
    uint64_t all = 0, sum = 0, longest = 0, reached = 0;
    for (const auto& [a, b] : v) {
        sum += b - a, longest = std::max(longest, b - a);
        if (b > reached) all += b - std::max(a, reached), reached = b;
    }
    const double ns = (double)dev.props.limits.timestampPeriod;
    *covered = (int64_t)((double)all * ns), *summed = (int64_t)((double)sum * ns), st_gpu_max_ns = (int64_t)((double)longest * ns);
}
void gpu_time_begin(Recording& r) {
    std::call_once(ts_once, [] {
        VkQueryPoolCreateInfo qi{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
        qi.queryType = VK_QUERY_TYPE_TIMESTAMP;
        qi.queryCount = 2 * kTsSlots;
        if (vkCreateQueryPool(dev.device, &qi, nullptr, &ts_pool) != VK_SUCCESS) ts_pool = VK_NULL_HANDLE;
    });
    if (!ts_pool) return;
    vkCmdResetQueryPool(r.cmd, ts_pool, 2 * r.slot, 2);
    vkCmdWriteTimestamp2(r.cmd, VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT, ts_pool, 2 * r.slot);
}
void gpu_time_end(Recording& r, bool unit = false) {   // (unit: pending once it is submitted)
    if (!ts_pool) return;
    vkCmdWriteTimestamp2(r.cmd, VK_PIPELINE_STAGE_2_BOTTOM_OF_PIPE_BIT, ts_pool, 2 * r.slot + 1);
    if (!unit) ts_pending[r.slot] = true;
}

// (RX_VK_UNITS) what the replay's side holds units_rw for, below
enum { UH_OTHER, UH_SUBMIT, UH_SLOT, UH_PRESENT, UH_COUNT };
std::atomic<uint64_t> hand_floor{0};   // (RX_VK_UNITS_HAND; 0: none is to come)
std::atomic<int> hand_n{0};            // (how many are)
std::atomic<int> unit_holder{UH_OTHER};
struct UnitsExclusive;
bool units_release_qsubmit_on();
bool units_release_wait_on();
bool units_release_seg_on();
void units_ex_release(UnitsExclusive* ex);
bool units_ex_temp_unlock();
void units_ex_temp_relock();
/// The next recording slot, begun, for the submission that will signal value
Recording& begin_recording(uint64_t value, bool already_unlocked = false, uint64_t seg_id = 0) {
    Recording& r = recordings[recording_index];
    recording_index = (recording_index + 1) % kRecordings;
    bool need_relock = already_unlocked;
    if (r.value) {
        PROF(PROF_SLOTWAIT);
        const auto t0 = std::chrono::steady_clock::now();
        if (!need_relock && units_release_wait_on() && units_ex_temp_unlock()) need_relock = true;
        const int held = unit_holder.exchange(need_relock ? UH_OTHER : UH_SLOT, std::memory_order_relaxed);
        recording_wait(r);
        if (need_relock) { units_ex_temp_relock(); need_relock = false; }
        unit_holder.store(held, std::memory_order_relaxed);
        st_wait_ns += std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count();
        gpu_time_collect(r);
        gprof_collect(r.slot);
    }
    if (need_relock) { units_ex_temp_relock(); need_relock = false; }
    if (seg_id) { texture_async_readback_hold(true); texture_set_segment(seg_id); }
    vkResetCommandPool(dev.device, r.pool, 0);
    vkResetCommandPool(dev.device, r.upload_pool, 0);
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(r.cmd, &bi);
    vkBeginCommandBuffer(r.upload, &bi);
    gpu_time_begin(r);
    gprof_begin_recording(r.slot, r.cmd, r.upload);
    r.value = value;
    memory_recording_value(value, completed());
    texture_begin_recording(r.upload, value);
    draw_begin_recording(r.slot, r.cmd, value);
    return r;
}
void submit_recording(Recording& r, bool signal_value = true, uint64_t signal_at = 0,
                      int why = SUBMIT_WHY_RECORDING, UnitsExclusive* release_ex = nullptr,
                      bool* temp_unlocked = nullptr) {
    const bool uploads = texture_uploads_recorded();
    gprof_submitted(r.slot, uploads);
    gpu_time_end(r);
    vkEndCommandBuffer(r.upload);
    vkEndCommandBuffer(r.cmd);
    // (RX_VK_UNITS_RELEASE_QSUBMIT=1: release units_rw AFTER both command buffers are closed and without re-locking)
    if (release_ex && units_release_qsubmit_on()) units_ex_release(release_ex);
    else if (temp_unlocked && units_release_seg_on()) {
        unit_holder.store(UH_OTHER, std::memory_order_relaxed);
        *temp_unlocked = units_ex_temp_unlock();
    }
    VkSemaphoreSubmitInfo signal{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO};
    signal.semaphore = timeline;
    signal.value = signal_at ? signal_at : r.value;
    signal.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    VkCommandBufferSubmitInfo cb[2]{{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO}, {VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO}};
    uint32_t n = 0;
    if (uploads) cb[n++].commandBuffer = r.upload;
    cb[n++].commandBuffer = r.cmd;
    VkSubmitInfo2 si{VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
    si.commandBufferInfoCount = n;
    si.pCommandBufferInfos = cb;
    VkSemaphoreSubmitInfo signals[2] = {signal, {VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO}};
    uint32_t nsig = signal_value ? 1 : 0;
    uint64_t seq = 0;
    if (rec_timeline) {   // (and its number on the recordings' timeline; every caller holds replay_mu: in order)
        seq = ++rec_seq;
        signals[nsig].semaphore = rec_timeline;
        signals[nsig].value = seq;
        signals[nsig].stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        nsig++;
        std::lock_guard mk(rec_map_mu);
        for (uint64_t v : rec_open_values) value_rec.emplace(v, seq);
        if (r.value) value_rec.emplace(r.value, seq);
        rec_open_values.clear();
        while (value_rec.size() > 8192) value_rec.erase(value_rec.begin());
    }
    si.signalSemaphoreInfoCount = nsig;
    si.pSignalSemaphoreInfos = nsig ? signals : nullptr;
    if (batch_on()) {
        // (RX_VK_SUBMIT_WORKER: the append takes the held list's lock only, never waiting behind the worker's queue submit)
        const bool worker = submit_worker_on();
        std::unique_lock<std::mutex> qk;
        if (!worker) qk = std::unique_lock<std::mutex>(dev.present_mu);
        const auto a = pend.append(cb, n, signal_value, signal.value, seq);
        r.batch = a.batch;
        r.submitted = true;
        // (RX_VK_BATCH_MAX=<command buffers>: held at most this many, default 32)
        static const size_t cap = getenv("RX_VK_BATCH_MAX") ? (size_t)std::max(1, atoi(getenv("RX_VK_BATCH_MAX"))) : 32;
        if (a.held >= cap) {
            if (!qk.owns_lock()) qk = std::unique_lock<std::mutex>(dev.present_mu);
            flush_reason = FR_CAP, queue_flush_locked();
        } else if (worker && a.first) {
            submit_worker_wake();
        }
        return;
    }
    std::lock_guard lk(dev.present_mu);   // (one queue: submits and presents take turns)
    PROF(PROF_QSUBMIT);
    const VkResult res = queue_submit2(dev.queue, 1, &si, r.fence, why);
    r.submitted = res == VK_SUCCESS;
    static int failures;
    if (res != VK_SUCCESS && failures++ < 8) logf("vk: submit %llu failed (%d)", (unsigned long long)r.value, (int)res);
    if (res == VK_ERROR_DEVICE_LOST) checkpoints_report();
}

// ---- NVN state (the draw path's, vk_state.h) ----
NvnState state;
// (each of the game's queues has one of its own, as the console's channels do: their command buffers are replayed in
// turns at their event waits (submit_job), and one's draws went on with what another's had set. A queue seen first
// starts from the state the replay was at, as all of them did before. The queue-less replays (RX_VK_ASYNC=0, the
// bench) keep the one above. RX_VK_QUEUE_STATE=0: one for all of them, as before.)
std::unordered_map<uint64_t, NvnState> qstates;
NvnState* cur_state = &state;
bool queue_state_on() {
    static const bool v = !getenv("RX_VK_QUEUE_STATE") || atoi(getenv("RX_VK_QUEUE_STATE")) != 0;
    return v;
}
uint64_t state_gen_next() {   // (0 is never given: "none" in vk_draw.cpp's memos)
    static thread_local uint64_t last = 0;
    return ++last;
}
void state_gens_renew(StateGens& g) { g.dyn_gen = state_gen_next(), g.pipe_gen = state_gen_next(), g.vb_gen = state_gen_next(); }
/// The state the replay goes on with: its queue's. (The draw path's caches made afresh: they are keyed on the state's
/// counters, which the queues' states share no order of.)
void use_queue_state(uint64_t queue) {
    NvnState* s = &state;
    if (queue && queue_state_on()) {
        auto it = qstates.find(queue);
        if (it == qstates.end()) it = qstates.emplace(queue, *cur_state).first;
        s = &it->second;
    }
    if (s == cur_state) return;
    cur_state = s;
    if (cur_state_gens) state_gens_renew(*cur_state_gens);
    static uint64_t gen_base = 0;
    gen_base += 1ull << 32;
    s->bind_gen = gen_base, s->rt_serial = gen_base;
    for (int k = 0; k < kNvnStages; k++) s->tex_gen[k] = gen_base, s->ssbo_gen[k] = gen_base;
}

template <class T>
T payload(const uint8_t* a, uint32_t bytes) {
    T v{};
    std::memcpy(&v, a, std::min<size_t>(sizeof v, bytes));
    return v;
}

int64_t st_barriers, st_ub_updates, st_ub_overlays, st_submits;
std::map<int32_t, int64_t> st_barrier_flags;   // (the game's nvnCommandBufferBarrier bits: how many of each combination, the frame log)
std::mutex st_barrier_flags_mu;   // (a parallel replay's threads count their barriers too)
// (RX_VK_BARRIER_FASTPATH) This thread's flag combinations, a last-hit scan: the logs show 4-5 of them, so the map's lock is
// paid only when there are more than 8. Merged into the map under the lock when the frame line reads it.
struct FlagCount {
    int32_t bits = 0;
    int64_t n = 0;
};
thread_local FlagCount tl_flags[8];
void note_barrier_flags(int32_t bits) {
    // (a parallel replay's threads record too: they keep the map, so the line still counts every barrier)
    if (barrier_fastpath_on && !par_active.load(std::memory_order_relaxed)) {
        for (FlagCount& f : tl_flags)
            if (f.n && f.bits == bits) {
                f.n++;
                return;
            }
        for (FlagCount& f : tl_flags)
            if (!f.n) {
                f.bits = bits, f.n = 1;
                return;
            }
        // (more combinations than entries: this one takes the lock, as off)
    }
    std::lock_guard lk(st_barrier_flags_mu);
    st_barrier_flags[bits]++;
}
// ---- events in replay order: the values the stream's signals and the CPU's set, for the GPU's waits on them. The
// game's three queues order their work with events (a command buffer waits for another queue's to reach a stage);
// replayed on one queue in the order they were submitted, a waiter submitted before its signaller ran first ----
std::unordered_map<uint64_t, uint32_t> ev_values;
// (afterglow) The CPU's signals, while a replay holds replay_mu: the main thread stopped for it in nvnEventSignal, ~1.7 ms
// a frame of the critical path. They wait here for the replay's next look at the events (ev_cpu_apply).
std::mutex ev_cpu_mu;
std::vector<std::pair<uint64_t, uint32_t>> ev_cpu_pending;
std::atomic<bool> ev_cpu_any{false};
std::unordered_set<uint64_t> cpu_events;   // (events the CPU has signalled, nvnEventSignal; ev_cpu_mu)
void ev_cpu_apply() {
    if (!ev_cpu_any.load(std::memory_order_acquire)) return;
    std::lock_guard lk(ev_cpu_mu);
    for (const auto& e : ev_cpu_pending) ev_values[e.first] = e.second, cpu_events.insert(e.first);
    ev_cpu_pending.clear();
    ev_cpu_any.store(false, std::memory_order_release);
}
int64_t st_waits_met, st_waits_unmet;
bool event_wait_met(uint32_t have, uint32_t mode, uint32_t want) {
    return mode == 0 ? have == want : (int32_t)(have - want) >= 0;   // (NVN: EQUAL, GEQUAL_WRAP)
}
using EvMap = std::unordered_map<uint64_t, uint32_t>;
uint32_t event_value_in(const EvMap& ev, uint64_t gpu) {   // (one the stream never set: as the CPU has it)
    auto it = ev.find(gpu);
    if (it != ev.end()) return it->second;
    uint32_t v = 0;
    host->gpu_read(gpu, &v, 4);
    return v;
}
thread_local bool suspend_ok = false;               // (a serial replay that stops at a wait not met: submit_job)
thread_local const uint8_t* suspend_at = nullptr;   // (the wait it stopped at)
uint64_t ts_anchor_ns = 0;   // (the last present's time: counter timestamps are scaled from it)

/// A GPU-timeline write of guest memory (the stream's own writes: they reach memory in command order)
void gpu_write(VkCommandBuffer cmd, uint64_t gpu, const void* data, uint64_t n) {
    const uint8_t* d = (const uint8_t*)data;
    while (n) {   // (vkCmdUpdateBuffer: up to 64 KB, 4-byte aligned)
        const uint64_t k = std::min<uint64_t>(n, 65536);
        BufferRef b = gpu_buffer_bind(gpu, k, true);
        if (!b || (b.offset & 3) || (k & 3)) {   // (unaligned or outside the pools: on the CPU, as before)
            host->gpu_write(gpu, d, k);
        } else {
            vkCmdUpdateBuffer(cmd, b.buffer, b.offset, k, d);
        }
        gpu += k, d += k, n -= k;
    }
}

// ---- uniform updates (UPDATE_UB): written at the end of their recording; ub_overlay applies them to copies ----
struct UbUpdate {
    uint64_t value;   // the submission that writes it
    uint64_t dst;
    std::vector<uint8_t> bytes;
};
std::deque<UbUpdate> ub_updates;   // in stream order, oldest first
std::atomic<uint64_t> ub_list_epoch{1};   // (bumped when that deque gains or loses an update)
thread_local uint64_t ub_gen = 0;   // (each recording thread's: its draws' overlays change with what it passed)

// ---- parallel replay (RX_VK_PARALLEL=<threads>): MKW hands over nearly a frame's draws in one command buffer with
// its present, and waits for the last frame's GPU work before it submits the next: the replay of that command buffer
// (6-10 ms) was on the frame's critical path. A pass over its ops on the replay thread keeps only the state, and
// what has to happen in stream order (counter reports and the render conditions that read them, uniform updates);
// segments of it are then recorded on several threads from the state there, each into a command buffer of its own,
// submitted in order. ----
// (Scan: the look-ahead's walk, RX_VK_LOOKAHEAD: the state alone, and each draw's program and pipeline asked for, nothing
// written and nothing recorded)
enum class Mode { Serial, Dry, Worker, Scan };
thread_local Mode rmode = Mode::Serial;
// (the look-ahead's places: the op after the draw being made, and the submission's command buffers with the one being replayed)
thread_local const uint8_t* la_next = nullptr;
thread_local const uint64_t* la_handles = nullptr;
thread_local int la_n = 0, la_cb = -1;
thread_local int64_t la_submit = 0, la_walked_submit = -1;
thread_local int la_walked_cb = -1;
thread_local bool unit_dry = false;   // (RX_VK_UNITS: the dry walk of a command buffer sent as a unit: it makes the unit's CPU writes)
thread_local size_t ub_limit = SIZE_MAX;   // (a worker: the uniform updates before its place in the stream)
thread_local size_t cond_at = 0;           // (a worker: the next render condition's result)
std::vector<uint8_t> par_conds;            // (the render conditions' results, in stream order: the dry pass's)
struct UnitCond {   // (RX_VK_UNITS: a render condition a unit decided from memory at its EndRecording: asked again at its submit)
    uint64_t addr;
    int32_t mode;
    bool on;
};
thread_local std::vector<UnitCond> tl_unit_conds;
std::atomic<int64_t> st_unit_waits{0}, st_unit_self_waits{0};   // (waits given a barrier in a unit; command buffers that wait for their own signal)
struct UnitDep {   // (a piece of the start state a unit used, as it stood at the translation: in Unit::dep_bytes, one after the other)
    uint32_t off, n;
    bool loose;
};
struct UnitRead {   // (RX_VK_UNITS_CHECK: a piece of state the op at p used, and what it held)
    const uint8_t* p;
    uint32_t off, n;
    uint64_t hash;
};
// (a byte for each of NvnState's: 0 as the unit started, 1 set by this command buffer or noted, 2 noted as perhaps read)
thread_local std::vector<uint8_t> unit_set;
thread_local std::vector<UnitDep> tl_unit_deps;
thread_local std::vector<uint8_t> tl_unit_dep_bytes;
thread_local std::vector<UnitRead> tl_unit_reads;
thread_local const uint8_t* unit_op = nullptr;
thread_local const std::vector<UnitRead>* unit_reads = nullptr;   // (the dry walk's, with how far it is)
thread_local size_t unit_read_at = 0;
struct UnitMem {   // (guest memory read on the CPU for a unit: n bytes at gpu, what they were; ok: the read went through)
    uint64_t gpu, n, hash;
    bool ok;
};
thread_local std::vector<UnitMem> tl_unit_mem;
thread_local std::vector<nvn_p_copy_bb> tl_unit_copies;   // (the unit's buffer copies so far)
std::atomic<int64_t> st_unit_object_reads{0}, st_unit_object_copied{0}, st_unit_object_failed{0};
uint64_t unit_bytes_hash(const uint8_t* d, size_t n) {
    uint64_t x = 1469598103934665603ull;
    size_t i = 0;
    for (; i + 8 <= n; i += 8) {
        uint64_t w;
        std::memcpy(&w, d + i, 8);
        x = (x ^ w) * 0x9E3779B97F4A7C15ull, x ^= x >> 32;
    }
    for (; i < n; i++) x = (x ^ d[i]) * 1099511628211ull;
    return x;
}
/// The fixed-function state the draw, dispatch, clear or copy op uses (the rest: program_state_used)
void unit_op_fields_used(const NvnState& s, uint32_t op) {
    const auto use = [&](const auto& f) { unit_state_used(s, &f, sizeof f); };
    const bool draw = op == NOP_DRAW || op == NOP_DRAW_IDX || op == NOP_DRAW_INDIRECT || op == NOP_DRAW_MESH;
    const bool compute = op == NOP_DISPATCH || op == NOP_DISPATCH_INDIRECT, clear = op == NOP_CLEAR_COLOR || op == NOP_CLEAR_DS;
    if (op == NOP_COPY_B2T || op == NOP_COPY_T2B) return use(s.copy_stride);
    if (!draw && !compute && !clear) return;
    use(s.render_enabled);
    if (!s.render_enabled) return;
    if (clear) return use(s.rt), use(s.scissor);
    if (draw) use(s.raster_discard);
    if (draw && s.raster_discard) return;
    use(s.has_prog);
    if (s.has_prog) use(s.prog);
    if (compute) return;
    use(s.rt), use(s.viewport[0]), use(s.depth_near), use(s.depth_far), use(s.scissor);
    use(s.color), use(s.chmask), use(s.ms), use(s.poly), use(s.depth_clamp);
    bool blends = false;
    for (int i = 0; i < std::clamp(s.rt.n, 0, 8); i++)
        if (s.color.blend_en >> i & 1) use(s.blend[i]), blends = true;
    if (blends) use(s.blend_color);
    if (s.poly.offset_en) use(s.poly_offset);
    if (s.rt.depth) {
        use(s.ds);
        if (s.ds.st) use(s.stencil_value_mask), use(s.stencil_mask), use(s.stencil_ref);
    }
    if (op == NOP_DRAW_IDX || op == NOP_DRAW_INDIRECT) use(s.restart);
}
void unit_op_state_used(const NvnState& s, uint32_t op) {
    // (RX_VK_UNITS_LEAN: what is noted once for a unit stays noted or set. The op and all that picks the fields above, seen before
    // in this unit: nothing new to note)
    if (!unit_lean()) return unit_op_fields_used(s, op);
    const uint64_t key = (uint64_t)op << 32 | (uint64_t)(s.color.blend_en & 0xFF) << 16 | (uint64_t)std::clamp(s.rt.n, 0, 8) << 8 |
                         (uint64_t)(s.render_enabled != 0) | (uint64_t)(s.raster_discard != 0) << 1 | (uint64_t)(s.has_prog != 0) << 2 |
                         (uint64_t)(s.poly.offset_en != 0) << 3 | (uint64_t)(s.rt.depth != nullptr) << 4 | (uint64_t)(s.ds.st != 0) << 5;
    static thread_local struct { uint64_t unit, key; } seen[64];
    auto& e = seen[(key * 0x9E3779B97F4A7C15ull) >> 58];
    const bool known = e.unit == tl_unit_id && e.key == key;
    if (known && !unit_check_on()) return;
    const size_t deps = tl_unit_deps.size();
    unit_op_fields_used(s, op);
    if (known) unit_memo_check(tl_unit_deps.size() == deps, "an op's state (pieces noted)", key, deps, 0, tl_unit_deps.size(), 0);
    e = {tl_unit_id, key};
}
/// The name of the state at an offset of NvnState, for the counts
std::string unit_state_name(uint32_t off) {
    const auto at = [off](size_t from, size_t n) { return off >= from && off < from + n; };
    char t[48];
#define IN(f) at(offsetof(NvnState, f), sizeof(NvnState::f))
#define PER_STAGE(f, name) \
    if (IN(f)) { \
        snprintf(t, sizeof t, "stage %d " name, (int)((off - offsetof(NvnState, f)) / (sizeof(NvnState::f) / kNvnStages))); \
        return t; \
    }
    PER_STAGE(ubo, "uniform buffers") PER_STAGE(ssbo, "storage buffers") PER_STAGE(tex, "textures") PER_STAGE(samp, "samplers")
    PER_STAGE(img, "images")
#undef PER_STAGE
    if (IN(prog) || IN(has_prog)) return "program";
    if (IN(blend)) return "blend";
    if (IN(color)) return "color";
    if (IN(chmask)) return "channel mask";
    if (IN(ms)) return "multisample";
    if (IN(poly)) return "polygon";
    if (IN(ds)) return "depth-stencil";
    if (IN(vattr) || IN(nvattr)) return "vertex attributes";
    if (IN(vstream)) return "vertex streams";
    if (IN(vbuf)) return "vertex buffers";
    if (IN(rt)) return "render targets";
    if (IN(viewport)) return "viewport";
    if (IN(depth_near) || IN(depth_far)) return "depth range";
    if (IN(scissor)) return "scissor";
    if (IN(stencil_value_mask) || IN(stencil_mask) || IN(stencil_ref)) return "stencil";
    if (IN(poly_offset)) return "polygon offset";
    if (IN(blend_color)) return "blend color";
    if (IN(restart) || IN(restart_index)) return "primitive restart";
    if (IN(depth_clamp)) return "depth clamp";
    if (IN(raster_discard)) return "raster discard";
    if (IN(render_enabled)) return "render enable";
    if (IN(copy_stride)) return "copy stride";
    if (IN(patch_size)) return "patch size";
    if (IN(cs_push) || IN(cs_push_n)) return "push constants";
#undef IN
    return "other";
}
bool cond_always() {   // (RX_VK_COND_ALWAYS=1 (test): every condition holds)
    static const bool v = getenv("RX_VK_COND_ALWAYS") != nullptr;
    return v;
}
struct ParPoint {
    const uint8_t* p;
    NvnState s;
    size_t ub, cond;
    int64_t work;
};
std::vector<ParPoint> par_points;   // (every 64 draws and dispatches of the dry pass)
int64_t dry_work = 0;
size_t ub_first_of_recording = 0;  // (the current recording's first entry)
uint64_t rec_value_now = 0;

bool deferred_late() {   // (RX_VK_DEFERRED_LATE=1: deferred binds read from the game's arrays at the replay)
    static const bool v = getenv("RX_VK_DEFERRED_LATE") != nullptr;
    return v;
}

void ub_prune(uint64_t done) {
    if (ub_updates.empty() || ub_updates.front().value > done) return;
    while (!ub_updates.empty() && ub_updates.front().value <= done) {
        ub_updates.pop_front();
        if (ub_first_of_recording) ub_first_of_recording--;
    }
    ub_list_epoch.fetch_add(1, std::memory_order_relaxed);
}

} // namespace

uint64_t ub_generation() {
    return ub_gen;
}
void ub_thread_off() {
    ub_limit = 0;
}
/// The open gap around [addr, addr+bytes) that no update covers. False when one does. [lo, hi) is that gap.
bool ub_gap(const uint64_t* dst, const uint64_t* end, int n, uint64_t addr, uint64_t bytes, uint64_t* lo, uint64_t* hi) {
    if (!bytes || addr + bytes < addr) return false;
    uint64_t left = 0, right = ~uint64_t{0};
    const uint64_t stop = addr + bytes;
    for (int i = 0; i < n; i++) {
        if (dst[i] < stop && addr < end[i]) return false;
        if (end[i] <= addr && end[i] > left) left = end[i];
        if (dst[i] >= stop && dst[i] < right) right = dst[i];
    }
    *lo = left;
    *hi = right;
    return true;
}
struct UbGapCache {
    uint64_t epoch = 0, lo = 0, hi = 0;
    size_t first = 0, lim = 0;
    bool on = false;
};
thread_local UbGapCache ub_gap_cache;
bool ub_gap_holds(uint64_t addr, uint64_t n, size_t first, size_t lim) {
    return n && ub_gap_cache.on && ub_gap_cache.epoch == ub_list_epoch.load(std::memory_order_relaxed) &&
           ub_gap_cache.first == first && ub_gap_cache.lim == lim && addr >= ub_gap_cache.lo &&
           addr + n >= addr && addr + n <= ub_gap_cache.hi;
}
bool ub_try_gap(size_t first, size_t lim, uint64_t addr, uint64_t n) {
    if (first > lim) return false;
    const uint64_t epoch = ub_list_epoch.load(std::memory_order_relaxed);
    static thread_local std::vector<uint64_t> dst, end;
    dst.clear();
    end.clear();
    dst.reserve(lim - first);
    end.reserve(lim - first);
    for (size_t i = first; i < lim; i++) {
        dst.push_back(ub_updates[i].dst);
        end.push_back(ub_updates[i].dst + ub_updates[i].bytes.size());
    }
    uint64_t lo = 0, hi = 0;
    if (!ub_gap(dst.data(), end.data(), (int)dst.size(), addr, n, &lo, &hi)) return false;
    if (ub_list_epoch.load(std::memory_order_relaxed) != epoch) return false;   // (the list changed: do not keep the gap)
    ub_gap_cache = {epoch, lo, hi, first, lim, true};
    return true;
}
// (a draw reads the same uniform words as the draw before it. The gap is what says later updates missed the word:
// it is kept while that gap covers it and its page is unstamped)
struct UbWord {
    uint64_t addr = 0, rec = 0;
    uint32_t page = 0, v = 0;
    bool on = false;
};
thread_local UbWord ub_words[1024];
bool ub_word_hit(uint64_t addr, size_t lim, uint32_t* out) {
    UbWord& w = ub_words[(addr >> 2) & 1023];
    if (!w.on || w.addr != addr || w.rec != rec_value_now || w.page != memory_page_stamp(addr)) return false;
    if (!ub_gap_holds(addr, 4, 0, lim)) return false;
    *out = w.v;
    return true;
}
// (a range an update does overlap: the stream copy stays while the gap's update list is unchanged and the copy is
// still in the recording's stream. A range in the gap has no copy)
struct UbCopy {
    const uint8_t* base = nullptr;
    uint64_t addr = 0, n = 0, at = 0, rec = 0, view = 0, epoch = 0;
    size_t lim = 0, first = 0;
    bool on = false;
};
thread_local UbCopy ub_copies[8];
bool ub_copy_hit(uint64_t addr, uint64_t n, const uint8_t* base, size_t first, size_t lim, uint64_t* at) {
    UbCopy& c = ub_copies[((addr >> 4) ^ n) & 7];
    if (!c.on || c.base != base || c.addr != addr || c.n != n || c.first != first || c.lim != lim ||
        c.rec != rec_value_now || c.epoch != ub_list_epoch.load(std::memory_order_relaxed) ||
        c.view != memory_capture_view())
        return false;
    if (!stream_holds(base, c.at, n)) return false;
    *at = c.at;
    return true;
}
void ub_copy_keep(uint64_t addr, uint64_t n, const uint8_t* base, size_t first, size_t lim, uint64_t at,
                  uint64_t view, uint64_t epoch) {
    if (view != memory_capture_view()) return;
    if (epoch != ub_list_epoch.load(std::memory_order_relaxed)) return;
    UbCopy& c = ub_copies[((addr >> 4) ^ n) & 7];
    c = {};
    c.on = true, c.base = base, c.addr = addr, c.n = n, c.at = at, c.first = first, c.lim = lim;
    c.rec = rec_value_now, c.view = view, c.epoch = epoch;
}
// RX_VK_UB_NO_UPDATES_FAST (on by default, 0: off): with no uniform update before this place in the stream (the list empty,
// or a background thread), ub_overlay and ub_read leave out the gap tests: no update can cover the range.
bool ub_no_updates_fast() {
    static const bool v = !getenv("RX_VK_UB_NO_UPDATES_FAST") || atoi(getenv("RX_VK_UB_NO_UPDATES_FAST")) != 0;
    return v;
}
// RX_VK_UB_STATS=1 (off by default; counts only): a line every 120 presents with a frame's ub_read calls, its word
// cache's hits, the reads that went on to memory_read_as_submitted, ub_overlay calls, and the draws' descriptors.
bool ub_stats_on() {
    static const bool v = getenv("RX_VK_UB_STATS") && atoi(getenv("RX_VK_UB_STATS")) != 0;
    return v;
}
std::atomic<int64_t> st_ubs_reads{0}, st_ubs_word_hits{0}, st_ubs_slow{0}, st_ubs_overlay_calls{0}, st_ubs_fast{0};
std::atomic<int64_t> st_ubs_desc[3];
#define UBS(c) do { if (ub_stats_on()) (c).fetch_add(1, std::memory_order_relaxed); } while (0)
void ub_stats_desc(int kind) {
    if (ub_stats_on() && kind >= 0 && kind < 3) st_ubs_desc[kind].fetch_add(1, std::memory_order_relaxed);
}
void ub_stats_report(double frames) {
    if (!ub_stats_on()) return;
    static int64_t l[8], l_sub[4];
    const int64_t now[8] = {st_ubs_reads.load(), st_ubs_word_hits.load(), st_ubs_slow.load(), st_ubs_overlay_calls.load(),
                            st_ubs_fast.load(), st_ubs_desc[0].load(), st_ubs_desc[1].load(), st_ubs_desc[2].load()};
    int64_t sub[4] = {};
    memory_submitted_cache_stats(&sub[0], &sub[1], &sub[2], &sub[3]);
    logf("vk: a frame (RX_VK_UB_STATS): %.0f ub_read calls, %.0f word-cache hits, %.0f slow-path reads, %.0f ub_overlay "
         "calls, %.0f through the no-updates path; descriptors: %.0f built, %.0f from a memo, %.0f kept from the draw before; "
         "page cache (RX_VK_SUBMITTED_PAGE_CACHE): %.0f from a kept copy, %.0f guest memory on a kept answer, %.0f made "
         "again, %.0f reads over two pages",
         (now[0] - l[0]) / frames, (now[1] - l[1]) / frames, (now[2] - l[2]) / frames, (now[3] - l[3]) / frames,
         (now[4] - l[4]) / frames, (now[7] - l[7]) / frames, (now[6] - l[6]) / frames, (now[5] - l[5]) / frames,
         (sub[0] - l_sub[0]) / frames, (sub[1] - l_sub[1]) / frames, (sub[2] - l_sub[2]) / frames,
         (sub[3] - l_sub[3]) / frames);
    for (int i = 0; i < 8; i++) l[i] = now[i];
    for (int i = 0; i < 4; i++) l_sub[i] = sub[i];
}
// RX_VK_UB_FINAL_CHECK=1 (off by default; a measurement, nothing it reads is used): a ub_read whose bytes came from a
// capture's copy is compared with guest memory as it is now. Counted: the reads so checked and the ones that differ
// (the game wrote the bytes again between that submit and this replay); the first 16 differing addresses are logged.
bool ub_final_check_on() {
    static const bool v = getenv("RX_VK_UB_FINAL_CHECK") && atoi(getenv("RX_VK_UB_FINAL_CHECK")) != 0;
    return v;
}
void ub_final_check(uint64_t addr, const void* got, uint64_t n) {
    static std::atomic<int64_t> reads{0}, from_cap{0}, differ{0}, unread{0}, told{0};
    const int64_t k = reads.fetch_add(1, std::memory_order_relaxed) + 1;
    if (memory_last_read_from_capture() && n && n <= 256) {
        uint8_t live[256];
        from_cap.fetch_add(1, std::memory_order_relaxed);
        if (!host->gpu_read(addr, live, n)) {
            unread.fetch_add(1, std::memory_order_relaxed);
        } else if (std::memcmp(live, got, (size_t)n) != 0) {
            differ.fetch_add(1, std::memory_order_relaxed);
            if (told.fetch_add(1, std::memory_order_relaxed) < 16) {
                uint32_t a = 0, b = 0;
                std::memcpy(&a, got, std::min<size_t>(4, (size_t)n)), std::memcpy(&b, live, std::min<size_t>(4, (size_t)n));
                logf("vk: RX_VK_UB_FINAL_CHECK: %#llx +%llu differs: the capture has %#x, guest memory now %#x (recording %llu)",
                     (unsigned long long)addr, (unsigned long long)n, a, b, (unsigned long long)rec_value_now);
            }
        }
    }
    if (k % 50000 == 0)
        logf("vk: RX_VK_UB_FINAL_CHECK: %lld slow-path ub_reads so far, %lld from a capture and compared, %lld differ from "
             "guest memory now, %lld unreadable", (long long)k, (long long)from_cap.load(), (long long)differ.load(),
             (long long)unread.load());
}

uint64_t ub_overlay(uint64_t addr, uint64_t n, uint8_t* base, const std::function<uint64_t(uint64_t)>& alloc) {
    if (tl_unit) return UINT64_MAX;
    // (a worker: those before its place in the stream; a background thread: none, not even the list's size)
    const size_t lim = ub_limit ? std::min(ub_limit, ub_updates.size()) : 0;
    UBS(st_ubs_overlay_calls);
    if (!lim && ub_no_updates_fast()) return UINT64_MAX;   // (the scan below finds none either)
    static const bool cur_only = getenv("RX_VK_UB_CUR_ONLY") != nullptr;   // (A/B: this submission's updates only)
    const size_t first = cur_only ? std::min(ub_first_of_recording, lim) : 0;
    if (ub_gap_holds(addr, n, first, lim)) return UINT64_MAX;
    const uint64_t view = memory_capture_view();
    uint64_t kept = 0;
    if (ub_copy_hit(addr, n, base, first, lim, &kept)) return kept;
    if (ub_try_gap(first, lim, addr, n)) return UINT64_MAX;
    const uint64_t epoch = ub_list_epoch.load(std::memory_order_relaxed);
    bool any = false;
    for (size_t i = first; i < lim; i++) {
        const UbUpdate& u = ub_updates[i];
        if (u.dst < addr + n && addr < u.dst + u.bytes.size()) {
            any = true;
            break;
        }
    }
    if (!any) return UINT64_MAX;
    const uint64_t at = alloc(n);
    if (at == UINT64_MAX) return UINT64_MAX;
    uint8_t* p = base + at;
    if (!memory_read_as_submitted(addr, p, n)) std::memset(p, 0, n);
    for (size_t i = first; i < lim; i++) {
        const UbUpdate& u = ub_updates[i];
        const uint64_t lo = std::max(addr, u.dst), hi = std::min(addr + n, u.dst + u.bytes.size());
        if (lo < hi) std::memcpy(p + (lo - addr), u.bytes.data() + (lo - u.dst), hi - lo);
    }
    st_ub_overlays++;
    ub_copy_keep(addr, n, base, first, lim, at, view, epoch);
    return at;
}

/// Guest memory as the stream's place sees it: as it was at the submission (the capture), with the uniform updates
/// the stream made before this place (a worker: before its segment) over it. For what the replay reads on the CPU for
/// the GPU's sake (handles in uniform and storage buffers): the game's memory now may be its next frames'.
bool ub_read(uint64_t addr, void* dst, uint64_t n) {
    if (tl_unit) return unit_memory_read(addr, dst, n);   // (RX_VK_UNITS: no update ops in a unit)
    const size_t lim = ub_limit ? std::min(ub_limit, ub_updates.size()) : 0;
    UBS(st_ubs_reads);
    if (!lim && ub_no_updates_fast()) {   // (a word is kept by its recording and its page's stamp alone: no gap to hold)
        UBS(st_ubs_fast);
        UbWord* w = n == 4 ? &ub_words[(addr >> 2) & 1023] : nullptr;
        const uint32_t page = w ? memory_page_stamp(addr) : 0;
        if (w && w->on && w->addr == addr && w->rec == rec_value_now && w->page == page) {
            UBS(st_ubs_word_hits);
            std::memcpy(dst, &w->v, 4);
            return true;
        }
        UBS(st_ubs_slow);
        if (!memory_read_as_submitted(addr, dst, n)) return false;
        if (ub_final_check_on()) ub_final_check(addr, dst, n);
        if (w && page == memory_page_stamp(addr)) {
            uint32_t v = 0;
            std::memcpy(&v, dst, 4);
            *w = {};
            w->on = true, w->addr = addr, w->v = v, w->rec = rec_value_now, w->page = page;
        }
        return true;
    }
    if (n == 4) {
        uint32_t v = 0;
        if (ub_word_hit(addr, lim, &v)) {
            UBS(st_ubs_word_hits);
            std::memcpy(dst, &v, 4);
            return true;
        }
    }
    const uint32_t page = n == 4 ? memory_page_stamp(addr) : 0;
    UBS(st_ubs_slow);
    if (!memory_read_as_submitted(addr, dst, n)) return false;
    if (ub_final_check_on()) ub_final_check(addr, dst, n);
    // (most words are not inside an inline update: the scan that finds that is kept for the gap, and the next words
    // in the gap do not walk the list. A word kept from that gap is the capture's own bytes)
    if (ub_gap_holds(addr, n, 0, lim) || ub_try_gap(0, lim, addr, n)) {
        if (n == 4 && page == memory_page_stamp(addr)) {
            UbWord& w = ub_words[(addr >> 2) & 1023];
            uint32_t v = 0;
            std::memcpy(&v, dst, 4);
            w = {};
            w.on = true, w.addr = addr, w.v = v, w.rec = rec_value_now, w.page = page;
        }
        return true;
    }
    for (size_t i = 0; i < lim; i++) {
        const UbUpdate& u = ub_updates[i];
        const uint64_t lo = std::max(addr, u.dst), hi = std::min(addr + n, u.dst + u.bytes.size());
        if (lo < hi) std::memcpy((uint8_t*)dst + (lo - addr), u.bytes.data() + (lo - u.dst), hi - lo);
    }
    return true;
}

namespace {
uint64_t fence();   // (the last submission's value)

/// The recording's uniform updates into guest memory (after its draws: the ones that came after an update read
/// their overlay copies)
void flush_ub_updates(VkCommandBuffer cmd) {
    if (ub_first_of_recording >= ub_updates.size()) return;
    GprofSpan gp(cmd, "ubupd (the stream's uniform updates -> guest memory, with its barriers)");
    gp.items = (int)(ub_updates.size() - ub_first_of_recording);
    full_barrier(cmd);
    for (size_t i = ub_first_of_recording; i < ub_updates.size(); i++)
        gpu_write(cmd, ub_updates[i].dst, ub_updates[i].bytes.data(), ub_updates[i].bytes.size()), gp.bytes += ub_updates[i].bytes.size();
    full_barrier(cmd);
}

/// (mesh shading: the stages its resources are bound to, beyond NVN's six)
void log_stage_bind(uint32_t op, int stage) {
    static int logged[64];
    if (stage >= 0 && stage < 64 && logged[stage]++ < 3) logf("vk: record %u binds to stage %d", op, stage);
}

void maybe_split(VkCommandBuffer& cmd);

// (RX_VK_EVENT_ORDER_AT_WAIT=1, off by default) A CPU-written event signal records nothing on the GPU, as with
// RX_VK_EVENT_SIGNAL_NO_BARRIER=1, and the wait that reads the event records the barrier instead: signal + wait is how NVN
// orders work, a signal alone is not. And a command buffer recorded in one piece (record_segment) goes without the barriers
// at its two ends that only a piece recorded by a thread of its own needs: with RX_VK_PARALLEL they stood in for the signals'
bool event_order_at_wait() {
    static const bool on = [] {
        const char* e = getenv("RX_VK_EVENT_ORDER_AT_WAIT");
        const bool v = e && atoi(e) != 0;
        if (v) logf("vk: RX_VK_EVENT_ORDER_AT_WAIT on: event signals and whole command buffers record no barrier, event waits do");
        return v;
    }();
    return on;
}
std::atomic<int64_t> st_eo_signals, st_eo_waits, st_eo_buffers;   // (what the knob left out or added)

// (the GPU writes the event value; else the CPU does at replay time)
bool event_gpu_on() {
    static const bool v = getenv("RX_VK_EVENT_GPU") != nullptr;
    return v;
}

// (RX_VK_EVENT_SIGNAL_NO_BARRIER: a CPU-written signal records no end_pass or full_barrier; on by default, 0 turns it off)
bool event_signal_no_barrier() {
    static const bool on = [] {
        const char* e = getenv("RX_VK_EVENT_SIGNAL_NO_BARRIER");
        const bool v = brules::event_signal_no_barrier_on(e ? e : "1");
        if (v) logf("vk: RX_VK_EVENT_SIGNAL_NO_BARRIER on: CPU-written event signals record no end_pass or barrier "
                    "(RX_VK_EVENT_GPU still orders its write)");
        return v;
    }();
    if (event_order_at_wait()) return st_eo_signals++, true;   // (asked once a signal: the wait records the barrier)
    return on;
}

/// The handles already stored, so a rebind of the same ones does not rebuild descriptors
bool handles_unchanged(const uint64_t* have, const uint64_t* next, int n) {
    if (n < 0) return false;
    for (int i = 0; i < n; i++)
        if (have[i] != next[i]) return false;
    return true;
}
/// A uniform or storage binding already stored
bool buf_unchanged(int32_t stage, int32_t index, uint64_t addr, uint64_t size, int32_t nstage, int32_t nindex,
                   uint64_t naddr, uint64_t nsize) {
    return stage == nstage && index == nindex && addr == naddr && size == nsize;
}

/// (RX_VK_UNITS_CHECK, the dry walk) what the unit's op at p used of the state, against the state here: the same, or logged
int64_t st_check_reads, st_check_differ, st_check_units, st_check_unmatched;
std::map<std::string, int64_t> check_differ_by;
void unit_check_op(const NvnState& s, const uint8_t* p) {
    for (; unit_read_at < unit_reads->size() && (*unit_reads)[unit_read_at].p == p; unit_read_at++) {
        const UnitRead& r = (*unit_reads)[unit_read_at];
        st_check_reads++;
        if (unit_bytes_hash((const uint8_t*)&s + r.off, r.n) == r.hash) continue;
        st_check_differ++, check_differ_by[unit_state_name(r.off)]++;
        static int told;
        nvn_op_hdr h;
        std::memcpy(&h, p, sizeof h);
        if (told++ < 40) logf("vk: units check: op %u of a unit used other state than the replay has there: %s", (unsigned)h.op,
                              unit_state_name(r.off).c_str());
    }
}

/// What the command buffer being translated set: f, n bytes of s from here on its own
#define UNIT_SET(f, n) \
    do { \
        if (tl_unit) unit_state_set(s, (f), (n)); \
    } while (0)

/// A replay()'s StateGens: new numbers at its start, as the state may have come from anywhere (another queue's, a segment's
/// or a unit's copy, a walk ahead), and for the replay() around it once this one is done
struct StateGensScope {
    StateGens g;
    StateGens* const was = cur_state_gens;
    const NvnState* const was_of = cur_state_gens_of;
    explicit StateGensScope(const NvnState& s) {
        state_gens_renew(g);
        cur_state_gens = &g, cur_state_gens_of = &s;
    }
    ~StateGensScope() {
        cur_state_gens = was, cur_state_gens_of = was_of;
        if (was) state_gens_renew(*was);
    }
    StateGensScope(const StateGensScope&) = delete;
    StateGensScope& operator=(const StateGensScope&) = delete;
};
/// from's bytes into to; false: they were there already
bool state_put(void* to, const void* from, size_t n) {
    if (!std::memcmp(to, from, n)) return false;
    std::memcpy(to, from, n);
    return true;
}

void replay(VkCommandBuffer& cmd, NvnState& s, const uint8_t* p, const uint8_t* end = nullptr) {
    const Mode mode = rmode;
    const bool scan = mode == Mode::Scan, dry = mode == Mode::Dry || scan, worker = mode == Mode::Worker;
    StateGensScope gens(s);
    const auto dyn_set = [&] { gens.g.dyn_gen = state_gen_next(); };
    const auto pipe_set = [&] { gens.g.pipe_gen = state_gen_next(); };
    const auto vb_set = [&] { gens.g.vb_gen = state_gen_next(); };
    for (;;) {
        if (p == end) return;
        nvn_op_hdr h;
        std::memcpy(&h, p, sizeof h);
        const uint8_t* a = p + 8;
        const uint32_t avail = h.size - 8;
        if (tl_unit) unit_op = p, unit_op_state_used(s, h.op);
        if (unit_reads && unit_dry) unit_check_op(s, p);
        switch (h.op) {
        case NOP_END: return;
        case NOP_BEGIN: case NOP_JUMP: case NOP_CALL: break;
        // ---- memory the stream writes: on the GPU timeline ----
        case NOP_SIGNAL_EVENT: {
            if (scan) break;
            if (!worker) {   // (in stream order: the replay thread's pass)
                const auto e = payload<nvn_p_signal>(a, avail);
                ev_cpu_apply();
                auto it = ev_values.find(e.gpu);
                uint32_t old = it != ev_values.end() ? it->second : 0;
                if (it == ev_values.end()) host->gpu_read(e.gpu, &old, 4);
                ev_values[e.gpu] = e.mode == NVN_EVENT_SIGNAL_MODE_ADD ? old + e.value : e.value;
            }
            // (RX_VK_UNITS: a unit is recorded before its submit, so it leaves the CPU's write to the submit's dry walk)
            if (dry && !(unit_dry && !scan && !event_gpu_on())) break;
            if (tl_unit) {
                if (event_gpu_on()) unit_fail("an event the GPU writes");
                break;
            }
            const auto e = payload<nvn_p_signal>(a, avail);
            uint32_t v = e.value;
            if (e.mode == NVN_EVENT_SIGNAL_MODE_ADD) {   // (the add on the CPU's view: events are few and in order)
                uint32_t old = 0;
                host->gpu_read(e.gpu, &old, 4);
                v = old + e.value;
            }
            const bool event_gpu = event_gpu_on();
            // (a CPU-written signal has no GPU command after it to order, and NVN's signal orders no later work:
            // vk_barrier_rules.h. A dump keeps the pass breaks: its images are per pass.)
            if (!dry && (brules::event_signal_needs_barrier(event_gpu, event_signal_no_barrier()) || dump_on())) {
                end_pass(cmd);
                GprofSpan gp(cmd, "event signal (barrier, write, barrier)");
                full_barrier(cmd);
            }
            // (afterglow) written by the CPU at replay: Duskbloods' main thread spun on nvnEventGetValue, the GPU's write never
            // reaching guest memory over the dma-buf import. RX_VK_EVENT_GPU=1: the GPU's write, as before
            if (dry) {   // (unit_dry: the write alone)
                host->gpu_write(e.gpu, &v, 4);
                break;
            }
            if (event_gpu) gpu_write(cmd, e.gpu, &v, 4);
            else host->gpu_write(e.gpu, &v, 4);
            break;
        }
        case NOP_WAIT_EVENT: {   // (a wait for an event another queue's work signals: submit_job orders them)
            if (!dry && (event_order_at_wait() || tl_unit)) {   // (what came before the signal, done and visible from the wait on)
                end_pass(cmd);
                full_barrier(cmd, "barrier (event wait)");
                if (tl_unit) st_unit_waits++;   // (each lane's line counts its own)
                else st_eo_waits++;
            }
            if (worker || scan) break;
            const auto w = payload<nvn_p_wait_event>(a, avail);
            ev_cpu_apply();
            const uint32_t have = event_value_in(ev_values, w.gpu);
            if (event_wait_met(have, w.mode, w.value)) {
                st_waits_met++;
            } else if (suspend_ok) {   // (on once that work is replayed; a dry pass: its part up to here)
                suspend_at = p;
                return;
            } else {
                st_waits_unmet++;
                static int logged;
                if (logged++ < 20 || st_waits_unmet % 5000 == 0)
                    logf("vk: a wait not met in replay order: event %#llx wants %s %u, has %u (submit %llu; %lld met, %lld "
                         "not)", (unsigned long long)w.gpu, w.mode == 0 ? "==" : ">=", w.value, have,
                         (unsigned long long)st_submits, (long long)st_waits_met, (long long)st_waits_unmet);
            }
            break;
        }
        case NOP_REPORT_COUNTER: {
            if (worker || scan) break;   // (written by the dry pass, in stream order)
            const auto c = payload<nvn_p_counter>(a, avail);
            const bool flag_written = (c.type & NVN_COUNTER_WRITTEN) != 0;   // (a clear flag: nvn_native.c wrote it as it was recorded)
            const bool samples = (uint32_t)c.type == NVN_COUNTER_TYPE_SAMPLES_PASSED;
            // (timestamps on the guest tick clock in counter ticks (19.2 MHz, nvnDeviceGetTimestampInNanoseconds
            // converts), the replay's time; occlusion counts grow with every draw, as in the WebGPU renderer)
            // (the GPU's time as the game measures it: from the frame's present on, at RX_VK_TS_SCALE (default 0.1)
            // times the real clock. The reports are written as the replay records them, so the real clock gave the
            // replay's time and its lag, not the GPU's: MKW's dynamic resolution moved every frame (each new size a
            // new set of ~20 render targets, re-registered textures, 20-25 ms of replay a frame) and kept low. The
            // GPU takes 6-7 ms a frame at the resolution it then holds. RX_VK_TS_SCALE=1: the real clock;
            // RX_VK_TS_GLOBAL=1: scaled from the start, not from each present.)
            static const double ts_scale = getenv("RX_VK_TS_SCALE") ? atof(getenv("RX_VK_TS_SCALE")) : 0.1;
            static const bool ts_global = getenv("RX_VK_TS_GLOBAL") != nullptr;
            static uint64_t ts_base = 0;
            uint64_t ns = host->ticks() * 32;
            if (ts_scale != 1.0) {
                const uint64_t base = ts_global ? (ts_base ? ts_base : (ts_base = ns)) : std::min(ns, ts_anchor_ns ? ts_anchor_ns : ns);
                ns = base + (uint64_t)((double)(ns - base) * ts_scale);
            }
            // (afterglow) Every samples-passed report reads 4096: everything visible. The count of 16 a draw since the reset went
            // up and down from frame to frame, and OoT's sun visibility followed it: for one frame in ~70 the sunlight left the
            // ground and the haze brightened over the whole picture (one-frame flicker, most of it at load-in; 30-52 per 2,700
            // frames in Kokiri, 4-6 with this, RX 7900 GRE). RX_VK_OCC_FIXED=<n>: that value; -1: the per-draw count as before
            static const int64_t occ_fixed = getenv("RX_VK_OCC_FIXED") ? atoll(getenv("RX_VK_OCC_FIXED")) : 4096;
            // (RX_VK_OCC_STEP on, =0 off: count x report n, so end - begin reads visible; f_844cdf80 wants >= 11)
            static const bool occ_step = occ_fixed > 0 && (!getenv("RX_VK_OCC_STEP") || atoi(getenv("RX_VK_OCC_STEP")) != 0);
            static std::atomic<uint64_t> occ_n{0}, occ_skipped{0};
            uint64_t occ = occ_fixed >= 0 ? (uint64_t)occ_fixed : s.samples_passed;
            if (samples && occ_step) {
                static std::once_flag told;
                std::call_once(told, [] { logf("vk: RX_VK_OCC_STEP on: occlusion counts step by %lld a report", (long long)occ_fixed); });
                if (occ_cond_slot(c.addr) == c.addr) {
                    const uint64_t k = ++occ_skipped;   // (logs the first 4, then each power of two)
                    if (k <= 4 || !(k & (k - 1)))
                        logf("vk: RX_VK_OCC_STEP: report at %#llx is read by a render condition: fixed count kept (%llu so far)",
                             (unsigned long long)c.addr, (unsigned long long)k);
                } else {
                    occ = (uint64_t)occ_fixed * (occ_n.fetch_add(1, std::memory_order_relaxed) + 1);
                }
            }
            const uint64_t rec[2] = {samples ? occ : 0, ns * 12 / 625};
            if (dump_on())
                logf("vk: dump-op %03d REPORT_COUNTER type %d at %#llx: %llu", dump_seq(), (int)c.type,
                     (unsigned long long)c.addr, (unsigned long long)rec[0]);
            // (written now, in stream order, not on the GPU timeline: SetRenderEnableConditional reads these words at
            // replay time, and MKW gates clears with them as TOTK does (the CPU writes 1 to ask for a clear, the report
            // after the clear resets it). A GPU-timeline write left the 1 in place for the stream's later conditions on
            // the same words, depending on how far the GPU was: extra clears of the HDR target, black frames at random;
            // and its late write could undo the game's next request. No pass ends for it either.)
            if (flag_written) host->gpu_write(c.addr + 8, rec + 1, 8);
            else host->gpu_write(c.addr, rec, sizeof rec);
            if (memory_device_only(c.addr, sizeof rec)) {   // (RX_VK_NOCPU_DEVICE: the conditions read it; a shader would not)
                static std::atomic<int> told{0};
                if (told.fetch_add(1, std::memory_order_relaxed) < 8)
                    logf("vk: counter report at %#llx in a pool held in VRAM: written to guest memory only", (unsigned long long)c.addr);
            }
            memory_cpu_owned(host->gpu_guest(c.addr), sizeof rec);   // (vk_memory.cpp: kept out of the mirrors' write-backs)
            break;
        }
        case NOP_RESET_COUNTER: {
            const auto c = payload<nvn_p_counter>(a, avail);
            if (c.type == NVN_COUNTER_TYPE_SAMPLES_PASSED) s.samples_passed = 0;
            break;
        }
        case NOP_COPY_B2B: {
            if (dry) break;
            ParLock lk;
            const auto c = payload<nvn_p_copy_bb>(a, avail);
            if (tl_unit) tl_unit_copies.push_back(c);
            BufferRef src = gpu_buffer_bind(c.src, c.size, false), dst = gpu_buffer_bind(c.dst, c.size, true);
            {   // (RX_VK_WATCH_RANGE=<lo>:<hi>: buffer copies into it or out of it, 400 lines)
                static const std::pair<uint64_t, uint64_t> range = [] {
                    unsigned long long lo = 0, hi = 0;
                    if (const char* e = getenv("RX_VK_WATCH_RANGE")) sscanf(e, "%llx:%llx", &lo, &hi);
                    return std::pair<uint64_t, uint64_t>{lo, hi};
                }();
                static int logged;
                const bool hit = range.second && ((c.dst < range.second && c.dst + c.size > range.first) ||
                                                  (c.src < range.second && c.src + c.size > range.first));
                if (hit && logged++ < 400)
                    logf("vk: watch range buffer copy %#llx -> %#llx (%#llx bytes): source %s, destination %s", (unsigned long long)c.src,
                         (unsigned long long)c.dst, (unsigned long long)c.size, src ? "bound" : "NOT bound",
                         dst ? "bound" : "NOT bound (on the CPU)");
            }
            end_pass(cmd);
            GprofSpan gp(cmd, "copy buffer->buffer (with its barriers)");
            gp.bytes = c.size;
            full_barrier(cmd);
            if (tl_unit && !(src && dst)) unit_abandon("a buffer copy made on the CPU");
            if (src && dst) {
                const VkBufferCopy r{src.offset, dst.offset, c.size};
                vkCmdCopyBuffer(cmd, src.buffer, dst.buffer, 1, &r);
                const uint64_t guest = host->gpu_guest(c.dst);
                if (guest) memory_stamp_gpu(guest, c.size);
            } else {   // (outside the pools: on the CPU)
                for (uint64_t done = 0; done < c.size;) {
                    uint8_t buf[65536];
                    const uint64_t k = std::min<uint64_t>(sizeof buf, c.size - done);
                    if (!host->gpu_read(c.src + done, buf, k) || !host->gpu_write(c.dst + done, buf, k)) break;
                    done += k;
                }
            }
            // (RX_VK_COPY_BUF_GATE=1, off by default: a copy on the GPU leaves its barrier to its first reader, xfer_barrier)
            static const bool gate = getenv("RX_VK_COPY_BUF_GATE") && atoi(getenv("RX_VK_COPY_BUF_GATE")) != 0;
            if (gate && src && dst) xfer_barrier(cmd, c.dst, c.dst + c.size);
            else full_barrier(cmd);
            break;
        }
        case NOP_CLEAR_BUF: {   // (afterglow) nvnCommandBufferClearBuffer: on the GPU in order, as a buffer copy
            const auto c0 = payload<nvn_p_clear_buf>(a, avail);
            // (the small ones are the counters the reports and conditions use, which happen here on the CPU in stream order. Left
            // to the GPU, a clear earlier in the stream reached guest memory after a later report and wiped it, as far as the GPU
            // was behind: lights and whole rooms switched off by their conditions for a frame. RX_VK_CLEAR_CPU_MAX=0: on the GPU)
            static const uint64_t cpu_max = getenv("RX_VK_CLEAR_CPU_MAX") ? (uint64_t)atoll(getenv("RX_VK_CLEAR_CPU_MAX")) : 256;
            const bool in_stream = c0.size && c0.size <= cpu_max;
            if (in_stream && !worker && !scan) {
                uint32_t words[64];
                for (auto& w : words) w = c0.value;
                host->gpu_write(c0.dst, words, c0.size);
            }
            if (dry) break;
            ParLock lk;
            const auto c = c0;
            if (!c.size) break;
            BufferRef dst = gpu_buffer_bind(c.dst, c.size, true);
            {   // (EvilOOT: RX_VK_WATCH_RANGE, the clears into it too)
                unsigned long long lo = 0, hi = 0;
                static const char* e = getenv("RX_VK_WATCH_RANGE");
                if (e) sscanf(e, "%llx:%llx", &lo, &hi);
                static int logged;
                if (hi && c.dst < hi && c.dst + c.size > lo && logged++ < 400)
                    logf("vk: watch range buffer clear %#llx (%#llx bytes) to %#x: %s", (unsigned long long)c.dst,
                         (unsigned long long)c.size, (unsigned)c.value, dst ? "on the GPU" : "NOT bound");
            }
            end_pass(cmd);
            GprofSpan gp(cmd, "clear buffer (with its barriers)");
            gp.bytes = c.size;
            full_barrier(cmd);
            bool filled = false;
            if (dst && !(dst.offset & 3) && !(c.size & 3)) {
                vkCmdFillBuffer(cmd, dst.buffer, dst.offset, c.size, c.value);
                const uint64_t guest = host->gpu_guest(c.dst);
                if (guest && !in_stream) memory_stamp_gpu(guest, c.size);
                filled = true;
            } else if (!in_stream) {   // (outside the pools or unaligned: on the CPU)
                if (tl_unit) unit_abandon("a buffer clear made on the CPU");
                uint32_t buf[1024];
                for (auto& w : buf) w = c.value;
                for (uint64_t done = 0; done < c.size;) {
                    const uint64_t k = std::min<uint64_t>(sizeof buf, c.size - done);
                    if (!host->gpu_write(c.dst + done, buf, k)) break;
                    done += k;
                }
            }
            // (RX_VK_XFER_BARRIER_GATE=1: the fill's write reaches its reader with one barrier there, not one here; a clear
            // done on the CPU has no transfer write to gate)
            if (filled) xfer_barrier(cmd, c.dst, c.dst + c.size);
            else full_barrier(cmd);
            break;
        }
        case NOP_COPY_B2T: if (!dry) { ParLock lk; copy_b2t(cmd, s, payload<nvn_p_copy_bt>(a, avail), true); } break;
        case NOP_COPY_T2B: if (!dry) { ParLock lk; copy_b2t(cmd, s, payload<nvn_p_copy_bt>(a, avail), false); } break;
        case NOP_COPY_T2T: if (!dry) { ParLock lk; copy_t2t(cmd, s, payload<nvn_p_copy_tt>(a, avail)); } break;
        case NOP_CLEAR_TEX:
            if (!dry) {
                ParLock lk;
                const nvn_p_clear_tex cp = payload<nvn_p_clear_tex>(a, avail);
                clear_tex(cmd, s, cp);
                // (afterglow) RX_VK_RECLEAR_TAKE=1: a clear of the whole texture takes the CPU's writes after it over the
                // clear, as a first one does; the game's text cache, cleared when the language changes (README's ghost letters)
                static const bool reclear_take = getenv("RX_VK_RECLEAR_TAKE") && atoi(getenv("RX_VK_RECLEAR_TAKE")) != 0;
                if (reclear_take) clear_tex_note_whole(cp);
            }
            break;
        case NOP_UPDATE_UB: {
            if (worker) {   // (appended by the dry pass: the draws after it read it from here on)
                ub_limit++, ub_gen++;
                break;
            }
            if (scan) break;
            const auto u = payload<nvn_p_update_ub>(a, avail);
            if (dump_on() && u.size && u.size <= avail - sizeof u) {   // (in a dump: each update, its first words)
                float f[12] = {};
                std::memcpy(f, a + sizeof u, std::min<size_t>(sizeof f, u.size));
                logf("vk: dump-op %03d UPDATE_UB %#llx +%#x: %.5g %.5g %.5g %.5g | %.5g %.5g %.5g %.5g | %.5g %.5g %.5g %.5g", dump_seq(),
                     (unsigned long long)u.dst, (unsigned)u.size, f[0], f[1], f[2], f[3], f[4], f[5], f[6], f[7], f[8], f[9], f[10], f[11]);
            }
            if (u.size && u.size <= avail - sizeof u) {
                UbUpdate up{rec_value_now, u.dst, std::vector<uint8_t>(a + sizeof u, a + sizeof u + u.size)};
                ub_updates.push_back(std::move(up));
                ub_list_epoch.fetch_add(1, std::memory_order_relaxed);
                ub_gen++;
                st_ub_updates++;
            }
            break;
        }
        // ---- state ----
        case NOP_SET_RT: s.rt = payload<nvn_p_set_rt>(a, avail), s.rt_serial++; UNIT_SET(&s.rt, sizeof s.rt); break;
        case NOP_VIEWPORTS: {
            const auto v = payload<nvn_p_viewports>(a, avail);
            for (int i = 0; i < v.n && v.first + i < 16; i++) {
                if (state_put(s.viewport[v.first + i], v.v[i], 16)) dyn_set();
                UNIT_SET(s.viewport[v.first + i], 16);
            }
            break;
        }
        case NOP_SCISSOR: {
            const auto c = payload<nvn_p_scissor>(a, avail);
            const int32_t to[4] = {(int32_t)c.x, (int32_t)c.y, (int32_t)c.w, (int32_t)c.h};
            static_assert(sizeof to == sizeof s.scissor);
            if (state_put(s.scissor, to, sizeof to)) dyn_set();
            UNIT_SET(s.scissor, sizeof s.scissor);
            break;
        }
        case NOP_DEPTH_RANGE: {
            const auto d = payload<nvn_p_depth_range>(a, avail);
            const float n = d.n, f = d.f;
            if (state_put(&s.depth_near, &n, 4) | state_put(&s.depth_far, &f, 4)) dyn_set();
            UNIT_SET(&s.depth_near, 4);
            UNIT_SET(&s.depth_far, 4);
            break;
        }
        case NOP_BIND_PROGRAM: {
            const auto b = payload<nvn_p_bind_program>(a, avail);
            // (the same program bound again: its descriptors already stand)
            const bool same = b.prog && s.has_prog ? std::memcmp(&s.prog, b.prog, sizeof s.prog) == 0 : !b.prog && !s.has_prog;
            if (!same) s.bind_gen++;
            if (b.prog) s.prog = *b.prog;
            s.has_prog = b.prog != nullptr && b.prog->nstage > 0;
            if (b.prog) UNIT_SET(&s.prog, sizeof s.prog);
            UNIT_SET(&s.has_prog, sizeof s.has_prog);
            break;
        }
        case NOP_BIND_STATE: {
            const auto b = payload<nvn_p_bind_state>(a, avail);
            switch (b.kind) {
            case 0: {
                nvn_blend_st st;
                std::memcpy(&st, b.bytes, sizeof st);
                if (state_put(&s.blend[st.target & 7], &st, sizeof st)) {
                    dyn_set();
                    if (!dev.eds3_blend) pipe_set();
                }
                UNIT_SET(&s.blend[st.target & 7], sizeof st);
                break;
            }
            case 1:
                if (state_put(&s.color, b.bytes, sizeof s.color)) {
                    dyn_set();
                    if (!dev.eds3_blend) pipe_set();
                }
                UNIT_SET(&s.color, sizeof s.color);
                break;
            case 2:
                if (state_put(&s.chmask, b.bytes, sizeof s.chmask)) {
                    dyn_set();
                    if (!dev.eds3_blend) pipe_set();
                }
                UNIT_SET(&s.chmask, sizeof s.chmask);
                break;
            case 3:
                if (state_put(&s.ms, b.bytes, sizeof s.ms)) {
                    dyn_set();
                    if (!dev.eds3_a2c) pipe_set();
                }
                UNIT_SET(&s.ms, sizeof s.ms);
                break;
            case 4:
                if (state_put(&s.poly, b.bytes, sizeof s.poly)) {
                    dyn_set();
                    if (!dev.eds3_polygon) pipe_set();
                }
                UNIT_SET(&s.poly, sizeof s.poly);
                break;
            case 5: if (state_put(&s.ds, b.bytes, sizeof s.ds)) dyn_set(); UNIT_SET(&s.ds, sizeof s.ds); break;
            default: break;
            }
            break;
        }
        case NOP_BIND_VATTR: {
            const auto v = payload<nvn_p_bind_vattr>(a, avail);
            std::remove_reference_t<decltype(s.vattr)> to;
            std::memset(to, 0, sizeof to);
            for (int i = 0; i < v.n && i < 16; i++) to[i] = v.st[i];
            const int n = std::min(v.n, 16);
            if (state_put(s.vattr, to, sizeof to) | (s.nvattr != n)) pipe_set();
            s.nvattr = n;
            UNIT_SET(s.vattr, sizeof s.vattr);
            UNIT_SET(&s.nvattr, sizeof s.nvattr);
            break;
        }
        case NOP_BIND_VSTREAM: {
            const auto v = payload<nvn_p_bind_vstream>(a, avail);
            bool changed = false;
            for (int i = 0; i < v.n && i < 16; i++) changed |= state_put(&s.vstream[i], &v.st[i], sizeof s.vstream[i]);
            if (changed) pipe_set(), vb_set();   // (its divisors, its strides)
            UNIT_SET(s.vstream, sizeof s.vstream[0] * (size_t)std::clamp(v.n, 0, 16));
            break;
        }
        case NOP_BIND_VBUF: {
            const auto v = payload<nvn_p_bind_vbuf>(a, avail);
            for (int i = 0; i < v.n && v.first + i < 16; i++) {
                if (state_put(&s.vbuf[v.first + i], &v.r[i], sizeof s.vbuf[0])) vb_set();
                UNIT_SET(&s.vbuf[v.first + i], sizeof s.vbuf[0]);
            }
            break;
        }
        case NOP_BIND_BUFS: {
            auto b = payload<nvn_p_bind_bufs>(a, avail);
            // (deferred binds: the ranges as the game's array held them at the submit, which the host copied into
            // the recording then (nvn_native.c resolve_deferred). Read again here, at the replay, the array was
            // often the next frame's already (MKW refills it as soon as the submit returns): the terrain patches
            // took other patches' placements (holes in the far terrain, the minimap's triangles). RX_VK_DEFERRED_LATE=1:
            // read at the replay, as before.)
            {   // (EvilOOT, RX_VK_LOG_DEFERRED=1: compute's deferred binds, as at the submit and as the array holds them now)
                static const bool on = getenv("RX_VK_LOG_DEFERRED") != nullptr;
                static std::atomic<int> told{0};
                if (on && b.src && b.stage == 5 && told < 400) {
                    NVNbufferRange now[16]{};
                    const int n = std::clamp(b.n, 0, 16);
                    host->gpu_read(b.src, now, (uint64_t)n * sizeof(NVNbufferRange));
                    for (int i = 0; i < n && told < 400; i++, told++)
                        logf("vk: deferred %s stage 5 slot %d (array %#llx): submit %#llx+%#llx, now %#llx+%#llx%s", b.ssbo ? "ssbo" : "ubo",
                             b.first + i, (unsigned long long)b.src, (unsigned long long)b.r[i].address, (unsigned long long)b.r[i].size,
                             (unsigned long long)now[i].address, (unsigned long long)now[i].size,
                             now[i].address != b.r[i].address || now[i].size != b.r[i].size ? "  DIFFERS" : "");
                }
            }
            if (b.src && deferred_late()) {
                const int n = std::clamp(b.n, 0, 16);
                std::memset(b.r, 0, sizeof b.r);
                host->gpu_read(b.src, b.r, (uint64_t)n * sizeof(NVNbufferRange));
            }
            for (int i = 0; i < b.n && i < 16; i++) {
                const int index = b.first + i;
                if (b.stage < 0 || b.stage >= kNvnStages || index < 0 || index >= 16) continue;
                {
                    static const bool on = getenv("RX_VK_LOG_MESH_BINDS") != nullptr;
                    static std::atomic<int> told{0};
                    if (on && b.stage >= 6 && b.r[i].size != 0x100 && told++ < 300)
                        logf("vk: bind (many) %s stage %d index %d addr %#llx size %#llx", b.ssbo ? "ssbo" : "ubo", b.stage, index,
                             (unsigned long long)b.r[i].address, (unsigned long long)b.r[i].size);
                }
                nvn_p_bind_buf& u = (b.ssbo ? s.ssbo : s.ubo)[b.stage][index];
                if (!buf_unchanged(u.stage, u.index, u.addr, u.size, b.stage, index, b.r[i].address, b.r[i].size)) {
                    s.bind_gen++;
                    if (b.ssbo) s.ssbo_gen[b.stage] = s.bind_gen;
                }
                u.stage = b.stage, u.index = index, u.addr = b.r[i].address, u.size = b.r[i].size;
                UNIT_SET(&u, sizeof u);
            }
            break;
        }
        case NOP_BIND_UBO: case NOP_BIND_SSBO: {
            const auto b = payload<nvn_p_bind_buf>(a, avail);
            if (b.stage >= kNvnStages) log_stage_bind(h.op, b.stage);
            {   // (afterglow) RX_VK_LOG_MESH_BINDS=1: what the game binds to the task and mesh stages, 80 lines
                static const bool on = getenv("RX_VK_LOG_MESH_BINDS") != nullptr;
                static std::atomic<int> told{0};
                if (on && b.stage >= 6 && b.size != 0x100 && told++ < 300)
                    logf("vk: bind %s stage %d index %d addr %#llx size %#llx", h.op == NOP_BIND_UBO ? "ubo" : "ssbo", b.stage, b.index,
                         (unsigned long long)b.addr, (unsigned long long)b.size);
            }
            if (b.stage >= 0 && b.stage < kNvnStages && b.index >= 0 && b.index < 16) {
                nvn_p_bind_buf& u = (h.op == NOP_BIND_UBO ? s.ubo : s.ssbo)[b.stage][b.index];
                if (!buf_unchanged(u.stage, u.index, u.addr, u.size, b.stage, b.index, b.addr, b.size)) {
                    s.bind_gen++;
                    if (h.op == NOP_BIND_SSBO) s.ssbo_gen[b.stage] = s.bind_gen;
                }
                u = b;
                UNIT_SET(&u, sizeof u);
            }
            break;
        }
        case NOP_BIND_TEX: case NOP_BIND_SAMP: case NOP_BIND_IMG: {
            nvn_p_bind_handles b;
            std::memset(&b, 0, sizeof b);
            std::memcpy(&b, a, std::min<size_t>(sizeof b, h.size - 8));
            if (b.src && deferred_late()) {   // (deferred: the handles as of the submit, as the ranges above)
                const int n = std::clamp(b.n, 0, 32);
                std::memset(b.h, 0, sizeof b.h);
                host->gpu_read(b.src, b.h, (uint64_t)n * 8);
            }
            if (b.stage >= kNvnStages) log_stage_bind(h.op, b.stage);
            if (b.stage < 0 || b.stage >= kNvnStages || b.first < 0) break;
            uint64_t* to = h.op == NOP_BIND_TEX ? s.tex[b.stage] : h.op == NOP_BIND_SAMP ? s.samp[b.stage] : s.img[b.stage];
            const int lim = h.op == NOP_BIND_IMG ? 32 : 128;
            int n = 0;
            while (n < b.n && b.first + n < lim) n++;
            if (!handles_unchanged(to + b.first, b.h, n)) {   // (the same handles: the draw keeps its descriptors)
                s.bind_gen++;
                s.tex_gen[b.stage] = s.bind_gen;
            }
            for (int k = 0; k < n; k++) to[b.first + k] = b.h[k];
            if (n > 0) UNIT_SET(to + b.first, (size_t)n * 8);
            break;
        }
        case NOP_STENCIL: {
            const auto st = payload<nvn_p_stencil>(a, avail);
            for (int f = 0; f < 2; f++) {
                if (!(st.face & (1 << f))) continue;
                uint32_t& to = st.which == 0 ? s.stencil_value_mask[f] : st.which == 1 ? s.stencil_mask[f] : s.stencil_ref[f];
                const uint32_t v = (uint32_t)(st.which == 0 ? st.value_mask : st.which == 1 ? st.mask : st.ref);
                if (to != v) to = v, dyn_set();
                UNIT_SET(&to, 4);
            }
            break;
        }
        case NOP_POLY_OFFSET: {
            const auto o = payload<nvn_p_poly_offset>(a, avail);
            const float to[3] = {o.factor, o.units, o.clamp};
            static_assert(sizeof to == sizeof s.poly_offset);
            if (state_put(s.poly_offset, to, sizeof to)) dyn_set();
            UNIT_SET(s.poly_offset, sizeof s.poly_offset);
            break;
        }
        case NOP_BLEND_COLOR:
            if (state_put(s.blend_color, payload<nvn_p_blend_color>(a, avail).rgba, 16)) dyn_set();
            UNIT_SET(s.blend_color, 16);
            break;
        case NOP_PRIMITIVE_RESTART: {
            const auto r = payload<nvn_p_restart>(a, avail);
            if (s.restart != (r.enable != 0)) dyn_set();
            s.restart = r.enable != 0, s.restart_index = (uint32_t)r.index;
            UNIT_SET(&s.restart, sizeof s.restart);
            break;
        }
        case NOP_DEPTH_CLAMP: {
            const bool on = payload<nvn_p_flag>(a, avail).value != 0;
            if (s.depth_clamp != on) {
                dyn_set();
                if (!dev.eds3_clamp) pipe_set();
            }
            s.depth_clamp = on;
            UNIT_SET(&s.depth_clamp, 1);
            break;
        }
        case NOP_RASTER_DISCARD: {
            const bool on = payload<nvn_p_flag>(a, avail).value != 0;
            if (s.raster_discard != on) dyn_set();
            s.raster_discard = on;
            UNIT_SET(&s.raster_discard, 1);
            break;
        }
        case NOP_RENDER_ENABLE:
            s.render_enabled = payload<nvn_p_flag>(a, avail).value != 0;
            UNIT_SET(&s.render_enabled, 1);
            if (dump_on()) logf("vk: dump-op %03d RENDER_ENABLE %d", dump_seq(), (int)s.render_enabled);
            break;
        case NOP_RENDER_COND: {   // (read on the CPU for now; VK_EXT_conditional_rendering later)
            if (tl_unit) {
                const auto r = payload<nvn_p_render_cond>(a, avail);
                uint64_t x = r.x, y = r.y;
                if (!r.snapped) host->gpu_read(r.addr, &x, 8), host->gpu_read(r.addr + 16, &y, 8);
                const bool on = r.mode == 0 ? x == y : x != y;
                if (!r.snapped) tl_unit_conds.push_back({r.addr, r.mode, on});
                s.render_enabled = on || cond_always();
                UNIT_SET(&s.render_enabled, 1);
                break;
            }
            if (worker) {   // (as the dry pass found it, with the reports before it written and none after)
                s.render_enabled = cond_at < par_conds.size() ? par_conds[cond_at] != 0 : true;
                cond_at++;
                break;
            }
            const auto r = payload<nvn_p_render_cond>(a, avail);
            if (scan) {   // (the words as memory holds them now, read only: a draw it turns off may still be prepared for)
                uint64_t x = r.x, y = r.y;
                if (!r.snapped) host->gpu_read(r.addr, &x, 8), host->gpu_read(r.addr + 16, &y, 8);
                s.render_enabled = r.mode == 0 ? x == y : x != y;
                break;
            }
            occ_cond_slot(r.addr) = r.addr, occ_cond_slot(r.addr + 16) = r.addr + 16;
            uint64_t x = r.x, y = r.y;
            if (!r.snapped) {
                host->gpu_read(r.addr, &x, 8);
                host->gpu_read(r.addr + 16, &y, 8);
            }
            s.render_enabled = r.mode == 0 ? x == y : x != y;
            {   // (RX_VK_COND_ALWAYS=1 (test): every condition holds. The frame log's dark frames dump the last ones)
                const bool always = cond_always();
                const uint32_t at = cond_ring_at++ % (1 << 15);
                cond_ring[at] = {presents_now, r.addr, x, y, (int)r.mode, s.render_enabled};
                if (always) s.render_enabled = true;
            }
            if (dry && !scan) par_conds.push_back(s.render_enabled ? 1 : 0);
            if (dump_on())
                logf("vk: dump-op %03d RENDER_COND mode %d at %#llx: %llu vs %llu: %s", dump_seq(), r.mode,
                     (unsigned long long)r.addr, (unsigned long long)x, (unsigned long long)y,
                     s.render_enabled ? "on" : "off");
            break;
        }
        case NOP_SET_TEX_POOL: case NOP_SET_SAMP_POOL:
            s.bind_gen++;
            for (int k = 0; k < kNvnStages; k++) s.tex_gen[k] = s.bind_gen;
            break;
        case NOP_SET_PATCH_SIZE: {
            const int32_t n = payload<nvn_p_patch_size>(a, avail).patch_size;
            if (s.patch_size != n) s.patch_size = n, pipe_set();
            UNIT_SET(&s.patch_size, 4);
            break;
        }
        case NOP_COPY_STRIDE: s.copy_stride = payload<nvn_p_copy_stride>(a, avail).stride; UNIT_SET(&s.copy_stride, 8); break;
        case NOP_PUSH_CONST: {   // (afterglow) compute push constants, kept in the state (vk_bank.cpp serves them from c0)
            const auto u = payload<nvn_p_push_const>(a, avail);
            if (u.size && u.size <= avail - sizeof u && (uint64_t)u.offset + u.size <= sizeof s.cs_push) {
                const uint8_t* src = a + sizeof u;
                const bool same = (uint64_t)u.offset + u.size <= s.cs_push_n && std::memcmp(s.cs_push + u.offset, src, u.size) == 0;
                std::memcpy(s.cs_push + u.offset, src, u.size);
                s.cs_push_n = std::max<uint32_t>(s.cs_push_n, u.offset + u.size);
                UNIT_SET(s.cs_push + u.offset, u.size);
                if (!same) s.bind_gen++;
            }
            break;
        }
        case NOP_BARRIER: {
            PROF_BARRIER_IF_ON();   // (RX_VK_BARRIER_DIAG=1: the game's barrier ops; the full_barrier it calls counts once)
            if (dry) break;
            const nvn_p_barrier gb = payload<nvn_p_barrier>(a, avail);   // (the bits, and the buffer's recording mode then)
            const int32_t bits = gb.bits;
            note_barrier_flags(bits);   // (RX_VK_BARRIER_FASTPATH=1: this thread's cache, else the map under its lock)
            if (pass_hold_game_barrier((uint32_t)bits, gb.rec_mode)) {   // (RX_VK_GAME_BARRIER_IN_PASS: recorded at the pass's end)
                st_barriers++;
                break;
            }
            end_pass(cmd);
            // (RX_VK_GAME_BARRIER_NARROW=1: as the driver's words for these bits ask, game_barrier_map.h; else, and for bits that
            // do not narrow, a full one)
            if (!game_barrier_narrow_on() || !narrow_barrier(cmd, (uint32_t)bits, gb.rec_mode))
                full_barrier(cmd, "barrier (the game's nvnCommandBufferBarrier)");
            st_barriers++;
            break;
        }
        // ---- work ----
        case NOP_CLEAR_COLOR:
            if (s.render_enabled && !dry) {
                const auto c = payload<nvn_p_clear_color>(a, avail);
                clear_color_target(cmd, s, c.index, c.rgba, (uint32_t)c.mask);
            }
            break;
        case NOP_CLEAR_DS:
            if (s.render_enabled && !dry) {
                const auto c = payload<nvn_p_clear_ds>(a, avail);
                clear_depth_stencil(cmd, s, c.depth, c.depth_mask != 0, (uint32_t)c.stencil, (uint32_t)c.stencil_mask);
            }
            break;
        case NOP_DRAW: {
            const auto d = payload<nvn_p_draw>(a, avail);
            if (s.render_enabled && !s.raster_discard && (!dry || scan)) {
                DrawArgs da;
                da.prim = d.prim, da.first = d.first, da.count = d.count;
                da.base_instance = d.base_instance, da.instances = d.instances;
                if (scan) draw_prepare(s, da);
                else la_next = p + h.size, draw(cmd, s, da);
            }
            s.samples_passed += 16;
            break;
        }
        case NOP_DRAW_IDX: {
            const auto d = payload<nvn_p_draw_idx>(a, avail);
            if (s.render_enabled && !s.raster_discard && (!dry || scan)) {
                DrawArgs da;
                da.prim = d.prim, da.indexed = true, da.itype = d.itype, da.count = d.count;
                da.base_vertex = d.base_vertex, da.base_instance = d.base_instance, da.instances = d.instances;
                da.ibuf = d.ibuf;
                if (scan) draw_prepare(s, da);
                else la_next = p + h.size, draw(cmd, s, da);
            }
            s.samples_passed += 16;
            break;
        }
        case NOP_DRAW_INDIRECT: {
            const auto d = payload<nvn_p_draw_indirect>(a, avail);
            if (s.render_enabled && !s.raster_discard && (!dry || scan)) {
                DrawArgs da;
                da.prim = d.prim, da.indexed = d.indexed != 0, da.itype = d.itype;
                da.indirect = d.indirect, da.count_addr = d.count_addr, da.max = d.max, da.stride = d.stride;
                da.ibuf = d.ibuf;
                if (scan) draw_prepare(s, da);
                else la_next = p + h.size, draw(cmd, s, da);
            }
            s.samples_passed += 16;
            break;
        }
        case NOP_DRAW_MESH: {
            const auto d = payload<nvn_p_draw_mesh>(a, avail);
            static int logged_mesh;
            if (!scan && logged_mesh++ < 8)
                logf("vk: mesh draw kind %d: %d %d %d, indirect %#llx count %#llx max %d stride %d", d.kind, d.x, d.y,
                     d.z, (unsigned long long)d.indirect, (unsigned long long)d.count_addr, d.max, d.stride);
            if (s.render_enabled && !s.raster_discard && (!dry || scan)) {
                DrawArgs da;
                da.mesh = true;
                // (DrawMeshTasks(first, count): the count of task workgroups, as Eden draws NVN2's mesh draws; a
                // first task other than 0 has no Vulkan counterpart)
                da.groups[0] = d.y, da.groups[1] = 1, da.groups[2] = 1;
                if (d.kind == NVN_MESH_DIRECT) da.first_task = d.x;   // (afterglow: the task programs add it, vk_draw.cpp's mesh_args)
                // (afterglow) NVN2's 3D forms: x * y * z workgroups from 0, and {x, y, z} records drawn as they are
                if (d.kind == NVN_MESH_3D) da.groups[0] = d.x, da.groups[1] = d.y, da.groups[2] = d.z;
                da.mesh_xyz = d.kind == NVN_MESH_3D_INDIRECT;
                da.indirect = d.indirect, da.count_addr = d.count_addr, da.max = d.max, da.stride = d.stride;
                if (scan) draw_prepare(s, da);
                else la_next = p + h.size, draw(cmd, s, da);
            }
            s.samples_passed += 16;
            break;
        }
        case NOP_DISPATCH: {
            const auto d = payload<nvn_p_dispatch>(a, avail);
            if (s.render_enabled && !dry) dispatch(cmd, s, (uint32_t)d.x, (uint32_t)d.y, (uint32_t)d.z, 0);
            break;
        }
        case NOP_DISPATCH_INDIRECT: {
            const auto d = payload<nvn_p_dispatch_indirect>(a, avail);
            if (s.render_enabled && !dry) dispatch(cmd, s, 1, 1, 1, d.addr);
            break;
        }
        default: break;
        }
        if (h.op == NOP_DRAW || h.op == NOP_DRAW_IDX || h.op == NOP_DRAW_INDIRECT || h.op == NOP_DRAW_MESH ||
            h.op == NOP_DISPATCH || h.op == NOP_DISPATCH_INDIRECT) {
            if (scan) {
            } else if (unit_dry) {   // (a unit's own log holds what it writes)
            } else if (dry) {
                const bool compute = h.op == NOP_DISPATCH || h.op == NOP_DISPATCH_INDIRECT;
                if (s.render_enabled && (compute || !s.raster_discard)) dry_mark_written(s, compute, dry_work == 0);
                if (++dry_work % 64 == 0) par_points.push_back({p + h.size, s, ub_updates.size(), par_conds.size(), dry_work});
            } else if (!worker) {
                maybe_split(cmd);
            }
        }
        p += h.size;
    }
}

// ---- chunks: a long submission goes to the GPU in parts (RX_VK_CHUNK=<draws and dispatches a part>, default 120;
// 0: whole), so the GPU starts on its first part while the rest is recorded. The game waits for its fences within
// the frame: with the whole submission recorded before the GPU saw any of it, its wait was the replay's time plus
// the GPU's. Only the last part signals the submission's timeline value; the parts' slots free with it. ----
Recording* rec_cur = nullptr;
uint64_t rec_cur_value = 0;
int rec_parts = 0;
int64_t part_work = 0, st_parts = 0;
// (a slot is used again once its own submit is done (recording_wait): a submission's parts may outnumber the slots,
// which a wait on the timeline value it signals at its end kept them from. A parallel replay's segments are recorded
// at once, kMaxBatch of them at most: fewer than the slots)
constexpr int kMaxParts = 32;
constexpr int kMaxBatch = 6;   // (three recording threads: more segments only took slots and submits)
// (each segment records into a slot of its own: two segments of one batch sharing a slot would record into one command
// buffer and one descriptor pool at once. The ring is drawn through by begin_segment_recording before any is submitted)
static_assert(kMaxBatch < kRecordings, "a batch must not come round the recording ring: two segments would share a slot");

void maybe_split(VkCommandBuffer& cmd) {
    static const int64_t every = getenv("RX_VK_CHUNK") ? atoll(getenv("RX_VK_CHUNK")) : 120;
    if (!rec_cur || every <= 0 || ++part_work < every || rec_parts + 1 >= kMaxParts || dump_on()) return;
    end_pass(cmd);
    flush_ub_updates(cmd);
    memory_end_submission(cmd);
    full_barrier(cmd, "barrier (recording end)");
    submit_recording(*rec_cur, false, 0, SUBMIT_WHY_CHUNK);
    ub_first_of_recording = ub_updates.size();
    Recording& r = begin_recording(rec_cur_value);
    memory_begin_submission();
    full_barrier(r.cmd, "barrier (recording start)");
    rec_cur = &r;
    cmd = r.cmd;
    part_work = 0;
    rec_parts++;
    st_parts++;
}

// ---- parallel replay: the threads and a command buffer's segments ----
// (RX_VK_PARALLEL=<threads recording a command buffer, the replay thread one of them>; 0, 1: off, the default. Segments
// recorded out of order left one-frame black scenes in play, 48-93 in a walk through Kakariko against none on the
// replay thread alone, at about the same frame rate here: 36-40 fps against 38-41)
int par_threads() {
    static const int n = std::clamp(getenv("RX_VK_PARALLEL") ? atoi(getenv("RX_VK_PARALLEL")) : 0, 0, 8);
    return n;
}
struct ParPool {
    std::mutex mu;
    std::condition_variable cv, done;
    std::deque<std::function<void()>> jobs;
    int pending = 0;
    bool started = false;
};
ParPool par_pool;
void par_worker_main() {
    SetThreadDescription(GetCurrentThread(), L"agvk replay worker");
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
    for (;;) {
        std::function<void()> fn;
        {
            std::unique_lock lk(par_pool.mu);
            par_pool.cv.wait(lk, [] { return !par_pool.jobs.empty(); });
            fn = std::move(par_pool.jobs.front());
            par_pool.jobs.pop_front();
        }
        // (a job that threw is logged, not std::terminate: it has already marked itself done, and the replay thread's
        // wait for the batch's pending count must still be met)
        try {
            fn();
        } catch (...) {
            logf("vk: parallel replay: a segment's recording failed");
        }
        std::lock_guard lk(par_pool.mu);
        if (--par_pool.pending == 0) par_pool.done.notify_all();
    }
}

/// A recording slot for a segment a worker records (its command buffer only: uploads go to the shared one)
Recording& begin_segment_recording(uint64_t value) {
    Recording& r = recordings[recording_index];
    recording_index = (recording_index + 1) % kRecordings;
    if (r.value) {
        PROF(PROF_SLOTWAIT);
        recording_wait(r);
        gpu_time_collect(r);
        gprof_collect(r.slot);
    }
    vkResetCommandPool(dev.device, r.pool, 0);
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(r.cmd, &bi);
    gpu_time_begin(r);
    r.value = value;
    return r;
}
void submit_segment_recording(Recording& r) {
    gpu_time_end(r);
    vkEndCommandBuffer(r.cmd);
    VkCommandBufferSubmitInfo cb{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO};
    cb.commandBuffer = r.cmd;
    VkSubmitInfo2 si{VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
    si.commandBufferInfoCount = 1;
    si.pCommandBufferInfos = &cb;
    std::lock_guard lk(dev.present_mu);
    queue_flush_locked();
    const VkResult res = queue_submit2(dev.queue, 1, &si, r.fence, SUBMIT_WHY_SEGMENT);
    r.submitted = res == VK_SUCCESS;
    if (res != VK_SUCCESS) logf("vk: segment submit %llu failed (%d)", (unsigned long long)r.value, (int)res);
    if (res == VK_ERROR_DEVICE_LOST) checkpoints_report();
}

struct SegmentMore {   // (a further command buffer of a group, recorded after the ones before it into the same recording)
    const uint8_t* p;
    size_t ub, cond;
};
struct Segment {
    const uint8_t *p, *end;   // (end: of the last command buffer it records; null: to its NOP_END)
    const NvnState* s;
    size_t ub, cond;
    const SegmentMore* more = nullptr;   // (RX_VK_PARALLEL_BUFFERS_GROUP)
    int nmore = 0;
};
/// One segment recorded into cmd from the state at its start (any thread: the replay thread's own included)
void record_segment(VkCommandBuffer& cmd, const Segment& g) {
    rmode = Mode::Worker;
    NvnState s = *g.s;
    ub_limit = g.ub, cond_at = g.cond;
    ub_gen++;
    full_barrier(cmd);   // (after what the command buffers before it did)
    replay(cmd, s, g.p, g.nmore ? nullptr : g.end);
    for (int i = 0; i < g.nmore; i++) {
        ub_limit = g.more[i].ub, cond_at = g.more[i].cond;
        ub_gen++;
        replay(cmd, s, g.more[i].p, i + 1 == g.nmore ? g.end : nullptr);
    }
    end_pass(cmd);
    full_barrier(cmd);
    rmode = Mode::Serial;
    ub_limit = SIZE_MAX;
}

int64_t st_par_buffers, st_par_segments;
std::recursive_mutex par_mu;
double par_dry_ms, par_seg_ms, par_segs_n;   // (the "parallel replay, a command buffer" line's sums)
int64_t par_timed;
uint64_t par_seq = 0;   // (the segments' order, across submissions: a recording's uploads precede it)
void run_segments(VkCommandBuffer& cmd, std::vector<Segment>& seg, int threads, int64_t per, int self = -1);

/// (RX_VK_EVENT_ORDER_AT_WAIT) as record_segment, for a command buffer in one piece, on the replay thread, into the recording
/// the one before it went to: in stream order, so there is nothing to order at its ends
void record_whole(VkCommandBuffer& cmd, const Segment& g) {
    st_eo_buffers++;
    rmode = Mode::Worker;
    NvnState s = *g.s;
    ub_limit = g.ub, cond_at = g.cond;
    ub_gen++;
    replay(cmd, s, g.p, g.end);
    rmode = Mode::Serial;
    ub_limit = SIZE_MAX;
}

/// A command buffer of the submission from h (its start, or where it stopped at a wait): on the replay thread alone
/// (RX_VK_PARALLEL off, a small one, dumps and profiles), or its dry pass there and its segments on the threads.
/// may_stop: up to a wait not met, which it returns (null: the command buffer done)
const uint8_t* replay_handle(VkCommandBuffer& cmd, const uint8_t* h, bool may_stop = false) {
    const int threads = par_threads();
    NvnState& state = *cur_state;
    suspend_at = nullptr;
    if (threads < 2 || !rec_cur || dump_on() || gprof_on() || probe_serial()) {
        suspend_ok = may_stop;
        replay(cmd, state, h);
        suspend_ok = false;
        return suspend_at;
    }
    // the dry pass: the state at every 64 draws and dispatches, the render conditions, the uniform updates
    const auto t_dry0 = std::chrono::steady_clock::now();
    const NvnState start = state;
    const size_t ub0 = ub_updates.size();
    par_points.clear(), par_conds.clear(), dry_work = 0;
    rmode = Mode::Dry;
    VkCommandBuffer none = cmd;
    suspend_ok = may_stop;
    replay(none, state, h);
    suspend_ok = false;
    rmode = Mode::Serial;
    const uint8_t* const stop = suspend_at;   // (the segments end there)
    const int64_t total = dry_work;
    par_dry_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t_dry0).count();
    // (segments of ~RX_VK_PARALLEL_SEG draws and dispatches (default 160), taken in order by the threads and submitted
    // as each is done with those before it: the GPU starts on the first while the rest are recorded)
    static const int64_t per = getenv("RX_VK_PARALLEL_SEG") ? std::max(32, atoi(getenv("RX_VK_PARALLEL_SEG"))) : 160;
    const int nseg = (int)std::clamp<int64_t>(total / per, 1, kMaxBatch);
    std::vector<Segment> seg;
    seg.push_back({h, nullptr, &start, ub0, 0});
    for (int k = 1; k < nseg; k++) {
        const int64_t want = total * k / nseg;
        const ParPoint* at = nullptr;
        for (const ParPoint& q : par_points)
            if (q.work >= want) { at = &q; break; }
        if (!at || at->p == seg.back().p) continue;
        seg.back().end = at->p;
        seg.push_back({at->p, nullptr, &at->s, at->ub, at->cond});
    }
    seg.back().end = stop;
    if (seg.size() == 1) {   // (one segment: here, as the dry pass left the reports and conditions)
        if (event_order_at_wait()) record_whole(cmd, seg[0]);
        else record_segment(cmd, seg[0]);
        return stop;
    }
    run_segments(cmd, seg, threads, per);
    return stop;
}

/// The segments (two or more, in stream order, the dry pass over them all done) each into a recording of its own on the
/// worker threads, submitted in order; cmd is the recording that follows them
/// self: the segment the calling thread records itself while the workers record the others (-1: none)
void run_segments(VkCommandBuffer& cmd, std::vector<Segment>& seg, int threads, int64_t per, int self) {
    if (!par_pool.started) {
        par_pool.started = true;
        const int made = std::max(threads, par_threads());   // (one pool for both knobs)
        for (int i = 0; i < made; i++) std::thread(par_worker_main).detach();
        if (per)
            logf("vk: parallel replay: big command buffers recorded on %d worker threads (the replay thread submits their "
                 "segments in order) in segments of ~%lld draws and dispatches", made, (long long)per);
        else
            logf("vk: parallel replay: a submit's command buffers recorded whole on %d worker threads, submitted in order "
                 "(RX_VK_PARALLEL_BUFFERS)", made);
    }
    // what came before, to the GPU now (its uploads included); then each segment into a recording of its own (its
    // command buffer and uploads), recorded in order by the threads and submitted in order as they are done
    Recording& r = *rec_cur;
    end_pass(r.cmd);
    full_barrier(r.cmd);
    memory_sync_mirrors_before_segments();   // (in r's uploads, ahead of every segment)
    submit_recording(r, false, 0, SUBMIT_WHY_SEGMENT);
    uint64_t& seq = par_seq;
    const uint64_t base = ++seq;
    seq += seg.size();
    struct Job {
        Recording* r;
        Segment g;
        uint64_t order;
        std::atomic<bool> done{false};
        bool uploads = false;
        int64_t t_begin = 0, t_end = 0;
    };
    std::vector<std::unique_ptr<Job>> jobs;
    for (size_t k = 0; k < seg.size(); k++) {
        auto j = std::make_unique<Job>();
        j->r = &begin_segment_recording(rec_cur_value);
        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        vkResetCommandPool(dev.device, j->r->upload_pool, 0);
        vkBeginCommandBuffer(j->r->upload, &bi);
        j->g = seg[k];
        j->order = base + k;
        jobs.push_back(std::move(j));
    }
    const auto t_seg0 = std::chrono::steady_clock::now();
    const int64_t wait0 = par_lock_wait_ns.load(), locks0 = par_locks.load();
    ParScope par_scope;   // (up for the batch, down on a throw too: see ParScope)
    std::condition_variable seg_cv;
    std::mutex seg_mu;
    const auto record = [&seg_cv, &seg_mu](Job* j) {
        j->t_begin = par_now_ns();
        texture_set_segment(j->order);
        texture_begin_recording(j->r->upload, j->r->value);
        draw_begin_recording(j->r->slot, j->r->cmd, j->r->value);
        VkCommandBuffer c = j->r->cmd;
        bool ended = false;
        try {
            record_segment(c, j->g);
            j->uploads = texture_uploads_recorded();
            vkEndCommandBuffer(j->r->upload);
            vkEndCommandBuffer(j->r->cmd);
            ended = true;
        } catch (...) {   // (closed below: the batch's other segments still submit, and the count is met)
            logf("vk: parallel replay: segment %llu stopped early", (unsigned long long)j->r->value);
            j->uploads = false;
        }
        if (!ended) vkEndCommandBuffer(j->r->upload), vkEndCommandBuffer(j->r->cmd);
        j->t_end = par_now_ns();
        {
            std::lock_guard l(seg_mu);
            j->done = true;
        }
        seg_cv.notify_all();
    };
    const int64_t t_post = par_now_ns();
    {
        std::lock_guard lk(par_pool.mu);
        for (size_t k = 0; k < jobs.size(); k++) {
            if ((int)k == self) continue;
            Job* j = jobs[k].get();
            par_pool.jobs.push_back([j, &record] { record(j); });
            par_pool.pending++;
        }
    }
    par_pool.cv.notify_all();
    if (self >= 0 && self < (int)jobs.size()) record(jobs[self].get());
    for (auto& jp : jobs) {   // (in order, each as soon as it is done)
        Job* j = jp.get();
        {
            std::unique_lock l(seg_mu);
            seg_cv.wait(l, [j] { return j->done.load(); });
        }
        VkCommandBufferSubmitInfo cb[2]{{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO}, {VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO}};
        uint32_t n = 0;
        if (j->uploads) cb[n++].commandBuffer = j->r->upload;
        cb[n++].commandBuffer = j->r->cmd;
        VkSubmitInfo2 si{VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
        si.commandBufferInfoCount = n;
        si.pCommandBufferInfos = cb;
        std::lock_guard lk(dev.present_mu);
        queue_flush_locked();
        const VkResult res = queue_submit2(dev.queue, 1, &si, j->r->fence, SUBMIT_WHY_SEGMENT);
        j->r->submitted = res == VK_SUCCESS;
        if (res != VK_SUCCESS) logf("vk: segment submit %llu failed (%d)", (unsigned long long)j->r->value, (int)res);
        if (res == VK_ERROR_DEVICE_LOST) checkpoints_report();
    }
    {
        std::unique_lock lk(par_pool.mu);
        par_pool.done.wait(lk, [] { return par_pool.pending == 0; });
    }
    par_scope.end();   // (the segments are all submitted: what follows is the replay thread's own recording again)
    par_seg_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t_seg0).count();
    par_segs_n += (double)seg.size();
    static double wait_ms, locks_n, begin_ms, begin_worst, rec_ms, rec_longest;
    wait_ms += (par_lock_wait_ns.load() - wait0) / 1e6, locks_n += (double)(par_locks.load() - locks0);
    double longest = 0;
    for (size_t k = 0; k < jobs.size(); k++) {
        const double b = (jobs[k]->t_begin - t_post) / 1e6, r = (jobs[k]->t_end - jobs[k]->t_begin) / 1e6;
        if ((int)k != self) begin_ms += b, begin_worst = std::max(begin_worst, b);
        rec_ms += r, longest = std::max(longest, r);
    }
    rec_longest += longest;
    if (++par_timed % 240 == 0) {
        logf("vk: parallel replay, a command buffer: dry pass %.2f ms, segments %.2f ms (%.1f of them), lock taken %.0f "
             "times, waited for %.2f ms (all threads)", par_dry_ms / 240, par_seg_ms / 240, par_segs_n / 240, locks_n / 240, wait_ms / 240);
        // (where a run's time goes: the workers' start after the post, their recording summed, and the longest of a run)
        logf("vk: parallel replay, a run: the workers began %.3f ms after the post (a segment's mean; worst %.3f), the "
             "segments recorded for %.2f ms summed, the longest of a run %.2f ms", begin_ms / std::max(1.0, par_segs_n),
             begin_worst, rec_ms / 240, rec_longest / 240);
        par_dry_ms = par_seg_ms = par_segs_n = wait_ms = locks_n = begin_ms = begin_worst = rec_ms = rec_longest = 0;
    }
    // what follows, after them all (the uniform updates are written to guest memory at the submission's end)
    // (RX_VK_READ_TEXELS_ASYNC: this submission's copies go in the recording below, submitted after every segment: the dry
    // pass's notes stand across it and the ones after it, and the replay thread alone copies)
    texture_async_readback_hold(true);
    texture_set_segment(++seq);
    Recording& nr = begin_recording(rec_cur_value);
    full_barrier(nr.cmd);
    rec_cur = &nr;
    cmd = nr.cmd;
    rec_parts += (int)seg.size() + 1;
    st_par_buffers++;
    st_par_segments += (int64_t)seg.size();
}

// ---- whole command buffers on the worker threads ----
// RX_VK_PARALLEL_BUFFERS=<worker threads> (0, 1: off, the default). The unit a worker records is a whole command buffer
// of a submit, not a slice of one: this game submits ~46 small ones a frame, none long enough for RX_VK_PARALLEL to cut.
// The command buffers of one submit are walked dry in order on the replay thread (state, signals, reports, waits, the
// images written), then each is recorded on a worker from the state at its start and submitted in order.
// RX_VK_PARALLEL_BUFFERS_MIN=<draws and dispatches> (default 8): a run starts and ends at command buffers with that many.
int par_buffers() {
    static const int n = std::clamp(getenv("RX_VK_PARALLEL_BUFFERS") ? atoi(getenv("RX_VK_PARALLEL_BUFFERS")) : 0, 0, 8);
    return n;
}
// RX_VK_PARALLEL_BUFFERS_GROUP=1 (off by default): a run is all the submit's command buffers left, cut into as many
// groups of about equal draws as there are threads; a group's command buffers go into one recording, one after the other.
bool par_buffers_group() {
    static const bool v = getenv("RX_VK_PARALLEL_BUFFERS_GROUP") && atoi(getenv("RX_VK_PARALLEL_BUFFERS_GROUP")) != 0;
    return v;
}
// RX_VK_PARALLEL_BUFFERS_SELF=1 (off by default): the replay thread records the run's largest unit itself, not waiting.
bool par_buffers_self() {
    static const bool v = getenv("RX_VK_PARALLEL_BUFFERS_SELF") && atoi(getenv("RX_VK_PARALLEL_BUFFERS_SELF")) != 0;
    return v;
}
// RX_VK_BUFFER_STATS=1 (off by default; counts only): a line every 120 presents with a frame's command buffers, their
// draws, how many went to the workers, and how many start a draw without having set a kind of state themselves.
bool buffer_stats_on() {
    static const bool v = getenv("RX_VK_BUFFER_STATS") && atoi(getenv("RX_VK_BUFFER_STATS")) != 0;
    return v;
}
enum { BS_RT, BS_PROGRAM, BS_VIEWPORT, BS_SCISSOR, BS_STATE, BS_VATTR, BS_VSTREAM, BS_VBUF, BS_KINDS };
struct BufferScan {
    int64_t work = 0;          // (draws and dispatches, whether or not rendering is enabled)
    uint32_t set_first = 0;    // (the BS_ kinds set before its first draw or dispatch)
};
/// A command buffer's ops counted from p to its end (the headers alone)
BufferScan scan_buffer(const uint8_t* p) {
    BufferScan b;
    uint32_t seen = 0;
    for (;;) {
        nvn_op_hdr h;
        std::memcpy(&h, p, sizeof h);
        if (h.op == NOP_END || h.size < 8) break;
        switch (h.op) {
        case NOP_SET_RT: seen |= 1u << BS_RT; break;
        case NOP_BIND_PROGRAM: seen |= 1u << BS_PROGRAM; break;
        case NOP_VIEWPORTS: seen |= 1u << BS_VIEWPORT; break;
        case NOP_SCISSOR: seen |= 1u << BS_SCISSOR; break;
        case NOP_BIND_STATE: seen |= 1u << BS_STATE; break;
        case NOP_BIND_VATTR: seen |= 1u << BS_VATTR; break;
        case NOP_BIND_VSTREAM: seen |= 1u << BS_VSTREAM; break;
        case NOP_BIND_VBUF: seen |= 1u << BS_VBUF; break;
        case NOP_DRAW: case NOP_DRAW_IDX: case NOP_DRAW_INDIRECT: case NOP_DRAW_MESH: case NOP_DISPATCH:
        case NOP_DISPATCH_INDIRECT:
            if (!b.work++) b.set_first = seen;
            break;
        default: break;
        }
        p += h.size;
    }
    return b;
}
int64_t st_bs_submits, st_bs_buffers, st_bs_work, st_bs_multi_submits, st_bs_multi_buffers, st_bs_multi_work;
int64_t st_bs_runs, st_bs_run_buffers, st_bs_run_work, st_bs_run_units, st_bs_missing[BS_KINDS], st_bs_with_work;
double st_bs_dry_ms, st_bs_seg_ms;
/// (RX_VK_BUFFER_STATS) a submit's command buffers counted (replay_mu held)
void buffer_stats_submit(const uint64_t* handles, int n) {
    int64_t buffers = 0, work = 0;
    for (int i = 0; i < n; i++) {
        if (!handles[i]) continue;
        const BufferScan b = scan_buffer(reinterpret_cast<const uint8_t*>(handles[i]));
        buffers++, work += b.work;
        if (!b.work) continue;
        st_bs_with_work++;
        for (int k = 0; k < BS_KINDS; k++) st_bs_missing[k] += !(b.set_first >> k & 1);
    }
    st_bs_submits++, st_bs_buffers += buffers, st_bs_work += work;
    if (buffers > 1) st_bs_multi_submits++, st_bs_multi_buffers += buffers, st_bs_multi_work += work;
}
void buffer_stats_report(double frames) {
    if (!buffer_stats_on() && par_buffers() < 2) return;
    static int64_t l[9], l_miss[BS_KINDS];
    static double l_dry, l_seg;
    const int64_t now[9] = {st_bs_submits, st_bs_buffers, st_bs_work, st_bs_multi_submits, st_bs_multi_buffers,
                            st_bs_multi_work, st_bs_runs, st_bs_run_buffers, st_bs_run_work};
    logf("vk: a frame (command buffers): %.1f submits with %.1f command buffers and %.0f draws and dispatches; of them "
         "%.1f submits of two or more, with %.1f command buffers and %.0f draws; RX_VK_PARALLEL_BUFFERS: %.1f runs, %.1f "
         "command buffers and %.0f draws on the workers, dry pass %.2f ms, the workers waited for %.2f ms",
         (now[0] - l[0]) / frames, (now[1] - l[1]) / frames, (now[2] - l[2]) / frames, (now[3] - l[3]) / frames,
         (now[4] - l[4]) / frames, (now[5] - l[5]) / frames, (now[6] - l[6]) / frames, (now[7] - l[7]) / frames,
         (now[8] - l[8]) / frames, (st_bs_dry_ms - l_dry) / frames, (st_bs_seg_ms - l_seg) / frames);
    {
        static int64_t l_units, l_waits, l_ns;
        int64_t waits = 0, ns = 0;
        memory_pools_lock_stats(&waits, &ns);
        logf("vk: a frame (command buffers): %.1f recordings for the runs (their units); pools_mu found held %.0f times, "
             "waited for %.3f ms (all threads)", (st_bs_run_units - l_units) / frames, (waits - l_waits) / frames,
             (ns - l_ns) / 1e6 / frames);
        l_units = st_bs_run_units, l_waits = waits, l_ns = ns;
    }
    if (buffer_stats_on()) {
        static int64_t l_with;
        const double with = (double)(st_bs_with_work - l_with);
        logf("vk: a frame (command buffers): %.1f with draws; of those, their first draw comes before they set: render "
             "targets %.1f, program %.1f, viewport %.1f, scissor %.1f, a state object %.1f, vertex attributes %.1f, "
             "vertex streams %.1f, vertex buffers %.1f", with / frames,
             (st_bs_missing[BS_RT] - l_miss[BS_RT]) / frames, (st_bs_missing[BS_PROGRAM] - l_miss[BS_PROGRAM]) / frames,
             (st_bs_missing[BS_VIEWPORT] - l_miss[BS_VIEWPORT]) / frames, (st_bs_missing[BS_SCISSOR] - l_miss[BS_SCISSOR]) / frames,
             (st_bs_missing[BS_STATE] - l_miss[BS_STATE]) / frames, (st_bs_missing[BS_VATTR] - l_miss[BS_VATTR]) / frames,
             (st_bs_missing[BS_VSTREAM] - l_miss[BS_VSTREAM]) / frames, (st_bs_missing[BS_VBUF] - l_miss[BS_VBUF]) / frames);
        l_with = st_bs_with_work;
        for (int k = 0; k < BS_KINDS; k++) l_miss[k] = st_bs_missing[k];
    }
    for (int i = 0; i < 9; i++) l[i] = now[i];
    l_dry = st_bs_dry_ms, l_seg = st_bs_seg_ms;
}

// ---- RX_VK_UNITS: a command buffer translated at its EndRecording, on the game thread that recorded it ----
// RX_VK_UNITS=1 (off by default; the host calls agvk_nvn_recorded with the same variable set). The game thread records the
// command buffer into a Vulkan command buffer of its own (a unit) as record_segment does for a parallel replay, reading
// guest memory as it is then. At the submit the replay thread walks it dry (state, signals, reports, the images
// written) and sends the unit in order. A command buffer with no usable unit is replayed at its submit as before.
// The replay's own work excludes the units' threads (units_rw); among themselves they are a parallel replay's threads.
// RX_VK_UNITS=2: all of it but the translation (the host's call, the scan, the locks, the slots): no unit is made.
// The first 6 translations and the first 6 runs of units are logged at their start and end (where a hang sits).
// What a unit writes (buffers, images, stamps) and samples is noted (UnitEffect) and done at its submit in stream order.
// RX_VK_UNITS_OPS=<sum> (default 15): ops a unit may hold: 1 dispatches, 2 copies and clears, 4 event waits, 8 conditions.
// RX_VK_UNITS_CHECK=1: every piece of state each op of a unit used compared with the replay's at that op: 0 must differ.
// RX_VK_UNITS_MIN=<draws, dispatches, copies, clears> (default 1). RX_VK_UNITS_WAIT_US=<us> (default 0): how long an EndRecording
// waits for the replay thread to be between its jobs; 0: not at all, the command buffer gets no unit.
// RX_VK_UNITS_STALE_GLOBAL=1: a unit is also dropped when any texture slot at all was registered since (the first rule).
int units_on() {
    static const int v = getenv("RX_VK_UNITS") ? atoi(getenv("RX_VK_UNITS")) : 0;
    return v;
}
std::shared_timed_mutex units_rw;   // (shared: a unit being translated; exclusive: the replay's work under replay_mu)
inline void unit_no_replay() {
    if (tl_unit) throw UnitAbandon{};   // (before replay_mu: its holder may be waiting for this thread's shared lock)
}
std::atomic<int64_t> st_units_held_ns{0};   // (the replay's side waiting for translations to end)
// (RX_VK_UNITS_REJOIN=1) A replay that is behind held units_rw nearly all the time: no EndRecording got its unit, so it had every draw to
// record itself and stayed behind. A thread now waits (RX_VK_UNITS_REJOIN_US, default 300; never MainThread), and the replay lets the
// waiting ones in between two command buffers. Registrations on their way refuse a unit only when it uses their slot (vk_bank.cpp)
bool async_on();
std::atomic<int> unit_waiters{0};
// (RX_VK_UNITS_REJOIN_SHARE=<%>, default 100, always: wait only after a frame with fewer % of its draws from units. Under 100 it swings where
// the replay is behind: a good frame stops the waits that made it good, 2 frames good, 2 bad. RX_VK_UNITS_HAND's threads wait by themselves)
std::atomic<bool> rejoin_wait{false};
std::atomic<int64_t> st_unit_gates{0}, st_unit_gate_ns{0}, st_unit_waited{0}, st_unit_waited_in{0}, st_unit_waited_ns{0};
std::atomic<int64_t> st_unit_held_by[UH_COUNT];   // (command buffers refused, by it)
bool units_release_qsubmit_on() {
    static const bool v = getenv("RX_VK_UNITS_RELEASE_QSUBMIT") && atoi(getenv("RX_VK_UNITS_RELEASE_QSUBMIT")) != 0;
    return v;
}
bool units_release_wait_on() {
    static const bool v = getenv("RX_VK_UNITS_RELEASE_WAIT") && atoi(getenv("RX_VK_UNITS_RELEASE_WAIT")) != 0;
    return v;
}
bool units_release_seg_on() {
    static const bool v = getenv("RX_VK_UNITS_RELEASE_SEG") && atoi(getenv("RX_VK_UNITS_RELEASE_SEG")) != 0;
    return v;
}
int units_reader_pref_us() {
    static const int v = getenv("RX_VK_UNITS_READER_PREF") ? std::clamp(atoi(getenv("RX_VK_UNITS_READER_PREF")), 0, 2000) : 0;
    return v;
}
inline void units_rw_lock_ex() {
    if (units_rw.try_lock()) return;
    if (const int us = units_reader_pref_us(); us > 0) {
        const int64_t t0 = par_now_ns();
        const int64_t lim = (int64_t)us * 1000ll;
        while (par_now_ns() - t0 < lim) {
            std::this_thread::yield();
            if (units_rw.try_lock()) return;
        }
    }
    units_rw.lock();
}
thread_local UnitsExclusive* tl_units_ex = nullptr;
struct UnitsExclusive {
    bool on;
    UnitsExclusive() : on(units_on() != 0) {
        if (!on) return;
        if (units_rw.try_lock()) { tl_units_ex = this; return; }
        if (const int us = units_reader_pref_us(); us > 0) {
            const int64_t p0 = par_now_ns();
            const int64_t lim = (int64_t)us * 1000ll;
            while (par_now_ns() - p0 < lim) {
                std::this_thread::yield();
                if (units_rw.try_lock()) { tl_units_ex = this; return; }
            }
        }
        const int64_t t0 = par_now_ns();
        units_rw.lock();
        tl_units_ex = this;
        st_units_held_ns += par_now_ns() - t0;
    }
    void release() {
        if (!on) return;
        on = false;
        if (tl_units_ex == this) tl_units_ex = nullptr;
        unit_holder.store(UH_OTHER, std::memory_order_relaxed);
        units_rw.unlock();
    }
    ~UnitsExclusive() { release(); }
    /// The threads waiting for units_rw in, and their translations waited for (the caller's pass ended and a barrier recorded first)
    void let_in() {
        const int64_t t0 = par_now_ns();
        units_rw.unlock();
        while (unit_waiters.load(std::memory_order_acquire) > 0 && par_now_ns() - t0 < 100000) std::this_thread::yield();
        units_rw.lock();
        st_unit_gates++, st_unit_gate_ns += par_now_ns() - t0;
    }
    UnitsExclusive(const UnitsExclusive&) = delete;
    UnitsExclusive& operator=(const UnitsExclusive&) = delete;
};
void units_ex_release(UnitsExclusive* ex) { if (ex) ex->release(); }
bool units_ex_temp_unlock() {
    if (!tl_units_ex || !tl_units_ex->on) return false;
    units_rw.unlock();
    return true;
}
void units_ex_temp_relock() {
    units_rw_lock_ex();
}
// (registrations the game made that the replay thread has not applied yet: the table a unit would read lags the game)
std::atomic<int64_t> reg_issued{0}, reg_applied{0};

constexpr int kUnits = 256;
static_assert(kRecordings + kUnits == kTsSlots);
enum { UNIT_FREE, UNIT_TRANSLATING, UNIT_READY, UNIT_SUBMITTED };
struct UnitEv {   // (an event wait or signal of a command buffer that waits, in its order)
    bool wait;
    uint64_t gpu;
    uint32_t mode, value;
};
struct UnitScan {
    int64_t work = 0;        // (its draws and dispatches)
    int64_t gpu = 0;         // (and its copies and clears)
    std::vector<UnitEv> evs;   // (empty: it waits for no event)
};
struct Unit {
    Recording r;
    int state = UNIT_FREE;        // (units_mu)
    uint64_t handle = 0;
    uint64_t reg_gen = 0, samp_gen = 0, pools_gen = 0, destroy_gen = 0;   // (as its translation found them: other at the submit, not used)
    std::vector<std::pair<int, uint64_t>> slots;   // (the texture slots it asked about, with their registrations' contents)
    std::vector<UnitEffect> effects;
    std::vector<UnitCond> conds;
    std::vector<UnitEv> evs;
    std::vector<UnitDep> deps;
    std::vector<uint8_t> dep_bytes;
    std::vector<UnitRead> reads;   // (RX_VK_UNITS_CHECK)
    std::vector<UnitMem> mem;
    uint32_t vmap_gen = 0;         // (the game's remaps of virtual pages so far, as its translation began)
    std::vector<UnitMap> maps;
    bool maps_any = false;
    int64_t work = 0;
    bool upload_begun = false;     // (RX_VK_UNITS_LEAN: r.upload was recorded into, its pool is reset at the next use)
};
Unit units[kUnits];
std::mutex units_mu;                          // (the units' states and unit_of)
std::unordered_map<uint64_t, int> unit_of;    // (command buffer handle -> its ready unit)
std::unordered_map<uint64_t, std::vector<UnitEv>> unit_light;   // (the ones with no GPU work: walked between units; units_mu)
std::atomic<bool> units_ready{false};
std::atomic<uint64_t> unit_ids{0};

enum { US_SEEN, US_SMALL, US_INHERITS, US_OP, US_BUSY, US_REG, US_NOSLOT, US_FAILED, US_MADE, US_SENT, US_SENT_WORK,
       US_STALE, US_NS, US_RUNS, US_LIGHT, US_LIGHT_IN, US_NS_CHECK, US_NS_EFFECTS, US_NS_DRY, US_NS_SEND, US_EFFECTS,
       US_REBOUND, US_DEPS, US_DEP_FIELDS, US_STATE, US_STATE_LOOSE, US_MEM_READS, US_NS_MEM, US_COUNT };
std::atomic<int64_t> st_unit[US_COUNT], st_unit_draws[US_COUNT];   // (command buffers, and the draws they hold)
// (why a unit's view of the world no longer holds: at its translation's end [0], at its submit [1])
enum { UC_SLOT, UC_SAMPLER, UC_POOLS, UC_DESTROYED, UC_REG, UC_ANY_SLOT, UC_COND, UC_WAIT, UC_STATE, UC_MEM, UC_MAPPED, UC_COUNT };
const char* const unit_cause_names[UC_COUNT] = {"a texture slot it read", "a sampler", "a pool or a mirror", "a texture destroyed",
                                                "registrations in flight", "any texture slot (STALE_GLOBAL)",
                                                "a render condition", "an event wait not met", "state from the command buffers before it",
                                                "guest memory it read", "virtual pages it used"};
const char* const unit_cause_whys[UC_COUNT] = {
    "a texture slot it read was registered anew meanwhile", "a sampler registration changed meanwhile",
    "a pool or a mirror left meanwhile", "a texture was destroyed meanwhile", "a registration was in flight at its end",
    "some texture slot was registered meanwhile (STALE_GLOBAL)", "a render condition changed", "an event wait not met",
    "state from the command buffers before it changed", "guest memory it read changed", "virtual pages it used were remapped meanwhile"};
std::atomic<int64_t> st_unit_cause[2][UC_COUNT];
// (the ops stage 1 refused: the command buffers that hold each, and those buffers' draws)
constexpr uint32_t kUnitOps[] = {NOP_DISPATCH, NOP_DISPATCH_INDIRECT, NOP_WAIT_EVENT, NOP_UPDATE_UB, NOP_RENDER_COND,
                                 NOP_COPY_B2B, NOP_COPY_B2T, NOP_COPY_T2B, NOP_COPY_T2T, NOP_CLEAR_BUF, NOP_CLEAR_TEX,
                                 NOP_JUMP, NOP_CALL};
const char* const unit_op_names[] = {"DISPATCH", "DISPATCH_INDIRECT", "WAIT_EVENT", "UPDATE_UB", "RENDER_COND", "COPY_B2B",
                                     "COPY_B2T", "COPY_T2B", "COPY_T2T", "CLEAR_BUF", "CLEAR_TEX", "JUMP", "CALL"};
constexpr int kUnitOpN = (int)(sizeof kUnitOps / sizeof kUnitOps[0]);
constexpr uint8_t kUnitOpClass[] = {1, 1, 4, 0, 8, 2, 2, 2, 2, 2, 2, 16, 16};   // (RX_VK_UNITS_OPS; 0: never, 16: always)
static_assert(std::size(unit_op_names) == (size_t)kUnitOpN && std::size(kUnitOpClass) == (size_t)kUnitOpN);
std::atomic<int64_t> st_unit_op[kUnitOpN], st_unit_op_draws[kUnitOpN], st_unit_op_refused[kUnitOpN];
struct UnitWhy {
    std::atomic<const char*> why{nullptr};
    std::atomic<int64_t> n{0};
};
UnitWhy unit_whys[12];
void unit_why(const char* why) {
    for (UnitWhy& w : unit_whys) {
        const char* have = w.why.load(std::memory_order_relaxed);
        if (!have && w.why.compare_exchange_strong(have, why)) have = why;
        if (have == why || !std::strcmp(have, why)) {
            w.n.fetch_add(1, std::memory_order_relaxed);
            return;
        }
    }
}

bool units_init(const VkCommandPoolCreateInfo& pi) {
    if (!units_on()) return true;
    VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    ai.commandBufferCount = 1;
    int slot = kRecordings;
    for (Unit& u : units) {
        Recording& r = u.r;
        r.slot = slot++;
        VkFenceCreateInfo rfi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        if (vkCreateFence(dev.device, &rfi, nullptr, &r.fence) != VK_SUCCESS) return false;
        if (vkCreateCommandPool(dev.device, &pi, nullptr, &r.pool) != VK_SUCCESS) return false;
        if (vkCreateCommandPool(dev.device, &pi, nullptr, &r.upload_pool) != VK_SUCCESS) return false;
        ai.commandPool = r.pool;
        vkAllocateCommandBuffers(dev.device, &ai, &r.cmd);
        ai.commandPool = r.upload_pool;
        vkAllocateCommandBuffers(dev.device, &ai, &r.upload);
    }
    draw_reserve_recordings(kRecordings + kUnits);
    units_ready = true;
    logf("vk: units: command buffers are translated at their EndRecording on the game's threads (RX_VK_UNITS), %d slots", kUnits);
    return true;
}

/// Whether a command buffer can be a unit (US_MADE), needs none (US_LIGHT: state, barriers, events and reports alone),
/// or why it cannot: an op left to the replay thread, state it takes over from the one before it
int unit_scan(const uint8_t* p, UnitScan* out) {
    static const int64_t min_work = getenv("RX_VK_UNITS_MIN") ? std::max(1, atoi(getenv("RX_VK_UNITS_MIN"))) : 1;
    static const uint32_t allowed = 16u | (getenv("RX_VK_UNITS_OPS") ? (uint32_t)atoi(getenv("RX_VK_UNITS_OPS")) & 15u : 15u);
    const uint32_t need = (1u << BS_KINDS) - 1;
    static const bool lean = unit_lean();
    static const std::array<uint8_t, 256> op_at = [] {   // (an op's place in kUnitOps; past its end: not one of them)
        std::array<uint8_t, 256> t;
        t.fill((uint8_t)kUnitOpN);
        for (int i = 0; i < kUnitOpN; i++)
            if (kUnitOps[i] < t.size()) t[kUnitOps[i]] = (uint8_t)i;
        return t;
    }();
    uint32_t seen = 0, ops = 0, refused = 0;
    bool inherits = false, drawn = false, waits = false, own = false;
    static thread_local std::vector<uint64_t> written;   // (counters this buffer writes: a condition on them is the stream's)
    written.clear(), out->evs.clear();
    for (;;) {
        nvn_op_hdr h;
        std::memcpy(&h, p, sizeof h);
        if (h.op == NOP_END || h.size < 8) break;
        const uint8_t* a = p + 8;
        const uint32_t avail = h.size - 8;
        for (int i = lean && h.op < op_at.size() ? op_at[h.op] : 0; i < kUnitOpN; i++)
            if (kUnitOps[i] == h.op) {
                ops |= 1u << i;
                if (!(kUnitOpClass[i] & allowed)) refused |= 1u << i;
                if (lean) break;
            }
        switch (h.op) {
        case NOP_SET_RT: seen |= 1u << BS_RT; break;
        case NOP_BIND_PROGRAM: seen |= 1u << BS_PROGRAM; break;
        case NOP_VIEWPORTS: seen |= 1u << BS_VIEWPORT; break;
        case NOP_SCISSOR: seen |= 1u << BS_SCISSOR; break;
        case NOP_BIND_STATE: seen |= 1u << BS_STATE; break;
        case NOP_BIND_VATTR: seen |= 1u << BS_VATTR; break;
        case NOP_BIND_VSTREAM: seen |= 1u << BS_VSTREAM; break;
        case NOP_BIND_VBUF: seen |= 1u << BS_VBUF; break;
        case NOP_DRAW: case NOP_DRAW_IDX: case NOP_DRAW_INDIRECT: case NOP_DRAW_MESH:
            out->work++, out->gpu++;
            if (!drawn) drawn = true, inherits |= (seen & need) != need;
            break;
        case NOP_DISPATCH: case NOP_DISPATCH_INDIRECT:   // (compute takes its program and bindings alone)
            out->work++, out->gpu++;
            inherits |= !(seen >> BS_PROGRAM & 1);
            break;
        case NOP_CLEAR_COLOR: case NOP_CLEAR_DS:
            out->gpu++;
            inherits |= !(seen >> BS_RT & 1);
            break;
        case NOP_COPY_B2B: case NOP_COPY_B2T: case NOP_COPY_T2B: case NOP_COPY_T2T: case NOP_CLEAR_TEX:
            out->gpu++;
            break;
        case NOP_CLEAR_BUF: {
            const auto c = payload<nvn_p_clear_buf>(a, avail);
            for (uint64_t q = c.dst; q < c.dst + std::min<uint64_t>(c.size, 4096); q += 16) written.push_back(q & ~15ull);
            out->gpu++;
            break;
        }
        case NOP_REPORT_COUNTER: written.push_back(payload<nvn_p_counter>(a, avail).addr & ~15ull); break;
        case NOP_RENDER_COND: {
            const auto r = payload<nvn_p_render_cond>(a, avail);
            for (uint64_t w : written)
                if (!r.snapped && (w == (r.addr & ~15ull) || w == ((r.addr + 16) & ~15ull))) refused |= 1u << 4;
            break;
        }
        case NOP_SIGNAL_EVENT: {
            const auto e = payload<nvn_p_signal>(a, avail);
            out->evs.push_back({false, e.gpu, (uint32_t)e.mode, (uint32_t)e.value});
            break;
        }
        case NOP_WAIT_EVENT: {
            const auto w = payload<nvn_p_wait_event>(a, avail);
            out->evs.push_back({true, w.gpu, (uint32_t)w.mode, (uint32_t)w.value});
            waits = true;
            for (const UnitEv& e : out->evs) own |= !e.wait && e.gpu == w.gpu;
            break;
        }
        default: break;
        }
        p += h.size;
    }
    if (!waits) out->evs.clear();
    if (own) st_unit_self_waits++;
    for (int i = 0; i < kUnitOpN; i++)
        if (ops >> i & 1) {
            st_unit_op[i]++, st_unit_op_draws[i] += out->work;
            if (refused >> i & 1) st_unit_op_refused[i]++;
        }
    if (refused) return US_OP;
    if (!out->gpu) return US_LIGHT;
    if (out->gpu < min_work) return US_SMALL;
    if (inherits) return US_INHERITS;
    return US_MADE;
}
/// Whether the waits of a command buffer are met where the replay stands, its own signals before them counted
bool unit_waits_met(const std::vector<UnitEv>& evs) {
    if (evs.empty()) return true;
    ev_cpu_apply();
    std::vector<std::pair<uint64_t, uint32_t>> own;
    for (const UnitEv& e : evs) {
        auto it = std::find_if(own.begin(), own.end(), [&](const auto& o) { return o.first == e.gpu; });
        const uint32_t have = it != own.end() ? it->second : event_value_in(ev_values, e.gpu);
        if (e.wait) {
            if (!event_wait_met(have, e.mode, e.value)) return false;
            continue;
        }
        const uint32_t v = e.mode == NVN_EVENT_SIGNAL_MODE_ADD ? have + e.value : e.value;
        if (it != own.end()) it->second = v;
        else own.push_back({e.gpu, v});
    }
    return true;
}

// ---- RX_VK_UNITS_HAND=<names> (off by default): the units of these threads are translated by threads of ours ----
// all: every thread's but GXRenderThread's, which submits its own at once; else a list of name starts: GXWorker,DrawThread. EndRecording
// only scans, so the game's recording job ends without its translation. RX_VK_UNITS_HANDS=<1-8> (default 3): how many threads;
// RX_VK_UNITS_HAND_PRIO=<-2..1> (default -1, below the game's).
// The submit settles them before its capture, so every read is still older than the submit: one not begun is translated there, one
// being translated is waited for (RX_VK_UNITS_HAND_US, default 1000), and one not ready by then gets no unit. The replay looks units
// up as before: the order is the submit's. The host frees no recording while its translation is to come (hand_floor, get_replayed).
// RX_VK_UNITS_HAND_LATER=1 (off by default; needs RX_VK_ASYNC): the submit waits for none, the replay thread does before that submit
// (RX_VK_UNITS_HAND_LATER_US, default 2000). What a unit read after its submit is asked again of the capture: other bytes, no unit.
struct UnitHand {
    uint64_t handle = 0, floor = 0;    // (floor: the last submission when it was handed over; its recording is let go after that or later)
    int64_t given_ns = 0;
    UnitScan scan;
    bool running = false;              // (hand_mu)
    std::atomic<bool> wanted{false};   // (its submit is waiting for it)
    std::atomic<bool> dropped{false};  // (its submit went on without it: no unit comes of it)
    std::atomic<bool> late{false};     // (RX_VK_UNITS_HAND_LATER: submitted, the game may write what it reads from here on)
};
thread_local const UnitHand* tl_unit_hand = nullptr;   // (the one this thread translates)
std::mutex hand_mu;
std::condition_variable hand_work, hand_done;
std::vector<std::unique_ptr<UnitHand>> hand_live, hand_spare;   // (in the order handed over; hand_mu)
std::atomic<int64_t> st_hand_given{0}, st_hand_full{0}, st_hand_own{0}, st_hand_submit{0}, st_hand_waits{0}, st_hand_settle_ns{0},
    st_hand_late{0}, st_hand_lag_ns{0};
std::atomic<int64_t> st_later_units{0}, st_later_reads{0}, st_later_waits{0}, st_later_wait_ns{0}, st_later_changed{0};
bool hand_later() {
    static const bool v = getenv("RX_VK_UNITS_HAND_LATER") && atoi(getenv("RX_VK_UNITS_HAND_LATER")) != 0 && async_on();
    return v;
}
int hand_us() {
    static const int v = std::clamp(getenv("RX_VK_UNITS_HAND_US") ? atoi(getenv("RX_VK_UNITS_HAND_US")) : 1000, 0, 10000);
    return v;
}
/// (hand_mu held, after hand_live changed)
void hand_changed() {
    uint64_t floor = 0;
    for (const auto& h : hand_live) floor = floor ? std::min(floor, h->floor) : h->floor;
    hand_floor.store(floor);
    hand_n.store((int)hand_live.size());
}
bool hand_takes(const char* name) {
    static const char* const list = getenv("RX_VK_UNITS_HAND");
    if (!list || !*list) return false;
    if (!strcmp(list, "all")) return strcmp(name, "GXRenderThread") != 0;
    for (const char* p = list; *p;) {
        const size_t n = strcspn(p, ",");
        if (n && !strncmp(name, p, n)) return true;
        p += n + (p[n] == ',');
    }
    return false;
}

/// What was kept for a handle goes: its address holds a new recording
void unit_forget(uint64_t handle) {
    std::lock_guard lk(units_mu);
    unit_light.erase(handle);
    if (auto it = unit_of.find(handle); it != unit_of.end()) {
        units[it->second].state = UNIT_FREE;
        unit_of.erase(it);
    }
}
/// A free unit for handle: -1 when none is free
int unit_take(uint64_t handle) {
    const uint64_t done = completed();
    std::lock_guard lk(units_mu);
    for (int i = 0; i < kUnits; i++) {   // (the lowest: a slot's stream buffer is made at its first use)
        Unit& u = units[i];
        if (u.state == UNIT_SUBMITTED && u.r.value <= done) gpu_time_collect(u.r), u.state = UNIT_FREE;
        if (u.state != UNIT_FREE) continue;
        u.state = UNIT_TRANSLATING;
        u.handle = handle;
        return i;
    }
    return -1;
}

bool unit_mem_on() {
    static const bool v = getenv("RX_VK_UNITS_MEM") ? atoi(getenv("RX_VK_UNITS_MEM")) != 0 : unit_check_on();
    return v;
}
/// (the replay thread) whether the guest memory u read at its translation holds other bytes as its submit has it
bool unit_memory_differs(const Unit& u) {
    static thread_local std::vector<uint8_t> now;
    st_unit[US_MEM_READS] += (int64_t)u.mem.size();
    for (const UnitMem& m : u.mem) {
        if (now.size() < m.n) now.resize(m.n);
        const bool ok = memory_read_as_submitted(m.gpu, now.data(), m.n);
        if (ok != m.ok || (ok && unit_bytes_hash(now.data(), m.n) != m.hash)) return true;
    }
    return false;
}

/// The submitted units' GPU times that are in, for the report
void units_collect_gpu_time() {
    if (!units_on() || !units_ready.load(std::memory_order_acquire)) return;
    const uint64_t done = completed();
    std::lock_guard lk(units_mu);
    for (Unit& u : units)
        if (u.state == UNIT_SUBMITTED && u.r.value <= done) gpu_time_collect(u.r);
}

/// (the replay thread) whether the state here is what u took over from before its command buffer: 0 the same, 2 what it uses
/// differs, 1 only what it may use (a driver bank bound whole)
std::map<std::string, int64_t> unit_state_by;   // (by name, since the last report)
int unit_state_differs(const Unit& u, const NvnState& s, bool count) {
    int worst = 0;
    size_t at = 0;
    for (const UnitDep& d : u.deps) {
        const bool same = !std::memcmp((const uint8_t*)&s + d.off, u.dep_bytes.data() + at, d.n);
        at += d.n;
        if (same) continue;
        worst = std::max(worst, d.loose ? 1 : 2);
        if (count) unit_state_by[unit_state_name(d.off) + (d.loose ? " (perhaps read)" : "")]++;
    }
    return worst;
}

// (the threads that translate: by name, their time in it)
struct UnitThread {
    char name[32];
    std::atomic<int64_t> ns{0}, units{0};
};
UnitThread unit_threads[32];
std::atomic<int> unit_thread_n{0};
UnitThread& unit_thread() {
    static thread_local UnitThread* mine = nullptr;
    if (mine) return *mine;
    const int i = std::min(unit_thread_n.fetch_add(1), 31);
    mine = &unit_threads[i];
    wchar_t* w = nullptr;
    char name[32] = "";
    if (i == 31) std::memcpy(name, "others", 7);
    else if (SUCCEEDED(GetThreadDescription(GetCurrentThread(), &w)) && w) {
        for (int k = 0; k < 31 && w[k]; k++) name[k] = w[k] < 128 ? (char)w[k] : '?', name[k + 1 < 32 ? k + 1 : 31] = 0;
        LocalFree(w);
    }
    if (!name[0]) snprintf(name, sizeof name, "thread %lu", GetCurrentThreadId());
    std::memcpy(mine->name, name, sizeof name);
    return *mine;
}

/// Whether a virtual page u used is mapped elsewhere now, or a run of them longer or shorter (the host changes its tables under no lock of ours)
bool unit_maps_moved(const Unit& u) {
    static const bool on = !getenv("RX_VK_UNITS_MAPS") || atoi(getenv("RX_VK_UNITS_MAPS")) != 0;
    if (!on || u.vmap_gen == host->vmap_generation()) return false;
    if (u.maps_any) return true;
    for (const UnitMap& m : u.maps) {
        uint64_t avail = 0;
        const uint8_t* const p = host->gpu_ptr(m.lo, &avail);
        if ((avail ? p : nullptr) != m.bytes || (m.bytes && m.lo + avail != m.end)) return true;
    }
    return false;
}
/// What changed since u was translated that it depends on (UC_*): -1 when nothing did
int unit_stale(const Unit& u) {
    static const bool global = getenv("RX_VK_UNITS_STALE_GLOBAL") && atoi(getenv("RX_VK_UNITS_STALE_GLOBAL")) != 0;
    if (u.samp_gen != sampler_registrations_generation()) return UC_SAMPLER;
    if (u.pools_gen != memory_pools_generation()) return UC_POOLS;
    if (u.destroy_gen != texture_destroy_generation()) return UC_DESTROYED;
    if (unit_maps_moved(u)) return UC_MAPPED;
    if (!unit_slots_same(u.slots)) return UC_SLOT;
    for (const UnitCond& c : u.conds) {
        uint64_t x = 0, y = 0;
        host->gpu_read(c.addr, &x, 8), host->gpu_read(c.addr + 16, &y, 8);
        if ((c.mode == 0 ? x == y : x != y) != c.on) return UC_COND;
    }
    if (global && u.reg_gen != registrations_generation()) return UC_ANY_SLOT;
    return -1;
}

// (RX_VK_UNITS_CHECK) the unit this thread translates, and its remembered answers that differed
thread_local const Unit* tl_unit_now = nullptr;
thread_local int64_t tl_unit_memo_bad = 0;
std::atomic<int64_t> st_unit_memo_dropped{0}, st_unit_memo_bad{0};   // (in units dropped for another reason anyway; in none: a fault)
std::atomic<int> unit_memo_logged{0};
void unit_make(uint64_t handle, const UnitScan& scan, UnitThread& me, UnitHand* hand);
bool hand_over(uint64_t handle, const UnitScan& scan);
/// (a game thread, at its EndRecording) the command buffer at handle translated into a unit, when it can be
void unit_translate(uint64_t handle) {
    if (!units_ready.load(std::memory_order_acquire) || !handle || tl_unit) return;
    const uint8_t* const p = reinterpret_cast<const uint8_t*>(handle);
    st_unit[US_SEEN]++;
    UnitThread& me = unit_thread();
    struct Took {
        UnitThread& me;
        int64_t t0;
        ~Took() { me.ns.fetch_add(par_now_ns() - t0, std::memory_order_relaxed); }
    } took{me, par_now_ns()};
    unit_forget(handle);
    static thread_local UnitScan scan;
    scan.work = scan.gpu = 0;
    const int why = unit_scan(p, &scan);
    const int64_t work = scan.work;
    if (why == US_LIGHT && units_on() != 2) {
        std::lock_guard lk(units_mu);
        unit_light[handle] = scan.evs;
    }
    if (why != US_MADE) {
        st_unit[why]++, st_unit_draws[why] += work;
        return;
    }
    {   // (RX_VK_UNITS_NOT_ON=<thread name>: that thread's command buffers are left to the replay thread; the ones with no GPU work stay in the runs)
        static const char* not_on = getenv("RX_VK_UNITS_NOT_ON");
        if (not_on && *not_on && !strcmp(not_on, me.name)) return;
    }
    st_unit_draws[US_SEEN] += work;   // (the draws of the command buffers a unit could hold)
    static thread_local const bool takes = hand_takes(me.name);
    if (takes && hand_over(handle, scan)) return;
    unit_make(handle, scan, me, nullptr);
}
/// The translation itself, on the thread that recorded it or (hand) handed over
void unit_make(uint64_t handle, const UnitScan& scan, UnitThread& me, UnitHand* hand) {
    const uint8_t* const p = reinterpret_cast<const uint8_t*>(handle);
    const int64_t work = scan.work;
    if (!unit_rejoin() && reg_issued.load(std::memory_order_acquire) != reg_applied.load(std::memory_order_acquire)) {
        st_unit[US_REG]++, st_unit_draws[US_REG] += work;
        return;
    }
    static const int64_t wait_us = getenv("RX_VK_UNITS_WAIT_US") ? std::max(0, atoi(getenv("RX_VK_UNITS_WAIT_US"))) : 0;
    std::shared_lock<std::shared_timed_mutex> sl(units_rw, std::defer_lock);
    static const int64_t rejoin_us = getenv("RX_VK_UNITS_REJOIN_US") ? std::clamp(atoi(getenv("RX_VK_UNITS_REJOIN_US")), 0, 5000) : 300;
    static thread_local const bool main_thread = !strcmp(me.name, "MainThread");
    bool in = wait_us ? sl.try_lock_for(std::chrono::microseconds(wait_us)) : sl.try_lock();
    if (!in && !hand && unit_rejoin() && rejoin_us && !main_thread && rejoin_wait.load(std::memory_order_relaxed) && async_on() && unit_holder.load(std::memory_order_relaxed) != UH_SLOT) {
        const int64_t w0 = par_now_ns();
        unit_waiters.fetch_add(1, std::memory_order_release);
        in = sl.try_lock_for(std::chrono::microseconds(rejoin_us));
        unit_waiters.fetch_sub(1, std::memory_order_release);
        st_unit_waited++, st_unit_waited_in += in, st_unit_waited_ns += par_now_ns() - w0;
    }
    if (!in && hand) {   // (handed over: 2 ms for the replay to be between its jobs; with the submit waiting half its limit, and none while the GPU is waited for)
        const int64_t w0 = par_now_ns();
        bool asked = false;   // (RX_VK_UNITS_REJOIN: to be let in, once the submit waits or after its time)
        while (!in && !hand->dropped) {
            const bool wanted = hand->wanted;
            const int64_t waited = par_now_ns() - w0;
            if (waited >= (hand_later() ? 20000000ll : wanted ? hand_us() * 500ll : 2000000ll)) break;   // (later: until the replay drops it)
            if (wanted && !hand_later() && unit_holder.load(std::memory_order_relaxed) == UH_SLOT) break;
            if (!asked && unit_rejoin() && async_on() && (wanted || waited >= rejoin_us * 1000)) asked = true, unit_waiters.fetch_add(1, std::memory_order_release);
            in = sl.try_lock_for(std::chrono::microseconds(100));
        }
        if (asked) unit_waiters.fetch_sub(1, std::memory_order_release);
    }
    if (!in) {
        st_unit_held_by[std::clamp(unit_holder.load(std::memory_order_relaxed), 0, UH_COUNT - 1)]++;
        st_unit[US_BUSY]++, st_unit_draws[US_BUSY] += work;
        return;
    }
    if (dump_on() || gprof_on() || probe_serial() || units_on() == 2) return;
    const int ui = unit_take(handle);
    if (ui < 0) {
        st_unit[US_NOSLOT]++, st_unit_draws[US_NOSLOT] += work;
        return;
    }
    Unit& u = units[ui];
    Recording& r = u.r;
    const int64_t t0 = par_now_ns();
    static std::atomic<int> traced{0};
    const int trace = traced.load(std::memory_order_relaxed) < 6 ? traced.fetch_add(1) : 6;
    if (trace < 6) logf("vk: units: translation %d begins (slot %d, %lld draws)", trace, ui, (long long)work);
    u.reg_gen = registrations_generation(), u.samp_gen = sampler_registrations_generation();
    u.pools_gen = memory_pools_generation(), u.destroy_gen = texture_destroy_generation();
    u.vmap_gen = host->vmap_generation();
    tl_unit_maps.clear(), tl_unit_maps_any = false;
    tl_unit_now = &u, tl_unit_memo_bad = 0;
    u.work = work;
    u.evs = scan.evs;
    unit_slots_begin();
    tl_unit_effects.clear(), tl_unit_conds.clear();
    unit_set.assign(sizeof(NvnState), 0);
    tl_unit_deps.clear(), tl_unit_dep_bytes.clear(), tl_unit_reads.clear(), tl_unit_mem.clear(), tl_unit_copies.clear();
    vkResetCommandPool(dev.device, r.pool, 0);
    // (a unit that uploads is given up, so its upload buffer is begun only by what would record into it: upload_cmd)
    const bool lean = unit_lean();
    if (!lean || u.upload_begun) vkResetCommandPool(dev.device, r.upload_pool, 0);
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(r.cmd, &bi);
    if (!lean) vkBeginCommandBuffer(r.upload, &bi);
    gpu_time_begin(r);
    // the state it starts from: the queue's as the replay left it (what it uses of it is noted and asked again at its
    // submit: unit_state_used), under counters no other state has (the draw path's caches)
    static thread_local NvnState start;
    start = *cur_state;
    static std::atomic<uint64_t> gen_base{1ull << 63};
    const uint64_t base = gen_base.fetch_add(1ull << 32, std::memory_order_relaxed);
    start.bind_gen = base, start.rt_serial = base;
    for (int k = 0; k < kNvnStages; k++) start.tex_gen[k] = start.ssbo_gen[k] = base;
    tl_unit_hand = hand;
    tl_unit = true, tl_unit_failed = nullptr, tl_unit_id = ++unit_ids;
    static const bool own_counters = getenv("RX_VK_UNITS_COUNTERS") && atoi(getenv("RX_VK_UNITS_COUNTERS")) != 0;
    int64_t prof[PROF_COUNT]{};
    if (own_counters) tl_prof = prof;   // (the threads' timers shared a cache line or two, written several times a draw)
    texture_begin_unit(r.upload, !lean);
    draw_begin_recording(r.slot, r.cmd, rec_value_now);
    bool threw = false;
    try {
        VkCommandBuffer c = r.cmd;
        const Segment g{p, nullptr, &start, 0, 0};
        record_segment(c, g);
    } catch (const UnitAbandon&) {
        threw = true;
        unit_fail("a wait for the replay or the GPU");
    } catch (...) {
        threw = true;
        unit_fail("an exception");
    }
    rmode = Mode::Serial;
    ub_limit = SIZE_MAX;
    if (texture_unit_uploads()) unit_fail("an upload");   // (they are the submits' own: one recorded here could be dropped)
    u.upload_begun = !lean || texture_unit_uploads();
    if (!threw && u.upload_begun) vkEndCommandBuffer(r.upload);
    if (!threw) gpu_time_end(r, true), vkEndCommandBuffer(r.cmd);   // (else left as they are: reset at the slot's next use)
    tl_prof = nullptr;
    if (own_counters)
        for (int i = 0; i < PROF_COUNT; i++)
            if (prof[i]) std::atomic_ref<int64_t>(prof_ticks[i]).fetch_add(prof[i], std::memory_order_relaxed);
    const char* failed = tl_unit_failed;
    tl_unit = false, tl_unit_failed = nullptr, tl_unit_hand = nullptr;
    unit_slots_end(&u.slots);
    u.effects.swap(tl_unit_effects), u.conds.swap(tl_unit_conds);
    u.deps.swap(tl_unit_deps), u.dep_bytes.swap(tl_unit_dep_bytes), u.reads.swap(tl_unit_reads), u.mem.swap(tl_unit_mem);
    u.maps.swap(tl_unit_maps), u.maps_any = tl_unit_maps_any;
    if (!failed) {
        int cause = unit_stale(u);
        if (cause < 0 && unit_rejoin()) cause = unit_slots_moved() ? UC_SLOT : -1;
        else if (cause < 0 && reg_issued.load(std::memory_order_acquire) != reg_applied.load(std::memory_order_acquire)) cause = UC_REG;
        if (cause >= 0) failed = unit_cause_whys[cause], st_unit_cause[0][cause]++;
    }
    if (tl_unit_memo_bad) {   // (RX_VK_UNITS_CHECK)
        (failed ? st_unit_memo_dropped : st_unit_memo_bad) += tl_unit_memo_bad;
        if (unit_memo_logged.load() <= 8)
            logf("vk: units check: unit %llu with %lld remembered answers that differ: %s%s", (unsigned long long)tl_unit_id, (long long)tl_unit_memo_bad,
                 failed ? "not used in any case, since: " : "A FAULT: nothing else would have dropped it", failed ? failed : "");
        if (!failed) failed = "a remembered answer that differs";
    }
    tl_unit_now = nullptr;
    {
        std::lock_guard lk(units_mu);
        if (!failed && hand && hand->dropped) failed = "handed over, and not ready at its submit";
        if (failed) u.state = UNIT_FREE;
        else u.state = UNIT_READY, unit_of[handle] = ui;
    }
    if (failed) st_unit[US_FAILED]++, st_unit_draws[US_FAILED] += work, unit_why(failed);
    else st_unit[US_MADE]++, st_unit_draws[US_MADE] += work;
    st_unit[US_NS] += par_now_ns() - t0;
    me.units.fetch_add(1, std::memory_order_relaxed);
    if (trace < 6)
        logf("vk: units: translation %d ends after %.2f ms: %s", trace, (par_now_ns() - t0) / 1e6, failed ? failed : "ready");
}

/// h translated and retired (its running set by the caller)
void hand_run(UnitHand* h) {
    UnitThread& me = unit_thread();
    const int64_t t0 = par_now_ns();
    if (!h->dropped) unit_make(h->handle, h->scan, me, h);
    const int64_t t1 = par_now_ns();
    me.ns.fetch_add(t1 - t0, std::memory_order_relaxed);
    st_hand_lag_ns += t1 - h->given_ns;
    std::lock_guard lk(hand_mu);
    const auto it = std::find_if(hand_live.begin(), hand_live.end(), [&](const auto& x) { return x.get() == h; });
    hand_spare.push_back(std::move(*it));
    hand_live.erase(it);
    hand_changed();
    hand_done.notify_all();
}
void hand_thread_main() {   // (on any core: the one kept for the replay is free while it waits)
    SetThreadDescription(GetCurrentThread(), L"agvk units");
    static const int prio = getenv("RX_VK_UNITS_HAND_PRIO") ? std::clamp(atoi(getenv("RX_VK_UNITS_HAND_PRIO")), -2, 1) : -1;
    SetThreadPriority(GetCurrentThread(), prio);   // (THREAD_PRIORITY_LOWEST -2 .. ABOVE_NORMAL 1)
    for (;;) {
        UnitHand* h = nullptr;
        {
            std::unique_lock lk(hand_mu);
            hand_work.wait(lk, [&] {
                for (auto& x : hand_live)   // (the first submitted one, else the oldest)
                    if (!x->running && (!h || (x->late && !h->late))) h = x.get();
                return h != nullptr;
            });
            h->running = true;
        }
        st_hand_own++;
        hand_run(h);
    }
}
/// (a game thread, at its EndRecording) the recording at handle left to our threads; false: not taken, the caller translates it
bool hand_over(uint64_t handle, const UnitScan& scan) {
    const uint64_t last = fence();
    if (!last) return false;   // (no submission yet: nothing would keep the recording)
    {
        std::lock_guard lk(hand_mu);
        if (hand_live.size() >= 160) return st_hand_full++, false;
        static bool started;
        if (!started) {
            started = true;
            const int n = std::clamp(getenv("RX_VK_UNITS_HANDS") ? atoi(getenv("RX_VK_UNITS_HANDS")) : 3, 1, 8);
            for (int i = 0; i < n; i++) std::thread(hand_thread_main).detach();
            logf("vk: units: translated by %d threads of ours, the submit waits for them (RX_VK_UNITS_HAND=%s)", n, getenv("RX_VK_UNITS_HAND"));
        }
        std::unique_ptr<UnitHand> h;
        if (!hand_spare.empty()) h = std::move(hand_spare.back()), hand_spare.pop_back();
        else h = std::make_unique<UnitHand>();
        h->handle = handle, h->floor = last, h->given_ns = par_now_ns();
        h->scan = scan;
        h->running = false, h->wanted = false, h->dropped = false, h->late = false;
        hand_live.push_back(std::move(h));
        hand_changed();
    }
    st_hand_given++;
    hand_work.notify_one();
    return true;
}
/// (RX_VK_UNITS_HAND_LATER, the replay thread before a submit, no lock held) its handed over units waited for; the ones not ready dropped
void hand_wait_replay(const std::vector<uint64_t>& handles) {
    if (!hand_later() || !hand_n.load()) return;
    static const int us = getenv("RX_VK_UNITS_HAND_LATER_US") ? std::clamp(atoi(getenv("RX_VK_UNITS_HAND_LATER_US")), 0, 20000) : 2000;
    std::unique_lock lk(hand_mu);
    const auto mine = [&](const UnitHand& h) { return !h.dropped && std::find(handles.begin(), handles.end(), h.handle) != handles.end(); };
    const auto ready = [&] { return std::none_of(hand_live.begin(), hand_live.end(), [&](const auto& h) { return mine(*h); }); };
    if (ready()) return;
    const int64_t t0 = par_now_ns();
    for (auto& h : hand_live)
        if (mine(*h)) h->wanted = true;
    if (!hand_done.wait_for(lk, std::chrono::microseconds(us), ready))
        for (auto& h : hand_live)
            if (mine(*h)) h->dropped = true, st_hand_late++;
    st_later_waits++, st_later_wait_ns += par_now_ns() - t0;
}
/// (the submitting thread, before the submit's capture) the handed over units among handles made ready, or dropped
void hand_settle(const uint64_t* handles, int n) {
    if (!hand_n.load() || tl_unit) return;
    if (hand_later()) {   // (marked before the capture: a read the mark is not seen after is older than the submit)
        std::lock_guard lk(hand_mu);
        for (auto& h : hand_live)
            if (std::find(handles, handles + n, h->handle) != handles + n) h->late.store(true), st_later_units++;
        return;
    }
    const auto mine = [&](const UnitHand& h) { return !h.dropped && std::find(handles, handles + n, h.handle) != handles + n; };
    std::unique_lock lk(hand_mu);
    const auto ready = [&] { return std::none_of(hand_live.begin(), hand_live.end(), [&](const auto& h) { return mine(*h); }); };
    if (ready()) return;
    const int64_t t0 = par_now_ns();
    for (;;) {   // (those not begun: here, while our threads go on with the others)
        UnitHand* next = nullptr;
        for (auto& h : hand_live)
            if (mine(*h)) {
                h->wanted = true;
                if (!h->running && !next) next = h.get();
            }
        if (!next) break;
        next->running = true;
        lk.unlock();
        st_hand_submit++;
        hand_run(next);
        lk.lock();
    }
    if (!ready()) {
        st_hand_waits++;
        if (!hand_done.wait_for(lk, std::chrono::microseconds(hand_us()), ready))
            for (auto& h : hand_live)
                if (mine(*h)) h->dropped = true, st_hand_late++;
    }
    st_hand_settle_ns += par_now_ns() - t0;
}

/// (the replay thread) what a unit noted, done in its order: its sampled textures checked and uploaded into the recording
/// before it, its written buffers bound (their write-backs, the stamps), its targets and images marked the GPU's
void unit_effects_apply(const Unit& u) {
    for (const UnitEffect& e : u.effects) {
        if (e.tex) e.tex->last_value = std::max(e.tex->last_value, rec_cur_value);
        switch (e.k) {
        case UnitEffect::Touch:
            if (!texture_touch_quick(e.tex, true)) texture_touch(e.tex, true);
            break;
        case UnitEffect::Written: texture_written(e.tex); break;
        case UnitEffect::Rendered: texture_rendered(e.tex); break;
        case UnitEffect::Cleared: texture_cleared(e.tex); break;
        case UnitEffect::ClearedWhole: texture_mark_only_cleared(e.tex); break;
        case UnitEffect::Wrote: texture_gpu_wrote(e.a, e.n); break;
        case UnitEffect::Stamp: memory_stamp_gpu(e.a, e.n); break;
        case UnitEffect::Protect: memory_protect_gpu(e.a, e.n); break;
        case UnitEffect::Use: memory_unit_used(e.a, e.n); break;
        case UnitEffect::Bind: {
            const BufferRef r = gpu_buffer_bind_kind(e.a, e.n, true, e.bind);
            if (r.buffer == e.buffer && r.offset == e.offset) break;
            st_unit[US_REBOUND]++;
            static int told;
            if (told++ < 16)
                logf("vk: units: a written buffer %#llx +%#llx is elsewhere at its submit than its unit bound it",
                     (unsigned long long)e.a, (unsigned long long)e.n);
            break;
        }
        }
    }
    st_unit[US_EFFECTS] += (int64_t)u.effects.size();
}
/// (the replay thread, replay_mu held) the submit's command buffers from handles[cb] on that have a usable unit, and the
/// ones between them with no GPU work: each in order, its unit's notes done and itself walked dry; then the recording so
/// far and the units to the GPU. False: handles[cb] has no usable unit, nothing done. may_stop: not past a wait not met.
bool replay_units(VkCommandBuffer& cmd, const uint64_t* handles, int n, int cb, bool may_stop, int* last) {
    if (!units_ready.load(std::memory_order_relaxed) || !rec_cur) return false;
    constexpr int kMaxRun = 96;
    static thread_local Unit* run[kMaxRun];
    int count = 0;
    static int traced = 0;
    const int trace = traced < 6 ? traced : 6;
    NvnState& state = *cur_state;
    int64_t t_check = 0, t_fx = 0, t_dry = 0;
    for (int i = cb; i < n && count < kMaxRun; i++) {
        if (!handles[i]) continue;
        const int64_t t0 = par_now_ns();
        Unit* u = nullptr;
        {
            std::lock_guard lk(units_mu);
            if (auto it = unit_of.find(handles[i]); it != unit_of.end()) u = &units[it->second];
            else if (auto l = unit_light.find(handles[i]); !count || l == unit_light.end() || (may_stop && !unit_waits_met(l->second))) break;
            else unit_light.erase(l);
        }
        if (u) {
            int cause = unit_stale(*u);
            // (RX_VK_UNITS_STATE: 2, the default, drops a unit whose start state differs here in anything it may use; 1: in what
            // it surely uses; 0: never, as before, only counted)
            static const int strict = getenv("RX_VK_UNITS_STATE") ? atoi(getenv("RX_VK_UNITS_STATE")) : 2;
            if (cause < 0 && !u->deps.empty())
                if (const int differs = unit_state_differs(*u, state, false)) {
                    if (differs + strict > 2) cause = UC_STATE;
                    if (cause < 0 || !count) {
                        unit_state_differs(*u, state, true);
                        st_unit[differs == 2 ? US_STATE : US_STATE_LOOSE]++;
                    }
                }
            // (RX_VK_UNITS_MEM=1: every byte the CPU read for the unit asked again; a check run's default)
            static const bool mem = unit_mem_on();
            if (cause < 0 && (mem || !u->mem.empty())) {   // (without MEM: what RX_VK_UNITS_HAND_LATER's units read after their submit)
                const int64_t tm = par_now_ns();
                if (unit_memory_differs(*u)) cause = UC_MEM, st_later_changed++;
                st_unit[US_NS_MEM] += par_now_ns() - tm;
            }
            if (cause < 0 && may_stop && !unit_waits_met(u->evs)) cause = UC_WAIT;
            if (cause < 0 && !u->deps.empty()) st_unit[US_DEPS]++, st_unit[US_DEP_FIELDS] += (int64_t)u->deps.size();
            if (cause < 0 || !count) {   // (the run's first that is not usable: replayed here. A later one is asked again then)
                std::lock_guard lk(units_mu);
                unit_of.erase(handles[i]);
                if (cause >= 0) u->state = UNIT_FREE;
            }
            if (cause >= 0) {
                if (!count) st_unit[US_STALE]++, st_unit_draws[US_STALE] += u->work, st_unit_cause[1][cause]++;
                break;
            }
            if (!count && trace < 6) traced++, logf("vk: units: run %d begins", trace);
        }
        const int64_t t1 = par_now_ns();
        if (u) unit_effects_apply(*u);
        const int64_t t2 = par_now_ns();
        if (!count) par_points.clear(), par_conds.clear(), dry_work = 0;
        rmode = Mode::Dry, unit_dry = true;
        suspend_at = nullptr, suspend_ok = false;
        if (unit_check_on() && u) unit_reads = &u->reads, unit_read_at = 0, st_check_units++;
        VkCommandBuffer none = cmd;
        replay(none, state, reinterpret_cast<const uint8_t*>(handles[i]));
        unit_dry = false, rmode = Mode::Serial;
        if (unit_reads) st_check_unmatched += (int64_t)(unit_reads->size() - unit_read_at), unit_reads = nullptr;
        const int64_t t3 = par_now_ns();
        t_check += t1 - t0, t_fx += t2 - t1, t_dry += t3 - t2;
        if (u) run[count++] = u;
        else st_unit[US_LIGHT_IN]++;
        *last = i;
    }
    st_unit[US_NS_CHECK] += t_check, st_unit[US_NS_EFFECTS] += t_fx, st_unit[US_NS_DRY] += t_dry;
    if (!count) return false;
    // what came before, to the GPU now (the mirrors synced and the textures uploaded ahead of every unit); then the units
    const int64_t t4 = par_now_ns();
    Recording& r = *rec_cur;
    end_pass(r.cmd);
    full_barrier(r.cmd);
    memory_sync_mirrors_before_segments();
    bool seg_unlocked = false;
    const int prev_holder = unit_holder.load(std::memory_order_relaxed);
    submit_recording(r, false, 0, SUBMIT_WHY_SEGMENT, nullptr, &seg_unlocked);
    VkCommandBufferSubmitInfo cbi[kMaxRun];
    int64_t work = 0;
    for (int k = 0; k < count; k++) {
        run[k]->r.value = rec_cur_value;   // (its slot is free again once the submission of that value is done)
        cbi[k] = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO};
        cbi[k].commandBuffer = run[k]->r.cmd;
        work += run[k]->work;
    }
    VkSubmitInfo2 si{VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
    si.commandBufferInfoCount = (uint32_t)count;
    si.pCommandBufferInfos = cbi;
    VkResult res;
    {
        std::lock_guard qk(dev.present_mu);
        queue_flush_locked();
        PROF(PROF_QSUBMIT);
        res = queue_submit2(dev.queue, 1, &si, VK_NULL_HANDLE, SUBMIT_WHY_SEGMENT);
    }
    if (res != VK_SUCCESS) logf("vk: units: the submit of %d units of %llu failed (%d)", count, (unsigned long long)rec_cur_value, (int)res);
    if (res == VK_ERROR_DEVICE_LOST) checkpoints_report();
    {
        std::lock_guard lk(units_mu);
        for (int k = 0; k < count; k++) run[k]->state = UNIT_SUBMITTED, ts_pending[run[k]->r.slot] = res == VK_SUCCESS;
    }
    st_unit[US_SENT] += count, st_unit[US_SENT_WORK] += work, st_unit[US_RUNS]++;
    Recording& nr = begin_recording(rec_cur_value, seg_unlocked, ++par_seq);
    if (seg_unlocked) unit_holder.store(prev_holder, std::memory_order_relaxed);
    full_barrier(nr.cmd);
    rec_cur = &nr;
    cmd = nr.cmd;
    rec_parts++;
    st_unit[US_NS_SEND] += par_now_ns() - t4;
    if (trace < 6) logf("vk: units: run %d sent (%d units)", trace, count);
    return true;
}
/// (the replay thread, each present) the stretches of presents with 100 draws or more and under 10 % of them from units
int64_t cov_frames, cov_bare, cov_now, cov_longest, cov_longest_ever;
int64_t units_draws_seen() {   // (the draws and dispatches of every command buffer ended, RX_VK_UNITS_NOT_ON's thread's left out)
    int64_t n = 0;
    for (const int i : {US_SEEN, US_SMALL, US_INHERITS, US_OP}) n += st_unit_draws[i].load(std::memory_order_relaxed);
    return n;
}
void units_present_note() {
    if (!units_on()) return;
    static int64_t l_seen, l_sent;
    const int64_t seen = units_draws_seen(), sent = st_unit[US_SENT_WORK].load(std::memory_order_relaxed);
    const int64_t d_seen = seen - l_seen, d_sent = sent - l_sent;
    l_seen = seen, l_sent = sent;
    static const int64_t share = getenv("RX_VK_UNITS_REJOIN_SHARE") ? std::clamp(atoi(getenv("RX_VK_UNITS_REJOIN_SHARE")), 0, 100) : 100;
    rejoin_wait.store(share == 100 || (d_seen >= 100 && d_sent * 100 < d_seen * share), std::memory_order_relaxed);
    if (d_seen < 100) return;
    cov_frames++;
    if (d_sent * 10 >= d_seen) return void(cov_now = 0);
    cov_bare++, cov_now++;
    cov_longest = std::max(cov_longest, cov_now), cov_longest_ever = std::max(cov_longest_ever, cov_now);
}
/// (the report's) how much units covered, what refused the others, and what RX_VK_UNITS_REJOIN did
void units_coverage_report(double frames) {
    static int64_t l_seen, l_sent, l[10], l_by[UH_COUNT];
    const int64_t seen = units_draws_seen(), sent = st_unit[US_SENT_WORK].load(std::memory_order_relaxed);
    const int64_t now[10] = {st_unit[US_BUSY], st_unit[US_REG], st_unit[US_NOSLOT], st_unit[US_FAILED], st_unit[US_STALE],
                             st_unit_waited, st_unit_waited_in, st_unit_waited_ns, st_unit_gates, st_unit_gate_ns};
    double d[10], by[UH_COUNT];
    for (int i = 0; i < 10; i++) d[i] = (double)(now[i] - l[i]) / frames, l[i] = now[i];
    for (int i = 0; i < UH_COUNT; i++) {
        const int64_t v = st_unit_held_by[i].load(std::memory_order_relaxed);
        by[i] = (double)(v - l_by[i]) / frames, l_by[i] = v;
    }
    logf("vk: units coverage: %.0f %% of %.0f draws a frame sent as units. Refused, command buffers a frame: replay busy %.1f (in a submit %.1f, "
         "waiting for the GPU %.1f, in a present %.1f, other %.1f), registrations in flight %.1f, no slot %.1f, failed %.1f, stale at the submit "
         "%.1f. Presents with 100+ draws: %lld, of them without units (under 10 %%) %lld; longest stretch without: %lld here, %lld since the start, "
         "%lld now", seen > l_seen ? 100.0 * (double)(sent - l_sent) / (double)(seen - l_seen) : 0.0, (double)(seen - l_seen) / frames, d[0],
         by[UH_SUBMIT], by[UH_SLOT], by[UH_PRESENT], by[UH_OTHER], d[1], d[2], d[3], d[4], (long long)cov_frames, (long long)cov_bare,
         (long long)cov_longest, (long long)cov_longest_ever, (long long)cov_now);
    if (unit_rejoin())
        logf("vk: units rejoin, a frame: %.1f command buffers waited for the replay, %.1f got in, %.3f ms waited (the game's threads, summed); the "
             "replay let them in %.1f times, %.3f ms", d[5], d[6], d[7] / 1e6, d[8], d[9] / 1e6);
    if (st_hand_given.load()) {
        static int64_t lh[8];
        const int64_t h[8] = {st_hand_given, st_hand_own, st_hand_submit, st_hand_waits, st_hand_settle_ns, st_hand_late, st_hand_lag_ns, st_hand_full};
        double e[8];
        for (int i = 0; i < 8; i++) e[i] = (double)(h[i] - lh[i]) / frames, lh[i] = h[i];
        logf("vk: units handed over, a frame: %.1f, done %.2f ms after their EndRecording on average; %.1f begun by our threads, %.1f by their "
             "submit; the submits were held %.2f ms, %.1f of them for a translation under way; not ready in time %.2f (%lld so far), no room %.2f",
             e[0], e[0] > 0 ? e[6] / 1e6 / e[0] : 0.0, e[1], e[2], e[4] / 1e6, e[3], e[5], (long long)h[5], e[7]);
        if (hand_later()) {
            static int64_t ll[4];
            const int64_t w[4] = {st_later_units, st_later_waits, st_later_wait_ns, st_later_reads};
            double g[4];
            for (int i = 0; i < 4; i++) g[i] = (double)(w[i] - ll[i]) / frames, ll[i] = w[i];
            logf("vk: units translated after their submit (RX_VK_UNITS_HAND_LATER), a frame: %.1f not ready at it; the replay waited %.1f times, "
                 "%.2f ms; %.0f reads made after the submit asked again; %lld units so far whose bytes had changed (not used)", g[0], g[1],
                 g[2] / 1e6, g[3], (long long)st_later_changed);
        }
    }
    if (unit_check_on())
        logf("vk: units check: covers %.1f %% of the draws so far (%lld of %lld; only draws sent as units are checked)",
             seen ? 100.0 * (double)sent / (double)seen : 0.0, (long long)sent, (long long)seen);
    l_seen = seen, l_sent = sent;
    cov_frames = cov_bare = 0, cov_longest = cov_now;
}
void units_report(double frames) {
    if (!units_on()) return;
    units_coverage_report(frames);
    static int64_t l[US_COUNT];
    int64_t now[US_COUNT];
    double d[US_COUNT];
    for (int i = 0; i < US_COUNT; i++) now[i] = st_unit[i].load(std::memory_order_relaxed), d[i] = (double)(now[i] - l[i]) / frames, l[i] = now[i];
    logf("vk: a frame (RX_VK_UNITS): %.1f command buffers ended; %.1f translated there in %.2f ms (the game's threads, "
         "summed); %.1f sent as units in %.1f runs, with %.0f draws; stale at the submit %.1f. No unit: %.1f small, %.1f "
         "inherit state, %.1f hold an op a unit cannot, %.1f the replay was busy, %.1f registrations in flight, %.1f no "
         "slot, %.1f failed in translation, %.1f need none (no GPU work; %.1f of them walked inside a run)",
         d[US_SEEN], d[US_MADE], d[US_NS] / 1e6, d[US_SENT], d[US_RUNS], d[US_SENT_WORK], d[US_STALE], d[US_SMALL],
         d[US_INHERITS], d[US_OP], d[US_BUSY], d[US_REG], d[US_NOSLOT], d[US_FAILED], d[US_LIGHT],
         d[US_LIGHT_IN]);
    {
        static int64_t l_held, l_w, l_o;
        const int64_t uw = st_unit_waits.load(std::memory_order_relaxed), uo = st_unit_self_waits.load(std::memory_order_relaxed);
        logf("vk: a frame (RX_VK_UNITS): %.1f event waits with a barrier in units; %.1f command buffers wait for an event they "
             "signal themselves", (double)(uw - l_w) / frames, (double)(uo - l_o) / frames);
        l_w = uw, l_o = uo;
        const int64_t held = st_units_held_ns.load(std::memory_order_relaxed);
        logf("vk: a frame (RX_VK_UNITS), the replay thread's part (ms): units looked up and checked %.2f, their notes done %.2f "
             "(%.0f of them, uploads included), the dry walk %.2f, sent %.2f (the recording before, the units, the next one "
             "begun); waited for translations to end %.2f; written buffers found elsewhere %.1f", d[US_NS_CHECK] / 1e6,
             d[US_NS_EFFECTS] / 1e6, d[US_EFFECTS], d[US_NS_DRY] / 1e6, d[US_NS_SEND] / 1e6, (double)(held - l_held) / 1e6 / frames,
             d[US_REBOUND]);
        l_held = held;
    }
    {
        std::string by;
        char t[128];
        for (const auto& [name, n] : unit_state_by) {
            snprintf(t, sizeof t, "%s%s %.1f", by.empty() ? "" : "; ", name.c_str(), (double)n / frames);
            by += t;
        }
        unit_state_by.clear();
        logf("vk: a frame (RX_VK_UNITS), state from before their command buffer: %.1f units sent use some (%.0f pieces); it had changed "
             "by the submit for %.1f, and for %.1f more in what they may read only. Changed: %s", d[US_DEPS], d[US_DEP_FIELDS],
             d[US_STATE], d[US_STATE_LOOSE], by.empty() ? "none" : by.c_str());
        logf("vk: a frame (RX_VK_UNITS), guest memory read at the translation and again at the submit: %.0f reads, %.2f ms",
             d[US_MEM_READS], d[US_NS_MEM] / 1e6);
        static int64_t l_or, l_oc, l_of;
        const int64_t o_r = st_unit_object_reads, o_c = st_unit_object_copied, o_f = st_unit_object_failed;
        logf("vk: a frame (RX_VK_UNITS), CPU reads of a 0x10000 uniform bind during translation: %.2f (%lld so far); %.2f taken from a copy "
             "in the same recording, %.2f gave the unit up", (double)(o_r - l_or) / frames, (long long)o_r, (double)(o_c - l_oc) / frames,
             (double)(o_f - l_of) / frames);
        l_or = o_r, l_oc = o_c, l_of = o_f;
        static int64_t l_ns[32], l_un[32];
        by.clear();
        for (int i = 0; i < std::min(unit_thread_n.load(), 32); i++) {
            const int64_t ns = unit_threads[i].ns.load(std::memory_order_relaxed), un = unit_threads[i].units.load(std::memory_order_relaxed);
            snprintf(t, sizeof t, "%s%s %.2f ms, %.1f units", by.empty() ? "" : "; ", unit_threads[i].name,
                     (double)(ns - l_ns[i]) / 1e6 / frames, (double)(un - l_un[i]) / frames);
            if (ns != l_ns[i]) by += t;
            l_ns[i] = ns, l_un[i] = un;
        }
        logf("vk: a frame (RX_VK_UNITS), translation by thread (its whole time at EndRecording): %s", by.empty() ? "none" : by.c_str());
        if (unit_check_on()) {
            by.clear();
            for (const auto& [name, n] : check_differ_by) by += (by.empty() ? "" : "; ") + name + " " + std::to_string(n);
            logf("vk: units check: %lld units so far, %lld pieces of state their draws, dispatches, clears and copies used, each against "
                 "the replay's state at the same op: %lld differ, %lld not reached: %s", (long long)st_check_units,
                 (long long)st_check_reads, (long long)st_check_differ, (long long)st_check_unmatched, by.empty() ? "none" : by.c_str());
            logf("vk: units check: remembered answers (RX_VK_UNITS_SPANS, _VIEWS) asked anew: %lld, %lld differ (a fault); %lld more in units "
                 "dropped for what changed", (long long)st_unit_memo_checked, (long long)st_unit_memo_bad, (long long)st_unit_memo_dropped);
        }
    }
    char line[800];
    int len = 0;
    for (const UnitWhy& w : unit_whys)
        if (const char* why = w.why.load(std::memory_order_relaxed); why && len < 500)
            len += snprintf(line + len, sizeof line - (size_t)len, "%s%lld %s", len ? "; " : "", (long long)w.n.load(), why);
    if (len) logf("vk: units failed in translation so far: %s", line);
    static int64_t ld[US_COUNT], lop[3][kUnitOpN], lc[2][UC_COUNT];
    double dd[US_COUNT];
    for (int i = 0; i < US_COUNT; i++) {
        const int64_t v = st_unit_draws[i].load(std::memory_order_relaxed);
        dd[i] = (double)(v - ld[i]) / frames, ld[i] = v;
    }
    logf("vk: a frame (RX_VK_UNITS), draws and dispatches by their command buffer's lot: %.0f in the ones a unit could "
         "hold, of them %.0f translated, %.0f stale at the submit, %.0f replay busy, %.0f registrations in flight, %.0f no "
         "slot, %.0f failed in translation. Never tried: %.0f in the small ones, %.0f inherit state, %.0f with an op a "
         "unit cannot hold",
         dd[US_SEEN], dd[US_MADE], dd[US_STALE], dd[US_BUSY], dd[US_REG], dd[US_NOSLOT], dd[US_FAILED], dd[US_SMALL],
         dd[US_INHERITS], dd[US_OP]);
    len = 0;
    for (int i = 0; i < kUnitOpN; i++) {
        const int64_t v[3] = {st_unit_op[i].load(std::memory_order_relaxed), st_unit_op_draws[i].load(std::memory_order_relaxed),
                              st_unit_op_refused[i].load(std::memory_order_relaxed)};
        const double b = (double)(v[0] - lop[0][i]) / frames, w = (double)(v[1] - lop[1][i]) / frames;
        const double no = (double)(v[2] - lop[2][i]) / frames;
        for (int k = 0; k < 3; k++) lop[k][i] = v[k];
        if (v[0] && len < 480)
            len += snprintf(line + len, sizeof line - (size_t)len, "%s%s %.1f (%.1f refused for it) holding %.0f draws",
                            len ? "; " : "", unit_op_names[i], b, no, w);
    }
    if (len) logf("vk: a frame (RX_VK_UNITS), command buffers by the special ops they hold (one may hold several): %s", line);
    len = 0;
    for (int at = 0; at < 2; at++)
        for (int i = 0; i < UC_COUNT; i++) {
            const int64_t v = st_unit_cause[at][i].load(std::memory_order_relaxed);
            const double c = (double)(v - lc[at][i]) / frames;
            lc[at][i] = v;
            if (v && len < 480)
                len += snprintf(line + len, sizeof line - (size_t)len, "%s%s %.2f (%s)", len ? "; " : "", unit_cause_names[i], c,
                                at ? "at the submit" : "at the translation's end");
        }
    if (len) logf("vk: a frame (RX_VK_UNITS), units dropped because this changed since their translation began: %s", line);
}

/// (RX_VK_PARALLEL_BUFFERS_GROUP) replay_buffers' run as groups: every command buffer left in the submit, in up to
/// kMaxBatch groups of consecutive ones with about equal draws; the same results as replay_buffers.
bool replay_buffer_groups(VkCommandBuffer& cmd, const uint64_t* handles, int n, int cb, const uint8_t* p, bool may_stop,
                          int* last, const uint8_t** stop, int threads, int64_t min_work) {
    constexpr int kMaxRun = 64;
    int idx[kMaxRun];
    const uint8_t* from[kMaxRun];
    int64_t work[kMaxRun], total = 0;
    int count = 0;
    for (int i = cb; i < n && count < kMaxRun; i++) {
        if (!handles[i]) continue;
        const uint8_t* at = i == cb && p ? p : reinterpret_cast<const uint8_t*>(handles[i]);
        idx[count] = i, from[count] = at, work[count] = scan_buffer(at).work, total += work[count], count++;
    }
    const int want = std::min<int>({threads + (par_buffers_self() ? 1 : 0), kMaxBatch, count});
    if (count < 2 || want < 2 || total < 2 * min_work) return false;
    // the groups' first command buffers: a group closes once the draws so far reach its share of the run's
    bool first[kMaxRun] = {};
    int groups = 0;
    int64_t so_far = 0;
    for (int k = 0; k < count; k++) {
        if (k == 0 || (groups < want && so_far * want >= total * groups)) first[k] = true, groups++;
        so_far += work[k];
    }
    NvnState& state = *cur_state;
    const auto t_dry0 = std::chrono::steady_clock::now();
    static thread_local std::vector<NvnState> starts;
    static thread_local std::vector<SegmentMore> more;
    starts.clear(), more.clear();
    starts.reserve(kMaxBatch), more.reserve(kMaxRun);   // (the segments point into them)
    std::vector<Segment> seg;
    int64_t seg_work[kMaxBatch] = {}, done_work = 0;
    par_points.clear(), par_conds.clear(), dry_work = 0;
    VkCommandBuffer none = cmd;
    *stop = nullptr;
    int buffers = 0;
    for (int k = 0; k < count; k++) {
        if (first[k]) {
            starts.push_back(state);
            seg.push_back({from[k], nullptr, &starts.back(), ub_updates.size(), par_conds.size()});
        } else {
            more.push_back({from[k], ub_updates.size(), par_conds.size()});
            Segment& g = seg.back();
            if (!g.nmore++) g.more = &more.back();
        }
        rmode = Mode::Dry;
        suspend_at = nullptr;
        suspend_ok = may_stop;
        replay(none, state, from[k]);
        suspend_ok = false;
        rmode = Mode::Serial;
        *last = idx[k];
        seg_work[seg.size() - 1] += work[k], done_work += work[k], buffers++;
        if (suspend_at) {   // (a wait not met: the run ends there, in this command buffer)
            *stop = suspend_at;
            seg.back().end = suspend_at;
            break;
        }
    }
    par_points.clear();   // (the dry pass's points every 64 draws: not this run's)
    st_bs_dry_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t_dry0).count();
    const auto t_seg0 = std::chrono::steady_clock::now();
    int self = -1;
    if (par_buffers_self())
        for (size_t k = 0; k < seg.size(); k++)
            if (self < 0 || seg_work[k] > seg_work[self]) self = (int)k;
    if (seg.size() == 1) record_segment(cmd, seg[0]);
    else run_segments(cmd, seg, threads, 0, self);
    st_bs_seg_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t_seg0).count();
    st_bs_runs++, st_bs_run_buffers += buffers, st_bs_run_work += done_work, st_bs_run_units += (int64_t)seg.size();
    return true;
}

/// The submit's command buffers from handles[cb] on (p: where the first goes on from; null: its start) as a run for the
/// workers. False: not taken, nothing done (the caller replays handles[cb] as before). True: handles[cb..*last] are
/// done, or the run stopped in handles[*last] at the wait *stop (may_stop).
bool replay_buffers(VkCommandBuffer& cmd, const uint64_t* handles, int n, int cb, const uint8_t* p, bool may_stop,
                    int* last, const uint8_t** stop) {
    const int threads = par_buffers();
    if (threads < 2 || !rec_cur || dump_on() || gprof_on() || probe_serial()) return false;
    static const int64_t min_work = getenv("RX_VK_PARALLEL_BUFFERS_MIN") ? std::max(1, atoi(getenv("RX_VK_PARALLEL_BUFFERS_MIN"))) : 8;
    if (par_buffers_group()) return replay_buffer_groups(cmd, handles, n, cb, p, may_stop, last, stop, threads, min_work);
    // the run: up to kMaxBatch command buffers in a row, from one with enough work to the last one with enough
    int idx[kMaxBatch];
    const uint8_t* from[kMaxBatch];
    int count = 0, keep = 0;
    int64_t work[kMaxBatch], total = 0;
    for (int i = cb; i < n && count < kMaxBatch; i++) {
        if (!handles[i]) continue;
        const uint8_t* at = i == cb && p ? p : reinterpret_cast<const uint8_t*>(handles[i]);
        const int64_t w = scan_buffer(at).work;
        if (!count && w < min_work) return false;
        idx[count] = i, from[count] = at, work[count] = w, count++;
        if (w >= min_work) keep = count;
    }
    if (keep < 2) return false;
    count = keep;
    NvnState& state = *cur_state;
    // the dry pass over the run, in order: the state at each command buffer's start, the signals, reports and waits
    const auto t_dry0 = std::chrono::steady_clock::now();
    static thread_local std::vector<NvnState> starts;
    starts.clear();
    starts.reserve(kMaxBatch);   // (the segments point into it)
    std::vector<Segment> seg;
    par_points.clear(), par_conds.clear(), dry_work = 0;
    VkCommandBuffer none = cmd;
    *stop = nullptr;
    for (int k = 0; k < count; k++) {
        starts.push_back(state);
        seg.push_back({from[k], nullptr, &starts.back(), ub_updates.size(), par_conds.size()});
        rmode = Mode::Dry;
        suspend_at = nullptr;
        suspend_ok = may_stop;
        replay(none, state, from[k]);
        suspend_ok = false;
        rmode = Mode::Serial;
        *last = idx[k];
        total += work[k];
        if (suspend_at) {   // (a wait not met: the run ends there, in this command buffer)
            *stop = suspend_at;
            seg.back().end = suspend_at;
            break;
        }
    }
    par_points.clear();   // (the dry pass's points every 64 draws: not this run's)
    st_bs_dry_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t_dry0).count();
    const auto t_seg0 = std::chrono::steady_clock::now();
    int self = -1;
    if (par_buffers_self())
        for (size_t k = 0; k < seg.size(); k++)
            if (self < 0 || work[k] > work[self]) self = (int)k;
    if (seg.size() == 1) record_segment(cmd, seg[0]);
    else run_segments(cmd, seg, threads, 0, self);
    st_bs_seg_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t_seg0).count();
    st_bs_runs++, st_bs_run_buffers += (int64_t)seg.size(), st_bs_run_work += total, st_bs_run_units += (int64_t)seg.size();
    return true;
}

// ---- (RX_VK_LOOKAHEAD) the look-ahead's walk: from the draw that waits to the submission's end, the state alone (Mode::Scan), each
// draw's pipeline asked for (vk_draw.cpp draw_prepare). Once per command buffer, on the replay thread's serial pass only ----
} // namespace (vk_draw.cpp calls it: agvk::, outside the file's anonymous namespace)
void lookahead_at_wait(const NvnState& now) {
    if (rmode != Mode::Serial || !la_handles || !la_next || la_cb < 0 || dump_on() || gprof_on()) return;
    if (la_walked_submit == la_submit && la_walked_cb == la_cb) return;
    la_walked_submit = la_submit, la_walked_cb = la_cb;
    const auto t0 = std::chrono::steady_clock::now();
    static thread_local NvnState walk;
    walk = now;
    const bool ok_was = suspend_ok;
    const uint8_t* const at_was = suspend_at;
    const uint8_t* const next_was = la_next;
    suspend_ok = false;
    rmode = Mode::Scan;
    lookahead_begin();
    VkCommandBuffer none = VK_NULL_HANDLE;
    int buffers = 1;
    replay(none, walk, next_was);
    for (int k = la_cb + 1; k < la_n; k++)
        if (la_handles[k]) replay(none, walk, reinterpret_cast<const uint8_t*>(la_handles[k])), buffers++;
    rmode = Mode::Serial;
    suspend_ok = ok_was, suspend_at = at_was, la_next = next_was;
    lookahead_end(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count(), buffers);
}
namespace {

// ---- the rx_* functions ----

// ---- a benchmark (RX_VK_BENCH=<present>[,<times>], default 50 times): the frame before that present replayed again and
// again, the game held (its next present waits) and the recordings kept (the replayed value the host frees them by
// is held at the frame's start); the replay's CPU time each time, logged. The same frame every time: what a change to
// the replay costs or saves, without the title scenes' differences. ----
std::vector<std::vector<uint64_t>> frame_submits;   // (this frame's submits' handles)
uint64_t frame_first_value = 0;
std::atomic<uint64_t> replayed_hold{0};             // (0: none)

void bench_replay(const std::vector<uint64_t>& handles) {
    const uint64_t value = pushed.load();   // (reached already: no slot waits on it)
    rec_value_now = value;
    ub_first_of_recording = ub_updates.size();
    Recording& first = begin_recording(value);
    memory_begin_submission();
    full_barrier(first.cmd);
    rec_cur = &first, rec_cur_value = value, rec_parts = 0, part_work = 0;
    VkCommandBuffer cmd = first.cmd;
    for (uint64_t h : handles)
        if (h) replay(cmd, *cur_state, reinterpret_cast<const uint8_t*>(h));
    Recording& r = *rec_cur;
    rec_cur = nullptr;
    end_pass(r.cmd);
    flush_ub_updates(r.cmd);
    memory_end_submission(r.cmd);
    full_barrier(r.cmd);
    submit_recording(r, false, 0, SUBMIT_WHY_OTHER);   // (RX_VK_BENCH: one frame replayed, not the game's submit)
}

void bench_frame(int64_t presents) {
    static int64_t at = -2;
    static int times = 50;
    if (at == -2) {
        at = -1;
        if (const char* e = getenv("RX_VK_BENCH")) {
            at = atoll(e);
            if (const char* c = strchr(e, ',')) times = std::max(1, atoi(c + 1));
        }
    }
    if (at < 0 || presents + 1 != at || frame_submits.empty()) return;
    replayed_hold = std::max<uint64_t>(1, frame_first_value - 1);
    int64_t draws0 = 0, sk = 0, di = 0, pl = 0;
    draw_stats(&draws0, &sk, &di, &pl);
    std::vector<double> ms;
    int64_t prof0[PROF_COUNT];
    for (int i = 0; i < PROF_COUNT; i++) prof0[i] = prof_phase_ns(i);
    const size_t ub_before = ub_updates.size();
    queue_flush();
    for (int i = 0; i < times; i++) {
        vkDeviceWaitIdle(dev.device);
        ub_updates.resize(ub_before);   // (the last time's uniform updates are written: as if pruned)
        const auto t0 = std::chrono::steady_clock::now();
        for (const auto& h : frame_submits) bench_replay(h);
        ms.push_back(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
    }
    vkDeviceWaitIdle(dev.device);
    int64_t draws1 = 0;
    draw_stats(&draws1, &sk, &di, &pl);
    replayed_hold = 0;
    std::vector<double> sorted = ms;
    std::sort(sorted.begin(), sorted.end());
    double sum = 0;
    for (double v : ms) sum += v;
    logf("vk: bench: the frame before present %lld (%zu submits, %lld draws) replayed %d times: median %.2f ms, min %.2f, "
         "mean %.2f, max %.2f", (long long)at, frame_submits.size(), (long long)((draws1 - draws0) / times), times,
         sorted[sorted.size() / 2], sorted.front(), sum / times, sorted.back());
    const char* const* names = prof_names;
    char line[600];
    int n = snprintf(line, sizeof line, "vk: bench: a replay's time (ms):");
    for (int i = 2; i < PROF_COUNT; i++)
        n += snprintf(line + n, sizeof line - n, " %s %.2f%s", names[i], (prof_phase_ns(i) - prof0[i]) / (double)times / 1e6,
                      i + 1 < PROF_COUNT ? "," : "");
    logf("%s", line);
}

/// A slow submit (over 15 ms): what took its time, logged (60 of them)
struct SlowWatch {
    std::chrono::steady_clock::time_point t0 = std::chrono::steady_clock::now();
    int64_t prof0[PROF_COUNT];
    const char* what;
    explicit SlowWatch(const char* w) : what(w) {
        for (int i = 0; i < PROF_COUNT; i++) prof0[i] = prof_phase_ns(i);
    }
    ~SlowWatch() {
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        static int logged;
        if (ms < 15.0 || logged >= 80 || presents_now < 600) return;   // (after the first load)
        logged++;
        const char* const* names = prof_names;
        char line[600];
        int k = snprintf(line, sizeof line, "vk: slow %s: %.1f ms:", what, ms);
        for (int i = 2; i < PROF_COUNT; i++) {
            const double d = (prof_phase_ns(i) - prof0[i]) / 1e6;
            if (d >= 1.0) k += snprintf(line + k, sizeof line - k, " %s %.1f", names[i], d);
        }
        logf("%s", line);
    }
};

/// The memory work before a submission's recording: the pools mapped, its capture taken, the other writes collected
/// (replay_mu held). In the order of the submits: one behind its queue's stopped one (submit_job) has it done as it comes.
void submit_memory_work(uint64_t value) {
    PROF(PROF_MEMSYNC);
    const auto m0 = std::chrono::steady_clock::now();
    memory_sync();
    // (the capture takes only the mirrored pools' pages, the collection the rest: skipping it whenever a capture was
    // taken, which with the replay thread is at every submit, left every other CPU write uncollected. Textures never
    // saw them: MK World's font cache kept its first glyphs (the menus lost letters), CPU-streamed terrain went stale)
    const auto m1 = std::chrono::steady_clock::now();
    memory_take_capture(value, completed());
    const auto m2 = std::chrono::steady_clock::now();
    memory_collect_written();
    const auto m3 = std::chrono::steady_clock::now();
    {   // (every 600 submits: what the memory work before a submit's recording cost)
        static double a, b, c;
        static int64_t k;
        a += std::chrono::duration<double, std::milli>(m1 - m0).count();
        b += std::chrono::duration<double, std::milli>(m2 - m1).count();
        c += std::chrono::duration<double, std::milli>(m3 - m2).count();
        if (++k % 600 == 0) {
            logf("vk: a submit's memory work (ms): maps %.2f, capture taken %.2f, writes collected %.2f", a / 600, b / 600, c / 600);
            a = b = c = 0;
        }
    }
}

// ---- the game's queues ordered by their events (RX_VK_EVENT_WAITS=0: every submit in the order it came, as before) ----
// MK World's two worker queues pass stages back and forth with events: a command buffer waits (nvnCommandBufferWaitEvent)
// for the other queue's to reach a stage, several times a frame, and the two are submitted one after the other.
// Replayed one after the other on the one Vulkan queue, the first went past waits for work the second had not done
// yet: what that work writes was read before it was written (55% of the waits). Now a submission is replayed as it
// comes as far as its waits allow, and what it recorded goes to the GPU; at a wait not met it stops, and its queue's
// later submits wait behind it (their memory work done in turn). Once another queue's work has signalled the event
// it goes on from there, as on the console, where it would have waited on the GPU. A present, a released texture or
// program, a wait from another thread for the replay, or RX_VK_HOLD_MS (default 3) with one stopped, and the stopped
// ones go on as their waits allow, the oldest past its wait whenever all of them wait. The timeline is signalled as
// far as no older submission is unfinished. (Holding a whole submission until the other queue's came, as this did
// first, had the registrations made meanwhile reach its draws before it: the menus' scenes in rectangles of fog.)
struct LaterSubmit {
    std::vector<uint64_t> handles;
    uint64_t value = 0;
};
struct QueueRun {   // (a queue stopped at a wait)
    bool waiting = false;
    std::vector<uint64_t> handles;   // (the submission it stopped in)
    int cb = 0;                      // (its command buffer, and the wait there)
    const uint8_t* p = nullptr;
    uint64_t value = 0;
    std::deque<LaterSubmit> later;   // (its queue's submits since)
    bool blocked() const { return waiting || !later.empty(); }
    uint64_t oldest() const { return waiting ? value : later.front().value; }
};
std::unordered_map<uint64_t, QueueRun> qruns;
// (afterglow) RX_VK_REPLAY_MU_FAIR=1: a game thread that wants replay_mu (an invalidate's texel flush) gets it between two
// jobs of the replay thread. The mutex is not fair: the replay thread took it again for job after job and the game's
// render thread stood ~10 ms a frame behind a whole frame's submits (Duskbloods, one invalidate a frame).
std::atomic<int> replay_mu_waiters{0};
bool replay_mu_fair() {
    static const bool on = getenv("RX_VK_REPLAY_MU_FAIR") && atoi(getenv("RX_VK_REPLAY_MU_FAIR")) != 0;
    return on;
}
std::atomic<int> blocked_n{0}, drain_waiters{0};    // (queues stopped, for the other threads; those in wait_queue_empty)
std::chrono::steady_clock::time_point blocked_since;
uint64_t done_max = 0, signaled = 0;                // (the newest value recorded whole; the timeline's last signal)
int64_t st_stops, st_resumed, st_forced_waits, st_forced[4], st_resume_captures;   // (made to go by: presents, releases, waits, time)
double st_stopped_max_ms;
bool event_waits_on() {
    static const bool v = !getenv("RX_VK_EVENT_WAITS") || atoi(getenv("RX_VK_EVENT_WAITS")) != 0;
    return v;
}
int hold_ms() {
    // (50: with the replay caught up, the worker queue's submission came up to 16 ms before the one that lets it on;
    // at 3 ms it went past its waits ~80 times a race. The game never waits for it before that submit)
    static const int v = getenv("RX_VK_HOLD_MS") ? std::max(0, atoi(getenv("RX_VK_HOLD_MS"))) : 50;
    return v;
}
const uint8_t* op_next(const uint8_t* p) {
    nvn_op_hdr h;
    std::memcpy(&h, p, sizeof h);
    return p + h.size;
}
nvn_p_wait_event wait_at(const uint8_t* p) {   // (p: a wait op)
    nvn_op_hdr h;
    std::memcpy(&h, p, sizeof h);
    return payload<nvn_p_wait_event>(p + 8, h.size - 8);
}
bool wait_met_at(const uint8_t* p) {
    const nvn_p_wait_event w = wait_at(p);
    ev_cpu_apply();
    return event_wait_met(event_value_in(ev_values, w.gpu), w.mode, w.value);
}
uint64_t oldest_unfinished() {
    uint64_t m = UINT64_MAX;
    for (const auto& [queue, q] : qruns)
        if (q.blocked()) m = std::min(m, q.oldest());
    return m;
}
// ---- (from PR 430, YunaraDebugs) Releases while queues are stopped: kept until the stopped work has gone on, instead of making it
// go at once (drain 1). Made to go early, a queue's work ran before the work it waits for, and about every 13th frame in Kokiri a
// pass read what was not there yet: the ground fog thinner for that frame, the light dimmed. The stopped work runs as before, at
// its wait, a present or hold_ms; the release follows it. RX_VK_RELEASE_DRAIN=1: as before ----
void do_texture_released(const nvn_tex* t);
void do_program_released(const nvn_prog* p);
std::mutex held_mu;   // (its own: sync_order_mu is held while whole submissions replay, and every release waited for them)
std::vector<nvn_tex> held_tex_releases;    // (held_mu)
std::vector<nvn_prog> held_prog_releases;  // (held_mu)
std::atomic<int64_t> st_held_releases{0};
bool hold_releases() {
    static const bool v = !getenv("RX_VK_RELEASE_DRAIN") || atoi(getenv("RX_VK_RELEASE_DRAIN")) == 0;
    return v;
}
void update_blocked() {
    int n = 0;
    for (const auto& [queue, q] : qruns) n += q.blocked();
    if (n && !blocked_n.load()) blocked_since = std::chrono::steady_clock::now();
    blocked_n = n;
    if (!n) {   // (the stopped work has gone on: its releases now)
        std::vector<nvn_tex> ts;
        std::vector<nvn_prog> ps;
        {
            std::lock_guard hl(held_mu);
            ts.swap(held_tex_releases);
            ps.swap(held_prog_releases);
        }
        for (const nvn_tex& t : ts) do_texture_released(&t);
        for (const nvn_prog& p : ps) do_program_released(&p);
    }
}
void log_order_stats() {
    logf("vk: queues ordered by their events: %lld submissions stopped at a wait, %lld went on once it was reached, %lld "
         "waits gone past; made to go by presents %lld, releases %lld, waits for the replay %lld, %d ms %lld (stopped "
         "%.2f ms at most); waits met %lld, not met %lld; captures at a CPU event's wait %lld", (long long)st_stops, (long long)st_resumed,
         (long long)st_forced_waits, (long long)st_forced[0], (long long)st_forced[1], (long long)st_forced[2], hold_ms(),
         (long long)st_forced[3], st_stopped_max_ms, (long long)st_waits_met, (long long)st_waits_unmet,
         (long long)st_resume_captures);
}

// ---- a burst: the pieces replayed one after the other with no memory work between them (a submit's job: its own
// piece and those of the stopped queues it lets on, then theirs again: MK World's two queues pass five or six stages
// back and forth a frame) go into one recording. Each piece had its own, and its memory sync, write-backs and submit:
// ~8 a frame. The burst's recording is tagged with the newest value among them (what is used in it is kept until
// that one is done; the timeline is signalled at its end as far as allowed, as for any). ----
bool burst_open = false;
uint64_t burst_value = 0;
void burst_begin(uint64_t value) {
    burst_open = event_waits_on() && !dump_on();
    burst_value = value;
    for (const auto& [queue, q] : qruns) {
        if (q.waiting) burst_value = std::max(burst_value, q.value);
        if (!q.later.empty()) burst_value = std::max(burst_value, q.later.back().value);
    }
}
void finish_recording(uint64_t value, UnitsExclusive* ex = nullptr);
void burst_end() {
    if (!burst_open) return;
    burst_open = false;
    unit_no_replay();
    std::lock_guard lk(replay_mu);
    UnitsExclusive units_ex;
    if (rec_cur) finish_recording(burst_value, &units_ex);
}

/// The recording being made: ended and submitted, the timeline signalled as far as no older submission is unfinished
void finish_recording(uint64_t value, UnitsExclusive* ex) {
    (void)value;
    Recording& r = *rec_cur;
    rec_cur = nullptr;
    end_pass(r.cmd);
    flush_ub_updates(r.cmd);
    memory_end_submission(r.cmd);
    full_barrier(r.cmd, "barrier (recording end)");
    // (RX_VK_READ_TEXELS_ASYNC: the small textures the GPU wrote here, into the ring, in this submission: a CPU read of one
    // a few frames later is a memcpy, where flush_texture submitted and waited)
    texture_async_readback_end(r.cmd, r.value);
    const uint64_t oldest = oldest_unfinished();
    const uint64_t at = oldest == UINT64_MAX ? done_max : std::min(done_max, oldest - 1);
    const bool signal = at > signaled;
    if (signal) signaled = at;
    submit_recording(r, signal, at, SUBMIT_WHY_RECORDING, ex);
}

/// A submission's command buffers from command buffer cb (op p; null: its start) on, into recordings of its own,
/// submitted: true when it finished; false when it stopped at a wait not met (may_stop), its place kept in qruns.
/// memory_work: its memory work first (else done as it came)
bool run_submit(const uint64_t* handles, int n, uint64_t value, uint64_t queue, bool memory_work, int cb = 0,
                const uint8_t* p = nullptr, bool may_stop = false) {
    unit_no_replay();
    std::lock_guard lk(replay_mu);
    UnitsExclusive units_ex;
    unit_holder.store(UH_SUBMIT, std::memory_order_relaxed);
    SlowWatch slow("submit");
    PROF(PROF_SUBMIT);
    if (memory_work) {
        if (frame_submits.empty()) frame_first_value = value;
        frame_submits.emplace_back(handles, handles + std::max(n, 0));
        if (buffer_stats_on() || par_buffers() >= 2) buffer_stats_submit(handles, n);
        submit_memory_work(value);
    }
    if (burst_open && rec_cur) {   // (the burst's recording goes on: what the piece before did, done first)
        end_pass(rec_cur->cmd);
        full_barrier(rec_cur->cmd, "barrier (a burst's next submit start)");
        use_queue_state(queue);
    } else {
        const uint64_t tag = burst_open ? std::max(burst_value, value) : value;
        use_queue_state(queue);
        ub_prune(completed());
        rec_value_now = tag;
        ub_first_of_recording = ub_updates.size();
        Recording& first = begin_recording(tag);
        memory_begin_submission();
        full_barrier(first.cmd, "barrier (recording start)");
        rec_cur = &first, rec_cur_value = tag, rec_parts = 0, part_work = 0;
    }
    texture_drain_image_inits();
    VkCommandBuffer cmd = rec_cur->cmd;
    gprof_queue(queue);   // (a timed run's split by the game's queue)
    const uint8_t* stop = nullptr;
    la_handles = handles, la_n = n, la_submit++;
    for (; cb < n; cb++, p = nullptr) {
        if (!handles[cb]) continue;
        la_cb = cb;
        if (!p && unit_waiters.load(std::memory_order_acquire) > 0) {   // (as between two pieces of a burst: no pass open, a barrier on both sides)
            end_pass(cmd);
            full_barrier(cmd, "barrier (units let in)");
            units_ex.let_in();
            texture_drain_image_inits();
            full_barrier(cmd, "barrier (units let in)");
        }
        if (int last = cb; !p && replay_units(cmd, handles, n, cb, may_stop, &last)) {
            cb = last;
            continue;
        }
        if (int last = cb; replay_buffers(cmd, handles, n, cb, p, may_stop, &last, &stop)) {
            cmd = rec_cur->cmd;
            cb = last;
            if (stop) break;
            continue;
        }
        stop = replay_handle(cmd, p ? p : reinterpret_cast<const uint8_t*>(handles[cb]), may_stop);
        if (stop) break;
    }
    la_handles = nullptr, la_cb = -1, la_next = nullptr;
    if (lookahead_on()) lookahead_drop();
    if (stop) {
        QueueRun& q = qruns[queue];
        q.waiting = true;
        q.handles.assign(handles, handles + n);
        q.cb = cb, q.p = stop, q.value = value;
        if (st_stops++ < 12) {
            const nvn_p_wait_event w = wait_at(stop);
            logf("vk: submission %llu (queue %#llx) stopped at command buffer %d's wait for event %#llx %s %u (has %u)",
                 (unsigned long long)value, (unsigned long long)queue, cb, (unsigned long long)w.gpu,
                 w.mode == 0 ? "==" : ">=", w.value, event_value_in(ev_values, w.gpu));
        }
        if (st_stops % 6000 == 0) log_order_stats();
    } else {
        done_max = std::max(done_max, value);
        rec_open_values.push_back(value);
    }
    if (!burst_open) finish_recording(value, &units_ex);   // (a burst's: at its end)
    if (stop) return false;
    if (pushed.load() < value) pushed = value;
    st_submits++;
    if (!burst_open && dump_pending()) wait_value(value), dump_write();
    return true;
}
void do_submit(const uint64_t* handles, int n) {   // (RX_VK_ASYNC=0: on the submitting thread, in its order)
    run_submit(handles, n, ++q_values, 0, true);
}

/// A stopped queue on (forced: past the wait it stopped at), then its later submits, as far as their waits allow
void resume_queue(uint64_t queue, bool forced) {
    QueueRun& q = qruns[queue];
    for (;;) {
        if (q.waiting) {
            // (afterglow) a wait for an event the CPU signals, met: the game wrote what this work reads after it submitted it,
            // up to the signal (OoT's presentation queue waits for its frame's data this way, 1 frame in 12 here). The
            // console's GPU reads memory after its wait; the capture taken at the submit had the frame before's: the fog and
            // exposure of the frame before, for a frame. A capture now, for what follows the wait. RX_VK_RESUME_CAPTURE=0: none
            static const bool resume_capture = !getenv("RX_VK_RESUME_CAPTURE") || atoi(getenv("RX_VK_RESUME_CAPTURE")) != 0;
            bool cpu_event = false;
            if (resume_capture && !forced) {
                std::lock_guard ek(ev_cpu_mu);
                cpu_event = cpu_events.count(wait_at(q.p).gpu) != 0;
            }
            if (cpu_event) {
                unit_no_replay();
                std::lock_guard lk(replay_mu);
                UnitsExclusive units_ex;
                if (rec_cur) finish_recording(burst_open ? burst_value : q.value);   // (its mirrors synced again after)
                memory_capture_now(q.value, completed());
                st_resume_captures++;
            }
            q.waiting = false;
            std::vector<uint64_t> handles = std::move(q.handles);
            q.handles.clear();
            const uint8_t* from = forced ? op_next(q.p) : q.p;
            (forced ? st_forced_waits : st_resumed)++;
            if (!run_submit(handles.data(), (int)handles.size(), q.value, queue, false, q.cb, from, true)) return;
            continue;
        }
        if (q.later.empty()) return;
        LaterSubmit s = std::move(q.later.front());
        q.later.pop_front();
        if (!run_submit(s.handles.data(), (int)s.handles.size(), s.value, queue, false, 0, nullptr, true)) return;
    }
}
/// The stopped queues whose events are reached go on, until none can
void schedule() {
    for (bool moved = true; moved;) {
        moved = false;
        for (auto& [queue, q] : qruns)
            if (q.waiting && wait_met_at(q.p)) {
                resume_queue(queue, false);
                moved = true;
            }
    }
}
/// Every stopped queue on now (why: an index of st_forced): in turn as their waits allow; when all of them wait, the
/// oldest past its wait
void drain(int why) {
    if (oldest_unfinished() == UINT64_MAX) return;
    st_forced[why]++;
    st_stopped_max_ms = std::max(st_stopped_max_ms,
                                 std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - blocked_since).count());
    burst_begin(0);
    for (;;) {
        schedule();
        uint64_t best = UINT64_MAX, bq = 0;
        for (const auto& [queue, q] : qruns)
            if (q.blocked() && q.oldest() < best) best = q.oldest(), bq = queue;
        if (best == UINT64_MAX) break;
        resume_queue(bq, qruns[bq].waiting);
    }
    burst_end();
    update_blocked();
}

// ---- (afterglow) the same on the submitting thread, the default. do_submit replayed each queue's submission as it came and went
// past every wait: 2 of 3 were not met. A lit pass waiting for another queue's work that had not been submitted yet read what
// that work makes before it was made, and for a frame lit surfaces came out black (a race with the game's threads: 3-9% of
// frames with frame generation off, less the less they overlapped). The stopped work goes on from whichever thread's submit or
// signal lets it, or a present, a wait for it, or hold_ms (sync_watch: nothing else may come while the game polls).
// RX_VK_SYNC_WAITS=0: as before ----
bool async_on();
/// RX_VK_PER_QUEUE_FENCES=0: a fence waits for every queue's work up to it, stopped work forced on, as before
bool per_queue_fences_off() {
    static const bool v = getenv("RX_VK_PER_QUEUE_FENCES") && atoi(getenv("RX_VK_PER_QUEUE_FENCES")) == 0;
    return v;
}
std::mutex sync_order_mu;   // (before replay_mu, always; all of the order's state: qruns, burst_*)
bool sync_waits_on() {
    static const bool v = !getenv("RX_VK_SYNC_WAITS") || atoi(getenv("RX_VK_SYNC_WAITS")) != 0;
    return v && event_waits_on() && !async_on() && !dump_on();
}
void sync_drain(int why) {
    if (!blocked_n.load()) return;
    std::lock_guard lk(sync_order_mu);
    drain(why);
    update_blocked();
}
/// (afterglow) The stopped queues whose waits are met go on; none is forced past its wait
void sync_settle() {
    if (!blocked_n.load()) return;
    std::lock_guard lk(sync_order_mu);
    burst_begin(0);
    schedule();
    burst_end();
    update_blocked();
}
void sync_watch() {
    SetThreadDescription(GetCurrentThread(), L"agvk order");
    for (;;) {
        Sleep(1);
        if (!blocked_n.load()) continue;
        std::unique_lock lk(sync_order_mu, std::try_to_lock);
        if (!lk) continue;
        burst_begin(0);   // (a signal from the CPU the thread that made it could not act on)
        schedule();
        burst_end();
        update_blocked();
        const double held = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - blocked_since).count();
        if (blocked_n.load() && held > hold_ms()) {
            drain(3);
            update_blocked();
        }
    }
}

/// A submit on the replay thread: replayed as far as its waits allow, or (its queue stopped) after its queue's
void submit_job(std::vector<uint64_t>& handles, uint64_t value, uint64_t queue) {
    const bool may_stop = event_waits_on() && !dump_on();
    if (!may_stop) drain(2);
    auto it = qruns.find(queue);
    if (it != qruns.end() && it->second.blocked()) {   // (its memory work now, in the order of the submits)
        unit_no_replay();
        std::lock_guard lk(replay_mu);
        UnitsExclusive units_ex;
        if (frame_submits.empty()) frame_first_value = value;
        frame_submits.emplace_back(handles);
        submit_memory_work(value);
        it->second.later.push_back({std::move(handles), value});
        return;
    }
    if (may_stop) burst_begin(value);   // (its piece and what it lets on: one recording)
    run_submit(handles.data(), (int)handles.size(), value, queue, true, 0, nullptr, may_stop);
    schedule();   // (what it signalled may let the stopped ones on)
    burst_end();
}
uint64_t get_replayed() {
    if (replayed_atomic() && !batch_on()) {   // (no submit is ever held then; the host only frees recordings by it: a value behind frees later)
        const uint64_t hold = replayed_hold.load(), seen = completed_seen.load(std::memory_order_acquire);
        return hold ? std::min(hold, seen) : seen;
    }
    queue_flush_poll();
    const uint64_t hold = replayed_hold.load();
    return hold ? std::min(hold, completed()) : completed();
}
/// The host's, which frees recordings by it: below what was submitted when the oldest unit still to translate was handed over
uint64_t get_replayed_kept() {
    const uint64_t v = get_replayed(), floor = hand_floor.load();
    return floor ? std::min(v, floor - 1) : v;
}
/// (afterglow) RX_VK_POLL_COUNTER (2 by default, 0: off): a wait with no timeout reads the timeline's counter. vkWaitSemaphores with timeout 0
/// enters the kernel on NVIDIA; the game polls every retired chunk so, holding the mutex its recording threads allocate under
int poll_counter_on() {
    static const int on = getenv("RX_VK_POLL_COUNTER") ? atoi(getenv("RX_VK_POLL_COUNTER")) : 2;
    return on;
}
/// (RX_VK_POLL_COUNTER) whether sem's counter has reached f; a failed read is "not yet", and a lost device is reported, as by the wait
bool poll_reached(VkSemaphore sem, uint64_t f) {
    uint64_t v = 0;
    const VkResult res = vkGetSemaphoreCounterValue(dev.device, sem, &v);
    if (res == VK_ERROR_DEVICE_LOST) checkpoints_report();
    return res == VK_SUCCESS && v >= f;
}
/// (afterglow) Waits for the recording submission value f (or the recording of value f) was finished in, on the recordings'
/// timeline: true when that recording is known (the result in *ok), false when it is not (f not finished yet)
bool wait_recorded(uint64_t f, uint64_t timeout_ns, int* ok) {
    if (!rec_timeline || per_queue_fences_off()) return false;
    uint64_t seq = 0;
    {
        std::lock_guard mk(rec_map_mu);
        auto it = value_rec.find(f);
        if (it == value_rec.end()) return false;
        seq = it->second;
    }
    if (!timeout_ns && poll_counter_on()) {
        *ok = poll_reached(rec_timeline, seq);
        return true;
    }
    VkSemaphoreWaitInfo wi{VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO};
    wi.semaphoreCount = 1;
    wi.pSemaphores = &rec_timeline;
    wi.pValues = &seq;
    *ok = vkWaitSemaphores(dev.device, &wi, timeout_ns) == VK_SUCCESS;
    return true;
}
uint64_t fence();
/// (afterglow) A fence of one queue (nvnQueueFenceSync): the value of that queue's last submission
uint64_t fence_q(uint64_t queue) {
    if (async_on() || !sync_waits_on() || per_queue_fences_off() || !queue) return fence();
    std::lock_guard lk(sync_order_mu);
    auto it = q_last.find(queue);
    return it != q_last.end() ? it->second : fence();
}
int wait(uint64_t f, uint64_t timeout_ns) {
    if (replayed_atomic() && completed_seen.load(std::memory_order_acquire) >= f) return 1;   // (seen done before: no call into the driver)
    if (completed() >= f) return 1;
    // (RX_VK_POLL_COUNTER=2: a poll does not queue for present_mu behind a queue submit either; no submit is held with batching off)
    if (timeout_ns || poll_counter_on() < 2 || batch_on()) queue_flush_for(FR_WAIT);
    // (afterglow) a fence of one queue whose work up to it is recorded whole (none of it stopped): that work, not the other
    // queues' stopped work the timeline above waits for (which a wait for it forced past its waits after RX_VK_WAIT_HOLD_US)
    if (!async_on() && sync_waits_on() && !per_queue_fences_off()) {
        bool mine = false;
        {
            std::lock_guard lk(sync_order_mu);
            auto it = value_queue.find(f);
            if (it != value_queue.end()) {
                auto q = qruns.find(it->second);
                mine = q == qruns.end() || !q->second.blocked() || q->second.oldest() > f;
            }
        }
        int ok = 0;
        if (mine && wait_recorded(f, timeout_ns, &ok)) return ok;
    }
    // (a wait that needs stopped work: another queue's submit usually lets that on in a moment. Forced at once, as the main thread
    // waits ~15 times a second, 69000 waits went past in five minutes, and each one that mattered was a black frame.
    // RX_VK_WAIT_HOLD_US: how long the waiter gives it. A wait for older work than the stopped ones needs nothing of them)
    if (timeout_ns && !async_on() && blocked_n.load()) {
        static const int64_t hold_ns = (getenv("RX_VK_WAIT_HOLD_US") ? atoll(getenv("RX_VK_WAIT_HOLD_US")) : 3000) * 1000;
        const auto t0 = std::chrono::steady_clock::now();
        for (;;) {
            queue_flush_for(FR_WAIT);
            if (completed() >= f) return 1;
            bool needs;
            {
                std::lock_guard lk(sync_order_mu);
                needs = oldest_unfinished() <= f;
            }
            if (!needs) break;
            const int64_t waited = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count();
            if ((uint64_t)waited >= timeout_ns) break;   // (sync_watch's, past hold_ms)
            if (waited >= hold_ns) {
                sync_drain(2);
                break;
            }
            std::this_thread::yield();
        }
    }
    if (!timeout_ns && poll_counter_on()) return poll_reached(timeline, f);   // (held submits were sent above)
    VkSemaphoreWaitInfo wi{VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO};
    wi.semaphoreCount = 1;
    wi.pSemaphores = &timeline;
    wi.pValues = &f;
    queue_flush_for(FR_WAIT);
    const VkResult res = vkWaitSemaphores(dev.device, &wi, timeout_ns);
    static int logged;
    if (res != VK_SUCCESS && timeout_ns > 1000000000ull && logged++ < 8)
        logf("vk: wait for fence %llu (done %llu, pushed %llu): %d", (unsigned long long)f,
             (unsigned long long)completed(), (unsigned long long)pushed.load(), (int)res);
    if (res == VK_ERROR_DEVICE_LOST) checkpoints_report();
    return res == VK_SUCCESS;
}
void wait_queue_empty();
bool replay_behind();
void finish() {
    wait_queue_empty();
    wait_value(pushed.load());
}
void wait_writebacks_reading(const void*, uint64_t) {}   // (nothing to write back: the GPU writes guest memory)
/// (host: the CPU is about to read [gpu, gpu + size), nvnMemoryPoolInvalidateMappedRange / nvnBufferInvalidateMappedRange)
/// RX_VK_LOG_INVALIDATE=1: the ranges, 400 lines, and the textures the GPU wrote there (their texels are not in memory)
// ---- live textures' storage, by 4 KB page (as the host made and finalized them, ahead of the replay) ----
// For invalidate: the CPU reads a range back; texels the GPU wrote into a texture there are not in memory until a
// write-back, and a texture the replay has not listed yet (it runs behind) needs it to catch up first. Ranges no live
// texture's storage touches hold buffers only, which the submissions write back themselves: no catch-up for them.
// (Counts per page: storage shared by several textures; two levels, chunks of 1M pages made when first touched.)
constexpr uint64_t kTexPageChunk = 1u << 20;
std::unique_ptr<std::atomic<uint16_t>[]> tex_pages[(1ull << 39 >> 12) / kTexPageChunk];
std::mutex tex_pages_mu;
void tex_pages_add(const nvn_tex* t, int d) {
    if (!t || !t->gpu || t->gpu >= (1ull << 39) || !t->L.size) return;   // (the guest window: virtual pools are not read)
    const uint64_t p0 = t->gpu >> 12, p1 = std::min((t->gpu + t->L.size - 1) >> 12, uint64_t((1ull << 39 >> 12) - 1));
    for (uint64_t p = p0; p <= p1; p++) {
        auto& c = tex_pages[p / kTexPageChunk];
        if (!c) {
            std::lock_guard lk(tex_pages_mu);
            if (!c) {
                auto n = std::make_unique<std::atomic<uint16_t>[]>(kTexPageChunk);
                for (uint64_t i = 0; i < kTexPageChunk; i++) n[i].store(0, std::memory_order_relaxed);
                c = std::move(n);
            }
        }
        std::atomic<uint16_t>& v = c[p % kTexPageChunk];
        if (d > 0) v.fetch_add(1, std::memory_order_relaxed);
        else if (v.load(std::memory_order_relaxed)) v.fetch_sub(1, std::memory_order_relaxed);
    }
}
bool tex_pages_any(uint64_t gpu, uint64_t size) {
    if (gpu >= (1ull << 39)) return true;   // (not tracked: as before)
    const uint64_t p0 = gpu >> 12, p1 = std::min((gpu + size - 1) >> 12, uint64_t((1ull << 39 >> 12) - 1));
    for (uint64_t p = p0; p <= p1; p++) {
        const auto& c = tex_pages[p / kTexPageChunk];
        if (!c) { p = (p / kTexPageChunk + 1) * kTexPageChunk - 1; continue; }
        if (c[p % kTexPageChunk].load(std::memory_order_relaxed)) return true;
    }
    return false;
}
void texture_created_of(const nvn_tex* t) { tex_pages_add(t, +1); }
uint64_t fence();
void invalidate_impl(uint64_t gpu, uint64_t size, bool own_small) {
    static const bool log_inv = getenv("RX_VK_LOG_INVALIDATE") != nullptr;
    static std::atomic<int> logged{0};
    if (log_inv && logged++ < 400) {
        std::string hits;
        {
            unit_no_replay();
            std::lock_guard lk(replay_mu);
            UnitsExclusive units_ex;
            texture_describe_written(gpu, size, hits);
        }
        logf("vk: invalidate %#llx +%#llx:%s", (unsigned long long)gpu, (unsigned long long)size,
             hits.empty() ? " no texture the GPU wrote" : hits.c_str());
    }
    {   // (EvilBoyce, diagnostics) RX_VK_LOG_READBACK=<present>: from that present on, 300 invalidates with the fence handed
        // out, the GPU's completed value, whether the replay is behind, and the first words the CPU is about to read
        static const int64_t from = getenv("RX_VK_LOG_READBACK") ? atoll(getenv("RX_VK_LOG_READBACK")) : -1;
        static std::atomic<int> n{0};
        if (from >= 0 && presents_now >= from && n++ < 300) {
            uint32_t w[8]{};
            host->gpu_read(gpu, w, sizeof w);
            logf("vk: readback %lld %#llx +%#llx: fence %llu done %llu behind %d | %08x %08x %08x %08x %08x %08x %08x %08x",
                 (long long)presents_now, (unsigned long long)gpu, (unsigned long long)size, (unsigned long long)fence(),
                 (unsigned long long)completed(), (int)replay_behind(), w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7]);
        }
    }
    // (EvilBoyce) GPU results in buffers: the CPU reads them once the submission that writes them back is done. The game
    // reads them when its own pacing says the GPU has finished that frame, which on the console's coherent memory means the
    // values are there; here they reach guest memory only with the write-back at the end of the submission that the replay
    // may not have recorded or the GPU not finished yet. OoT reads its exposure meter (a sum the GPU adds to each frame and
    // the CPU reads and sets to 0) this way: it read 0 one frame, then the old sum came back over the CPU's 0 and the next
    // frame added to it (2x): the exposure stepped 0.2 EV up and down several times a second (the white flashes).
    // RX_VK_NO_READBACK_WAIT=1: as before
    if (size) {
        static const bool off = getenv("RX_VK_NO_READBACK_WAIT") != nullptr;
        bool ever = false;
        if (!off && (memory_writeback_value(host->gpu_guest(gpu), size, &ever), ever)) {
            memory_note_readback(host->gpu_guest(gpu), size);   // (PR 430: the CPU may write it back: memory_rb_refresh)
            static std::atomic<int64_t> calls{0}, waited{0}, ns{0};
            const auto w0 = std::chrono::steady_clock::now();
            bool w = false;
            const uint64_t f0 = fence(), c0 = completed();
            const bool behind0 = replay_behind();
            static const bool no_catchup = getenv("RX_VK_READBACK_NO_CATCHUP") != nullptr;   // (A/B: recorded work only)
            // (afterglow) not on the submitting thread's replay (the default): there what is handed over is recorded at once, and
            // the work not recorded yet is stopped at an event wait. Catching up forced it past that wait, ahead of the work it
            // waits for (OoT's presentation work before the scene's: the fog of the frame before, for a frame, at 1 in 20 of the
            // exposure readbacks). The write-back is waited for on the recordings' timeline instead, which a stopped queue
            // does not hold back
            const bool unforced = !async_on() && sync_waits_on() && !per_queue_fences_off();
            if (behind0 && !no_catchup && !unforced) wait_queue_empty(), w = true;   // (work handed over may write it back too)
            const auto w1 = std::chrono::steady_clock::now();
            const uint64_t v = memory_writeback_value(host->gpu_guest(gpu), size, nullptr);
            if (v > completed()) {
                int ok = 0;
                if (!(unforced && wait_recorded(v, UINT64_MAX, &ok))) {
                    if (unforced && replay_behind()) wait_queue_empty();   // (not recorded whole: as before)
                    wait_value(v);
                }
                w = true;
            }
            if (w) {
                waited++;
                const int64_t d = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - w0).count();
                ns += d;
                static const bool log_each = getenv("RX_VK_LOG_READBACK_WAITS") != nullptr;
                static std::atomic<int> logged{0};
                if (log_each && presents_now > 4000 && logged++ < 300)
                    logf("vk: readback wait %lld %#llx +%#llx: %.2f ms (catch-up %.2f) value %llu, fence %llu, done %llu, behind %d",
                         (long long)presents_now, (unsigned long long)gpu, (unsigned long long)size, d / 1e6,
                         std::chrono::duration_cast<std::chrono::nanoseconds>(w1 - w0).count() / 1e6, (unsigned long long)v,
                         (unsigned long long)f0, (unsigned long long)c0, (int)behind0);
            }
            if (++calls % 3000 == 0) {
                const int64_t n = waited.exchange(0);
                logf("vk: readbacks of GPU results: %lld of 3000 waited for their write-back, %.2f ms each", (long long)n,
                     n ? ns.exchange(0) / (double)n / 1e6 : 0.0);
            }
        }
    }
    // (textures the GPU wrote there: their texels into memory before the CPU reads it, as vmap_changing does. The game
    // waited for the work that wrote them; the replay is caught up first)
    {   // (RX_VK_READBACK_OFF_FILE=<path> (A/B): while that file exists, not)
        static const char* off_file = getenv("RX_VK_READBACK_OFF_FILE");
        if (off_file && GetFileAttributesA(off_file) != INVALID_FILE_ATTRIBUTES) return;
    }
    // (the replay caught up first only for ranges a texture the GPU wrote may be in: MKW invalidates a few buffer
    // ranges every frame (GPU results it reads back, written back with their submission; one of them a ring of
    // slots at a new address each time), and the catch-up for each held its main thread until the replay had
    // recorded everything queued: ~10% of the main thread's time. A 1 MB region caught up for kProbe times without a
    // texture found holds buffers only from then on; one a texture was ever found in keeps the catch-up.
    // RX_VK_INVALIDATE_WAIT=1: every range, as before)
    // (decided by the live textures' storage, not by what the replay has listed: a region guessed to hold buffers
    // only, after probes that found no texture, left MKW's Grand Prix waiting at its map for a texture's texels)
    const bool always = live_knob(LIVE_INVALIDATE_WAIT) != 0;
    if (!size) return;
    // (afterglow) and on the submitting thread's replay, the catch-up lets on what may go without forcing anything past its wait
    // (once the exposure readback above no longer did, this one forced OoT's presentation work on, every frame or two)
    const bool unforced = !async_on() && sync_waits_on() && !per_queue_fences_off();
    // (afterglow) RX_VK_INVALIDATE_NO_CATCHUP=1, with RX_VK_ASYNC: the texels as the recorded work left them, without
    // waiting for the replay thread to record all that is queued behind it (Duskbloods invalidates one 0x200-byte
    // range a frame, its auto-exposure slot, and its render thread waited ~10 ms there each time). The game reads that
    // slot about three frames after the work that fills it, so texels one catch-up older are what it expects.
    static const bool no_catchup = getenv("RX_VK_INVALIDATE_NO_CATCHUP") && atoi(getenv("RX_VK_INVALIDATE_NO_CATCHUP")) != 0;
    const bool skip = no_catchup && async_on();
    if (!texture_gpu_written_in(gpu, size)) {
        if (!replay_behind()) return;
        if (!always && !tex_pages_any(gpu, size)) return;   // (no texture's storage there: buffers only)
        if (skip) return;
        unforced ? sync_settle() : wait_queue_empty();
        if (!texture_gpu_written_in(gpu, size)) return;
    }
    {   // (what the catch-ups for a texture cost the game's thread, every 300 calls)
        static std::atomic<int64_t> calls{0}, ns{0};
        const auto w0 = std::chrono::steady_clock::now();
        if (!skip) unforced ? sync_settle() : wait_queue_empty();
        if (replay_mu_fair() && async_on()) {
            replay_mu_waiters++;
            const auto l0 = std::chrono::steady_clock::now();
            {
                unit_no_replay();
                std::lock_guard lk(replay_mu);
                UnitsExclusive units_ex;
                replay_mu_waiters--;
                ns += std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - w0).count();
                static std::atomic<int64_t> lock_ns{0};
                lock_ns += std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - l0).count();
                if (++calls % 300 == 0)
                    logf("vk: invalidate %#llx +%#llx: textures there; the catch-ups waited %.2f ms each, of it the replay lock "
                         "%.2f (300 calls)", (unsigned long long)gpu, (unsigned long long)size, ns.exchange(0) / 300.0 / 1e6,
                         lock_ns.exchange(0) / 300.0 / 1e6);
                texture_flush_to_guest(gpu, size, own_small);
            }
            return;
        }
        ns += std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - w0).count();
        if (++calls % 300 == 0)
            logf("vk: invalidate %#llx +%#llx: textures there; the catch-ups waited %.2f ms each (300 calls)",
                 (unsigned long long)gpu, (unsigned long long)size, ns.exchange(0) / 300.0 / 1e6);
    }
    unit_no_replay();
    std::lock_guard lk(replay_mu);
    UnitsExclusive units_ex;
    texture_flush_to_guest(gpu, size, own_small);
}
void invalidate(uint64_t gpu, uint64_t size) { invalidate_impl(gpu, size, false); }
void invalidate_texels(uint64_t gpu, uint64_t size) { invalidate_impl(gpu, size, true); }
void do_texture_released(const nvn_tex* t) {
    unit_no_replay();
    std::lock_guard lk(replay_mu);
    UnitsExclusive units_ex;
    if (t) {
        agvk::texture_released(t->serial);   // (vk_bank.cpp: the registrations of it)
        agvk::texture_released(t);           // (vk_texture.cpp: its image may take CPU writes again)
    }
}

// ---- presents ----
struct Frame {
    VkCommandPool pool = VK_NULL_HANDLE;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    VkFence done = VK_NULL_HANDLE;
    VkSemaphore acquired = VK_NULL_HANDLE;
};
Frame frames[3];
uint32_t frame_index = 0;
int64_t presents = 0;

// offscreen (no window): the picture, and the readback of a screenshot
VkImage off_image = VK_NULL_HANDLE;
VmaAllocation off_alloc = nullptr;
// (two readbacks, by the present's parity: a shot is read at a later present, after that one's own copy was submitted,
// and with one buffer the CPU read it while the GPU wrote the next frame over it: torn shots, and flashes counted)
VkBuffer shot_bufs[2] = {VK_NULL_HANDLE, VK_NULL_HANDLE};
VmaAllocation shot_allocs[2] = {nullptr, nullptr};
void* shot_maps[2] = {nullptr, nullptr};
// (RX_VK_SHOT_W / RX_VK_SHOT_H: another size, e.g. the game's output size for its own pixels)
const uint32_t kShotW = getenv("RX_VK_SHOT_W") ? (uint32_t)atoi(getenv("RX_VK_SHOT_W")) : 1280,
               kShotH = getenv("RX_VK_SHOT_H") ? (uint32_t)atoi(getenv("RX_VK_SHOT_H")) : 720;
VkImage shot_image = VK_NULL_HANDLE;
VkBuffer made_buf = VK_NULL_HANDLE;   // (RX_VK_SHOT_MADE: a made frame's readback)
VmaAllocation made_buf_alloc = nullptr;
void* made_map = nullptr;
VmaAllocation shot_image_alloc = nullptr;

bool offscreen_init() {
    if (off_image) return true;
    VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ci.imageType = VK_IMAGE_TYPE_2D;
    ci.format = VK_FORMAT_R8G8B8A8_UNORM;
    ci.extent = {dev.swap_extent.width, dev.swap_extent.height, 1};
    ci.mipLevels = ci.arrayLayers = 1;
    ci.samples = VK_SAMPLE_COUNT_1_BIT;
    ci.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    if (!create_image(ci, off_image, off_alloc)) return false;
    ci.extent = {kShotW, kShotH, 1};
    ci.usage |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;   // (RX_VK_SHOT_OVERLAY: a plugin's pictures are blended in)
    if (!create_image(ci, shot_image, shot_image_alloc)) return false;
    for (int i = 0; i < 2; i++)
        if (!create_buffer_cached((uint64_t)kShotW * kShotH * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT, shot_bufs[i],
                                  shot_allocs[i], &shot_maps[i]))
            return false;
    return true;
}

void image_barrier(VkCommandBuffer cmd, VkImage image, VkImageLayout from, VkImageLayout to) {
    xfer_gate_absorb(cmd);   // (RX_VK_XFER_BARRIER_GATE=1: this barrier is ALL_COMMANDS, a superset of the gate's)
    VkImageMemoryBarrier2 b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
    b.srcStageMask = b.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    b.srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT;
    b.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
    b.oldLayout = from;
    b.newLayout = to;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = image;
    b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    VkDependencyInfo d{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    d.imageMemoryBarrierCount = 1;
    d.pImageMemoryBarriers = &b;
    vkCmdPipelineBarrier2(cmd, &d);
}

/// The crop of src (x, y, w, h; w 0: all of it) scaled into a rectangle of dst.
void blit_crop_to_rect(VkCommandBuffer cmd, VkImage src, uint32_t sw, uint32_t sh, const int crop[4], VkImage dst,
                       VkImageLayout dst_layout, PresentRect rect) {
    int x0 = 0, y0 = 0, x1 = (int)sw, y1 = (int)sh;
    if (crop && crop[2] > 0 && crop[3] > 0) x0 = crop[0], y0 = crop[1], x1 = crop[0] + crop[2], y1 = crop[1] + crop[3];
    VkImageBlit b{};
    b.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    b.srcOffsets[0] = {x0, y0, 0};
    b.srcOffsets[1] = {std::min(x1, (int)sw), std::min(y1, (int)sh), 1};
    b.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    b.dstOffsets[0] = {(int)rect.x, (int)rect.y, 0};
    b.dstOffsets[1] = {(int)(rect.x + rect.w), (int)(rect.y + rect.h), 1};
    vkCmdBlitImage(cmd, src, VK_IMAGE_LAYOUT_GENERAL, dst, dst_layout, 1, &b, VK_FILTER_LINEAR);
}

/// The crop of src scaled to the whole destination (captures keep their existing dimensions).
void blit_crop(VkCommandBuffer cmd, VkImage src, uint32_t sw, uint32_t sh, const int crop[4], VkImage dst,
               VkImageLayout dst_layout, uint32_t dw, uint32_t dh) {
    blit_crop_to_rect(cmd, src, sw, sh, crop, dst, dst_layout, {0, 0, dw, dh});
}

// ---- PNG (stored deflate blocks: no compression library needed) ----
uint32_t crc_table[256];
uint32_t crc32(const uint8_t* p, size_t n, uint32_t c = 0xFFFFFFFFu) {
    if (!crc_table[1])
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t k = i;
            for (int j = 0; j < 8; j++) k = k & 1 ? 0xEDB88320u ^ (k >> 1) : k >> 1;
            crc_table[i] = k;
        }
    for (size_t i = 0; i < n; i++) c = crc_table[(c ^ p[i]) & 0xFF] ^ (c >> 8);
    return c;
}
} // namespace

bool write_png(const char* path, const uint8_t* rgba, uint32_t w, uint32_t h) {
    std::vector<uint8_t> raw;
    raw.reserve((size_t)(w * 4 + 1) * h);
    for (uint32_t y = 0; y < h; y++) {
        raw.push_back(0);
        const uint8_t* row = rgba + (size_t)y * w * 4;
        raw.insert(raw.end(), row, row + (size_t)w * 4);
    }
    std::vector<uint8_t> z = {0x78, 0x01};
    uint32_t a = 1, b = 0;
    for (uint8_t c : raw) a = (a + c) % 65521, b = (b + a) % 65521;
    for (size_t at = 0; at < raw.size();) {
        const size_t n = std::min<size_t>(65535, raw.size() - at);
        z.push_back(at + n == raw.size() ? 1 : 0);
        z.push_back((uint8_t)n), z.push_back((uint8_t)(n >> 8));
        z.push_back((uint8_t)~n), z.push_back((uint8_t)(~n >> 8));
        z.insert(z.end(), raw.begin() + (long)at, raw.begin() + (long)(at + n));
        at += n;
    }
    const uint32_t adler = b << 16 | a;
    for (int i = 3; i >= 0; i--) z.push_back((uint8_t)(adler >> (i * 8)));
    FILE* f = fopen(path, "wb");
    if (!f) return false;
    auto be32 = [&](uint32_t v) { uint8_t q[4] = {(uint8_t)(v >> 24), (uint8_t)(v >> 16), (uint8_t)(v >> 8), (uint8_t)v}; fwrite(q, 1, 4, f); };
    auto chunk = [&](const char* type, const uint8_t* d, size_t n) {
        be32((uint32_t)n);
        std::vector<uint8_t> td(type, type + 4);
        td.insert(td.end(), d, d + n);
        fwrite(td.data(), 1, td.size(), f);
        be32(crc32(td.data(), td.size()) ^ 0xFFFFFFFFu);
    };
    static const uint8_t sig[8] = {0x89, 'P', 'N', 'G', 13, 10, 26, 10};
    fwrite(sig, 1, 8, f);
    uint8_t ihdr[13] = {(uint8_t)(w >> 24), (uint8_t)(w >> 16), (uint8_t)(w >> 8), (uint8_t)w,
                        (uint8_t)(h >> 24), (uint8_t)(h >> 16), (uint8_t)(h >> 8), (uint8_t)h, 8, 6, 0, 0, 0};
    chunk("IHDR", ihdr, 13);
    chunk("IDAT", z.data(), z.size());
    chunk("IEND", nullptr, 0);
    fclose(f);
    return true;
}

namespace {

int64_t fps_n = 0;
std::chrono::steady_clock::time_point fps_t = std::chrono::steady_clock::now();

/// RX_VK_SLOW_LOG=<ms>: a frame that long after the last: its replay's times, for what the stutters are
void log_slow_frame() {
    static const int limit = getenv("RX_VK_SLOW_LOG") ? atoi(getenv("RX_VK_SLOW_LOG")) : 0;
    if (!limit) return;
    static auto last_t = std::chrono::steady_clock::now();
    static int64_t last[PROF_COUNT];
    static int64_t last_pl, last_tr, last_d, last_up;
    static int logged;
    const auto now = std::chrono::steady_clock::now();
    const double ms = std::chrono::duration<double, std::milli>(now - last_t).count();
    last_t = now;
    int64_t d = 0, sk = 0, di = 0, pl = 0, tr = 0, fl = 0, up = 0, astc = 0, upb = 0;
    draw_stats(&d, &sk, &di, &pl);
    shader_stats(&tr, &fl);
    texture_stats(&up, &astc, &upb);
    const std::string la = lookahead_on() ? lookahead_frame_line() : std::string();   // (RX_VK_LOOKAHEAD: this frame's walks)
    if (ms >= limit && d - last_d >= 500 && logged < 800) {
        logged++;
        const auto dp = [](int i) { return (prof_phase_ns(i) - last[i]) / 1e6; };
        logf("vk: slow frame at present %lld: %.1f ms; submit %.1f, draw %.1f, descriptors %.1f, pipelines %.1f, programs %.1f, "
             "commands %.1f, memory sync %.1f, queue submit %.1f, slot wait %.1f, shader waits %.1f, pipeline waits %.1f; %lld draws, "
             "%lld new pipelines, %lld new programs, %lld uploads", (long long)presents, ms, dp(PROF_SUBMIT), dp(PROF_DRAW), dp(PROF_DESC),
             dp(PROF_PIPE), dp(PROF_PROGRAM), dp(PROF_CMDS), dp(PROF_MEMSYNC), dp(PROF_QSUBMIT), dp(PROF_SLOTWAIT), dp(PROF_WAITPROG),
             dp(PROF_WAITPIPE), (long long)(d - last_d), (long long)(pl - last_pl), (long long)(tr - last_tr), (long long)(up - last_up));
        if (!la.empty()) logf("vk: slow frame at present %lld: look-ahead: %s", (long long)presents, la.c_str());
    }
    for (int i = 0; i < PROF_COUNT; i++) last[i] = prof_phase_ns(i);
    last_pl = pl, last_tr = tr, last_d = d, last_up = up;
}

uint64_t made_ring[32];
int64_t made_ring_present = 0;
void log_frame_stats() {
    log_slow_frame();
    {   // RX_VK_UI_EDGE_FILL=2: whether a 3D scene is up (30 consecutive presents at >= 120 draws, or < 120 to drop)
        static int64_t last;
        static int up, down;
        int64_t d = 0, sk = 0, di = 0, pl = 0;
        draw_stats(&d, &sk, &di, &pl);
        if (d - last >= 120) { ++up; down = 0; } else { ++down; up = 0; }
        if (up >= 30) ui_edge_set_live(true, d - last);
        else if (down >= 30) ui_edge_set_live(false, d - last);
        last = d;
    }
    made_ring[presents % 32] = texture_made();
    made_ring_present = presents;
    if (++fps_n == 120) {
        const auto now = std::chrono::steady_clock::now();
        const double secs = std::chrono::duration<double>(now - fps_t).count();
        int64_t d = 0, sk = 0, di = 0, pl = 0, tr = 0, fl = 0, passes = 0, mesh = 0, up = 0, astc = 0, upb = 0;
        int64_t st_clears = 0, masked = 0;
        clear_stats(&st_clears, &masked);
        double pms = 0;
        draw_stats(&d, &sk, &di, &pl);
        draw_stats2(&passes, &mesh, &pms);
        shader_stats(&tr, &fl);
        texture_stats(&up, &astc, &upb);
        int64_t pskip = 0, pwaits = 0;
        double pwait_ms = 0;
        draw_stats3(&pskip, &pwaits, &pwait_ms);
        static int64_t l_pskip, l_pwaits;
        static double l_pwait_ms;
        static int64_t l_reused;
        logf("vk: a frame: %.0f draws kept their neighbour's descriptors", (draw_desc_reused() - l_reused) / 120.0);
        l_reused = draw_desc_reused();
        logf("vk: a frame: %.1f draws left out (not ready), %.2f waits for shaders or pipelines (%.1f ms); "
             "translation %.0f ms in all, %d jobs queued",
             (pskip - l_pskip) / 120.0, (pwaits - l_pwaits) / 120.0, (pwait_ms - l_pwait_ms) / 120.0,
             shader_translate_ms(), jobs_pending());
        l_pskip = pskip, l_pwaits = pwaits, l_pwait_ms = pwait_ms;
        if (draw_skip_recent_on())
            logf("vk: RX_VK_PIPE_SKIP_RECENT: %lld waits so far for draws into targets last rendered longer ago (left out without it)",
                 (long long)draw_kept_waits());
        {
            const char* const* names = prof_names;
            static int64_t last[PROF_COUNT];
            char line[600];
            int n = snprintf(line, sizeof line, "vk: a frame's replay time (ms):");
            for (int i = 0; i < PROF_COUNT; i++) {
                const int64_t now_ns = prof_phase_ns(i);
                if (i == PROF_BARRIER && !barrier_diag_on) {   // (off: the line is exactly as before)
                    last[i] = now_ns;
                    continue;
                }
                n += snprintf(line + n, sizeof line - n, " %s %.2f%s", names[i], (now_ns - last[i]) / 120.0 / 1e6,
                              i + 1 < PROF_COUNT ? "," : "");
                last[i] = now_ns;
            }
            logf("%s", line);
        }
        submit_diag_report();   // (RX_VK_SUBMIT_DIAG=1: every submit's cost, all sites; nothing when off)
        int64_t mirrors = 0, sync_b = 0, sync_c = 0, wb_b = 0;
        uint64_t mirror_mb = 0;
        memory_stats(&mirrors, &mirror_mb, &sync_b, &sync_c, &wb_b);
        static int64_t l_sync_b, l_sync_c, l_wb_b;
        logf("vk: a frame: mirrors %lld (%llu MB): %.2f MB synced in %.1f copies, %.2f MB written back",
             (long long)mirrors, (unsigned long long)mirror_mb, (sync_b - l_sync_b) / 120.0 / 1048576.0,
             (sync_c - l_sync_c) / 120.0, (wb_b - l_wb_b) / 120.0 / 1048576.0);
        l_sync_b = sync_b, l_sync_c = sync_c, l_wb_b = wb_b;
        static int64_t l_d, l_sk, l_di, l_pass, l_sub, l_up, l_upb, l_bar, l_ubu, l_ubo, l_wait;
        logf("vk: %lld presents, %.1f fps; a frame: %.0f draws (%.0f skipped), %.0f dispatches, %.0f passes, %.0f "
             "barriers, %.0f submits, %.1f uploads (%.1f MB), %.0f ub updates (%.0f overlays), GPU-bound wait %.1f ms; "
             "%lld pipelines (%.0f ms), %lld programs (%lld failed), %zu textures (%llu MB)",
             (long long)presents, 120.0 / secs, (d - l_d) / 120.0, (sk - l_sk) / 120.0, (di - l_di) / 120.0,
             (passes - l_pass) / 120.0, (st_barriers - l_bar) / 120.0, (st_submits - l_sub) / 120.0,
             (up - l_up) / 120.0, (upb - l_upb) / 120.0 / 1048576.0, (st_ub_updates - l_ubu) / 120.0,
             (st_ub_overlays - l_ubo) / 120.0, (st_wait_ns - l_wait) / 120.0 / 1e6, (long long)pl, pms,
             (long long)tr, (long long)fl, texture_count(), (unsigned long long)(texture_bytes() >> 20));
        draw_skip_report(120.0);
        ub_stats_report(120.0);
        buffer_stats_report(120.0);
    units_report(120.0);
        pipeline_ahead_report();
        {   // (afterglow: the full barriers recorded and the ones left out as the second of two in a row, RX_VK_BARRIER_DEDUPE_OFF=1)
            static int64_t l_made, l_left, l_parts, l_cbreaks, l_hazards;
            int64_t made = 0, left = 0, cbreaks = 0, hazards = 0;
            barrier_stats(&made, &left);
            pass_break_stats(&cbreaks, &hazards);
            // (and what makes extra ones: a submission's parts (RX_VK_CHUNK), passes cut by a clear after draws or a draw sampling
            // what its pass wrote)
            char calls[64] = "";   // (RX_VK_BARRIER_DIAG=1: the profiler's barrier call count, all sites)
            if (barrier_diag_on) {
                static int64_t l_calls;
                const int64_t c = st_pipeline_barrier_calls.load(std::memory_order_relaxed);
                snprintf(calls, sizeof calls, ", %.1f vkCmdPipelineBarrier2 calls", (c - l_calls) / 120.0);
                l_calls = c;
            }
            logf("vk: a frame: %.1f full barriers recorded, %.1f left out (nothing recorded since the one before); %.1f chunk splits, "
                 "%.1f clear breaks, %.1f pass hazards%s", (made - l_made) / 120.0, (left - l_left) / 120.0,
                 (st_parts - l_parts) / 120.0, (cbreaks - l_cbreaks) / 120.0, (hazards - l_hazards) / 120.0, calls);
            logf("vk: a frame: full barriers by site, recorded / left out:%s", barrier_sites_line(120.0).c_str());
            l_made = made, l_left = left, l_parts = st_parts, l_cbreaks = cbreaks, l_hazards = hazards;
            if (event_order_at_wait()) {
                static int64_t l_es, l_ew, l_eb;
                logf("vk: a frame: RX_VK_EVENT_ORDER_AT_WAIT: %.1f signals without a barrier, %.1f waits with one, %.1f command "
                     "buffers without barriers at their ends", ((int64_t)st_eo_signals - l_es) / 120.0, (st_eo_waits - l_ew) / 120.0,
                     (st_eo_buffers - l_eb) / 120.0);
                l_es = st_eo_signals, l_ew = st_eo_waits, l_eb = st_eo_buffers;
            }
            if (game_barrier_narrow_on()) {   // (RX_VK_GAME_BARRIER_NARROW=1: how many of the game's barriers narrowed)
                static int64_t l_gn, l_gl, l_gk, l_gm;
                int64_t gn = 0, gl = 0, gk = 0, gm = 0;
                game_barrier_stats(&gn, &gl, &gk, &gm);
                logf("vk: a frame: game barriers narrowed %.1f (recorded) + %.1f (left out), kept full %.1f (%.1f of them in a "
                     "compute recording mode) (RX_VK_GAME_BARRIER_NARROW=1)",
                     (gn - l_gn) / 120.0, (gl - l_gl) / 120.0, (gk - l_gk) / 120.0, (gm - l_gm) / 120.0);
                l_gn = gn, l_gl = gl, l_gk = gk, l_gm = gm;
            }
            std::string fl;   // (NVN's barrier bits: ORDER_PRIMITIVES 1, ORDER_FRAGMENTS 2, ORDER_FRAGMENTS_TILED 4, ORDER_INDIRECT_DATA 8, INVALIDATE_TEXTURE 0x10, _SHADER 0x20, _TEXTURE_DESCRIPTOR 0x40, _ZCULL 0x80)
            if (barrier_fastpath_on) {   // (RX_VK_BARRIER_FASTPATH=1: this thread's counts since the line before)
                std::lock_guard lk(st_barrier_flags_mu);
                for (FlagCount& f : tl_flags)
                    if (f.n) st_barrier_flags[f.bits] += f.n, f.n = 0;
            }
            std::lock_guard lk(st_barrier_flags_mu);
            for (const auto& [bits, n] : st_barrier_flags) {
                char b[48];
                snprintf(b, sizeof b, " %#x: %.1f;", (unsigned)bits, n / 120.0);
                fl += b;
            }
            logf("vk: a frame: the game's barriers by their NVN flags:%s", fl.c_str());
            st_barrier_flags.clear();
            if (xfer_gate_on()) {   // (RX_VK_XFER_BARRIER_GATE=1: what the gate did with the transfer barriers)
                static int64_t l_armed, l_flushed, l_absorbed;
                int64_t armed = 0, flushed = 0, absorbed = 0;
                xfer_gate_stats(&armed, &flushed, &absorbed);
                logf("vk: a frame: xfer gate armed %.1f, flushed %.1f, absorbed %.1f (RX_VK_XFER_BARRIER_GATE=1)",
                     (armed - l_armed) / 120.0, (flushed - l_flushed) / 120.0, (absorbed - l_absorbed) / 120.0);
                l_armed = armed, l_flushed = flushed, l_absorbed = absorbed;
            }
        }
        static uint64_t l_made;
        units_collect_gpu_time();
        int64_t gpu_ns = 0, gpu_sum_ns = 0;
        gpu_time_take(&gpu_ns, &gpu_sum_ns);
        logf("vk: GPU time %.2f ms a frame (the longest command buffer %.1f ms; their times summed %.2f); %.1f textures made a frame",
             gpu_ns / 120.0 / 1e6, st_gpu_max_ns / 1e6, gpu_sum_ns / 120.0 / 1e6, (texture_made() - l_made) / 120.0);
        {   // (issue 109: the movie networks too slow on this card: left out from now on, vk_draw.cpp movie_networks_slow)
            static const bool keep_all = getenv("RX_VK_NETWORK_KEEP") && !strcmp(getenv("RX_VK_NETWORK_KEEP"), "all");
            const double gpu_ms = gpu_sum_ns / 120.0 / 1e6, draws = (d - l_d) / 120.0;
            if (!keep_all && gpu_ms > 40.0 && draws < 40.0 && !movie_networks_slow.exchange(true))
                logf("vk: %.0f ms of GPU time a frame for %.0f draws (a movie): its upscaler networks are left out from now on "
                     "(a linear upscale; RX_VK_NETWORK_KEEP=all keeps them)", gpu_ms, draws);
        }
        l_made = texture_made();
        {
            static int64_t l_ub, l_un;
            int64_t ub = 0, un = 0;
            texture_unswizzle_stats(&ub, &un);
            logf("vk: a frame: %.2f MB unswizzled on the CPU in %.2f ms", (ub - l_ub) / 120.0 / 1048576.0,
                 (un - l_un) / 120.0 / 1e6);
            l_ub = ub, l_un = un;
        }
        {   // (RX_VK_TEX_PREDECODE: the transforms the worker made ahead that this frame's uploads used, and the dropped)
            static const bool on = getenv("RX_VK_TEX_PREDECODE") && atoi(getenv("RX_VK_TEX_PREDECODE")) > 0;
            static int64_t l_pd, l_pdd, l_pdb;
            int64_t pd = 0, pdd = 0, pdb = 0;
            texture_predecode_stats(&pd, &pdd, &pdb);
            if (on)
                logf("vk: a frame: %.1f predecoded (%.2f MB), %.1f dropped", (pd - l_pd) / 120.0, (pdb - l_pdb) / 120.0 / 1048576.0,
                     (pdd - l_pdd) / 120.0);
            l_pd = pd, l_pdd = pdd, l_pdb = pdb;
        }
        gprof_report(120);
        l_d = d, l_sk = sk, l_di = di, l_pass = passes, l_sub = st_submits, l_up = up, l_upb = upb, l_bar = st_barriers;
        l_ubu = st_ub_updates, l_ubo = st_ub_overlays, l_wait = st_wait_ns;
        fps_t = now, fps_n = 0;
    }
}

uint64_t present_value = 0;   // (the present job's value, handed out as it came; 0: the next one)
/// (RX_LIVE_KNOBS) the knob file's changes, applied between two frames
void live_knobs_apply() {
    if (!live_knob_poll(presents)) return;
    sampler_registrations_changed();   // (samplers, descriptors and units made under the old values)
    static const bool worker = getenv("RX_VK_SUBMIT_WORKER") && atoi(getenv("RX_VK_SUBMIT_WORKER")) != 0;
    const int batch = live_knob(LIVE_BATCH);
    if (worker || batch < 0) return;   // (the submit worker needs the batch path)
    std::lock_guard rk(replay_mu);
    std::lock_guard qk(dev.present_mu);
    if (!batch) queue_flush_locked();   // (held submits first: with batching off, nothing looks for them)
    batch_state() = batch != 0;
}
void do_present(const nvn_tex* t, const int crop[4]) {
    live_knobs_apply();
    {   // (afterglow, RX_VK_PASS_TRACE_AT=<frames>: the passes of the frames around these frame numbers, for finding what a frame is made of)
        static std::atomic<int64_t> seen{0};
        static const int64_t at = getenv("RX_VK_PASS_TRACE_AT") ? atoll(getenv("RX_VK_PASS_TRACE_AT")) : 0;
        if (at && ++seen % at == 0) pass_traces_log(texture_frame_no() - 1, texture_frame_no());
    }
    static const char* shots = getenv("RX_VK_SHOTS");
    static const int shot_every = getenv("RX_VK_SHOT_EVERY") ? std::max(1, atoi(getenv("RX_VK_SHOT_EVERY"))) : 300;
    VkImage src = VK_NULL_HANDLE;
    VkImageView direct_view = VK_NULL_HANDLE;
    VkFormat src_format = VK_FORMAT_UNDEFINED;   // (the present texture's: present_image's 1:1 copy wants it)
    uint32_t sw = 0, sh = 0;
    bool shot = false, interpolated = false;
    VkImage made_src = VK_NULL_HANDLE;
    {
        unit_no_replay();
        std::lock_guard lk(replay_mu);
        UnitsExclusive units_ex;
        unit_holder.store(UH_PRESENT, std::memory_order_relaxed);
        bench_frame(presents);
#ifdef AFTERGLOW_VK_PGO_FLUSH
        static const bool pgo_flush = getenv("RX_VK_PGO_FLUSH") && atoi(getenv("RX_VK_PGO_FLUSH")) != 0;
        if (pgo_flush && presents > 0 && (presents % 600) == 0) {
            __llvm_profile_write_file();
        }
#endif
        SlowWatch slow("present");
        frame_submits.clear();
        PROF(PROF_PRESENT);
        const uint64_t value = present_value ? present_value : ++q_values;
        present_value = 0;
        rec_value_now = value;
        ub_first_of_recording = ub_updates.size();
        Recording& r = begin_recording(value);
        memory_begin_submission();
        Texture* tex = t ? texture_for_present(t) : nullptr;
        static int logged_p;
        if (logged_p++ < 8)
            logf("vk: present texture %#llx %ux%u format %#x -> VkImage %p: %s", (unsigned long long)(t ? t->gpu : 0),
                 t ? t->d.width : 0, t ? t->d.height : 0, t ? t->d.format : 0,
                 tex ? (void*)tex->image : nullptr,
                 tex ? (tex->gpu_written ? "rendered" : "never rendered") : "no image");
        if (tex && !tex->gpu_written) {
            static int unrendered_logged = 0;
            if (unrendered_logged++ < 4) {
                logf("vk: present texture %#llx: never rendered, showing cleared black image", (unsigned long long)(t ? t->gpu : 0));
            }
        }
        if (tex) src = tex->image, sw = tex->width, sh = tex->height, src_format = tex->format;
        if (tex && !dev.offscreen && (opts.upscale || opts.sharpness)) {
            // Keep the sampled view with the same cached image as the direct present, before advancing its age.
            direct_view = texture_view(tex, t, nullptr, VK_IMAGE_VIEW_TYPE_2D, ViewUse::Sample);
            tex->last_frame = texture_frame_no();
            tex->last_value = std::max(tex->last_value, value);
        }
        // (frame interpolation: made frames and this one shown by the display thread, vk_framegen.cpp. Recorded
        // after the submit that signals the present's value, in a submit of its own: the game waits for that value
        // before it submits its next frame, and the interpolation's GPU work (~1 ms) held it back. The display
        // thread's present follows it on the one queue. RX_VK_SHOT_MADE shots need it in this recording.)
        static const bool fg_inline = getenv("RX_VK_SHOT_MADE") != nullptr;
        const bool fg_after = framegen_on() && tex && !fg_inline;
        interpolated = framegen_on() && tex && fg_inline &&
                       framegen_record(r.cmd, texture_view(tex, t, nullptr, VK_IMAGE_VIEW_TYPE_2D, ViewUse::Sample), sw,
                                       sh, crop);
        texture_frame(completed());
        full_barrier(r.cmd);
        presents++;
        presents_now = presents;
        units_present_note();
        if (presents == 1) hang_watch_start();
        jobs_presented(presents);
        {   // (EvilBoyce, diagnostics) RX_VK_WATCH_CPU=<present>:<gpu address>[,...] (hex addresses): from that present on, the
            // CPU's writes to those 4 KB pages logged with the writer's stack (host page watch: 12 reports)
            static bool armed = false;
            static const char* e = getenv("RX_VK_WATCH_CPU");
            if (e && !armed && host->watch_guest_writes && presents >= atoll(e)) {
                armed = true;
                for (const char* q = strchr(e, ':'); q && *q;) {
                    char* end;
                    const uint64_t a = strtoull(q + 1, &end, 16);
                    if (end == q + 1) break;
                    if (const uint64_t g = host->gpu_guest(a)) host->watch_guest_writes(g & ~4095ull, 4096);
                    q = *end ? end : nullptr;
                }
            }
        }
        ts_anchor_ns = host->ticks() * 32;
        dump_present(presents);
        static const char* hos_screenshot = getenv("HOS_SCREENSHOT");
        static const int hos_interval_s = getenv("HOS_SCREENSHOT_INTERVAL") ? atoi(getenv("HOS_SCREENSHOT_INTERVAL")) : 10;
        static auto last_hos_shot = std::chrono::steady_clock::time_point{};
        static int hos_shot_count = 0;
        bool hos_shot = false;
        if (hos_screenshot) {
            auto now = std::chrono::steady_clock::now();
            if (presents == 1 || (hos_interval_s > 0 && last_hos_shot != std::chrono::steady_clock::time_point{} &&
                std::chrono::duration_cast<std::chrono::seconds>(now - last_hos_shot).count() >= hos_interval_s)) {
                hos_shot = true;
                last_hos_shot = now;
            } else if (last_hos_shot == std::chrono::steady_clock::time_point{}) {
                last_hos_shot = now;
            }
        }
        if (src && (dev.offscreen || shots || hos_shot) && offscreen_init()) {
            if (dev.offscreen) {
                image_barrier(r.cmd, off_image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
                blit_crop(r.cmd, src, sw, sh, crop, off_image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                          dev.swap_extent.width, dev.swap_extent.height);
            }
            // (RX_VK_SHOT_FROM / _TO: every present in that range too)
            static const int64_t shot_from = getenv("RX_VK_SHOT_FROM") ? atoll(getenv("RX_VK_SHOT_FROM")) : -1;
            static const int64_t shot_to = getenv("RX_VK_SHOT_TO") ? atoll(getenv("RX_VK_SHOT_TO")) : -1;
            shot = (shots && (presents % shot_every == 0 || (presents >= shot_from && presents <= shot_to))) || hos_shot;
            // (RX_VK_SHOT_MADE=1: the frame interpolation made before it too, written beside it as vk_N_made.png)
            static const bool shot_made = getenv("RX_VK_SHOT_MADE") != nullptr;
            uint32_t mw = 0, mh = 0;
            made_src = shot && shot_made && interpolated ? framegen_made_image(&mw, &mh) : VK_NULL_HANDLE;
            if (made_src) {
                static VkImage made_image = VK_NULL_HANDLE;
                static VmaAllocation made_alloc = nullptr;
                if (!made_image) {
                    VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
                    ci.imageType = VK_IMAGE_TYPE_2D;
                    ci.format = VK_FORMAT_R8G8B8A8_UNORM;
                    ci.extent = {kShotW, kShotH, 1};
                    ci.mipLevels = ci.arrayLayers = 1;
                    ci.samples = VK_SAMPLE_COUNT_1_BIT;
                    ci.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
                    create_image(ci, made_image, made_alloc);
                    create_buffer((uint64_t)kShotW * kShotH * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT, true, made_buf,
                                  made_buf_alloc, &made_map);
                }
                image_barrier(r.cmd, made_image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
                blit_crop(r.cmd, made_src, mw, mh, nullptr, made_image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, kShotW, kShotH);
                image_barrier(r.cmd, made_image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
                const VkBufferImageCopy c{0, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {kShotW, kShotH, 1}};
                vkCmdCopyImageToBuffer(r.cmd, made_image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, made_buf, 1, &c);
            }
            if (shot) {
                if (src) image_barrier(r.cmd, src, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL);
                image_barrier(r.cmd, shot_image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
                blit_crop(r.cmd, src, sw, sh, crop, shot_image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, kShotW, kShotH);
                static const bool shot_overlay = getenv("RX_VK_SHOT_OVERLAY") != nullptr;
                if (shot_overlay) {
                    static bool said;   // (M1b: which order each destination gets, once, for the report)
                    if (!said) said = true, logf("vk: the shot's overlay image is VK_FORMAT_R8G8B8A8_UNORM: the menu's bytes as R,G,B,A");
                    menu_record(r.cmd, shot_image, (int)(presents % 3), kShotW, kShotH, VK_FORMAT_R8G8B8A8_UNORM, true);
                }
                image_barrier(r.cmd, shot_image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
                const VkBufferImageCopy c{0, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {kShotW, kShotH, 1}};
                vkCmdCopyImageToBuffer(r.cmd, shot_image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, shot_bufs[presents & 1], 1, &c);
                VkMemoryBarrier2 hb{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
                hb.srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
                hb.srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT;
                hb.dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT;
                hb.dstAccessMask = VK_ACCESS_2_HOST_READ_BIT;
                VkDependencyInfo hd{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
                hd.memoryBarrierCount = 1;
                hd.pMemoryBarriers = &hb;
                vkCmdPipelineBarrier2(r.cmd, &hd);
            }
        }
        memory_end_submission(r.cmd);
        full_barrier(r.cmd);
        submit_recording(r, true, 0, SUBMIT_WHY_PRESENT_COPY);   // (nothing is stopped at a present: drain; keep units_ex held for log_frame_stats)
        gprof_present();       // (RX_VK_GPU_PASSES: the frame's place count starts again; the report when its interval has passed)
        if (pushed.load() < value) pushed = value;
        done_max = std::max(done_max, value), signaled = std::max(signaled, value);
        if (fg_after) {
            // (its slot is free again once the next submit's value is reached: that one comes after it)
            Recording& g = begin_recording(value + 1);
            interpolated = framegen_record(g.cmd, texture_view(tex, t, nullptr, VK_IMAGE_VIEW_TYPE_2D, ViewUse::Sample),
                                           sw, sh, crop);
            submit_recording(g, false, 0, SUBMIT_WHY_FRAMEGEN);
        }
        if (interpolated) framegen_queue(value);
        else menu_note_frame(true);   // (the FPS counter's, as frame generation's thread counts what it shows)
        {   // (RX_VK_WAIT_GPU=<frames>: the replay no further ahead of the GPU than that)
            const int ahead = std::clamp(live_knob(LIVE_WAIT_GPU), 0, 8);
            static uint64_t values[8];
            if (ahead > 0) {
                const uint64_t old = values[presents % ahead];
                values[presents % ahead] = value;
                if (old) wait_value(old);
            }
        }
        robust_poll();   // (M4b) the Robust buffers row's live change, once a frame (a no-op unless the knob is on)
        if (presents % 300 == 0) pipeline_cache_save(false);
        inline_later_presented(presents);   // (RX_VK_INLINE_LATER; and the frames that waited for pipelines)
        {   // (RX_VK_DUMP_KEY: F9 dumps the next frame, 8 times at most)
            static const bool dump_key = getenv("RX_VK_DUMP_KEY") != nullptr;
            static bool was_down;
            static int key_left = 8;
            const bool down = dump_key && (GetAsyncKeyState(VK_F9) & 0x8000) != 0;
            if (down && !was_down && key_left > 0) {
                key_left--;
                static const int n = getenv("RX_VK_DUMP_KEY_N") ? std::max(1, atoi(getenv("RX_VK_DUMP_KEY_N"))) : 1;
                logf("vk: F9 at present %lld: the next %d frame(s) are dumped", (long long)presents, n);
                dump_request(presents + 1, n);
            }
            was_down = down;
        }
        {   // (RX_VK_DUMP_FILE=<path>: that file appearing dumps the next frame, and is deleted: a test that steers the
            // game live (HOS_INPUT_LIVE) dumps where it stands)
            // (RX_VK_DUMP_MOD=<m>,<r>[,<n>]: the file arms the next n frames (default 2) whose present is r mod m
            // instead: a glitch that comes back every m frames, dumped in its own frame (the flash detector names it))
            static const char* dump_file = getenv("RX_VK_DUMP_FILE");
            static int mod_m = -1, mod_r = 0, mod_n = 2, mod_left = 0;
            if (mod_m < 0) {
                mod_m = 0;
                if (const char* e = getenv("RX_VK_DUMP_MOD")) sscanf(e, "%d,%d,%d", &mod_m, &mod_r, &mod_n);
            }
            if (dump_file && presents % 10 == 0 && GetFileAttributesA(dump_file) != INVALID_FILE_ATTRIBUTES) {
                DeleteFileA(dump_file);
                if (mod_m > 0) {
                    mod_left = std::max(1, mod_n);
                    logf("vk: dump file at present %lld: the next %d frames at %d mod %d are dumped", (long long)presents,
                         mod_left, mod_r, mod_m);
                } else {
                    logf("vk: dump file at present %lld: the next frame is dumped", (long long)presents);
                    dump_request(presents + 1, 1);
                }
            }
            if (mod_left > 0 && (presents + 2) % mod_m == mod_r) {   // (armed at the present before the frame's own)
                mod_left--;
                dump_request(presents + 1, 1);
            }
        }
        // (a shot is read once the GPU reached its frame, at a later present, and written on a thread of its own:
        // waiting for the GPU and encoding the PNG there took the replay ~570 ms a shot, and frequent shots
        // halved the frame rate test runs measured. RX_VK_SHOT_MADE shots are taken at once, as before.)
        static struct { bool on; uint64_t value; int64_t presents; } pending{};
        auto take = [&](uint64_t at_value, int64_t at_present, bool is_hos = false, int hos_idx = 0) {
            wait_value(at_value);
            invalidate_mapped(shot_allocs[at_present & 1], (uint64_t)kShotW * kShotH * 4);
            const uint8_t* const sm = (const uint8_t*)shot_maps[at_present & 1];
            auto px = std::make_shared<std::vector<uint8_t>>(sm, sm + (size_t)kShotW * kShotH * 4);
            // (RX_VK_DUMP_BLACK=<n>: a shot with 12-90% pure black pixels in a lit picture, or a green cast over it,
            // dumps the next frame, n times at most: the glitches some scenes show now and then)
            static int black_left = getenv("RX_VK_DUMP_BLACK") ? atoi(getenv("RX_VK_DUMP_BLACK")) : 0;
            if (black_left > 0) {
                const uint8_t* q0 = px->data();
                uint64_t black = 0, white = 0, sum = 0, ch[3] = {};
                const uint64_t n = (uint64_t)kShotW * kShotH;
                for (uint64_t i = 0; i < n; i++) {
                    const uint8_t* q = q0 + i * 4;
                    black += q[0] < 3 && q[1] < 3 && q[2] < 3;
                    white += q[0] > 235 && q[1] > 235 && q[2] > 235;
                    sum += q[0] + q[1] + q[2];
                    ch[0] += q[0], ch[1] += q[1], ch[2] += q[2];
                }
                // (afterglow: a picture blown out to white, the HUD on it: written as white_<present>.png, 40 of them)
                static int white_left = 40;
                if (at_present > 600 && white * 100 > n * 40 && white_left > 0) {
                    white_left--;
                    logf("vk: present %lld: %.1f%% white pixels, mean %llu %llu %llu", (long long)at_present, 100.0 * white / n,
                         (unsigned long long)(ch[0] / n), (unsigned long long)(ch[1] / n), (unsigned long long)(ch[2] / n));
                    auto w0 = px;
                    const std::string name = std::string(shots) + "/white_" + std::to_string(at_present) + ".png";
                    std::thread([w0, name] {
                        SetThreadDescription(GetCurrentThread(), L"agvk png");
                        write_png(name.c_str(), w0->data(), kShotW, kShotH);
                    }).detach();
                }
                const bool green = ch[1] * 10 > ch[0] * 12 && ch[1] * 10 > ch[2] * 14 && ch[1] / n > 120;
                if (at_present > 600 && ((black * 8 > n && black * 100 < n * 97 && sum / (n * 3) > 4) || green)) {
                    black_left--;
                    logf("vk: present %lld: %.1f%% black pixels, mean %llu %llu %llu: the next frame is dumped",
                         (long long)at_present, 100.0 * black / n, (unsigned long long)(ch[0] / n),
                         (unsigned long long)(ch[1] / n), (unsigned long long)(ch[2] / n));
                    dump_request(presents + 1);
                }
            }
            // (RX_VK_FLASH=1, with RX_VK_SHOT_EVERY=1: a frame that differs from both its neighbours in a part of the
            // picture where they agree is a one-frame flash: the three are written as flash_<present>_{a,b,c}.png and
            // the next frame is dumped (a few times). The other shots are written every 300th present only.)
            static const bool flash = getenv("RX_VK_FLASH") && atoi(getenv("RX_VK_FLASH")) != 0;
            if (flash) {
                constexpr uint32_t W = 64, H = 36;
                auto small = std::make_shared<std::vector<uint8_t>>(W * H * 3);
                for (uint32_t y = 0; y < H; y++)
                    for (uint32_t x = 0; x < W; x++)
                        for (int ch = 0; ch < 3; ch++) {
                            uint32_t sum = 0;
                            for (uint32_t yy = 0; yy < kShotH / H; yy += 4)
                                for (uint32_t xx = 0; xx < kShotW / W; xx += 4)
                                    sum += (*px)[((size_t)(y * (kShotH / H) + yy) * kShotW + x * (kShotW / W) + xx) * 4 + ch];
                            (*small)[(y * W + x) * 3 + ch] = (uint8_t)(sum / ((kShotH / H / 4) * (kShotW / W / 4)));
                        }
                static std::shared_ptr<std::vector<uint8_t>> sa, sb, pa, pb;
                static int64_t present_b = -1;
                static int flashes_left = 400, dumps_left = getenv("RX_VK_FLASH_DUMPS") ? atoi(getenv("RX_VK_FLASH_DUMPS")) : 6;
                if (sa && sb && present_b == at_present - 1) {
                    // (RX_VK_FLASH_DIFF, RX_VK_FLASH_CELLS: a subtler flash; logged with how many cells went up, and where)
                    static const int fl_diff = getenv("RX_VK_FLASH_DIFF") ? atoi(getenv("RX_VK_FLASH_DIFF")) : 48;
                    static const int fl_cells = getenv("RX_VK_FLASH_CELLS") ? atoi(getenv("RX_VK_FLASH_CELLS")) : 40;
                    int hits = 0, up = 0, minx = W, maxx = -1, miny = H, maxy = -1, peak = 0;
                    uint64_t tab = 0, tac = 0;   // (camera motion: a and c differ as much as either from b; a flash: a ~ c)
                    for (uint32_t i = 0; i < W * H * 3; i++)
                        tab += std::abs((*sa)[i] - (*sb)[i]), tac += std::abs((*sa)[i] - (*small)[i]);
                    for (uint32_t i = 0; i < W * H; i++) {
                        int dab = 0, dbc = 0, dac = 0;
                        for (int ch = 0; ch < 3; ch++) {
                            dab = std::max(dab, std::abs((*sa)[i * 3 + ch] - (*sb)[i * 3 + ch]));
                            dbc = std::max(dbc, std::abs((*sb)[i * 3 + ch] - (*small)[i * 3 + ch]));
                            dac = std::max(dac, std::abs((*sa)[i * 3 + ch] - (*small)[i * 3 + ch]));
                        }
                        if (dab > fl_diff && dbc > fl_diff && dac < fl_diff / 3) {
                            hits++;
                            up += (*sb)[i * 3 + 1] > (*sa)[i * 3 + 1];
                            peak = std::max(peak, dab);
                            const int cx = (int)(i % W), cy = (int)(i / W);
                            minx = std::min(minx, cx), maxx = std::max(maxx, cx);
                            miny = std::min(miny, cy), maxy = std::max(maxy, cy);
                        }
                    }
                    // (RX_VK_FLASH_REGION=<level>: also while the picture moves, when the cells' test cannot hold: a 16x9 block of
                    // the picture whose mean brightness jumps by the level and comes back the next frame)
                    static const int fl_region = getenv("RX_VK_FLASH_REGION") ? atoi(getenv("RX_VK_FLASH_REGION")) : 0;
                    int region_hits = 0, region_peak = 0, region_at = -1;
                    if (fl_region)
                        for (uint32_t ry = 0; ry < 9; ry++)
                            for (uint32_t rx = 0; rx < 16; rx++) {
                                int m[3] = {0, 0, 0};
                                for (uint32_t y = ry * 4; y < ry * 4 + 4; y++)
                                    for (uint32_t x = rx * 4; x < rx * 4 + 4; x++) {
                                        const size_t o = (y * W + x) * 3 + 1;
                                        m[0] += (*sa)[o], m[1] += (*sb)[o], m[2] += (*small)[o];
                                    }
                                const int ab = (m[1] - m[0]) / 16, cb = (m[1] - m[2]) / 16, ac = std::abs(m[0] - m[2]) / 16;
                                if (((ab > fl_region && cb > fl_region) || (ab < -fl_region && cb < -fl_region)) &&
                                    ac * 2 < std::min(std::abs(ab), std::abs(cb))) {
                                    region_hits++;
                                    if (std::abs(ab) > std::abs(region_peak)) region_peak = ab, region_at = (int)(ry * 16 + rx);
                                }
                            }
                    if (region_hits && flashes_left > 0)
                        logf("vk: region flash at present %lld: %d regions, peak %+d at region %d,%d", (long long)present_b, region_hits,
                             region_peak, region_at % 16, region_at / 16);
                    if (((hits >= fl_cells && tac * 2 < tab) || region_hits) && flashes_left > 0) {
                        flashes_left--;
                        logf("vk: flash at present %lld: %d of %u cells differ from both neighbours, %d brighter, peak %d, "
                             "cells %d,%d-%d,%d (now present %lld, texture frame %llu)", (long long)present_b, hits, W * H, up,
                             peak, minx, miny, maxx, maxy, (long long)presents, (unsigned long long)texture_frame_no());
                        const std::string base = std::string(shots) + "/flash_" + std::to_string(present_b);
                        auto a0 = pa, b0 = pb, c0 = px;
                        std::thread([a0, b0, c0, base] {
                            SetThreadDescription(GetCurrentThread(), L"agvk png");
                            write_png((base + "_a.png").c_str(), a0->data(), kShotW, kShotH);
                            write_png((base + "_b.png").c_str(), b0->data(), kShotW, kShotH);
                            write_png((base + "_c.png").c_str(), c0->data(), kShotW, kShotH);
                        }).detach();
                        if (dumps_left > 0) dumps_left--, dump_request(presents + 1);
                        static int records_left = 12;   // (RX_VK_FLASH_RECORD: the draws around it)
                        const uint64_t tf = (uint64_t)(present_b + (int64_t)texture_frame_no() - presents);
                        probe_log(tf);
                        if (records_left > 0) records_left--, draw_records_log(tf - 1, tf + 1), pass_traces_log(tf - 1, tf + 1);
                    }
                }
                sa = sb, pa = pb, sb = small, pb = px, present_b = at_present;
                if (at_present % 300) return;
            }
            std::string path;
            if (shots) {
                path = std::string(shots) + "/vk_" + std::to_string(1000000 + at_present).substr(1) + ".png";
            }
            int64_t draws_total = 0, draws_sk = 0, draws_di = 0, draws_pl = 0;
            draw_stats(&draws_total, &draws_sk, &draws_di, &draws_pl);
            const bool do_hos = is_hos;
            const int shot_idx = hos_idx;
            std::thread([px, path, at_present, do_hos, shot_idx, draws_total] {
                SetThreadDescription(GetCurrentThread(), L"agvk png");
                uint64_t sr = 0, sg = 0, sb = 0, sa = 0;
                const uint64_t npix = (uint64_t)kShotW * kShotH;
                const uint8_t* pdata = px->data();
                for (uint64_t i = 0; i < npix; i++) {
                    sr += pdata[i * 4 + 0];
                    sg += pdata[i * 4 + 1];
                    sb += pdata[i * 4 + 2];
                    sa += pdata[i * 4 + 3];
                }
                logf("vk: screenshot pixel stats: mean RGBA=(%.4f, %.4f, %.4f, %.4f)",
                     (double)sr / npix / 255.0, (double)sg / npix / 255.0,
                     (double)sb / npix / 255.0, (double)sa / npix / 255.0);
                if (!path.empty()) {
                    if (write_png(path.c_str(), px->data(), kShotW, kShotH))
                        logf("vk: present %lld written to %s", (long long)at_present, path.c_str());
                    else
                        logf("vk: present %lld NOT written: cannot open %s", (long long)at_present, path.c_str());
                }
                const char* hos_screenshot = std::getenv("HOS_SCREENSHOT");
                if (hos_screenshot && do_hos) {
                    char buf[1024];
                    if (strchr(hos_screenshot, '%')) {
                        snprintf(buf, sizeof buf, hos_screenshot, shot_idx);
                    } else {
                        const char* dot = strrchr(hos_screenshot, '.');
                        if (dot) {
                            int base_len = (int)(dot - hos_screenshot);
                            snprintf(buf, sizeof buf, "%.*s_%03d%s", base_len, hos_screenshot, shot_idx, dot);
                        } else {
                            snprintf(buf, sizeof buf, "%s_%03d.png", hos_screenshot, shot_idx);
                        }
                    }
                    write_png(buf, px->data(), kShotW, kShotH);
                    logf("vk: captured screenshot to %s (present %lld, total draws %lld)", buf, (long long)at_present, (long long)draws_total);
                    if (at_present == 1 && !strchr(hos_screenshot, '%')) {
                        write_png(hos_screenshot, px->data(), kShotW, kShotH);
                        logf("vk: captured clear color screenshot to %s", hos_screenshot);
                    }
                }
            }).detach();
        };
        if (pending.on && (shot || completed() >= pending.value)) take(pending.value, pending.presents, false, 0), pending.on = false;
        if (hos_shot) {
            take(value, presents, true, hos_shot_count++);
        } else if (shot && made_src && made_map) {
            take(value, presents, false, 0);
            char path[1024];
            snprintf(path, sizeof path, "%s/vk_%06lld_made.png", shots, (long long)presents);
            write_png(path, (const uint8_t*)made_map, kShotW, kShotH);
        } else if (shot) {
            pending = {true, value, presents};
        }
        log_frame_stats();
        ::agvk::validation_report();
    }
    if (dev.offscreen || interpolated) return;
    present_image(src, sw, sh, crop, direct_view);
}

} // namespace

// (afterglow) RX_VK_FRAMELOG=<file>: every frame shown, the game's and the made ones, as they go to the screen, 320x180, while
// <file>.go exists (scripts/framelog.py finds the flashes). Taken at the last step and written on a thread of its own, so
// that the game keeps its speed: a shot of every frame at 1280x720 held it at 30 fps, where the flashes may not show.
// A record: u64 time (ns), u32 sequence, u32 kind (0 the game's, 1 made), 320x180 RGBA.
void exposure_log_dump(const char* why);   // (vk_draw.cpp)
void probe_dump_all(const char* why);
bool probe_serial();
namespace {
constexpr uint32_t kLogW = 320, kLogH = 180;
const char* framelog_path() {
    static const char* p = getenv("RX_VK_FRAMELOG");
    return p;
}
struct LogSlot {
    VkBuffer buf = VK_NULL_HANDLE;
    VmaAllocation alloc = nullptr;
    void* map = nullptr;
    bool used = false;
    int64_t at = 0;
    uint32_t seq = 0, kind = 0;
};
LogSlot log_slots[3];
VkImage log_image = VK_NULL_HANDLE;
VmaAllocation log_image_alloc = nullptr;
std::mutex log_mu;
std::condition_variable log_cv;
std::deque<std::vector<uint8_t>> log_queue;
bool framelog_ready() {
    static int state = 0;
    if (state) return state > 0;
    state = -1;
    if (!framelog_path()) return false;
    VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ci.imageType = VK_IMAGE_TYPE_2D;
    ci.format = VK_FORMAT_R8G8B8A8_UNORM;
    ci.extent = {kLogW, kLogH, 1};
    ci.mipLevels = ci.arrayLayers = 1;
    ci.samples = VK_SAMPLE_COUNT_1_BIT;
    ci.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    if (!create_image(ci, log_image, log_image_alloc)) return false;
    for (LogSlot& l : log_slots)
        if (!create_buffer_cached((uint64_t)kLogW * kLogH * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT, l.buf, l.alloc, &l.map)) return false;
    std::thread([] {
        SetThreadDescription(GetCurrentThread(), L"agvk frame log");
        FILE* f = fopen(framelog_path(), "wb");
        for (;;) {
            std::vector<uint8_t> rec;
            {
                std::unique_lock lk(log_mu);
                log_cv.wait(lk, [] { return !log_queue.empty(); });
                rec = std::move(log_queue.front());
                log_queue.pop_front();
            }
            if (f) fwrite(rec.data(), 1, rec.size(), f), fflush(f);
        }
    }).detach();
    logf("vk: the frame log writes every frame shown to %s", framelog_path());
    state = 1;
    return true;
}
bool framelog_on() {
    static bool on = false;
    static int64_t next = 0;
    if (!framelog_path()) return false;
    const int64_t now = prof_now();
    if (now >= next) {
        next = now + 250000000;
        const std::string go = std::string(framelog_path()) + ".go";
        on = GetFileAttributesA(go.c_str()) != INVALID_FILE_ATTRIBUTES;
    }
    return on && framelog_ready();
}
void framelog_collect(int slot) {
    LogSlot& l = log_slots[slot];
    if (!l.used) return;
    l.used = false;
    std::vector<uint8_t> rec(16 + (size_t)kLogW * kLogH * 4);
    std::memcpy(rec.data(), &l.at, 8);
    std::memcpy(rec.data() + 8, &l.seq, 4);
    std::memcpy(rec.data() + 12, &l.kind, 4);
    std::memcpy(rec.data() + 16, l.map, (size_t)kLogW * kLogH * 4);
    {   // (a picture blown out to white: what the exposure was)
        const uint8_t* q = rec.data() + 16;
        uint64_t sum = 0;
        const size_t n = (size_t)kLogW * kLogH;
        for (size_t i = 0; i < n; i += 7) sum += q[i * 4 + 1];
        const uint64_t mean = sum / (n / 7 + 1);
        static uint64_t last_mean;
        if (mean > 225 && last_mean < 215 && l.kind == 0) {
            logf("vk: white frame: frame log sequence %u, present %lld, brightness %llu after %llu", l.seq, (long long)presents,
                 (unsigned long long)mean, (unsigned long long)last_mean);
            char line[700];
            int n2 = snprintf(line, sizeof line, "vk: white detail: textures made by present (now %lld):", (long long)made_ring_present);
            for (int k = 30; k >= 0 && n2 < 660; k--) {
                const int64_t at = made_ring_present - k;
                const uint64_t a = made_ring[(at - 1) & 31], b = made_ring[at & 31];
                if (b > a) n2 += snprintf(line + n2, sizeof line - n2, " -%d:%llu", k, (unsigned long long)(b - a));
            }
            logf("%s", line);
            exposure_log_dump("white frame");
            probe_dump_all("white frame");
        }
        if (l.kind == 0 && mean * 2 < last_mean && last_mean > 40) {   // (a picture gone dark for a frame, the HUD on it)
            static int dark_left = 6;
            if (dark_left > 0) {
                dark_left--;
                logf("vk: dark frame: frame log sequence %u, present %lld, brightness %llu after %llu", l.seq, (long long)presents,
                     (unsigned long long)mean, (unsigned long long)last_mean);
                char name[32];
                snprintf(name, sizeof name, "cond_%d.txt", dark_left);
                if (FILE* o = fopen(name, "w")) {
                    for (uint32_t i = 0; i < (1 << 15); i++) {
                        const CondNote& c = cond_ring[(cond_ring_at + i) % (1 << 15)];
                        if (c.addr)
                            fprintf(o, "%lld %#llx %d %llu %llu %d%c", (long long)c.present, (unsigned long long)c.addr, c.mode,
                                    (unsigned long long)c.x, (unsigned long long)c.y, c.on ? 1 : 0, 10);
                    }
                    fclose(o);
                }
                exposure_log_dump("dark frame");
                probe_dump_all("dark frame");
                pass_traces_log(texture_frame_no() - 7, texture_frame_no());
            }
        }
        if (l.kind == 0) last_mean = mean;
    }
    static const bool drop = getenv("RX_VK_FRAMELOG_DROP") != nullptr;
    if (drop) return;
    std::lock_guard lk(log_mu);
    if (log_queue.size() < 512) log_queue.push_back(std::move(rec));
    log_cv.notify_one();
}
} // namespace
std::atomic<uint32_t> present_kind{0};   // (vk_framegen.cpp: 1 while a made frame goes out)

// (afterglow) One thread in here at a time; the queue's own lock (dev.present_mu, the replay's submits take it too) is held only
// for the submit and the present. Held over vkAcquireNextImageKHR and the fence, it stopped the replay's submits for as long as
// the swapchain had no image free, twice a frame with frame interpolation.
std::mutex present_image_mu;
void present_image(VkImage src, uint32_t sw, uint32_t sh, const int crop[4], VkImageView view) {
    std::lock_guard lk(present_image_mu);
    if (const uint64_t want = dev.swap_resize.exchange(0, std::memory_order_acquire)) {   // (the window was resized: main's resize)
        std::lock_guard qk(dev.present_mu);
        create_swapchain((uint32_t)(want >> 32), (uint32_t)want);
    }
    menu_tick();
    Frame& f = frames[frame_index];
    const int log_slot = frame_index;
    frame_index = (frame_index + 1) % 3;
    vkWaitForFences(dev.device, 1, &f.done, VK_TRUE, UINT64_MAX);
    framelog_collect(log_slot);
    gprof_window_collect(log_slot);   // (RX_VK_GPU_PASSES / RX_VK_PASS_TIMING: the slot's last window present, its fence passed)
    uint32_t index = 0;
#ifdef _WIN32
    const uint64_t acquire_timeout = UINT64_MAX;
#else
    // (linux: a Wayland compositor gives no image back while the window cannot be seen: its screen asleep, another workspace. A wait
    // without end there held the presentation thread, and with it the game, until the screen came back. 100 ms, then the window is
    // taken as not shown: frames are not waited for and not shown, and the game goes on at its speed, as on Windows, until an image
    // comes back)
    static bool unseen = false;
    const uint64_t acquire_timeout = unseen ? 0 : 100000000ull;
#endif
    VkResult res = vkAcquireNextImageKHR(dev.device, dev.swapchain, acquire_timeout, f.acquired, VK_NULL_HANDLE, &index);
#ifndef _WIN32
    if (res == VK_TIMEOUT || res == VK_NOT_READY) {
        if (!unseen) logf("vk: the window is not shown (no image back in 100 ms): frames are not shown until it is");
        unseen = true;
        return;
    }
    if (unseen && (res == VK_SUCCESS || res == VK_SUBOPTIMAL_KHR)) {
        unseen = false;
        logf("vk: the window is shown again");
    }
#endif
    if (res == VK_ERROR_OUT_OF_DATE_KHR) {
        std::lock_guard qk(dev.present_mu);
        create_swapchain(dev.swap_extent.width, dev.swap_extent.height);
        return;
    }
    if (res != VK_SUCCESS && res != VK_SUBOPTIMAL_KHR) return;
    vkResetFences(dev.device, 1, &f.done);
    vkResetCommandPool(dev.device, f.pool, 0);
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(f.cmd, &bi);
    VkImage dst = dev.swap_images[index];
    full_barrier(f.cmd);   // (after the game's work for the frame: earlier submits on this queue)
    image_barrier(f.cmd, dst, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    gprof_window_begin(log_slot, f.cmd);   // (timed: the bars, the scale pass and the blit; after the full barrier: the game's work done)
    // (U7) HOS_MOVIE_PILLARBOX=1: a pre-rendered movie is drawn across the whole picture, so an ultrawide screen stretches it. Only
    // a movie is playing (host/nn_fs.c): such frames go in the middle 16:9, the scene keeps the whole width.
    static const bool pillarbox = getenv("HOS_MOVIE_PILLARBOX") && atoi(getenv("HOS_MOVIE_PILLARBOX")) != 0;
    // RX_VK_MOVIE_BOX: the film's draw is boxed inside the target (vk_draw.cpp), so pillarboxing the picture here as well
    // would squeeze it twice: the picture goes as it comes, the film's own side bars included.
    const bool movie_on = host && host->movie_active && host->movie_active() != 0;
    static uint64_t box_seen;
    static bool boxed_movie;
    if (!movie_on) boxed_movie = false;
    else if (movie_box_program() != 0 && movie_box_draws.load() != box_seen) boxed_movie = true;   // (it drew this movie)
    box_seen = movie_box_draws.load();
    const uint32_t dw = dev.swap_extent.width, dh = dev.swap_extent.height;
    const bool movie = pillarbox && movie_on && !boxed_movie && (uint64_t)dw * 9 > (uint64_t)dh * 16;
    const bool preserve_stretch = !movie && host && host->aspect_ratio && host->aspect_ratio() > 1.0f;
    PresentRect rect = present_rect(sw, sh, crop, dw, dh, preserve_stretch);
    static bool logged_movie;
    if (movie) {   // 16:9, centred, the bars cleared black below
        uint32_t w = (uint32_t)((uint64_t)dh * 16 / 9);
        if (w > dw) w = dw;
        rect = {(dw - w) / 2, 0, w ? w : 1, dh};
        if (!logged_movie) logf("vk: movie: pillarboxed %ux%u in %ux%u at present %lld (HOS_MOVIE_PILLARBOX)", rect.w, rect.h, dw, dh, (long long)presents);
    } else if (pillarbox && logged_movie) {
        logf("vk: movie: off, the picture as it comes (%ux%u) at present %lld", dw, dh, (long long)presents);
    }
    logged_movie = movie;
    const bool has_bars = rect.x || rect.y || rect.w != dev.swap_extent.width || rect.h != dev.swap_extent.height;
    if (has_bars) {
        const VkClearColorValue black{0.0f, 0.0f, 0.0f, 1.0f};
        const VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCmdClearColorImage(f.cmd, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1, &range);
        // The following blit overlaps the clear in the content rectangle.
        image_barrier(f.cmd, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    }
    const VkImage scaled = src && view ? framegen_scale(f.cmd, view, src, sw, sh, crop, rect.w, rect.h) : VK_NULL_HANDLE;
    if (scaled) {
        blit_crop_to_rect(f.cmd, scaled, rect.w, rect.h, nullptr, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, rect);
    } else if (src) {
        blit_crop_to_rect(f.cmd, src, sw, sh, crop, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, rect);
    } else {
        const VkClearColorValue black{};
        const VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCmdClearColorImage(f.cmd, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1, &range);
    }
    if (gprof_on()) {
        char l[160];
        snprintf(l, sizeof l, "window present %ux%u -> %ux%u window %ux%u (%s%s%s)", sw, sh, rect.w, rect.h, dev.swap_extent.width,
                 dev.swap_extent.height, scaled ? "scale pass + blit" : src ? "blit" : "clear", has_bars ? ", bars cleared" : "",
                 present_kind.load() ? ", a made frame" : "");
        gprof_window_end(log_slot, f.cmd, l);
    }
    if (src && framelog_on()) {
        static uint32_t seq;
        LogSlot& l = log_slots[log_slot];
        image_barrier(f.cmd, log_image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        blit_crop(f.cmd, src, sw, sh, crop, log_image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, kLogW, kLogH);
        image_barrier(f.cmd, log_image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        const VkBufferImageCopy c{0, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {kLogW, kLogH, 1}};
        vkCmdCopyImageToBuffer(f.cmd, log_image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, l.buf, 1, &c);
        l.used = true, l.at = prof_now(), l.seq = seq++, l.kind = present_kind.load();
    }
    {   // (M1b) the menu's bytes in the order this swapchain's image takes, logged once
        static bool said;
        const bool dst_rgba = swap_format_rgba(dev.swap_format);
        if (!said) said = true, logf("vk: the swapchain's image is %s: the menu's bytes as %s", swap_format_name(dev.swap_format),
                                     dst_rgba ? "R,G,B,A" : "B,G,R,A");
        menu_record(f.cmd, dst, log_slot, dev.swap_extent.width, dev.swap_extent.height, dev.swap_format, false);
    }
    image_barrier(f.cmd, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
    vkEndCommandBuffer(f.cmd);
    // after the image's acquisition. (Not on the timeline: one queue runs submits in order, and a wait for a value
    // another thread had counted but not yet submitted blocked the queue for good)
    VkSemaphoreSubmitInfo waits[1] = {{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO}};
    waits[0].semaphore = f.acquired;
    waits[0].stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    VkSemaphoreSubmitInfo signal{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO};
    signal.semaphore = dev.swap_rendered[index];
    signal.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    VkCommandBufferSubmitInfo cb{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO};
    cb.commandBuffer = f.cmd;
    VkSubmitInfo2 si{VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
    si.waitSemaphoreInfoCount = 1;
    si.pWaitSemaphoreInfos = waits;
    si.commandBufferInfoCount = 1;
    si.pCommandBufferInfos = &cb;
    si.signalSemaphoreInfoCount = 1;
    si.pSignalSemaphoreInfos = &signal;
    std::lock_guard qk(dev.present_mu);
    if (pend.size()) flush_reason = FR_PRESENT;
    queue_flush_locked();
    static int64_t presents_counted, st_flushes0, st_cbs0, r0[FR_COUNT];
    if (st_flushes && ++presents_counted % 120 == 0) {
        logf("vk: batched submits: %lld flushes, %.1f command buffers each, over 120 presents; by reason: poll %lld, wait %lld, "
             "slot %lld, present %lld, cap %lld, value %lld, worker %lld, other %lld", (long long)(st_flushes - st_flushes0),
             (double)(st_batched_cbs - st_cbs0) / std::max<int64_t>(1, st_flushes - st_flushes0),
             (long long)(st_reason[FR_POLL] - r0[FR_POLL]), (long long)(st_reason[FR_WAIT] - r0[FR_WAIT]),
             (long long)(st_reason[FR_SLOT] - r0[FR_SLOT]), (long long)(st_reason[FR_PRESENT] - r0[FR_PRESENT]),
             (long long)(st_reason[FR_CAP] - r0[FR_CAP]), (long long)(st_reason[FR_VALUE] - r0[FR_VALUE]),
             (long long)(st_reason[FR_WORKER] - r0[FR_WORKER]), (long long)(st_reason[FR_OTHER] - r0[FR_OTHER]));
        st_flushes0 = st_flushes, st_cbs0 = st_batched_cbs;
        std::memcpy(r0, st_reason, sizeof r0);
        if (submit_worker_on()) {   // (RX_VK_SUBMIT_WORKER: its queue submits, not in the replay time line's "queue submit")
            static int64_t wf0, wc0, wns0, aw0;
            const int64_t aw = pend.append_wait_ns.load();
            logf("vk: submit worker: %lld flushes, %.1f command buffers a flush, %.3f ms a frame; appends waited %.3f ms a frame",
                 (long long)(st_worker_flushes - wf0), (double)(st_worker_cbs - wc0) / std::max<int64_t>(1, st_worker_flushes - wf0),
                 (st_worker_ns - wns0) / 120.0 / 1e6, (aw - aw0) / 120.0 / 1e6);
            wf0 = st_worker_flushes, wc0 = st_worker_cbs, wns0 = st_worker_ns, aw0 = aw;
        }
    }
    queue_submit2(dev.queue, 1, &si, f.done, SUBMIT_WHY_SWAP);
    VkPresentInfoKHR pi{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
    pi.waitSemaphoreCount = 1;
    pi.pWaitSemaphores = &dev.swap_rendered[index];
    pi.swapchainCount = 1;
    pi.pSwapchains = &dev.swapchain;
    pi.pImageIndices = &index;
    res = vkQueuePresentKHR(dev.queue, &pi);
    if (res == VK_ERROR_OUT_OF_DATE_KHR || res == VK_SUBOPTIMAL_KHR)
        create_swapchain(dev.swap_extent.width, dev.swap_extent.height);
}


namespace {

void set_texture_pool_size(int) {}
bool queue_write_texels(const nvn_tex* t, unsigned level, unsigned layer0, const NVNcopyRegion* r, const uint8_t* src,
                        uint64_t row, uint64_t img);
bool write_texels_queued_in(uint64_t gpu, uint64_t size);
thread_local uint64_t read_no_catchup_gpu;   // (the texture this thread last read without a catch-up: its write-back may queue)
static void wait_texture_use(const nvn_tex* t) {
    uint64_t v = 0;
    if (t) {
        {
            unit_no_replay();
            std::lock_guard lk(replay_mu);
            UnitsExclusive units_ex;
            v = texture_last_value_at(t->gpu);
        }
        if (const uint64_t g = host->gpu_guest(t->gpu))
            v = std::max(v, memory_writeback_value(g, t->L.size, nullptr));
    }
    const uint64_t last_pushed = pushed.load();
    if (v > last_pushed) {
        finish();
    } else if (v > 0) {
        wait_queue_empty();
        wait_value(v);
    }
}
void read_texels(const nvn_tex* t, unsigned level, unsigned layer0, const NVNcopyRegion* r, uint8_t* dst, uint64_t row,
                 uint64_t img) {
    static const bool targeted = !getenv("RX_VK_READ_TEXELS_WAIT") || atoi(getenv("RX_VK_READ_TEXELS_WAIT")) != 0;
    // (afterglow) RX_VK_READ_TEXELS_NO_CATCHUP=1, with RX_VK_ASYNC: a small texture is read as the work done so far left
    // it (the ring's copy, else its memory), without the replay catching up first. Off by default.
    static const bool no_catchup_knob = getenv("RX_VK_READ_TEXELS_NO_CATCHUP") && atoi(getenv("RX_VK_READ_TEXELS_NO_CATCHUP")) != 0;
    const bool no_catchup = no_catchup_knob && async_on() && t && t->L.size <= 0x1000 &&
                            !write_texels_queued_in(t->gpu, t->L.size);   // (a queued write of it first: the catch-up)
    if (no_catchup) {
        read_no_catchup_gpu = t->gpu;
    } else if (targeted) {
        wait_texture_use(t);
    } else {
        finish();   // (what the submits before it wrote)
    }
    const auto lock_t0 = std::chrono::steady_clock::now();
    if (no_catchup) replay_mu_waiters++;   // (the replay thread lets this in between two jobs, as RX_VK_REPLAY_MU_FAIR)
    unit_no_replay();
    std::lock_guard lk(replay_mu);
    UnitsExclusive units_ex;
    if (no_catchup) {
        replay_mu_waiters--;
        static int64_t n;
        static double ms;
        ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - lock_t0).count();
        if (++n % 600 == 0) {
            logf("vk: RX_VK_READ_TEXELS_NO_CATCHUP: ReadTexels without a catch-up, the replay lock %.2f ms each (600 calls)", ms / 600.0);
            ms = 0;
        }
    }
    {   // (RX_VK_LOG_READ_TEXELS=1: the CPU reading textures back, 200 lines: are they ones the GPU wrote?)
        static const bool log_reads = getenv("RX_VK_LOG_READ_TEXELS") != nullptr;
        static int logged;
        if (log_reads && t && logged < 200) {
            logged++;
            Texture* tex = texture_get(t, false);
            logf("vk: ReadTexels %#llx %ux%ux%u NVN %#x level %u layer %u region (%d,%d,%d %dx%dx%d) row %llu: %s", (unsigned long long)t->gpu,
                 t->d.width, t->d.height, t->d.depth, t->d.format, level, layer0, r ? r->xoffset : 0, r ? r->yoffset : 0,
                 r ? r->zoffset : 0, r ? r->width : 0, r ? r->height : 0, r ? r->depth : 0, (unsigned long long)row,
                 !tex ? "no image" : tex->gpu_written ? (tex->released ? "rendered, finalized" : "RENDERED (guest memory is stale)")
                                                     : "uploaded");
        }
    }
    // (RX_VK_READ_TEXELS_FLUSH, on by default; =0 turns it off) a small texture the GPU wrote (an exposure ring slot the
    // CPU polls): its texels into its memory first, so the read below returns what the GPU shows and not stale bytes (lichii a831d50e)
    static const bool flush_reads = rb::on(getenv("RX_VK_READ_TEXELS_FLUSH"));
    if (flush_reads && t && t->L.size <= 0x1000) {
        // (RX_VK_READ_TEXELS_ASYNC: its texels were copied into the ring with the submission that wrote them, and that is
        // done by now: from the mapping. 0: no copy ready, so the read-back below, which submits and waits)
        if (texture_flush_from_ring(t) != 1 && !no_catchup) texture_flush_for_cpu(t, true, true);
    }
    texture_read_texels(t, level, layer0, r, dst, row, img, false);
}
/// (host: virtual pages [gpu, gpu + size) are about to be unmapped or remapped) what the GPU wrote into textures there
/// goes into their memory first, as on the console, where it is there all along (vk_texture.cpp, texture_flush_to_guest)
bool replay_behind();
void vmap_changing(uint64_t gpu, uint64_t size) {
    if (!size) return;
    static const bool log_calls = getenv("RX_VK_LOG_VMAP_CHANGING") != nullptr;   // (each call, 300 lines)
    static std::atomic<int> logged{0};
    // (the list of GPU-written textures is complete only once the replay has caught up: MK World unmaps a tile's pool
    // a frame or two after it submitted the drawing, which the replay may not have recorded yet)
    const bool listed = texture_gpu_written_in(gpu, size);
    bool behind = false, listed_after = listed;
    if (!listed) {
        behind = replay_behind();
        if (behind) {
            wait_queue_empty();
            listed_after = texture_gpu_written_in(gpu, size);
        }
    }
    if (log_calls && logged++ < 300)
        logf("vk: vmap changing %#llx..%#llx: listed %d, replay behind %d, listed after %d", (unsigned long long)gpu,
             (unsigned long long)(gpu + size), (int)listed, (int)behind, (int)listed_after);
    if (!listed_after) return;
    wait_queue_empty();   // (the work the game recorded before: submitted)
    unit_no_replay();
    std::lock_guard lk(replay_mu);
    UnitsExclusive units_ex;
    const int n = texture_flush_to_guest(gpu, size);
    if (log_calls && logged < 300) logf("vk: vmap changing %#llx: %d written back", (unsigned long long)gpu, n);
}
void write_texels(const nvn_tex* t, unsigned level, unsigned layer0, const NVNcopyRegion* r, const uint8_t* src,
                  uint64_t row, uint64_t img) {
    // (afterglow) RX_VK_WRITE_TEXELS_FLUSH=1: what the GPU wrote into the texture goes into its memory before the CPU's write.
    // The write below lands in guest memory and makes the whole texture upload again from there; the GPU's texels never
    // reached that memory, so a clear's zeros were replaced by what it held before. The game's text cache is cleared on the
    // GPU and its glyphs written with WriteTexelsStrided: after a language change the old language's glyphs came back
    // around the new ones (README: "overlapping ghost letters"; at a start in that language its memory is still zero). On
    // the console the clear is in memory and the write changes only its region. Off by default; RX_VK_LOG_WRITE_TEXELS=1
    // only logs such writes (40 lines). The replay catches up first, so a clear the game submitted before is known.
    static const bool flush_first = getenv("RX_VK_WRITE_TEXELS_FLUSH") && atoi(getenv("RX_VK_WRITE_TEXELS_FLUSH")) != 0;
    static const bool log_over = getenv("RX_VK_LOG_WRITE_TEXELS") != nullptr;
    if (queue_write_texels(t, level, layer0, r, src, row, img)) return;   // (RX_VK_WRITE_TEXELS_QUEUE)
    if (flush_first && replay_behind()) wait_queue_empty();
    static const bool targeted = !getenv("RX_VK_WRITE_TEXELS_WAIT") || atoi(getenv("RX_VK_WRITE_TEXELS_WAIT")) != 0;
    if (targeted) {
        wait_texture_use(t);
    } else {
        finish();   // (after the submits before it read the texture)
    }
    unit_no_replay();
    std::lock_guard lk(replay_mu);
    UnitsExclusive units_ex;
    if (flush_first || log_over) texture_flush_for_cpu(t, flush_first, false);
    texture_read_texels(t, level, layer0, r, const_cast<uint8_t*>(src), row, img, true);
}
void stats(int64_t* draws, int64_t* skipped, int64_t* pipelines) {
    int64_t v[4] = {0, 0, 0, 0};
    draw_stats(&v[0], &v[1], &v[2], &v[3]);
    if (draws) *draws = v[0];
    if (skipped) *skipped = v[1];
    if (pipelines) *pipelines = v[3];
}
void register_texture_locked(int id, const nvn_tex* t, const nvn_view* v) { register_texture(id, t, v); }
void do_program_released(const nvn_prog* p) {
    unit_no_replay();
    std::lock_guard lk(replay_mu);
    UnitsExclusive units_ex;   // (the replay may be translating it)
    program_released(p);
}

// ---- the replay thread (RX_VK_ASYNC=0: none) ----
// The game's submits and presents are queued and replayed by a thread of the back end's own, so the game's thread
// (MKW's Presentation Thread, 70% busy replaying before) goes on with its frame while the last one is recorded. As on
// the console, where the GPU reads the commands and the memory they name after the submit: the host resolves the
// deferred bindings at the submit and keeps the recordings until rx_nvn_replayed() passes them (nvn_native.c), and
// a fence value is handed out at the submit, signalled when the replay's submission completes. At most two presents
// wait: the game is held at that when the replay falls behind. Finalized textures and programs are queued too, in
// order with the work that may still use them.
enum JobKind { JOB_SUBMIT, JOB_PRESENT, JOB_TEXTURE_RELEASED, JOB_PROGRAM_RELEASED, JOB_REGISTER_TEXTURE, JOB_REGISTER_SAMPLER,
               JOB_EVENT_SIGNAL, JOB_WRITE_TEXELS };
struct Job {
    JobKind kind;
    std::vector<uint64_t> handles;
    nvn_tex tex;
    bool has_tex = false;
    int id = 0;                 // (a registration's slot, its view and sampler)
    nvn_view view{};
    bool has_view = false;
    nvn_samp_par samp{};
    uint64_t ev_gpu = 0;        // (a CPU signal: the event and its value)
    uint32_t ev_value = 0;
    uint64_t value = 0;         // (a submit's or present's timeline value: its fence, handed out as it came)
    uint64_t queue = 0;         // (a submit's queue)
    int crop[4] = {0, 0, 0, 0};
    bool has_crop = false;
    nvn_prog prog;
    std::vector<uint8_t> texels;   // (a WriteTexels: its bytes, region and strides)
    NVNcopyRegion region{};
    unsigned level = 0, layer0 = 0;
    uint64_t row = 0, img = 0;
    std::chrono::steady_clock::time_point queued;
};
std::mutex wq_mu;
std::vector<std::pair<uint64_t, uint64_t>> wq_ranges;   // (queued WriteTexels not yet done: their textures' pages)
std::mutex q_mu;
std::condition_variable q_cv, q_space, q_idle;
std::deque<Job> q_jobs;
int q_presents = 0;
bool q_busy = false;
int presents_ahead() {   // (RX_VK_PRESENTS_AHEAD=<n>: how many presents the game may hand over ahead of the replay)
    static const int n = std::clamp(getenv("RX_VK_PRESENTS_AHEAD") ? atoi(getenv("RX_VK_PRESENTS_AHEAD")) : 2, 1, 8);
    return n;
}

bool async_on() {
    // (afterglow: off by default. OoT rewrites double-buffered data right after a submit with no fence, which lands
    // inside a replay running behind (TotK Recomp's reason to replay on the submitting thread): whole-screen white or
    // black frames, 28 per 1000 gameplay frames, against 1.3 synchronous, at the same frame rate. RX_VK_ASYNC=1: on)
    static const bool on = getenv("RX_VK_ASYNC") && atoi(getenv("RX_VK_ASYNC")) != 0;
    return on;
}

void replay_thread_main() {
    SetThreadDescription(GetCurrentThread(), L"agvk replay");
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
    // (on the core the host keeps free of the game's threads, hos_reserved_cpus: its last physical one)
    if (host->reserved_cpus) {
        if (const uint64_t m = host->reserved_cpus()) {
            SetThreadAffinityMask(GetCurrentThread(), (DWORD_PTR)m);
            logf("vk: the replay thread runs on logical processors %#llx, kept from the game's threads", (unsigned long long)m);
        }
    }
    for (;;) {
        Job j;
        bool have = false;
        {
            std::unique_lock lk(q_mu);
            if (blocked_n.load())   // (a queue stopped at a wait: the next job, or on without it after a while)
                q_cv.wait_until(lk, blocked_since + std::chrono::milliseconds(hold_ms()),
                                [] { return !q_jobs.empty() || drain_waiters.load() > 0; });
            else
                q_cv.wait(lk, [] { return !q_jobs.empty(); });
            if (!q_jobs.empty()) j = std::move(q_jobs.front()), q_jobs.pop_front(), have = true;
            q_busy = true;
        }
        if (blocked_n.load()) {   // (stopped ones: on now when another thread waits for the replay, or stopped too long)
            if (!have && drain_waiters.load() > 0) drain(2);   // (the jobs before its wait done)
            else if (std::chrono::steady_clock::now() >= blocked_since + std::chrono::milliseconds(hold_ms())) drain(3);
        }
        if (!have) {
            update_blocked();
            std::lock_guard lk(q_mu);
            q_busy = false;
            if (q_jobs.empty() && !blocked_n.load()) q_idle.notify_all();
            continue;
        }
        // (RX_VK_TIMELINE: one frame's jobs every 240 presents: when the game handed each over, how long it waited
        // for the replay thread, how long it took, its draws; the present's time is 0)
        static const bool timeline = getenv("RX_VK_TIMELINE") != nullptr;
        static const bool timeline_late = timeline && atoi(getenv("RX_VK_TIMELINE")) >= 2;
        const auto t_start = std::chrono::steady_clock::now();
        int64_t d0 = 0, x;
        if (timeline) draw_stats(&d0, &x, &x, &x);
        while (replay_mu_waiters.load(std::memory_order_acquire) > 0) std::this_thread::yield();   // (RX_VK_REPLAY_MU_FAIR)
        switch (j.kind) {
        case JOB_SUBMIT:
            hand_wait_replay(j.handles);
            submit_job(j.handles, j.value, j.queue);
            break;
        case JOB_PRESENT:   // (the frame's work whole before it is shown)
            drain(0);
            present_value = j.value;
            do_present(j.has_tex ? &j.tex : nullptr, j.has_crop ? j.crop : nullptr);
            break;
        case JOB_TEXTURE_RELEASED:   // (after the stopped work that may use it)
            drain(1);
            do_texture_released(&j.tex);
            reg_applied.fetch_add(1, std::memory_order_release);
            break;
        case JOB_PROGRAM_RELEASED:
            drain(1);
            do_program_released(&j.prog);
            break;
        case JOB_REGISTER_TEXTURE:
            register_texture_copy(j.id, j.tex, j.has_view ? &j.view : nullptr);
            unit_slot_applied(j.id);
            reg_applied.fetch_add(1, std::memory_order_release);
            break;
        case JOB_REGISTER_SAMPLER:
            register_sampler_copy(j.id, j.samp);
            reg_applied.fetch_add(1, std::memory_order_release);
            break;
        case JOB_EVENT_SIGNAL:   // (the CPU set an event: the stopped ones may go on)
            ev_values[j.ev_gpu] = j.ev_value;
            burst_begin(0);
            schedule();
            burst_end();
            break;
        case JOB_WRITE_TEXELS: {   // (after the work recorded before it, which may read the texture as it was)
            drain(1);
            static const bool flush_first = getenv("RX_VK_WRITE_TEXELS_FLUSH") && atoi(getenv("RX_VK_WRITE_TEXELS_FLUSH")) != 0;
            {
                unit_no_replay();
                std::lock_guard lk(replay_mu);
                UnitsExclusive units_ex;
                if (flush_first) texture_flush_for_cpu(&j.tex, true, false);
                texture_read_texels(&j.tex, j.level, j.layer0, &j.region, j.texels.data(), j.row, j.img, true);
            }
            std::lock_guard lk(wq_mu);
            for (size_t i = 0; i < wq_ranges.size(); i++)
                if (wq_ranges[i].first == j.tex.gpu) { wq_ranges.erase(wq_ranges.begin() + i); break; }
            break;
        }
        }
        update_blocked();
        if (j.kind == JOB_PRESENT && presents % 3600 == 0) log_order_stats();
        if (timeline && (j.kind == JOB_SUBMIT || j.kind == JOB_PRESENT)) {
            struct T { char k; double q, s, e; int64_t d; size_t h; };
            static std::vector<T> frame;
            const auto t_end = std::chrono::steady_clock::now();
            int64_t d1 = 0;
            draw_stats(&d1, &x, &x, &x);
            auto ms = [](auto a) { return std::chrono::duration<double, std::milli>(a.time_since_epoch()).count(); };
            frame.push_back({j.kind == JOB_SUBMIT ? 's' : 'p', ms(j.queued), ms(t_start), ms(t_end), d1 - d0, j.handles.size()});
            if (j.kind == JOB_PRESENT) {
                // (RX_VK_TIMELINE=2: also every frame handed over 20 ms or more after the last one, 200 of them)
                static double last_q = 0;
                static int late_logged = 0;
                const double q_now = frame.back().q;
                const bool late = timeline_late && last_q && q_now - last_q >= 20.0 && late_logged < 200;
                if (late) late_logged++;
                last_q = q_now;
                if (presents % 240 == 0 || late) {
                    const double base = frame.back().q;
                    char line[2048];
                    int n = snprintf(line, sizeof line, "vk: timeline%s (ms from the present's hand-over):",
                                     late ? " of a late frame" : "");
                    for (const T& t : frame)
                        if (n < 1900)
                            n += snprintf(line + n, sizeof line - n, " %c q%+.1f s%+.1f e%+.1f %lldd %zuh;", t.k, t.q - base,
                                          t.s - base, t.e - base, (long long)t.d, t.h);
                    logf("%s", line);
                }
                frame.clear();
            }
        }
        std::lock_guard lk(q_mu);
        if (j.kind == JOB_PRESENT) q_presents--, q_space.notify_all();
        q_busy = false;
        if (q_jobs.empty() && !blocked_n.load()) q_idle.notify_all();
    }
}

void enqueue(Job&& j) {
    j.queued = std::chrono::steady_clock::now();
    std::unique_lock lk(q_mu);
    static bool started;
    if (!started) {
        started = true;
        std::thread(replay_thread_main).detach();
        logf("vk: the replay runs on a thread of its own (RX_VK_ASYNC=0: on the submitting thread)");
    }
    if (j.kind == JOB_PRESENT) {
        q_space.wait(lk, [] { return q_presents < presents_ahead(); });
        q_presents++;
    }
    if (j.kind == JOB_SUBMIT || j.kind == JOB_PRESENT) j.value = ++q_values;
    q_jobs.push_back(std::move(j));
    q_cv.notify_one();
}

/// (afterglow) RX_VK_WRITE_TEXELS_QUEUE=1, with RX_VK_ASYNC: a WriteTexels into a texture of 512 bytes or less is copied and done by the
/// replay thread in the order of the submits, and the caller does not wait for the replay. Off by default.
bool queue_write_texels(const nvn_tex* t, unsigned level, unsigned layer0, const NVNcopyRegion* r, const uint8_t* src,
                        uint64_t row, uint64_t img) {
    static const bool on = getenv("RX_VK_WRITE_TEXELS_QUEUE") && atoi(getenv("RX_VK_WRITE_TEXELS_QUEUE")) != 0;
    if (!on || !async_on() || !t || !t->gpu || !r || !src || t->L.size > 0x200) return false;
    if (t->gpu != read_no_catchup_gpu) return false;   // (only the read-then-write-back of one slot: nothing draws from it on the CPU's word)   // (later submits read their own captures of larger ones)
    int bw = 1, bh = 1;
    const int bpb = nvn_block_size(t->d.format, &bw, &bh);
    if (bpb <= 0) return false;
    const uint64_t w = (uint64_t)(std::max(0, r->width) + bw - 1) / bw, h = (uint64_t)(std::max(0, r->height) + bh - 1) / bh;
    const uint64_t pitch = row ? row : w * bpb, image = img ? img : pitch * h;
    const uint64_t bytes = image * (uint64_t)std::max(1, r->depth);
    if (!bytes || bytes > (1u << 20)) return false;
    Job j;
    j.kind = JOB_WRITE_TEXELS;
    j.tex = *t, j.has_tex = true;
    j.level = level, j.layer0 = layer0, j.region = *r, j.row = row, j.img = img;
    j.texels.assign(src, src + bytes);
    {
        std::lock_guard lk(wq_mu);
        wq_ranges.push_back({t->gpu, std::max<uint64_t>(t->L.size, 1)});
    }
    static int64_t n, all_bytes;
    all_bytes += (int64_t)bytes;
    if (n++ < 4 || n % 600 == 0)
        logf("vk: RX_VK_WRITE_TEXELS_QUEUE: WriteTexels %#llx %ux%u NVN %#x level %u region (%d,%d %dx%d) %llu bytes queued "
             "(%lld in all, %lld KB)", (unsigned long long)t->gpu, t->d.width, t->d.height, t->d.format, level, r->xoffset,
             r->yoffset, r->width, r->height, (unsigned long long)bytes, (long long)n, (long long)(all_bytes >> 10));
    enqueue(std::move(j));
    return true;
}
bool write_texels_queued_in(uint64_t gpu, uint64_t size) {
    std::lock_guard lk(wq_mu);
    for (const auto& w : wq_ranges)
        if (w.first < gpu + std::max<uint64_t>(size, 1) && gpu < w.first + w.second) return true;
    return false;
}

void wait_queue_empty() {
    if (!async_on()) {
        // A catch-up (a queue finish, a CPU read back of what the GPU wrote, a pool remapped) used to force every queue
        // stopped at an event wait past it. The work those waits are for is mostly not submitted yet (the waiting thread is the one
        // that submits it), so the stopped submission went on without it and its lit passes read what that work makes before it
        // was made: the scene black, or grey, or blown out for a frame, every other frame for seconds at a time in Kokiri Forest
        // once the game ran at 60 fps (at 4-8 fps the work had always come first). Measured over 70 s of Kokiri gameplay: 10000-
        // 40000 waits gone past and 250-1100 flashing frames before, ~300 and ~65 now, 60 fps either way. A catch-up now lets on the
        // waits that are met; what stays stopped goes on with its own queue's work, a present, or sync_watch's hold_ms as before.
        // RX_VK_CATCHUP_FORCE=1: forced, as before.
        static const bool force = getenv("RX_VK_CATCHUP_FORCE") != nullptr;
        if (force) return sync_drain(2);
        if (!blocked_n.load()) return;
        std::lock_guard lk(sync_order_mu);
        burst_begin(0);
        schedule();
        burst_end();
        update_blocked();
        return;
    }
    std::unique_lock lk(q_mu);
    drain_waiters++;   // (stopped submissions go on now: replay_thread_main)
    q_cv.notify_all();
    q_idle.wait(lk, [] { return q_jobs.empty() && !q_busy && blocked_n.load() == 0; });
    drain_waiters--;
}
/// (work handed to the replay thread and not yet recorded)
bool replay_behind() {
    if (!async_on()) return blocked_n.load() > 0;
    std::lock_guard lk(q_mu);
    return !q_jobs.empty() || q_busy || blocked_n.load() > 0;
}

std::mutex submit_order_mu;   // (captures and submits queued in the same order)
void submit_q(const uint64_t* handles, int n, uint64_t queue) {
    // (RX_VK_EXIT_IDLE: the window is closing; take no more work, the host is about to wait for the GPU)
    if (exit_idle.load(std::memory_order_relaxed)) return;
    hand_settle(handles, std::max(n, 0));   // (RX_VK_UNITS_HAND: before any lock and the capture)
    if (!async_on()) {
        std::lock_guard order(sync_order_mu);
        // (the replay here is on the submitting thread, but the game's other threads go on writing their next frames: a pool
        // synced from guest memory later in the frame read those. The capture is taken here too)
        // (EvilOOT) on by default: without it every mirror sync read guest memory as it was at the replay, the game's later
        // frames. OoT's GPU culling alternates two list sets: every other frame its setup read the next frame's records,
        // counted into the other set, and the foliage, grass, characters and particles of that frame were never drawn.
        // With it the syncs take the submits' captures, as the console's GPU sees its memory. RX_VK_SYNC_CAPTURE=0: off.
        static const bool capture = !getenv("RX_VK_SYNC_CAPTURE") || atoi(getenv("RX_VK_SYNC_CAPTURE")) != 0;
        if (capture) memory_capture_submit();
        // (RX_VK_SUBMIT_DELAY_US=<us> (a test): a console's GPU starts later than this replay does. Does what a submission reads
        // arrive just after it, from the game's other threads?)
        static const int delay_us = getenv("RX_VK_SUBMIT_DELAY_US") ? atoi(getenv("RX_VK_SUBMIT_DELAY_US")) : 0;
        if (delay_us) {
            const auto until = std::chrono::steady_clock::now() + std::chrono::microseconds(delay_us);
            while (std::chrono::steady_clock::now() < until) std::this_thread::yield();
        }
        if (sync_waits_on()) {
            static std::once_flag watch;
            std::call_once(watch, [] { std::thread(sync_watch).detach(); });
            std::vector<uint64_t> h(handles, handles + std::max(n, 0));
            const uint64_t value = ++q_values;
            if (queue) {
                q_last[queue] = value;
                value_queue[value] = queue;
                while (value_queue.size() > 8192) value_queue.erase(value_queue.begin());
            }
            submit_job(h, value, queue);
            update_blocked();
            return;
        }
        return do_submit(handles, n);
    }
    std::lock_guard lk(submit_order_mu);
    memory_capture_submit();   // (the pages as they are now, on the game's thread: vk_memory.cpp)
    Job j{JOB_SUBMIT};
    j.handles.assign(handles, handles + std::max(n, 0));
    j.queue = queue;
    enqueue(std::move(j));
}
void submit(const uint64_t* handles, int n) {
    submit_q(handles, n, 0);
}
void present(const nvn_tex* t, const int crop[4]) {
    if (!async_on()) {
        std::lock_guard order(sync_order_mu);
        if (sync_waits_on()) {
            drain(0);   // (the frame's work whole before it is shown)
            update_blocked();
            present_value = ++q_values;
            return do_present(t, crop);
        }
        return do_present(t, crop);
    }
    Job j{JOB_PRESENT};
    if (t) j.tex = *t, j.has_tex = true;
    if (crop) std::memcpy(j.crop, crop, sizeof j.crop), j.has_crop = true;
    enqueue(std::move(j));
}
void texture_released_of(const nvn_tex* t) {
    if (!t) return;
    tex_pages_add(t, -1);
    if (!async_on()) {
        // (PR 430: after the stopped work that may use it, when it goes on. The lock is held_mu, only while queues are
        // stopped: sync_order_mu, taken on every release, made the thread finalizing textures (OptimizeChangeBank) wait for whole
        // submissions being replayed under it, 45% of its time in Kokiri. A release just after the stopped work went on waits
        // for the next update_blocked: the next submit or present)
        if (hold_releases() && sync_waits_on() && blocked_n.load()) {
            {
                std::lock_guard hl(held_mu);
                held_tex_releases.push_back(*t);
            }
            if (++st_held_releases % 2000 == 1) logf("vk: releases kept for stopped work: %lld", (long long)st_held_releases.load());
            return;
        }
        sync_drain(1);   // (after the stopped work that may use it)
        return do_texture_released(t);
    }
    Job j{JOB_TEXTURE_RELEASED};
    reg_issued.fetch_add(1, std::memory_order_release);
    j.tex = *t, j.has_tex = true;
    enqueue(std::move(j));
}
void program_released_locked(const nvn_prog* p) {
    if (!p) return;
    if (!async_on()) {
        if (hold_releases() && sync_waits_on() && blocked_n.load()) {   // (PR 430: as texture releases, on held_mu)
            {
                std::lock_guard hl(held_mu);
                held_prog_releases.push_back(*p);
            }
            st_held_releases++;
            return;
        }
        sync_drain(1);
        return do_program_released(p);
    }
    Job j{JOB_PROGRAM_RELEASED};
    j.prog = *p;
    enqueue(std::move(j));
}
// ---- texture and sampler registrations: in order with the submits ----
// A registration took effect at once, on the game's thread, while the replay recorded submits up to two presents
// older: the game, which registers the slots of its next frames as it builds them (sets of render targets at each
// dynamic-resolution step), had the frame being recorded sample the next ones' textures, of another size: its
// picture went to pieces below or above a line (edges clamped into stripes, the sky's or fog's colour, the shadows
// dark) for a frame, with the size changes (every few frames when the resolution swung). Now they are jobs, applied
// where the game made them among its submits, as finalized textures already were. RX_VK_REGISTER_AT_ONCE=1: as before.
bool register_at_once() {
    static const bool v = getenv("RX_VK_REGISTER_AT_ONCE") != nullptr;
    return v;
}
void register_texture_queued(int id, const nvn_tex* t, const nvn_view* v) {
    if (!async_on() || register_at_once()) return register_texture_locked(id, t, v);
    if (id < 0 || id >= (1 << 20) || !t) return;
    t = (const nvn_tex*)descriptor_ok(t, sizeof(nvn_tex));
    if (!t) return;
    v = (const nvn_view*)descriptor_ok(v, sizeof(nvn_view));
    Job j{JOB_REGISTER_TEXTURE};
    unit_slot_issued(id, *t, v);
    reg_issued.fetch_add(1, std::memory_order_release);
    j.id = id, j.tex = *t;
    if (v) j.view = *v, j.has_view = true;
    enqueue(std::move(j));
}
void event_signal_queued(uint64_t gpu, uint32_t value) {
    if (!async_on()) {
        std::lock_guard lk(ev_cpu_mu);
        ev_cpu_pending.emplace_back(gpu, value);
        ev_cpu_any.store(true, std::memory_order_release);
        return;   // (sync_watch or the next submit lets the stopped ones on: not this thread, ~1.7 ms a frame of the critical path)
    }
    Job j{JOB_EVENT_SIGNAL};
    j.ev_gpu = gpu, j.ev_value = value;
    enqueue(std::move(j));
}
void register_sampler_queued(int id, const nvn_samp_par* p) {
    if (!async_on() || register_at_once()) return register_sampler(id, p);
    if (id < 0 || id >= (1 << 12) || !p) return;
    p = (const nvn_samp_par*)descriptor_ok(p, sizeof(nvn_samp_par));
    if (!p) return;
    Job j{JOB_REGISTER_SAMPLER};
    reg_issued.fetch_add(1, std::memory_order_release);
    j.id = id, j.samp = *p;
    enqueue(std::move(j));
}
uint64_t fence() { return async_on() || sync_waits_on() ? q_values.load() : pushed.load(); }
uint64_t get_pushed() { return fence(); }

} // namespace

bool replay_start() {
    menu_init();
    if (!memory_init() || !vma_init(instance_proc())) return false;
    VkSemaphoreTypeCreateInfo ti{VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO};
    ti.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
    VkSemaphoreCreateInfo tsi{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    tsi.pNext = &ti;
    if (vkCreateSemaphore(dev.device, &tsi, nullptr, &timeline) != VK_SUCCESS) return false;
    if (vkCreateSemaphore(dev.device, &tsi, nullptr, &batch_tl) != VK_SUCCESS) batch_tl = VK_NULL_HANDLE;
    if (vkCreateSemaphore(dev.device, &tsi, nullptr, &rec_timeline) != VK_SUCCESS) rec_timeline = VK_NULL_HANDLE;
    VkCommandPoolCreateInfo pi{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    pi.queueFamilyIndex = dev.queue_family;
    pi.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
    VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    int slot = 0;
    for (Recording& r : recordings) {
        r.slot = slot++;
        VkFenceCreateInfo rfi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        if (vkCreateFence(dev.device, &rfi, nullptr, &r.fence) != VK_SUCCESS) return false;
        if (vkCreateCommandPool(dev.device, &pi, nullptr, &r.pool) != VK_SUCCESS) return false;
        if (vkCreateCommandPool(dev.device, &pi, nullptr, &r.upload_pool) != VK_SUCCESS) return false;
        ai.commandPool = r.pool;
        ai.commandBufferCount = 1;
        vkAllocateCommandBuffers(dev.device, &ai, &r.cmd);
        ai.commandPool = r.upload_pool;
        vkAllocateCommandBuffers(dev.device, &ai, &r.upload);
    }
    if (!units_init(pi)) return false;
    ai.commandBufferCount = 1;
    for (Frame& f : frames) {
        if (vkCreateCommandPool(dev.device, &pi, nullptr, &f.pool) != VK_SUCCESS) return false;
        ai.commandPool = f.pool;
        vkAllocateCommandBuffers(dev.device, &ai, &f.cmd);
        VkFenceCreateInfo fi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        fi.flags = VK_FENCE_CREATE_SIGNALED_BIT;
        vkCreateFence(dev.device, &fi, nullptr, &f.done);
        VkSemaphoreCreateInfo si{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        vkCreateSemaphore(dev.device, &si, nullptr, &f.acquired);
    }
    logf("vk: submit diag %s (RX_VK_SUBMIT_DIAG=1: every vkQueueSubmit2 timed, a call and its reason)",
         submit_diag ? "on" : "off");
    logf("vk: replay ready (%s; push descriptors %s (%u), extended dynamic state 3 %s, custom border colours %s)",
         dev.offscreen ? "offscreen" : "window", dev.push_descriptor ? "yes" : "no", dev.max_push_descriptors,
         dev.eds3_blend ? "yes" : "no", dev.custom_border_color ? "yes" : "no");
    return true;
}

// (the window closed while the GPU was mid-frame - stop taking submissions, then wait for the work already queued,
// bounded: whatever the GPU is doing, the exit goes on after the timeout. RX_VK_EXIT_IDLE=0: off, returns at once.)
static bool exit_idle_on() {   // (on by default, RX_VK_EXIT_IDLE=0 turns it off)
    static const bool on = [] { const char* v = getenv("RX_VK_EXIT_IDLE"); return !v || strcmp(v, "0"); }();
    return on;
}
int renderer_idle(uint64_t timeout_ns) {
    submit_worker_stop(std::min<uint64_t>(timeout_ns, 500000000ull));   // (RX_VK_SUBMIT_WORKER: it sends what it holds, then ends)
    if (!exit_idle_on()) return 1;
    exit_idle.store(true, std::memory_order_relaxed);
    const uint64_t f = fence();
    const int idle = !f || wait(f, timeout_ns);
    pipeline_cache_exit_save();   // (afterglow: the pipelines built since the last save, before the process ends)
    return idle;
}

void fill_replay_table(AgVkRenderer& t) {
    t.stats = stats;
    t.nvn_submit = submit;
    t.nvn_submit_q = submit_q;
    t.nvn_fence_q = fence_q;
    t.nvn_fence = fence;
    t.nvn_pushed = get_pushed;
    t.nvn_replayed = get_replayed_kept;
    t.nvn_wait = wait;
    t.wait_writebacks_reading = wait_writebacks_reading;
    t.nvn_finish = finish;
    t.idle = renderer_idle;
    t.nvn_present = present;
    t.nvn_register_texture = register_texture_queued;
    t.nvn_event_signal = event_signal_queued;
    t.option = [](int id) -> int {   // (the ids are the host's: 0 the game's time, 1 the menu, 4 the controllers, 6-8 the mouse, 16-17 the camera)
        if (id == 1) {
            if (menu_is_open()) return 1;
#ifdef _WIN32
            static const bool scripted = getenv("HOS_INPUT_SCRIPT") != nullptr || getenv("HOS_INPUT_LIVE") != nullptr;
            if (!scripted) {
                extern HWND app_window();
                const HWND mw = app_window();
                const HWND fg = GetForegroundWindow();
                if (mw && fg && fg != mw) {
                    const LONG_PTR ex = GetWindowLongPtrA(fg, GWL_EXSTYLE);
                    if ((ex & (WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE)) == 0) return 1;
                }
            }
#endif
            return 0;
        }
        return id == 0 ? opts.realtime : id == 4 ? opts.pad_background : id == 6 ? opts.mouse_native :
               id == 7 ? opts.mouse_sens : id == 8 ? opts.mouse_invert : id == 16 ? opts.invert_cam_x : id == 17 ? opts.invert_cam_y : 0;
    };
    t.option_set = menu_option_set;
    t.nvn_register_sampler = register_sampler_queued;
    t.nvn_set_texture_pool_size = set_texture_pool_size;
    t.nvn_texture_released = texture_released_of;
    t.nvn_program_released = program_released_locked;
    t.nvn_read_texels = read_texels;
    t.nvn_write_texels = write_texels;
    t.nvn_invalidate = invalidate;
    t.nvn_invalidate_texels = invalidate_texels;
    t.nvn_pool_created = memory_pool_created;
    t.guest_imported = memory_guest_imported;
    t.nvn_vmap_changing = vmap_changing;
    t.nvn_texture_created = texture_created_of;
    t.nvn_program_set = program_ahead;
}

std::atomic<bool> par_active{false};
thread_local bool tl_unit = false;
thread_local const char* tl_unit_failed = nullptr;
thread_local std::vector<UnitEffect> tl_unit_effects;
std::atomic<int64_t> st_unit_memo_checked{0};
thread_local std::vector<UnitMap> tl_unit_maps;
thread_local bool tl_unit_maps_any = false;
void unit_memo_differs(const char* kind, uint64_t key, uint64_t was_a, uint64_t was_b, uint64_t now_a, uint64_t now_b) {
    if (!tl_unit || !tl_unit_now) return;
    tl_unit_memo_bad++;
    if (unit_memo_logged.fetch_add(1) >= 8) return;
    const Unit& u = *tl_unit_now;
    logf("vk: units check: %s differs, key %#llx: remembered %#llx %#llx, now %#llx %#llx. Unit %llu on %s, present %lld. Generations at its "
         "start and now: pools %llu %llu, textures destroyed %llu %llu, virtual pages %u %u, samplers %llu %llu; a slot it read %s; failed before: %s",
         kind, (unsigned long long)key, (unsigned long long)was_a, (unsigned long long)was_b, (unsigned long long)now_a, (unsigned long long)now_b,
         (unsigned long long)tl_unit_id, unit_thread().name, (long long)presents_now, (unsigned long long)u.pools_gen,
         (unsigned long long)memory_pools_generation(), (unsigned long long)u.destroy_gen, (unsigned long long)texture_destroy_generation(),
         u.vmap_gen, host->vmap_generation(), (unsigned long long)u.samp_gen, (unsigned long long)sampler_registrations_generation(),
         unit_slots_moved() ? "registered anew" : "unchanged", tl_unit_failed ? tl_unit_failed : "no");
}
bool unit_locks_off() {
    static const bool v = getenv("RX_VK_UNITS_LOCKS") && atoi(getenv("RX_VK_UNITS_LOCKS")) != 0;
    return v;
}
size_t unit_deps_noted() { return tl_unit_deps.size(); }
bool unit_lean() {
    static const bool v = getenv("RX_VK_UNITS_LEAN") && atoi(getenv("RX_VK_UNITS_LEAN")) != 0;
    return v;
}
bool unit_rejoin() {
    static const bool v = getenv("RX_VK_UNITS_REJOIN") && atoi(getenv("RX_VK_UNITS_REJOIN")) != 0;
    return v;
}
bool unit_flat() {
    static const bool v = getenv("RX_VK_UNITS_FLAT") && atoi(getenv("RX_VK_UNITS_FLAT")) != 0;
    return v;
}
bool unit_memory_read(uint64_t gpu, void* dst, uint64_t n) {
    bool ok = true;
    if (const uint8_t* const p = unit_span_bytes(gpu, n)) {
        if (n == 4) std::memcpy(dst, p, 4);
        else std::memcpy(dst, p, (size_t)n);
        if (unit_check_on()) {
            uint64_t avail = 0;
            const uint8_t* const now = host->gpu_ptr(gpu, &avail);
            unit_memo_check(now == p && avail >= n, "a span (bytes, how many)", gpu, (uint64_t)p, n, (uint64_t)now, avail);
        }
    } else {
        if (gpu >= (1ull << 40)) tl_unit_maps_any = true;   // (not mapped in one run: not noted)
        ok = host->gpu_read(gpu, dst, n);
    }
    std::atomic_signal_fence(std::memory_order_seq_cst);   // (the bytes read before the mark is)
    const bool late = tl_unit_hand && tl_unit_hand->late.load(std::memory_order_acquire);
    if (!unit_mem_on() && !late) return ok;
    static thread_local struct { uint64_t gpu, n, unit, hash; } noted[256];   // (the same bytes once a unit, or nearly)
    auto& e = noted[(gpu >> 2 ^ gpu >> 12) & 255];
    const uint64_t hash = ok ? unit_bytes_hash((const uint8_t*)dst, n) : 0;
    if (e.gpu == gpu && e.n == n && e.unit == tl_unit_id && e.hash == hash) return ok;
    e = {gpu, n, tl_unit_id, hash};
    st_later_reads += late;
    tl_unit_mem.push_back({gpu, n, hash, ok});
    return ok;
}
bool unit_object_read(uint64_t addr, uint64_t off, void* dst, uint64_t n) {
    st_unit_object_reads++;
    const uint64_t at = addr + off;
    for (size_t i = tl_unit_copies.size(); i-- > 0;) {
        const nvn_p_copy_bb& c = tl_unit_copies[i];
        if (c.dst >= at + n || c.dst + c.size <= at) continue;
        if (c.dst > at || c.dst + c.size < at + n) break;   // (only part of it: the rest is not known)
        st_unit_object_copied++;
        return unit_memory_read(c.src + (at - c.dst), dst, n);
    }
    st_unit_object_failed++;
    unit_fail("a 0x10000 uniform bind read on the CPU, no copy into it in the recording");
    return unit_memory_read(at, dst, n);
}
bool unit_check_on() {
    static const bool v = getenv("RX_VK_UNITS_CHECK") && atoi(getenv("RX_VK_UNITS_CHECK")) != 0;
    return v;
}
void unit_state_set(const NvnState& s, const void* field, size_t n) {
    const size_t off = (size_t)((const uint8_t*)field - (const uint8_t*)&s);
    if (off + n <= unit_set.size()) std::memset(unit_set.data() + off, 1, n);
}
void unit_state_used(const NvnState& s, const void* field, size_t n, bool loose) {
    const size_t off = (size_t)((const uint8_t*)field - (const uint8_t*)&s);
    if (!tl_unit || off + n > unit_set.size()) return;
    const uint8_t* const f = (const uint8_t*)field;
    if (unit_check_on() && !loose) tl_unit_reads.push_back({unit_op, (uint32_t)off, (uint32_t)n, unit_bytes_hash(f, n)});
    uint8_t* const set = unit_set.data() + off;
    static const std::vector<uint8_t> ones(4096, 1);
    if (n <= ones.size() && !std::memcmp(set, ones.data(), n)) return;   // (nearly every call after a unit's first draw)
    const auto noted = [&](size_t i) { return set[i] == 1 || (loose && set[i] == 2); };
    for (size_t i = 0; i < n;) {   // (a byte not set: still as the unit started)
        if (noted(i)) {
            i++;
            continue;
        }
        size_t e = i + 1;
        while (e < n && !noted(e)) e++;
        tl_unit_deps.push_back({(uint32_t)(off + i), (uint32_t)(e - i), loose});
        tl_unit_dep_bytes.insert(tl_unit_dep_bytes.end(), f + i, f + e);
        std::memset(set + i, loose ? 2 : 1, e - i);
        i = e;
    }
}
thread_local uint64_t tl_unit_id = 0;
void unit_recorded(uint64_t handle) {
    if (units_on()) unit_translate(handle);
}
std::atomic<int64_t> par_lock_wait_ns{0}, par_locks{0};
std::recursive_mutex& par_mutex() {
    return par_mu;
}
int64_t par_now_ns() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

} // namespace agvk
