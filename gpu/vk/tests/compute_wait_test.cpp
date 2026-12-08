// Desk test of RX_VK_COMPUTE_WAIT's reading (gpu/vk/compute_wait.h). No renderer, no Vulkan, no GPU, no game.
// Build: clang++ -std=c++20 -O1 gpu/vk/tests/compute_wait_test.cpp; tests\win\compute_wait.cmd on Windows.
#include <cstdio>

#include "../compute_wait.h"

namespace {
using agvk::computewait::on;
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
} // namespace

int main() {
    // off by default: unset, empty and 0 change nothing (a dispatch is left out as before)
    CHECK(!on(nullptr), "unset turned the wait on");
    CHECK(!on(""), "empty turned the wait on");
    CHECK(!on("0"), "0 turned the wait on");
    // on for the number the report names, and for any other nonzero as the other knobs' atoi
    CHECK(on("1"), "1 did not turn the wait on");
    const struct {
        const char* v;
        bool want;
    } parse[] = {{nullptr, false}, {"", false}, {"0", false}, {"1", true},  {"2", true},
                 {"-1", true},    {"1x", true}, {"yes", false}, {" 1", true}, {"0x1", false}};
    for (const auto& p : parse)
        CHECK(on(p.v) == p.want, "%s: %d", p.v ? p.v : "(null)", (int)on(p.v));
    std::printf("%s: %d checks, %d failed\n", failures ? "FAIL" : "ok", checks, failures);
    return failures ? 1 : 0;
}
