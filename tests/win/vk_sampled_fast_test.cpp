#include "vk_draw_fast.h"
#include <cstdio>
#include <vector>
#include <algorithm>

static int fails;
static void expect(const char* what, bool ok) { printf("%-4s %s\n", ok ? "ok" : "FAIL", what); if (!ok) fails++; }

int main(void) {
    vkfast::SampledSeen seen;
    std::vector<const void*> base;
    int mismatches = 0;
    for (uintptr_t i = 0; i < 2000; i++) {
        const void* p = (const void*)(0x100000 + (i * 0x40));
        const bool dup = std::find(base.begin(), base.end(), p) != base.end();
        const int got = seen.add(p);
        const bool added = got == 1 || got < 0;   /* (full table: caller falls back to linear) */
        if (added == dup) mismatches++;
        if (!dup) base.push_back(p);
    }
    expect("2,000-entry hits match the linear check", mismatches == 0);
    expect("all 2,000 were new", base.size() == 2000);
    seen.reset();
    expect("reset empties", seen.add(base[0]) == 1 && seen.add(base[0]) == 0);

    vkfast::SampledSeen wrap;   /* 2^32 resets: an entry of the first generation must not come back */
    expect("first generation takes an entry", wrap.gen == 1 && wrap.add(base[0]) == 1);
    wrap.gen = UINT32_MAX;
    expect("last generation starts empty", wrap.add(base[0]) == 1 && wrap.add(base[1]) == 1 && wrap.add(base[1]) == 0);
    wrap.reset();
    expect("wrapped past 0", wrap.gen == 1);
    expect("empty after the wrap", wrap.add(base[0]) == 1 && wrap.add(base[1]) == 1 && wrap.add(base[0]) == 0);

    vkfast::SampledSeen collision;
    const void* a = (const void*)(0x100000 + 0x10);
    const void* b = (const void*)(0x100000 + 0x1010);
    expect("colliding pointers both register", collision.add(a) == 1 && collision.add(b) == 1);
    expect("colliding pointer repeated", collision.add(a) == 0 && collision.add(b) == 0);

    vkfast::SampledSeen full;
    int news = 0, full_result = 0;
    for (uintptr_t i = 0; i < 257; i++) {
        const int r = full.add((const void*)(0x200000 + i * 0x10000));
        if (r == 1) news++;
        else if (r < 0) full_result++;
    }
    expect("full table reports fallback", news == 256 && full_result == 1);
    expect("full table still recognizes existing", full.add((const void*)(0x200000)) == 0);

    printf(fails ? "%d FAILED\n" : "ALL PASSED\n", fails);
    return fails != 0;
}
