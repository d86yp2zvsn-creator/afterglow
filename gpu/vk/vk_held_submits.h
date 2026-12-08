// (afterglow) The held submits of RX_VK_BATCH and the RX_VK_SUBMIT_WORKER hand-off (vk_replay.cpp, THREADS.md 19): what an
// append, a take and the worker's wait share. No Vulkan calls: tests/held_submits_test.cpp runs it with a stand-in queue.
#pragma once
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <vector>

namespace agvk {

template <class CB>
struct HeldSubmits {
    using clock = std::chrono::steady_clock;
    struct Taken {
        uint64_t batch = 0, signal = 0, rec = 0;   // (its number on the batches' timeline; the GPU and recordings' values it reaches)
        bool any_signal = false;
    };
    struct Appended {
        uint64_t batch;   // (the batch the appended ones go out in)
        bool first;       // (the list was empty: the worker has something to send now)
        size_t held;      // (command buffers held, these included)
    };

    // (the list, the batch numbers and the worker's flags. Lock order: the queue's lock first, then this one. Whoever takes
    // holds the queue's lock until its submit is made, so batches reach the queue in order)
    std::mutex mu;
    std::condition_variable cv;
    std::vector<CB> cbs;
    uint64_t signal = 0, rec = 0, batch_next = 0;
    bool any_signal = false;
    clock::time_point since;   // (when the list last went from empty to held)
    bool started = false, stopping = false, exited = false;
    std::atomic<int64_t> append_wait_ns{0};   // (appends that found the lock taken: the time they waited)

    Appended append(const CB* in, uint32_t n, bool sig, uint64_t value, uint64_t seq) {
        std::unique_lock<std::mutex> lk(mu, std::try_to_lock);
        if (!lk.owns_lock()) {
            const auto t0 = clock::now();
            lk.lock();
            append_wait_ns += std::chrono::duration_cast<std::chrono::nanoseconds>(clock::now() - t0).count();
        }
        const bool first = cbs.empty();
        if (first) batch_next++, since = clock::now();
        cbs.insert(cbs.end(), in, in + n);
        if (sig) signal = std::max(signal, value), any_signal = true;
        if (seq) rec = std::max(rec, seq);
        return {batch_next, first, cbs.size()};
    }
    /// Everything held into out (its storage swapped, none freed); false when nothing is held. The queue's lock held
    bool take(std::vector<CB>& out, Taken& t) {
        std::lock_guard<std::mutex> lk(mu);
        if (cbs.empty()) return false;
        out.clear();
        out.swap(cbs);
        t.batch = batch_next, t.signal = signal, t.rec = rec, t.any_signal = any_signal;
        signal = 0, rec = 0, any_signal = false;
        return true;
    }
    size_t size() {
        std::lock_guard<std::mutex> lk(mu);
        return cbs.size();
    }
    /// (a progress poll: something held for at least us microseconds; us <= 0: anything held)
    bool held_for(int64_t us) {
        std::lock_guard<std::mutex> lk(mu);
        return !cbs.empty() && (us <= 0 || clock::now() - since >= std::chrono::microseconds(us));
    }

    // ---- the worker ----
    /// (after an append that found the list empty) true: no worker yet, the caller starts one; the worker is woken either way
    bool wake() {
        bool start = false;
        {
            std::lock_guard<std::mutex> lk(mu);
            if (stopping) return false;
            if (!started) started = start = true;
        }
        cv.notify_one();
        return start;
    }
    /// The worker's wait: until something is held (and has been for gather_us), or a stop. false: stopping (the worker sends
    /// what is held once more, then calls ended())
    bool wait_work(int64_t gather_us) {
        std::unique_lock<std::mutex> lk(mu);
        for (;;) {
            if (stopping) return false;
            if (cbs.empty()) {
                cv.wait(lk);
                continue;
            }
            const auto until = since + std::chrono::microseconds(gather_us);
            if (gather_us > 0 && clock::now() < until) {
                cv.wait_until(lk, until);
                continue;
            }
            return true;
        }
    }
    void ended() {
        std::lock_guard<std::mutex> lk(mu);
        exited = true;
        cv.notify_all();
    }
    /// No more wakes; a running worker sends what it holds and ends. false: it did not end within timeout
    bool stop(std::chrono::nanoseconds timeout) {
        std::unique_lock<std::mutex> lk(mu);
        stopping = true;
        if (!started) return true;
        cv.notify_all();
        return cv.wait_for(lk, timeout, [this] { return exited; });
    }
};

/// (a batch whose queue submit failed, the queue's lock still held) Its slots wait for batch on the batches' timeline. A host
/// signal must stay below every pending signal (VUID-VkSemaphoreSignalInfo-value-03259), so it waits first for the GPU to
/// reach the last batch that went out (last_sent), then signals batch. false: that wait or the signal failed
template <class WaitFor, class SignalHost>
bool release_failed_batch(uint64_t batch, uint64_t last_sent, WaitFor&& wait_for, SignalHost&& signal_host) {
    if (last_sent && !wait_for(last_sent)) return false;
    return signal_host(batch);
}

} // namespace agvk
