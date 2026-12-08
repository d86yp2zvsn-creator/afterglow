#include "vk_draw_fast.h"
#include <cstdio>
#include <cstring>

static int fails;
static void expect(const char* what, int ok) { printf("%-4s %s\n", ok ? "ok" : "FAIL", what); if (!ok) fails++; }

struct State {
    bool valid = false;
    const void* cmd = nullptr;
    const void* layout = nullptr;
    uint32_t stages = 0, size = 0;
    uint8_t data[256]{};
};

static bool apply(State& s, vkfast::PushCache& c, bool fast, const void* cmd, const void* layout, uint32_t stages,
                  const void* data, uint32_t n) {
    if (fast && c.same(cmd, layout, stages, data, n)) return false;
    s.valid = true, s.cmd = cmd, s.layout = layout, s.stages = stages, s.size = n;
    std::memcpy(s.data, data, n);
    if (fast) c.save(cmd, layout, stages, data, n);
    return true;
}

int main(void) {
    const char A[] = "aaaa", B[] = "bbbb", C[] = "cccc";
    for (int fast = 0; fast <= 1; fast++) {
        State off, on;
        vkfast::PushCache cache;
        int n_off = 0, n_on = 0;
        const char* seq[] = {A, A, B, A, B, B, C, C};
        for (const char* d : seq) {
            State next = off;
            if (apply(next, cache, false, (void*)1, (void*)2, 1, d, 4)) n_off++;
            off = next;
            State next_on = on;
            if (apply(next_on, cache, fast != 0, (void*)1, (void*)2, 1, d, 4)) n_on++;
            on = next_on;
            expect(fast ? "fast: effective state matches off at each step" : "off: state",
                   on.valid == off.valid && on.size == off.size && !std::memcmp(on.data, off.data, off.size));
        }
        if (fast) expect("fast: redundant pushes skipped", n_on == 5 && n_off == 8);
        else expect("off: every push emitted", n_on == 8);
    }
    vkfast::PushCache c;
    expect("invalid cache never matches", !c.same((void*)1, (void*)2, 1, A, 4));
    c.save((void*)1, (void*)2, 1, A, 4);
    expect("same push skipped", c.same((void*)1, (void*)2, 1, A, 4));
    expect("changed data emitted", !c.same((void*)1, (void*)2, 1, B, 4));
    expect("changed command buffer", !c.same((void*)3, (void*)2, 1, A, 4));
    expect("changed layout", !c.same((void*)1, (void*)3, 1, A, 4));
    expect("changed stages", !c.same((void*)1, (void*)2, 2, A, 4));
    expect("changed size", !c.same((void*)1, (void*)2, 1, A, 3));
    c.reset();
    expect("reset invalidates", !c.same((void*)1, (void*)2, 1, A, 4));
    uint8_t big[257];
    c.save((void*)1, (void*)2, 1, big, 257);
    expect("over-size push is not cached", !c.same((void*)1, (void*)2, 1, big, 257));
    printf(fails ? "%d FAILED\n" : "ALL PASSED\n", fails);
    return fails != 0;
}
