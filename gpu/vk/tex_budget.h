#pragma once
#include <cstdint>

// (afterglow, desk) The texture cache's budget rules, out of vk_texture.cpp so a test can run them
// (tests/test_tex_budget_mirror2.py). The old rule is the default; the knobs are off.
namespace agvk::texbudget {
constexpr uint64_t kMiB = 1024ull * 1024ull;
constexpr uint64_t kCap = 6144ull * kMiB;   // (afterglow: a 16 GB card's 10.8 GB filled and read as a leak, 105/106)
constexpr unsigned kPct = 70;               // (of the driver's allowance, when the card is known)

struct Knobs {
    int64_t mb = 0;    // RX_VK_TEX_BUDGET_MB (0: none)
    int pct = 0;       // RX_VK_TEX_BUDGET_PCT (0: 70% capped at 6144 MB, as before)
    int low_pct = 0;   // RX_VK_EVICT_LOW_PCT (0: 7/8 of the budget, as before)
};

/// The cache's ceiling: explicit MB, else pct of the driver's allowance, else 70% capped at 6144 MB.
inline uint64_t own_bytes(bool known, uint64_t allowed, const Knobs& k) {
    if (k.mb > 0) {
        const uint64_t want = (uint64_t)k.mb * kMiB;
        return known && want > allowed ? allowed : want;
    }
    if (!known) return 4096ull * kMiB;
    if (k.pct > 0) {   // (the adaptive rule: no fixed cap, 97% of the allowance at most)
        const uint64_t pct = k.pct > 97 ? 97 : (uint64_t)k.pct;
        return allowed * pct / 100;
    }
    const uint64_t v = allowed / 10 * 7;   // (as before: this order, the truncation included)
    return v < kCap ? v : kCap;
}

/// Default RX_VK_TEX_BUDGET_PCT by VRAM tier: 65% on <= 6.5 GiB cards so active scenes don't thrash, 48% on > 6.5 GiB.
inline int default_pct(uint64_t vram_bytes) {
    return (vram_bytes > 0 && vram_bytes <= (6ull << 30) + (512ull << 20)) ? 65 : 48;
}

/// Apply 90% working-set pressure and 97% hard-VRAM squeeze against a recent-60-frame floor.
/// On 97% hard pressure, the floor drops to recent_60 (no 256 MiB pad, capped at allowed / 2) so 4 GB cards can still squeeze.
inline uint64_t apply_pressure(uint64_t budget, uint64_t total_bytes, uint64_t used, uint64_t allowed,
                               uint64_t block_free, uint64_t recent_60, bool by_blocks) {
    const uint64_t pressure = by_blocks ? used : used - (used < block_free ? used : block_free);
    const uint64_t half_allowed = allowed / 2;
    const uint64_t soft_floor = (recent_60 + 256ull * kMiB) < half_allowed ? (recent_60 + 256ull * kMiB) : half_allowed;
    if (pressure > allowed / 10 * 9) {
        const uint64_t over = pressure - allowed / 10 * 9;
        const uint64_t squeezed = total_bytes > over ? total_bytes - over : 0;
        const uint64_t target = squeezed > soft_floor ? squeezed : soft_floor;
        if (target < budget) budget = target;
    }
    if (!by_blocks && used > allowed / 100 * 97) {
        const uint64_t over = used - allowed / 100 * 97;
        const uint64_t squeezed = total_bytes > over ? total_bytes - over : 0;
        const uint64_t hard_floor = recent_60 < half_allowed ? recent_60 : half_allowed;
        const uint64_t target = squeezed > hard_floor ? squeezed : hard_floor;
        if (target < budget) budget = target;
    }
    return budget;
}

/// Where eviction stops: the low-water mark (the loop evicts down to it, not to the budget).
inline uint64_t low_water(uint64_t budget, const Knobs& k) {
    if (k.low_pct > 0) {
        const uint64_t pct = k.low_pct > 100 ? 100 : (uint64_t)k.low_pct;
        return budget * pct / 100;
    }
    return budget / 8 * 7;
}
} // namespace agvk::texbudget
