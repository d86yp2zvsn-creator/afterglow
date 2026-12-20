// Desk test: the texture cache's budget rule (tex_budget.h) and the RX_VK_MIRROR=2 policy (mirror2_policy.h).
// No renderer, no Vulkan, no GPU: compiled and run by tests/test_tex_budget_mirror2.py.
#include <cstdio>

#include "mirror2_policy.h"
#include "tex_budget.h"

static int fails;
#define CHECK(x)                                                       \
    do {                                                               \
        if (!(x)) {                                                    \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #x);   \
            fails++;                                                   \
        }                                                              \
    } while (0)

int main() {
    using namespace agvk;
    using namespace agvk::texbudget;
    const uint64_t mib = kMiB;

    // The old rule is the default: 70% of the allowance, capped at 6144 MB, or 4096 MB unknown.
    {
        const Knobs old{};
        CHECK(own_bytes(false, 0, old) == 4096 * mib);
        CHECK(own_bytes(true, 10000 * mib, old) == kCap);   // (70% is 7000, the cap 6144)
        CHECK(own_bytes(true, 8192 * mib, old) == 8192 * mib / 10 * 7);
        CHECK(own_bytes(true, 11175 * mib, old) == kCap);   // (the RTX 5070 run: 70% is 7819, the cap 6144)
        CHECK(own_bytes(true, 20480 * mib, old) == kCap);
        CHECK(low_water(6144 * mib, old) == 5376 * mib);    // (7/8: the 751 MB the 5070 run shed at once)
    }

    // RX_VK_TEX_BUDGET_PCT: a fraction of the card, no fixed cap (97% at most).
    {
        Knobs k{};
        k.pct = 85;
        CHECK(own_bytes(true, 11175 * mib, k) == 11175 * mib * 85 / 100);
        CHECK(own_bytes(true, 10000 * mib, k) == 8500 * mib);
        k.pct = 99;
        CHECK(own_bytes(true, 10000 * mib, k) == 9700 * mib);
        k.pct = 0;
        CHECK(own_bytes(true, 10000 * mib, k) == kCap);   // (back to the old rule: the cap)
    }

    // RX_VK_TEX_BUDGET_MB: explicit, never past what the driver allows, and it stands without one.
    {
        Knobs k{};
        k.mb = 7000;
        CHECK(own_bytes(true, 11175 * mib, k) == 7000 * mib);
        CHECK(own_bytes(false, 0, k) == 7000 * mib);
        k.mb = 12000;
        CHECK(own_bytes(true, 11175 * mib, k) == 11175 * mib);
    }

    // RX_VK_EVICT_LOW_PCT: evict only down to the mark, not 12.5% past it.
    {
        Knobs k{};
        k.low_pct = 97;
        CHECK(low_water(6144 * mib, k) == 6144 * mib * 97 / 100);
        CHECK(low_water(7822 * mib, k) > low_water(7822 * mib, Knobs{}));
        k.low_pct = 150;
        CHECK(low_water(1000 * mib, k) == 1000 * mib);
    }

    using namespace agvk::mirror2;

    // RX_VK_MIRROR: 2 is read-only, 1 today's, anything else off.
    CHECK(mode_from_value(0) == Mode::Off);
    CHECK(mode_from_value(1) == Mode::Full);
    CHECK(mode_from_value(2) == Mode::ReadOnly);
    CHECK(mode_from_value(7) == Mode::Off);
    CHECK(mode_from_value(-2) == Mode::Off);

    // The four draw inputs and a read-only storage bind are eligible; every other use refuses the pool.
    CHECK(draws_input(BindKind::Vertex));
    CHECK(draws_input(BindKind::Index));
    CHECK(draws_input(BindKind::Uniform));
    CHECK(draws_input(BindKind::Indirect));
    CHECK(!draws_input(BindKind::Unknown));
    CHECK(!draws_input(BindKind::StorageRead));
    CHECK(!draws_input(BindKind::StorageWrite));
    CHECK(!draws_input(BindKind::InlineUniform));
    CHECK(!draws_input(BindKind::CopyDst));
    CHECK(read_only_input(BindKind::StorageRead));   // (a read-only SSBO is a mirror input now)
    CHECK(!read_only_input(BindKind::StorageWrite));
    CHECK(!read_only_input(BindKind::Unknown));

    CHECK(!refuses(BindKind::Vertex, false));
    CHECK(refuses(BindKind::Vertex, true));   // (a written vertex range is not a draw input any more)
    CHECK(!refuses(BindKind::StorageRead, false));
    CHECK(refuses(BindKind::StorageRead, true));   // (a written storage read is not read-only)
    CHECK(refuses(BindKind::Unknown, false));  // (an unclassified bind refuses: the safe default)
    CHECK(refuses(BindKind::StorageWrite, false));

    // A pool is eligible only while every bind seen was a read-only input; the first other one is for good.
    {
        Use u{};
        u = note(u, BindKind::Vertex, false);
        u = note(u, BindKind::Uniform, false);
        CHECK(eligible(u));
        u = note(u, BindKind::StorageRead, false);
        CHECK(eligible(u));
        u = note(u, BindKind::StorageWrite, true);
        CHECK(!eligible(u));
        u = note(u, BindKind::Vertex, false);   // (still refused: not un-refused by a later draw input)
        CHECK(!eligible(u));
        CHECK(u.refused && u.input);
    }
    {
        Use u{};
        u = note(u, BindKind::Index, false);
        CHECK(eligible(u));
    }

    // Bind selection: mirror for a draw input, refuse for anything else, guest while there is no mirror.
    {
        Choice c = choose(true, BindKind::Vertex, false);
        CHECK(c.mirror && !c.refuse);
        c = choose(true, BindKind::StorageRead, false);
        CHECK(c.mirror && !c.refuse);
        c = choose(true, BindKind::StorageRead, true);
        CHECK(!c.mirror && c.refuse);
        c = choose(true, BindKind::Vertex, true);
        CHECK(!c.mirror && c.refuse);
        c = choose(false, BindKind::Uniform, false);
        CHECK(!c.mirror && !c.refuse);
    }

    // The wiring's four read-only kinds, and the refusing ones, are fixed: a UI pool's storage or a
    // bind that names no kind never mirrors, while an unmirrored draw input stays in guest memory.
    CHECK(choose(true, BindKind::Index, false).mirror);
    CHECK(choose(true, BindKind::Indirect, false).mirror);
    CHECK(choose(true, BindKind::StorageRead, false).mirror);
    CHECK(!choose(false, BindKind::Index, false).mirror && !choose(false, BindKind::Index, false).refuse);
    CHECK(choose(false, BindKind::StorageWrite, false).refuse);
    CHECK(choose(false, BindKind::Unknown, false).refuse);
    CHECK(!choose(false, BindKind::StorageWrite, false).mirror);
    CHECK(refuses(BindKind::StorageWrite, true));
    CHECK(refuses(BindKind::Unknown, true));
    CHECK(refuses(BindKind::Uniform, true));   // (a written draw input is not read-only)
    {
        Use u{};
        u = note(u, BindKind::Uniform, false);
        CHECK(eligible(u));
        u = note(u, BindKind::StorageWrite, true);   // (the HUD's storage: refused for the pool's life)
        CHECK(!eligible(u));
        CHECK(u.refused && u.input);
    }
    {
        Use u{};
        u = note(u, BindKind::Vertex, true);
        CHECK(!eligible(u) && u.refused);
    }

    // Adaptive default_pct by VRAM tier: 65% on <= 6.5 GiB, 48% on > 6.5 GiB.
    CHECK(default_pct(4096 * mib) == 65);
    CHECK(default_pct(6144 * mib) == 65);
    CHECK(default_pct(6656 * mib) == 65);
    CHECK(default_pct(8192 * mib) == 48);
    CHECK(default_pct(12288 * mib) == 48);
    CHECK(default_pct(0) == 48);

    // 4 GB card under 97% hard pressure: must still squeeze even when block_free >= 1 GiB and recent_60 is small.
    {
        const uint64_t allowed = 3584 * mib;   // ~3.5 GiB
        const uint64_t budget = 2200 * mib;
        const uint64_t total = 1600 * mib;
        const uint64_t used = 3550 * mib;      // > 97% of 3584 MiB (3476 MiB)
        const uint64_t block_free = 1200 * mib; // >= 1 GiB free inside VMA blocks
        const uint64_t recent_60 = 900 * mib;
        const uint64_t squeezed = apply_pressure(budget, total, used, allowed, block_free, recent_60, false);
        CHECK(squeezed < total);
        CHECK(squeezed >= recent_60);
    }
    // 12 GB card under 90% working-set pressure: soft floor respects recent_60 + 256 MiB (capped at allowed / 2).
    {
        const uint64_t allowed = 11000 * mib;
        const uint64_t budget = 5280 * mib;
        const uint64_t total = 5000 * mib;
        const uint64_t used = 10500 * mib;     // pressure = 10200 > 9900 (90%)
        const uint64_t block_free = 300 * mib;
        const uint64_t recent_60 = 4900 * mib;
        const uint64_t squeezed = apply_pressure(budget, total, used, allowed, block_free, recent_60, false);
        CHECK(squeezed == 5156 * mib);         // recent_60 + 256 MiB = 5156 < budget (5280) and < allowed/2 (5500)
    }

    if (fails) {
        std::printf("%d check(s) failed\n", fails);
        return 1;
    }
    std::printf("ok: tex_budget and mirror2 policy\n");
    return 0;
}
