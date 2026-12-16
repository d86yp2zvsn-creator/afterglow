// The worker threads (vk_jobs.h). As many as a third of the hardware threads (2 to 4): the game itself runs six
// virtual cores, and the replay thread is one of the busiest. RX_VK_PRECOMPILE_WORKERS widens them up to a present.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>
#include <vector>

#include "vk_jobs.h"
#include "vk_internal.h"
#include "vk_draw.h"   // (ub_thread_off)

namespace agvk {
namespace {

std::mutex mu;
std::condition_variable work_cv, done_cv;
std::deque<std::function<void()>> queue;
std::atomic<int> pending{0};
bool started = false;
std::atomic<unsigned> allowed{0};   // (workers with a lower number take jobs; the others end)

// (RX_VK_PRECOMPILE_WORKERS=<n>[:<present>]: n workers (0: hardware threads less 4, at least 4) until that present (1, the first
// frame, when not given), then the usual count. A cold start builds its pipelines in play, on these workers)
struct Boot {
    unsigned n = 0;
    int64_t until = 0;
};
const Boot& boot() {
    static const Boot b = [] {
        Boot r;
        const char* e = getenv("RX_VK_PRECOMPILE_WORKERS");
        if (!e || !*e) return r;
        const unsigned hw = std::max(1u, std::thread::hardware_concurrency());
        const long v = atol(e);
        r.n = v > 0 ? (unsigned)std::min(v, 64L) : std::max(4u, hw > 4 ? hw - 4 : 0u);
        const char* c = strchr(e, ':');
        r.until = c ? std::max(1LL, atoll(c + 1)) : 1;
        return r;
    }();
    return b;
}
std::atomic<bool> boot_over{false};   // (set under mu)
// (the boot's jobs, counted only with the knob: how many, their time summed, the span from the first start to the last end)
std::atomic<int64_t> boot_jobs{0}, boot_work_us{0};
std::chrono::steady_clock::time_point boot_first, boot_last;   // (under mu)
unsigned normal_count() {
    return std::clamp(std::thread::hardware_concurrency() / 3, 2u, 4u);
}

// (a job that throws: the game ended at once ("approach Malon, crash": an exception escaped a worker, KERNELBASE's RaiseException
// with no handler, 2026-11-08). It is logged and let go; what it was making stays not ready and is asked for again)
void run_guarded(std::function<void()>& fn) {
    try {
        fn();
    } catch (const std::exception& e) {
        static std::atomic<int> logged;
        if (logged++ < 20) logf("vk: a background job failed: %s", e.what());
    } catch (...) {
        static std::atomic<int> logged;
        if (logged++ < 20) logf("vk: a background job failed (not a std::exception)");
    }
}
// (with RX_VK_PRECOMPILE_WORKERS, until its present: each job timed for the line at that present)
void run_counted(std::function<void()>& fn) {
    if (!boot().n || boot_over.load(std::memory_order_relaxed)) return run_guarded(fn);
    const auto t0 = std::chrono::steady_clock::now();
    {
        std::lock_guard lk(mu);
        if (boot_first == std::chrono::steady_clock::time_point{}) boot_first = t0;
    }
    run_guarded(fn);
    const auto t1 = std::chrono::steady_clock::now();
    boot_jobs++;
    boot_work_us += std::chrono::duration_cast<std::chrono::microseconds>(t1 - t0).count();
    std::lock_guard lk(mu);
    if (!boot_over) boot_last = std::max(boot_last, t1);
}

void worker(unsigned index) {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    SetThreadDescription(GetCurrentThread(), L"agvk worker");
    ub_thread_off();
    for (;;) {
        std::function<void()> fn;
        {
            std::unique_lock lk(mu);
            work_cv.wait(lk, [index] { return !queue.empty() || index >= allowed.load(); });
            if (index >= allowed.load()) return;   // (the boot's extra workers, after it)
            fn = std::move(queue.front());
            queue.pop_front();
        }
        run_counted(fn);
        pending--;
        jobs_notify();
    }
}

void start() {   // (under mu)
    const unsigned n = normal_count();
    const unsigned first = boot().n && !boot_over ? boot().n : n;
    allowed = first;
    for (unsigned i = 0; i < first; i++) std::thread(worker, i).detach();
    started = true;
    if (first != n)
        logf("vk: %u background workers (shader translation, pipelines) until present %lld (RX_VK_PRECOMPILE_WORKERS), then %u", first,
             (long long)boot().until, n);
    else
        logf("vk: %u background workers (shader translation, pipelines)", n);
}

} // namespace

void jobs_push(std::function<void()> fn, bool urgent) {
    std::lock_guard lk(mu);
    if (!started) start();
    pending++;
    if (urgent) queue.push_front(std::move(fn));
    else queue.push_back(std::move(fn));
    work_cv.notify_one();
}
// (issue 496) Intel A750: four of the game's big compute pipelines built at once by Intel's compiler (up to 58 s each) froze
// the whole PC. One thread builds them one at a time there, below normal priority, beside the shared workers
void jobs_push_serial(std::function<void()> fn) {
    static std::mutex smu;
    static std::condition_variable scv;
    static std::deque<std::function<void()>> sq;
    static bool sstarted = false;
    std::lock_guard lk(smu);
    if (!sstarted) {
        sstarted = true;
        std::thread([] {
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
            SetThreadDescription(GetCurrentThread(), L"agvk serial builds");
            ub_thread_off();
            for (;;) {
                std::function<void()> fn;
                {
                    std::unique_lock lk(smu);
                    scv.wait(lk, [] { return !sq.empty(); });
                    fn = std::move(sq.front());
                    sq.pop_front();
                }
                run_guarded(fn);
                jobs_notify();
            }
        }).detach();
        logf("vk: compute pipelines are built one at a time");
    }
    sq.push_back(std::move(fn));
    scv.notify_one();
}
static uint64_t jobs_finished = 0;   // (jobs done: jobs_wait_any's change to wait for, under mu)
void jobs_notify() {
    std::lock_guard lk(mu);
    jobs_finished++;
    done_cv.notify_all();
}
void jobs_wait(const std::atomic<bool>& flag) {
    if (tl_unit && !flag.load(std::memory_order_acquire)) unit_abandon("a program or pipeline not made yet");
    std::unique_lock lk(mu);
    done_cv.wait(lk, [&] { return flag.load(std::memory_order_acquire); });
}
void jobs_wait_any(const std::atomic<bool>& flag) {
    if (tl_unit && !flag.load(std::memory_order_acquire)) unit_abandon("a program or pipeline not made yet");
    std::unique_lock lk(mu);
    const uint64_t seen = jobs_finished;
    done_cv.wait_for(lk, std::chrono::milliseconds(4), [&] { return flag.load(std::memory_order_acquire) || jobs_finished != seen; });
}
int jobs_pending() {
    return pending.load();
}
unsigned jobs_boot_workers() {
    return boot().n;
}
void jobs_presented(int64_t presents) {
    const Boot& b = boot();
    if (!b.n || presents != b.until) return;
    unsigned was, now = normal_count();
    double span_s = 0;
    {
        std::lock_guard lk(mu);
        boot_over = true;
        was = started ? allowed.load() : 0;
        if (started && was != now) {   // (fewer: the extra ones end when they next look for work; more: started)
            allowed = now;
            for (unsigned i = was; i < now; i++) std::thread(worker, i).detach();
            work_cv.notify_all();
        }
        if (boot_first != std::chrono::steady_clock::time_point{} && boot_last > boot_first)
            span_s = std::chrono::duration<double>(boot_last - boot_first).count();
    }
    int64_t draws = 0, skipped = 0, dispatches = 0, pipes = 0, passes = 0, mesh = 0, pskips = 0, waits = 0;
    double pipe_ms = 0, wait_ms = 0;
    draw_stats(&draws, &skipped, &dispatches, &pipes);
    draw_stats2(&passes, &mesh, &pipe_ms);
    draw_stats3(&pskips, &waits, &wait_ms);
    logf("vk: present %lld: background workers %u -> %u (RX_VK_PRECOMPILE_WORKERS); so far %lld jobs, %.1f s of their work summed in "
         "%.1f s from the first job's start to the last one's end, %d still queued; %lld pipelines (%.0f ms), %lld draws left out, %lld "
         "waits for shaders or pipelines (%.0f ms)", (long long)presents, was, now, (long long)boot_jobs.load(),
         boot_work_us.load() / 1e6, span_s, pending.load(), (long long)pipes, pipe_ms, (long long)skipped, (long long)waits, wait_ms);
}

} // namespace agvk
