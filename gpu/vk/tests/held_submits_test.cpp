// Game-free test of vk_held_submits.h (RX_VK_BATCH / RX_VK_SUBMIT_WORKER), driven as vk_replay.cpp drives it: a stand-in queue
// whose lock is held from take to submit, a stand-in batches' timeline with the GPU's in-order signals and the Vulkan rule for a
// host signal, failing submits, slot waits, sync-point and poll flushes, the worker and its stop.
// Build: clang++ -std=c++20 -O1 gpu/vk/tests/held_submits_test.cpp (Linux: add -pthread); tests\win\held_submits.cmd on Windows.
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <mutex>
#include <random>
#include <thread>
#include <vector>

#include "../vk_held_submits.h"

namespace {
using namespace std::chrono_literals;
std::atomic<int> failures{0};
// (short pauses by the clock: sleep_for rounds up to the system timer on Windows, a millisecond or more)
void pause_us(int64_t us) {
    const auto until = std::chrono::steady_clock::now() + std::chrono::microseconds(us);
    while (std::chrono::steady_clock::now() < until) std::this_thread::yield();
}
#define CHECK(c, ...)                                                                                                              \
    do {                                                                                                                           \
        if (!(c)) {                                                                                                                \
            std::fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #c);                                                     \
            std::fprintf(stderr, __VA_ARGS__);                                                                                     \
            std::fprintf(stderr, "\n");                                                                                            \
            failures++;                                                                                                            \
        }                                                                                                                          \
    } while (0)

// (a timeline semaphore: queue signals complete in order on a GPU thread; a host signal must be above the current value and
// below every pending signal, VUID-VkSemaphoreSignalInfo-value-03258 / 03259)
struct Timeline {
    std::mutex m;
    std::condition_variable cv;
    uint64_t value = 0;
    std::deque<uint64_t> pending;
    bool quit = false;
    std::thread gpu;
    std::mt19937 rng{7};
    void start() {
        gpu = std::thread([this] {
            std::unique_lock lk(m);
            for (;;) {
                cv.wait(lk, [this] { return quit || !pending.empty(); });
                if (pending.empty()) return;
                lk.unlock();
                pause_us(rng() % 200);
                lk.lock();
                const uint64_t v = pending.front();
                pending.pop_front();
                CHECK(v > value, "a GPU signal of %llu after the value reached %llu", (unsigned long long)v, (unsigned long long)value);
                value = v;
                cv.notify_all();
            }
        });
    }
    void stop() {
        {
            std::lock_guard lk(m);
            quit = true;
        }
        cv.notify_all();
        gpu.join();
    }
    void queue_signal(uint64_t v) {
        std::lock_guard lk(m);
        CHECK(v > value && (pending.empty() || v > pending.back()), "queue signal %llu not above %llu / pending", (unsigned long long)v,
              (unsigned long long)value);
        pending.push_back(v);
        cv.notify_all();
    }
    bool host_signal(uint64_t v) {
        std::lock_guard lk(m);
        CHECK(v > value, "host signal %llu not above the value %llu", (unsigned long long)v, (unsigned long long)value);
        for (uint64_t p : pending) CHECK(v < p, "host signal %llu not below the pending %llu", (unsigned long long)v, (unsigned long long)p);
        value = v;
        cv.notify_all();
        return true;
    }
    bool wait(uint64_t v, std::chrono::milliseconds timeout) {
        std::unique_lock lk(m);
        return cv.wait_for(lk, timeout, [&] { return value >= v; });
    }
};

struct Slot {
    uint64_t batch = 0;
};

// (one run: appenders serialized as replay_mu serializes them, the worker or none, sync and poll flushers)
struct World {
    agvk::HeldSubmits<int> held;
    std::mutex qmu;   // (dev.present_mu)
    std::vector<int> buf;
    uint64_t flushed = 0, sent = 0, last_batch = 0, last_signal = 0;
    int expect_next = 0;   // (the next item the queue must see: each once, in order)
    int failed_batches = 0, sent_batches = 0, worker_flushes = 0, cap_flushes = 0;
    Timeline tl;
    int fail_every = 0;   // (every n-th submit fails; 0 none)
    int submits = 0;

    bool worker_mode = false;
    int64_t gather_us = 0;
    size_t cap = 32;
    std::thread worker;
    std::mutex replay;   // (replay_mu)
    int next_id = 0;
    int64_t record_us = 0;   // (a recording's time before its submit)
    Slot slots[48];          // (kRecordings)
    int slot_at = 0;

    void flush_locked(bool by_worker = false) {   // (queue_flush_locked)
        agvk::HeldSubmits<int>::Taken t;
        if (!held.take(buf, t)) return;
        CHECK(t.batch > last_batch, "batch %llu after %llu", (unsigned long long)t.batch, (unsigned long long)last_batch);
        last_batch = t.batch;
        CHECK(!buf.empty() && buf.front() == expect_next, "batch starts at %d, expected %d", buf.empty() ? -1 : buf.front(), expect_next);
        for (size_t i = 0; i < buf.size(); i++) CHECK(buf[i] == expect_next + (int)i, "item %d out of order", buf[i]);
        expect_next += (int)buf.size();
        CHECK(t.any_signal && t.signal == (uint64_t)buf.back() + 1, "signal %llu for last item %d", (unsigned long long)t.signal, buf.back());
        CHECK(t.signal > last_signal, "signal %llu after %llu", (unsigned long long)t.signal, (unsigned long long)last_signal);
        last_signal = t.signal;
        const bool ok = !(fail_every && ++submits % fail_every == 0);
        if (ok) {
            tl.queue_signal(t.batch);
            sent = t.batch, sent_batches++;
        } else {
            failed_batches++;
            const bool released = agvk::release_failed_batch(
                t.batch, sent, [&](uint64_t v) { return tl.wait(v, 2000ms); }, [&](uint64_t v) { return tl.host_signal(v); });
            CHECK(released, "batch %llu not released", (unsigned long long)t.batch);
        }
        flushed = t.batch;
        if (by_worker) worker_flushes++;
    }
    void worker_main() {
        for (;;) {
            const bool more = held.wait_work(gather_us);
            {
                std::lock_guard lk(qmu);
                flush_locked(true);
            }
            if (!more) break;
        }
        held.ended();
    }
    // (submit_recording's batch branch, with begin_recording's slot wait before it)
    void submit_one() {
        std::lock_guard rk(replay);
        Slot& s = slots[slot_at];
        slot_at = (slot_at + 1) % 48;
        if (s.batch) {   // (recording_wait)
            {
                std::lock_guard lk(qmu);
                if (flushed < s.batch) flush_locked();
            }
            CHECK(tl.wait(s.batch, 5000ms), "slot wait for batch %llu hung (value %llu)", (unsigned long long)s.batch,
                  (unsigned long long)tl.value);
            s.batch = 0;
        }
        if (record_us) pause_us(record_us);
        const int id = next_id++;
        std::unique_lock<std::mutex> qk;
        if (!worker_mode) qk = std::unique_lock<std::mutex>(qmu);
        const auto a = held.append(&id, 1, true, (uint64_t)id + 1, 0);
        s.batch = a.batch;
        if (a.held >= cap) {
            if (!qk.owns_lock()) qk = std::unique_lock<std::mutex>(qmu);
            flush_locked();
            cap_flushes++;
        } else if (worker_mode && a.first) {
            if (held.wake()) worker = std::thread([this] { worker_main(); });
        }
    }
};

struct Opts {
    bool worker = false;
    int64_t gather_us = 0;
    int fail_every = 0;
    size_t cap = 32;
    int items = 20000;
    bool stop_mid = false;
    int64_t record_us = 0;   // (each recording's time)
    int sync_max_us = 400;   // (a sync-point flush at random times up to this apart)
    int poll_held_us = 300;  // (RX_VK_BATCH_POLL_US)
    bool expect_worker = true;   // (a worker run where the worker must send some: not when the cap always comes first)
};

void run(const char* name, const Opts& o) {
    const bool worker_mode = o.worker, stop_mid = o.stop_mid;
    const int items = o.items;
    World w;
    w.worker_mode = o.worker, w.gather_us = o.gather_us, w.fail_every = o.fail_every, w.cap = o.cap, w.record_us = o.record_us;
    w.tl.start();
    std::atomic<bool> done{false};
    std::atomic<int> made{0};
    auto appender = [&] {
        while (made.fetch_add(1) < items) {
            w.submit_one();
            if ((made.load() & 63) == 0) std::this_thread::yield();
        }
    };
    std::thread a1(appender), a2(appender);
    std::thread sync([&] {   // (waits and presents: a flush with the queue's lock)
        std::mt19937 r(3);
        while (!done) {
            pause_us(r() % o.sync_max_us);
            std::lock_guard lk(w.qmu);
            if (w.held.size()) w.flush_locked();
        }
    });
    std::thread poll([&] {   // (queue_flush_poll)
        while (!done) {
            pause_us(150);
            std::lock_guard lk(w.qmu);
            if (w.held.held_for(o.poll_held_us)) w.flush_locked();
        }
    });
    bool stopped_ok = true;
    if (stop_mid) {
        while (made.load() < items / 2) std::this_thread::yield();
        stopped_ok = w.held.stop(1000ms);
        CHECK(!w.held.wake(), "%s: a wake after the stop", name);
    }
    a1.join(), a2.join();
    done = true;
    sync.join(), poll.join();
    {
        std::lock_guard lk(w.qmu);
        w.flush_locked();
    }
    if (!stop_mid && worker_mode) stopped_ok = w.held.stop(1000ms);
    if (w.worker.joinable()) w.worker.join();
    CHECK(stopped_ok, "%s: the worker did not end", name);
    CHECK(w.expect_next == items, "%s: %d of %d items reached the queue", name, w.expect_next, items);
    CHECK(w.tl.wait(w.last_batch, 5000ms), "%s: the timeline never reached the last batch", name);
    w.tl.stop();
    std::printf("%-34s %5d items, %4d batches sent, %3d failed (released), %4d by the worker, %3d at the cap\n", name, items,
                w.sent_batches, w.failed_batches, w.worker_flushes, w.cap_flushes);
    if (worker_mode && !stop_mid && o.expect_worker) CHECK(w.worker_flushes > 0, "%s: the worker sent nothing", name);
}

void unit() {
    agvk::HeldSubmits<int> h;
    std::vector<int> out;
    agvk::HeldSubmits<int>::Taken t;
    CHECK(!h.take(out, t), "take of nothing");
    CHECK(!h.held_for(0), "held_for of nothing");
    const int a[3] = {1, 2, 3};
    auto r = h.append(a, 2, true, 10, 4);
    CHECK(r.batch == 1 && r.first && r.held == 2, "first append: batch %llu first %d held %zu", (unsigned long long)r.batch, r.first, r.held);
    r = h.append(a + 2, 1, false, 99, 2);
    CHECK(r.batch == 1 && !r.first && r.held == 3, "second append");
    CHECK(h.held_for(0) && !h.held_for(60000000), "held_for");
    out.reserve(64);
    const int* storage = out.data();
    CHECK(h.take(out, t), "take");
    CHECK(out.size() == 3 && out[0] == 1 && out[2] == 3, "taken items");
    CHECK(t.batch == 1 && t.signal == 10 && t.any_signal && t.rec == 4, "taken values");
    h.append(a, 1, false, 0, 0);
    CHECK(h.cbs.data() == storage, "the held list reuses the taken storage");
    CHECK(h.take(out, t) && t.batch == 2 && !t.any_signal && t.signal == 0 && t.rec == 0, "second batch values");
    CHECK(h.wake() && !h.wake(), "wake starts once");
    h.ended();
    CHECK(h.stop(10ms), "stop after the end");
    agvk::HeldSubmits<int> n;
    CHECK(n.stop(10ms) && !n.wake(), "stop before any start");
    // (release: the wait first, then the signal; a failed wait signals nothing)
    int order = 0, waited = 0, signalled = 0;
    uint64_t wait_v = 0, signal_v = 0;
    auto wait_ok = [&](uint64_t v) {
        waited = ++order, wait_v = v;
        return true;
    };
    auto signal_ok = [&](uint64_t v) {
        signalled = ++order, signal_v = v;
        return true;
    };
    const bool rel = agvk::release_failed_batch(5, 4, wait_ok, signal_ok);
    CHECK(rel && waited == 1 && signalled == 2 && wait_v == 4 && signal_v == 5, "release: the wait for 4, then the signal of 5");
    signalled = 0;
    const bool rel2 = agvk::release_failed_batch(5, 4, [](uint64_t) { return false; }, signal_ok);
    CHECK(!rel2 && !signalled, "a failed wait signals nothing");
    waited = 0;
    const bool rel3 = agvk::release_failed_batch(1, 0, wait_ok, signal_ok);
    CHECK(rel3 && !waited && signal_v == 1, "nothing sent before: no wait");
}

} // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    std::thread watchdog([] {   // (a deadlock fails the test instead of hanging it)
        std::this_thread::sleep_for(120s);
        std::fprintf(stderr, "FAIL: still running after 120 s (deadlock?)\n");
        std::fflush(stderr);
        std::_Exit(3);
    });
    watchdog.detach();
    unit();
    run("batch, no failures", {});
    run("batch, every 7th submit fails", {.fail_every = 7});
    run("batch, cap 3, every 5th fails", {.fail_every = 5, .cap = 3});
    run("worker", {.worker = true});
    run("worker, every 7th submit fails", {.worker = true, .fail_every = 7});
    run("worker, 30 us recordings", {.worker = true, .items = 5000, .record_us = 30, .sync_max_us = 20000, .poll_held_us = 2000});
    run("worker, gather 2 ms", {.worker = true, .gather_us = 2000, .cap = 1000, .items = 3000, .record_us = 100,
                                .sync_max_us = 20000, .poll_held_us = 50000});
    run("worker, gather 2 ms, cap 4, fails", {.worker = true, .gather_us = 2000, .fail_every = 3, .cap = 4, .items = 5000,
                                              .record_us = 30, .sync_max_us = 20000, .poll_held_us = 50000,
                                              .expect_worker = false});
    run("worker stopped halfway", {.worker = true, .fail_every = 9, .stop_mid = true});
    if (failures) {
        std::printf("held_submits_test: %d failed checks\n", failures.load());
        return 1;
    }
    std::printf("held_submits_test: all checks passed\n");
    return 0;
}
