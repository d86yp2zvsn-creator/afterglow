#pragma once
#include <algorithm>
#include <cstdint>
#include <utility>
#include <vector>

// (afterglow, desk) RX_VK_MIRROR_WB_SKIP_CPU: the write-back at a submission's end leaves out the pages the game's
// thread wrote while the submission was recorded. The mirror was filled from guest memory at the submission's start,
// so copying it back put the older page over the newer CPU bytes; the HUD's glyphs are written once, and a lost first
// write is missing for the run (SPEED.md, "The VRAM mirror made safe", M5). Off: today's mode 1.
namespace agvk::mirrorwb {
/// The soft write watch's page.
inline constexpr uint64_t page = 4096;

/// On when the knob is set and non-zero, and RX_VK_WB_REPORTS is not (that experiment writes every page back).
inline bool on(const char* skip, const char* reports) {
    if (!skip || reports) return false;
    for (; *skip == ' ' || *skip == '\t'; skip++) {}
    return *skip >= '1' && *skip <= '9';
}

/// Cuts the whole pages in `pages` (guest page numbers) out of `runs` (ascending, half-open [lo, hi) pool offsets),
/// merging what remains. `pool_lo` is the pool's guest base. Returns the bytes cut.
inline uint64_t cut(uint64_t pool_lo, std::vector<uint32_t> pages,
                    std::vector<std::pair<uint64_t, uint64_t>>& runs) {
    if (pages.empty() || runs.empty()) return 0;
    std::sort(pages.begin(), pages.end());
    pages.erase(std::unique(pages.begin(), pages.end()), pages.end());
    std::vector<std::pair<uint64_t, uint64_t>> out;
    uint64_t cut_bytes = 0;
    size_t first = 0;
    for (const auto& r : runs) {
        const uint64_t lo = r.first, hi = r.second;
        if (lo >= hi) continue;
        const uint64_t g_lo = pool_lo + lo, g_hi = pool_lo + hi;
        while (first < pages.size() && ((uint64_t)pages[first] + 1) * page <= g_lo) first++;
        uint64_t at = lo;
        for (size_t i = first; i < pages.size(); i++) {
            const uint64_t p_lo = (uint64_t)pages[i] * page;
            if (p_lo >= g_hi) break;
            const uint64_t p_hi = p_lo + page;
            // (a page straddling the run's start is below it in part: its overlap starts at the run)
            const uint64_t a = p_lo > g_lo ? std::max(at, p_lo - pool_lo) : at;
            const uint64_t b = std::min(hi, p_hi - pool_lo);   // (p_hi > g_lo >= pool_lo)
            if (b <= a) continue;
            if (a > at) out.push_back({at, a});
            cut_bytes += b - a;
            at = b;
        }
        if (at < hi) out.push_back({at, hi});
    }
    runs.swap(out);
    return cut_bytes;
}
} // namespace agvk::mirrorwb
