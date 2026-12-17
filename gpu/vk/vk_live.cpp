#include "vk_live.h"

#include <atomic>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <sstream>
#include <string>

namespace agvk {
void logf(const char* fmt, ...);
namespace {
struct Table {
    const char* name[LIVE_COUNT] = {"RX_VK_SLOT0_ZERO_TSC", "RX_VK_SAMPLER_CACHE", "RX_VK_SSBO_WIDE",
                                    "RX_VK_WAIT_GPU", "RX_VK_INVALIDATE_WAIT", "RX_VK_BATCH"};
    std::atomic<int> value[LIVE_COUNT] = {1, 1, 0, 0, 0, -1};
    Table() {
        for (int i = 0; i < LIVE_COUNT; i++)
            if (const char* e = getenv(name[i])) value[i] = i == LIVE_INVALIDATE_WAIT ? 1 : atoi(e);   // (that one: set at all is on)
    }
};
Table& table() {
    static Table t;
    return t;
}
} // namespace

int live_knob(LiveKnob k) { return table().value[k].load(std::memory_order_relaxed); }

bool live_knob_poll(int64_t present) {
    static const char* path = getenv("RX_LIVE_KNOBS");
    static unsigned tick;
    if (!path || !*path || tick++ % 30) return false;
    // (compared by content: size and write time miss a 0 -> 1 edit within the clock's step)
    static std::string last;
    std::ifstream f(path, std::ios::binary);
    if (!f) return false;
    std::string text{std::istreambuf_iterator<char>(f), {}};
    if (text == last) return false;
    last = std::move(text);
    bool changed = false;
    std::istringstream lines(last);
    for (std::string line; std::getline(lines, line);) {
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
        if (line.empty() || line[0] == '#') continue;
        const size_t eq = line.find('=');
        const std::string name = line.substr(0, eq);
        int k = 0;
        while (k < LIVE_COUNT && name != table().name[k]) k++;
        const char* s = eq == std::string::npos ? "" : line.c_str() + eq + 1;
        char* end;
        const int v = (int)strtol(s, &end, 10);
        if (k == LIVE_COUNT || end == s || *end) {
            logf("live: \"%s\" ignored (not a live knob, or not a number)", line.c_str());
            continue;
        }
        const int old = table().value[k].exchange(v, std::memory_order_relaxed);
        if (old == v) continue;
        logf("live: %s %d -> %d at present %lld", table().name[k], old, v, (long long)present);
        changed = true;
    }
    return changed;
}
} // namespace agvk
