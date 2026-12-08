// Desk test: the guest page table's windows (guest_page_windows.h): the 16 GB first window, the knob's parsing and
// clamping, the layout's table size, and the pools the old 8 GB default left out. No renderer, no Vulkan, no GPU.
// Compiled and run by tests/test_guest_page_windows.py.
#include <cstdint>
#include <cstdio>
#include <cstdlib>

#include "guest_page_windows.h"

static int fails;
#define CHECK(x)                                                       \
    do {                                                               \
        if (!(x)) {                                                    \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #x);   \
            fails++;                                                   \
        }                                                              \
    } while (0)

int main() {
    using namespace agvk_gp;
    const uint64_t gb = 1ull << 30;

    // The default is 16 GB: the 10959 MB game's pools reach past the old 8 GB window's end.
    CHECK(kBytes1Default == 16 * gb);
    CHECK(window1_bytes_from(nullptr) == 16 * gb);
    CHECK(window1_bytes_from("") == 16 * gb);

    // The knob: a whole number of GB from 8 to 32, else the default.
    CHECK(window1_bytes_from("8") == 8 * gb);
    CHECK(window1_bytes_from("12") == 12 * gb);
    CHECK(window1_bytes_from("16") == 16 * gb);
    CHECK(window1_bytes_from("32") == 32 * gb);
    CHECK(window1_bytes_from("7") == kBytes1Default);      // (below the floor)
    CHECK(window1_bytes_from("33") == kBytes1Default);     // (above the cap)
    CHECK(window1_bytes_from("0") == kBytes1Default);
    CHECK(window1_bytes_from("12GB") == kBytes1Default);   // (not a number)
    CHECK(window1_bytes_from("-12") == kBytes1Default);
    CHECK(window1_bytes_from("99999999999999999999999") == kBytes1Default);   // (overflow)

    // The default layout: window 2's entries after the first's 4 M pages, the table 48 MB.
    const Layout d = layout_for(kBytes1Default);
    CHECK(d.w[0].base == 0x1000000000ull && d.w[0].bytes == 16 * gb && d.w[0].first == 0);
    CHECK(d.w[1].base == 0x7f00000000ull && d.w[1].first == (16 * gb) >> 12);   // (0x400000)
    CHECK(d.w[2].base == 0x10000000000ull && d.w[2].first == (20 * gb) >> 12);  // (0x500000)
    CHECK(d.entries == (24 * gb) >> 12);
    CHECK(d.entries * 8 == 48ull << 20);
    CHECK(d.w[0].base + d.w[0].bytes < d.w[1].base);

    // The evidence's pool range (20261205_143314Z: 0x126a000000) is inside the default and at its own page.
    CHECK(entry_of(d, 0x126a000000ull) == (0x26a000000ull >> 12));
    CHECK(entry_of(d, 0x13fffff000ull) == (0x3fffff000ull >> 12));   // (the window's last page)
    CHECK(entry_of(d, 0x1400000000ull) == UINT64_MAX);               // (just past it)
    CHECK(entry_of(d, 0x7f00000000ull) == d.w[1].first);             // (the pools' window stays where it was)

    // The knob's 8 GB layout kept window 2 where it used to be, and 32 GB still fits before it.
    CHECK(layout_for(8 * gb).w[1].first == 0x200000);
    CHECK(layout_for(32 * gb).w[1].first == 0x800000);
    CHECK(layout_for(32 * gb).w[0].base + layout_for(32 * gb).w[0].bytes <= layout_for(32 * gb).w[1].base);

    if (fails) {
        std::printf("%d check(s) failed\n", fails);
        return 1;
    }
    std::printf("ok: guest page windows\n");
    return 0;
}
