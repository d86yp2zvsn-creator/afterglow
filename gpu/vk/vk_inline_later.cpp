// RX_VK_INLINE_LATER (vk_inline_later.h), and the log of frames that waited for pipelines
#include "vk_inline_later.h"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <exception>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <unordered_set>

#include "vk_draw.h"   // (ub_thread_off)

namespace agvk {
namespace {

std::mutex words_mu;
std::unordered_map<VkShaderModule, std::shared_ptr<const std::vector<uint32_t>>> twins;   // (plain module -> inlined words)
size_t twin_bytes = 0;   // (under words_mu)

struct Job {
    InlineLater* e;
    uint64_t key;
    std::function<VkPipeline()> make;
};
std::mutex mu;
std::condition_variable cv;
std::deque<Job> queue;
struct Made { InlineLater* e; VkPipeline p; };
std::vector<Made> made;   // (under mu; taken at the next present)
std::atomic<uint64_t> epoch{1};
std::atomic<int64_t> n_asked{0}, n_ready{0}, n_failed{0}, make_us{0}, longest_us{0};
std::atomic<uint64_t> longest_key{0}, making{0};

/// The plain words with the load helpers free to be inlined; empty: nothing to do. A load helper is a DontInline function that takes
/// one 64-bit address and returns a u32 or a vector of them: what spirv_emit_context.cpp defines for raw guest pointers.
/// (mt-work/gpu/inline_patch_test.py: the same over a whole cache, word for word what RX_VK_GLOBAL_INLINE=1 makes)
std::vector<uint32_t> inlined(const uint32_t* w, size_t n, size_t limit, bool every_stage) {
    std::unordered_set<uint32_t> u64, u32, ret;
    std::unordered_map<uint32_t, uint32_t> fn;   // (function type -> its only parameter's type)
    std::unordered_map<uint32_t, size_t> loads;  // (function -> its control word)
    std::unordered_map<uint32_t, size_t> calls;
    for (size_t i = 5; i < n;) {
        const uint32_t op = w[i] & 0xFFFF, len = w[i] >> 16;
        if (!len || i + len > n) return {};
        if (op == 15 && len >= 4) {            // OpEntryPoint: 4 fragment, 5 compute
            if (!every_stage && w[i + 1] != 4 && w[i + 1] != 5) return {};
        } else if (op == 21 && len >= 4) {     // OpTypeInt
            if (w[i + 2] == 64) u64.insert(w[i + 1]);
            if (w[i + 2] == 32) u32.insert(w[i + 1]), ret.insert(w[i + 1]);
        } else if (op == 23 && len >= 4) {     // OpTypeVector
            if (u32.count(w[i + 2])) ret.insert(w[i + 1]);
        } else if (op == 33 && len == 4) {     // OpTypeFunction, one parameter
            fn[w[i + 1]] = w[i + 3];
        } else if (op == 54 && len >= 5) {     // OpFunction
            if (w[i + 3] == 2 && ret.count(w[i + 1]))
                if (const auto f = fn.find(w[i + 4]); f != fn.end() && u64.count(f->second)) loads[w[i + 2]] = i + 3;
        } else if (op == 57 && len >= 4) {     // OpFunctionCall
            calls[w[i + 3]]++;
        }
        i += len;
    }
    size_t sites = 0;
    for (const auto& l : loads)
        if (const auto c = calls.find(l.first); c != calls.end()) sites += c->second;
    if (!sites || sites > limit) return {};
    std::vector<uint32_t> out(w, w + n);
    for (const auto& l : loads) out[l.second] = 0;
    return out;
}

void maker() {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST);
    SetThreadDescription(GetCurrentThread(), L"agvk inline later");
    ub_thread_off();
    for (;;) {
        Job j;
        {
            std::unique_lock lk(mu);
            cv.wait(lk, [] { return !queue.empty(); });
            j = std::move(queue.front());
            queue.pop_front();
        }
        making = j.key;
        const auto t0 = std::chrono::steady_clock::now();
        VkPipeline p = VK_NULL_HANDLE;
        try {
            p = j.make();
        } catch (const std::exception& e) {
            static int told = 0;
            if (told++ < 10) logf("vk: RX_VK_INLINE_LATER: program %016llx: %s", (unsigned long long)j.key, e.what());
        } catch (...) {
        }
        const int64_t us = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count();
        making = 0;
        make_us += us;
        if (us > longest_us.load()) longest_us = us, longest_key = j.key;
        if (!p) {   // (the plain one stays)
            n_failed++;
            j.e->state.store(3, std::memory_order_release);
            continue;
        }
        std::lock_guard lk(mu);
        made.push_back({j.e, p});
    }
}

struct Wait { const char* what; uint64_t key; double ms; };
std::mutex wait_mu;
std::vector<Wait> waits;   // (this frame's)
std::atomic<bool> any_wait{false};
double wait_limit() {
    static const double v = getenv("RX_VK_PIPE_WAIT_MS") ? atof(getenv("RX_VK_PIPE_WAIT_MS")) : 0.0;
    return v;
}

} // namespace

int inline_later_mode() {
    static const int v = getenv("RX_VK_INLINE_LATER") ? std::clamp(atoi(getenv("RX_VK_INLINE_LATER")), 0, 2) : 0;
    return v;
}

void inline_later_note(VkShaderModule plain, const uint32_t* words, size_t n) {
    const int mode = inline_later_mode();
    if (!mode || !plain) return;
    static const size_t limit = getenv("RX_VK_INLINE_LATER_MAX") ? (size_t)std::max(0, atoi(getenv("RX_VK_INLINE_LATER_MAX"))) : 64;
    std::vector<uint32_t> w = inlined(words, n, limit, mode == 2);
    inline_later_forget(plain);   // (a handle the driver gave out before)
    if (w.empty()) return;
    std::lock_guard lk(words_mu);
    twin_bytes += w.size() * 4;
    twins[plain] = std::make_shared<const std::vector<uint32_t>>(std::move(w));
}
void inline_later_forget(VkShaderModule plain) {
    if (!inline_later_mode()) return;
    std::lock_guard lk(words_mu);
    if (const auto it = twins.find(plain); it != twins.end()) twin_bytes -= it->second->size() * 4, twins.erase(it);
}
bool inline_later_has(VkShaderModule plain) {
    std::lock_guard lk(words_mu);
    return twins.count(plain) != 0;
}
VkShaderModule inline_later_module(VkShaderModule plain) {
    std::shared_ptr<const std::vector<uint32_t>> w;
    {
        std::lock_guard lk(words_mu);
        if (const auto it = twins.find(plain); it != twins.end()) w = it->second;
    }
    if (!w) return VK_NULL_HANDLE;
    VkShaderModuleCreateInfo ci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    ci.codeSize = w->size() * 4;
    ci.pCode = w->data();
    VkShaderModule m = VK_NULL_HANDLE;
    vkCreateShaderModule(dev.device, &ci, nullptr, &m);
    return m;
}

void inline_later_ask(InlineLater& e, uint64_t key, bool any, std::function<VkPipeline()> make) {
    int none = 0;
    if (!e.state.compare_exchange_strong(none, any ? 1 : 3)) return;
    if (!any) return;
    n_asked++;
    std::lock_guard lk(mu);
    static bool started = false;
    if (!started) {
        started = true;
        std::thread(maker).detach();
        logf("vk: RX_VK_INLINE_LATER=%d: draws start with their plain pipelines, the inlined ones are made behind them", inline_later_mode());
    }
    queue.push_back({&e, key, std::move(make)});
    cv.notify_one();
}
uint64_t inline_later_epoch() {
    return epoch.load(std::memory_order_acquire);
}

void inline_later_presented(int64_t presents) {
    if (inline_later_mode()) {
        std::vector<Made> now;
        size_t queued;
        {
            std::lock_guard lk(mu);
            now.swap(made);
            queued = queue.size();
        }
        // (from = the number the store below publishes: a pass that began before it has a smaller one and keeps the plain
        // pipeline to its end, whichever thread records it)
        const uint64_t next = epoch.load(std::memory_order_relaxed) + 1;
        for (const Made& m : now) {
            m.e->pipeline = m.p;
            m.e->from.store(next, std::memory_order_release);
            m.e->state.store(2, std::memory_order_release);
        }
        n_ready += (int64_t)now.size();
        epoch.store(next, std::memory_order_release);
        static int64_t last_ready = -1, last_asked = -1;
        if (presents % 120 == 0 && (n_ready != last_ready || n_asked != last_asked)) {
            last_ready = n_ready, last_asked = n_asked;
            size_t bytes, stages;
            {
                std::lock_guard lk(words_mu);
                bytes = twin_bytes, stages = twins.size();
            }
            logf("vk: inline later: present %lld: %lld inlined pipelines ready, %zu waiting, %d being made (%016llx), %lld failed; "
                 "%.0f ms of making, longest %.0f ms (%016llx); %zu stages' words kept, %.1f MB", (long long)presents, (long long)n_ready.load(),
                 queued, making.load() ? 1 : 0, (unsigned long long)making.load(), (long long)n_failed.load(), make_us.load() / 1e3,
                 longest_us.load() / 1e3, (unsigned long long)longest_key.load(), stages, bytes / 1048576.0);
        }
    }
    if (any_wait.exchange(false)) {
        std::vector<Wait> w;
        {
            std::lock_guard lk(wait_mu);
            w.swap(waits);
        }
        double sum = 0;
        for (const Wait& x : w) sum += x.ms;
        if (sum > wait_limit()) {
            std::sort(w.begin(), w.end(), [](const Wait& a, const Wait& b) { return a.ms > b.ms; });
            char line[640];
            int n = snprintf(line, sizeof line, "vk: pipe wait: present %lld waited %.0f ms in %zu waits:", (long long)presents, sum, w.size());
            for (const Wait& x : w)
                if (n < (int)sizeof line - 64)
                    n += snprintf(line + n, sizeof line - n, " %s %016llx %.0f ms;", x.what, (unsigned long long)x.key, x.ms);
            logf("%s", line);
        }
    }
}

void pipe_wait_note(const char* what, uint64_t key, double ms) {
    if (wait_limit() <= 0) return;
    std::lock_guard lk(wait_mu);
    if (waits.size() < 4096) waits.push_back({what, key, ms});
    any_wait = true;
}

} // namespace agvk
