// The guest page table's windows (gpu/vk/guest_page_windows.h) without the game or a GPU: the knob's parsing, the layout
// at 8 GB (the default before the Duskbloods pools) and at the knob's sizes, the table writer's index (vk_memory.cpp guest_pages_set)
// against the shaders' (spirv_emit_context.cpp guest_lookup, written out here in C++), and the Duskbloods pools that the
// 8 GB first window leaves out. Run by tests/win/guest_page_windows_check.py.
//   guest_page_windows_test.exe [expected first window GB for layout(), from the process's RX_VK_GP_WINDOW_GB]
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <vector>

#include "guest_page_windows.h"

using namespace agvk_gp;

static int fails = 0;
#define CHECK(c, ...)                                   \
    do {                                                \
        if (!(c)) {                                     \
            fails++;                                    \
            std::printf("FAIL %s:%d: ", __FILE__, __LINE__); \
            std::printf(__VA_ARGS__);                   \
            std::printf("\n");                          \
        }                                               \
    } while (0)

// (the shaders' index, as guest_lookup emits it: three unsigned compares and a select; UINT64_MAX for "not inside")
static uint64_t shader_index(const Layout& l, uint64_t addr) {
    const uint64_t oa = addr - l.w[0].base, ob = addr - l.w[1].base, oc = addr - l.w[2].base;
    const bool ia = oa < l.w[0].bytes, ib = ob < l.w[1].bytes, ic = oc < l.w[2].bytes;
    if (!(ia || ib || ic)) return UINT64_MAX;
    return ia ? (oa >> 12) : ib ? (ob >> 12) + l.w[1].first : (oc >> 12) + l.w[2].first;
}

// (the table writer: guest_pages_set's loop over the windows, entries of one range; returns the bytes it covered)
static uint64_t table_set(const Layout& l, std::vector<uint64_t>& table, uint64_t lo, uint64_t hi, uint64_t address) {
    uint64_t covered = 0;
    for (const auto& w : l.w) {
        const uint64_t a0 = (lo > w.base ? lo : w.base) & ~0xFFFull, a1 = hi < w.base + w.bytes ? hi : w.base + w.bytes;
        if (a0 >= a1) continue;
        covered += a1 - (lo > w.base ? lo : w.base);
        const uint64_t first = w.first + ((a0 - w.base) >> 12), count = (a1 - a0 + 0xFFF) >> 12;
        const uint64_t at = address ? address + (a0 - lo) : 0;
        for (uint64_t i = 0; i < count; i++) table.at(first + i) = at ? at + (i << 12) : 0;
    }
    return covered;
}

static void check_layout(uint64_t gb) {
    const Layout l = layout_for(gb << 30);
    CHECK(l.w[0].base == 0x1000000000ull && l.w[0].bytes == gb << 30 && l.w[0].first == 0, "%llu GB: window 1", (unsigned long long)gb);
    CHECK(l.w[1].base == 0x7f00000000ull && l.w[1].bytes == 4ull << 30 && l.w[1].first == (gb << 30) >> 12, "%llu GB: window 2",
          (unsigned long long)gb);
    CHECK(l.w[2].base == 0x10000000000ull && l.w[2].bytes == 4ull << 30 && l.w[2].first == ((gb + 4) << 30) >> 12,
          "%llu GB: window 3", (unsigned long long)gb);
    CHECK(l.entries == ((gb + 8) << 30) >> 12, "%llu GB: entries %llu", (unsigned long long)gb, (unsigned long long)l.entries);
    CHECK(l.w[0].base + l.w[0].bytes <= l.w[1].base && l.w[1].base + l.w[1].bytes <= l.w[2].base, "%llu GB: windows overlap",
          (unsigned long long)gb);

    // (every window's first and last page, and the pages just outside each: the writer and the shaders agree, entries in range)
    std::vector<uint64_t> table(l.entries, 0);
    for (const Window& w : l.w) {
        const uint64_t probes[] = {w.base, w.base + 0x1234, w.base + w.bytes - 4096, w.base + w.bytes - 1, w.base - 1, w.base + w.bytes};
        for (const uint64_t a : probes) {
            const uint64_t e = entry_of(l, a), s = shader_index(l, a);
            CHECK(e == s, "%llu GB: %#llx: entry_of %llu, shaders %llu", (unsigned long long)gb, (unsigned long long)a,
                  (unsigned long long)e, (unsigned long long)s);
            const bool inside = a - w.base < w.bytes;
            if (inside) {
                CHECK(e < l.entries, "%llu GB: %#llx: entry %llu past the table", (unsigned long long)gb, (unsigned long long)a,
                      (unsigned long long)e);
                std::fill(table.begin(), table.end(), 0);
                const uint64_t page = a & ~0xFFFull;
                table_set(l, table, page, page + 4096, 0xd000000000ull);
                CHECK(e < l.entries && table[e] == 0xd000000000ull, "%llu GB: %#llx: the writer's entry is not the shaders'",
                      (unsigned long long)gb, (unsigned long long)a);
            }
        }
    }
    // (a range across window 1's end: the part inside is written, the rest counted as outside)
    std::fill(table.begin(), table.end(), 0);
    const uint64_t end1 = l.w[0].base + l.w[0].bytes;
    const uint64_t cov = table_set(l, table, end1 - 0x10000, end1 + 0x10000, 0xe000000000ull);
    CHECK(cov == 0x10000, "%llu GB: straddling range covered %#llx", (unsigned long long)gb, (unsigned long long)cov);
    CHECK(table[shader_index(l, end1 - 4096)] == 0xe000000000ull + 0xF000, "%llu GB: straddling range's last page inside",
          (unsigned long long)gb);
}

int main(int argc, char** argv) {
    // the knob
    CHECK(window1_bytes_from(nullptr) == kBytes1Default, "unset");
    CHECK(window1_bytes_from("") == kBytes1Default, "empty");
    CHECK(window1_bytes_from("12") == 12ull << 30, "12");
    CHECK(window1_bytes_from("8") == 8ull << 30, "8");
    CHECK(window1_bytes_from("32") == 32ull << 30, "32");
    CHECK(window1_bytes_from("7") == kBytes1Default, "7: below the floor");
    CHECK(window1_bytes_from("33") == kBytes1Default, "33: above the cap");
    CHECK(window1_bytes_from("0") == kBytes1Default, "0");
    CHECK(window1_bytes_from("12GB") == kBytes1Default, "12GB: not a number");
    CHECK(window1_bytes_from("-12") == kBytes1Default, "-12");
    CHECK(window1_bytes_from("99999999999999999999999") == kBytes1Default, "overflow");

    // the 8 GB layout is the old constants exactly (table 32 MB; window 2's entries from 0x200000, window 3's from 0x300000)
    const Layout d = layout_for(8ull << 30);
    CHECK(d.w[1].first == 0x200000 && d.w[2].first == 0x300000 && d.entries * 8 == 32ull << 20, "8 GB layout changed");
    for (uint64_t gb = kWindow1MinGb; gb <= kWindow1MaxGb; gb++) check_layout(gb);

    // the run's pools above 0x1200000000 (20261205_143314Z: 0x121e000000 .. 0x1273000000): outside at 8 GB, inside at 12 GB
    const uint64_t pools[] = {0x121e000000ull, 0x1254000000ull, 0x1273000000ull, 0x1273000000ull + (16ull << 20) - 1};
    const Layout t = layout_for(12ull << 30);
    for (const uint64_t p : pools) {
        CHECK(entry_of(d, p) == UINT64_MAX, "%#llx inside the 8 GB window", (unsigned long long)p);
        CHECK(entry_of(t, p) == (p - 0x1000000000ull) >> 12, "%#llx not at its page in the 12 GB window", (unsigned long long)p);
    }
    CHECK(entry_of(d, 0x113e200000ull) == (0x13e200000ull >> 12), "a pool under 0x1200000000 moved");

    // layout(): what this process's RX_VK_GP_WINDOW_GB gives
    if (argc > 1) {
        const uint64_t want = strtoull(argv[1], nullptr, 10);
        const char* v = getenv("RX_VK_GP_WINDOW_GB");
        CHECK(layout().w[0].bytes == want << 30, "layout() with RX_VK_GP_WINDOW_GB=%s: %llu GB, expected %llu", v ? v : "(unset)",
              (unsigned long long)(layout().w[0].bytes >> 30), (unsigned long long)want);
        CHECK(&layout() == &layout(), "layout() is not one object");
    }
    std::printf("%s: %d failed (first window %llu GB in this process)\n", fails ? "FAIL" : "ok", fails,
                (unsigned long long)(layout().w[0].bytes >> 30));
    return fails ? 1 : 0;
}
