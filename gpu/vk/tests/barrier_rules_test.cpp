// Game-free test of vk_barrier_rules.h (RX_VK_EVENT_SIGNAL_NO_BARRIER): which event signals still record the
// end_pass + full_barrier before them. The GPU's write always keeps its barrier; the CPU's drops it only when asked.
// Build: clang++ -std=c++20 -O1 gpu/vk/tests/barrier_rules_test.cpp; tests\win\barrier_rules.cmd on Windows.
#include <cstdio>

#include "../vk_barrier_rules.h"

namespace {
using namespace agvk::brules;
int failures = 0, checks = 0;
#define CHECK(c, ...)                                                                                                              \
    do {                                                                                                                           \
        checks++;                                                                                                                  \
        if (!(c)) {                                                                                                                \
            failures++;                                                                                                            \
            std::fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #c);                                                     \
            std::fprintf(stderr, __VA_ARGS__);                                                                                     \
            std::fprintf(stderr, "\n");                                                                                            \
        }                                                                                                                          \
    } while (0)

// (the truth table the NOP_SIGNAL_EVENT path relies on, written out independently of the header's own array)
bool expected(bool event_gpu, bool no_barrier_on) {
    return event_gpu || !no_barrier_on;
}
} // namespace

int main() {
    for (int g = 0; g <= 1; g++)
        for (int k = 0; k <= 1; k++) {
            const bool got = event_signal_needs_barrier(g != 0, k != 0);
            CHECK(got == expected(g != 0, k != 0), "event_gpu=%d knob=%d: %d, expected %d", g, k, (int)got,
                  (int)expected(g != 0, k != 0));
            CHECK(got == kEventSignalNeedsBarrier[g][k], "event_gpu=%d knob=%d: the function and its table disagree", g, k);
        }
    // the default, knob unset: every signal keeps its barrier, whichever way the value is written
    CHECK(event_signal_needs_barrier(false, event_signal_no_barrier_on(nullptr)), "the default dropped the CPU write's barrier");
    CHECK(event_signal_needs_barrier(false, event_signal_no_barrier_on("0")), "0 dropped the CPU write's barrier");
    CHECK(event_signal_needs_barrier(true, event_signal_no_barrier_on(nullptr)), "the default dropped the GPU write's barrier");
    CHECK(event_signal_needs_barrier(true, event_signal_no_barrier_on("1")), "the GPU write lost its barrier");
    // atoi's reading, as the other knobs: only a nonzero number turns it on
    const struct {
        const char* v;
        bool on;
    } parse[] = {{nullptr, false}, {"", false}, {"0", false}, {"1", true},   {"2", true},
                 {"-1", true},     {"1x", true}, {"yes", false}, {" 1", true}, {"0x1", false}};
    for (const auto& p : parse)
        CHECK(event_signal_no_barrier_on(p.v) == p.on, "%s: %d", p.v ? p.v : "(null)", (int)event_signal_no_barrier_on(p.v));
    std::printf("%s: %d checks, %d failed\n", failures ? "FAIL" : "ok", checks, failures);
    return failures ? 1 : 0;
}
