// (afterglow) The windows of guest memory's page table (vk_memory.cpp guest_pages_set / memory_guest_pages) and the
// shaders' lookup of a pointer no bound buffer holds (spirv_emit_context.cpp DefineGlobalMemoryFunctions): one layout,
// read by both, so the table's entries and the shaders' index of them cannot drift apart.
//
// Three windows, their entries one after the other: the game's memory from 0x1000000000, the pools at 0x7fxxxxxxxx, the
// NVN virtual pools at 0x10000000000. The first was 8 GB, from a game with less memory. The Duskbloods port gives the
// game 10959 MB and places GPU pools up to 0x1273000000 (a hub load and bot match load, run 20261205_143314Z: 86 pool
// lines above 0x1200000000): at 8 GB a pointer a shader follows there found no entry and read 0, as an access outside
// every window always did. It is 16 GB now. RX_VK_GP_WINDOW_GB=<n> (8 to 32): the first window is n GB, the table 2 MB
// larger per GB. Unset or out of range: 16. (The program cache's stamp covers the layout, and RX_VK_GP_WINDOW_GB's value.)
#pragma once
#include <cstdint>
#include <cstdlib>

namespace agvk_gp {

struct Window {
    uint64_t base, bytes, first;   // (first: the window's first entry in the table)
};
struct Layout {
    Window w[3];
    uint64_t entries;   // (8 bytes each)
};

constexpr uint64_t kPageShift = 12;
constexpr uint64_t kBase1 = 0x1000000000ull, kBase2 = 0x7f00000000ull, kBase3 = 0x10000000000ull;
constexpr uint64_t kBytes2 = 4ull << 30, kBytes3 = 4ull << 30;
constexpr uint64_t kBytes1Default = 16ull << 30;
constexpr uint64_t kWindow1MinGb = 8, kWindow1MaxGb = 32;   // (32 GB: an 80 MB table; window 1 then ends at 0x1800000000)
static_assert(kBase1 + (kWindow1MaxGb << 30) <= kBase2, "the first window must end before the second starts");

/// The first window's size from the knob's text: n GB for a whole number from 8 to 32, else the 16 GB default.
inline uint64_t window1_bytes_from(const char* v) {
    if (!v || !*v) return kBytes1Default;
    uint64_t gb = 0;
    for (const char* c = v; *c; c++) {
        if (*c < '0' || *c > '9') return kBytes1Default;
        gb = gb * 10 + (uint64_t)(*c - '0');
        if (gb > kWindow1MaxGb) return kBytes1Default;
    }
    return gb < kWindow1MinGb ? kBytes1Default : gb << 30;
}

constexpr Layout layout_for(uint64_t bytes1) {
    return Layout{{{kBase1, bytes1, 0},
                   {kBase2, kBytes2, bytes1 >> kPageShift},
                   {kBase3, kBytes3, (bytes1 + kBytes2) >> kPageShift}},
                  (bytes1 + kBytes2 + kBytes3) >> kPageShift};
}

/// The process's layout: read once (the shaders translated and the table written must agree for the whole run).
inline const Layout& layout() {
    static const Layout l = layout_for(window1_bytes_from(getenv("RX_VK_GP_WINDOW_GB")));
    return l;
}

/// A guest address's entry, as the shaders compute it, or UINT64_MAX outside every window.
constexpr uint64_t entry_of(const Layout& l, uint64_t addr) {
    for (const Window& w : l.w)
        if (addr - w.base < w.bytes) return w.first + ((addr - w.base) >> kPageShift);   // (unsigned: below the base wraps)
    return UINT64_MAX;
}

}  // namespace agvk_gp
