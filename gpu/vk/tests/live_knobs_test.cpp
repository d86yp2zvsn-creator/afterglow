// Desk test of vk_live.cpp: no Vulkan, no renderer. Run by tests/test_live_knobs.py.
#include "../vk_live.cpp"

#include <cstdio>

namespace agvk {
int logged;
void logf(const char*, ...) { logged++; }
} // namespace agvk
using namespace agvk;

#define CHECK(c) do { if (!(c)) { printf("line %d: %s\n", __LINE__, #c); return 1; } } while (0)

static const char* path;
static bool poll_with(const char* text) {
    { std::ofstream(path, std::ios::binary) << text; }
    bool changed = false;
    for (int i = 0; i < 30; i++) changed |= live_knob_poll(i);
    return changed;
}

int main() {
    path = getenv("RX_LIVE_KNOBS");
    CHECK(path);
    CHECK(live_knob(LIVE_SSBO_WIDE) == 4);          // (from the environment)
    CHECK(live_knob(LIVE_INVALIDATE_WAIT) == 1);    // (set to 0 there: set at all is on)
    CHECK(live_knob(LIVE_SAMPLER_CACHE) == 1);
    CHECK(live_knob(LIVE_BATCH) == -1);

    CHECK(poll_with("RX_VK_BATCH=0\n"));
    CHECK(live_knob(LIVE_BATCH) == 0);
    CHECK(poll_with("RX_VK_BATCH=1\n"));            // (same size, same second)
    CHECK(live_knob(LIVE_BATCH) == 1);
    CHECK(!poll_with("RX_VK_BATCH=1\n"));

    CHECK(poll_with("# a comment\r\nRX_VK_SAMPLER_CACHE=0\r\nRX_VK_WAIT_GPU=2"));
    CHECK(live_knob(LIVE_SAMPLER_CACHE) == 0 && live_knob(LIVE_WAIT_GPU) == 2);
    CHECK(live_knob(LIVE_BATCH) == 1);              // (its line gone: the last value)

    logged = 0;
    CHECK(!poll_with("RX_NOT_A_KNOB=1\nRX_VK_WAIT_GPU=x\nRX_VK_WAIT_GPU\n"));
    CHECK(logged == 3 && live_knob(LIVE_WAIT_GPU) == 2);
    puts("ok: live knobs");
}
