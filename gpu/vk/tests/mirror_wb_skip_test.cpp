// Desk test: RX_VK_MIRROR_WB_SKIP_CPU's decision and page cut (mirror_wb_skip.h). No renderer, no Vulkan, no GPU:
// compiled and run by tests/test_mirror_wb_skip.py.
#include <cstdint>
#include <cstdio>
#include <utility>
#include <vector>

#include "mirror_wb_skip.h"

static int fails;
#define CHECK(x)                                                       \
    do {                                                               \
        if (!(x)) {                                                    \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #x);   \
            fails++;                                                   \
        }                                                              \
    } while (0)

using Run = std::pair<uint64_t, uint64_t>;

static bool same(const std::vector<Run>& a, const std::vector<Run>& b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); i++)
        if (a[i] != b[i]) return false;
    return true;
}

int main() {
    using namespace agvk::mirrorwb;

    // Off is the default: unset or 0 changes nothing (today's mode 1). RX_VK_WB_REPORTS wins over the knob.
    CHECK(!on(nullptr, nullptr));
    CHECK(!on("", nullptr));
    CHECK(!on("0", nullptr));
    CHECK(!on(" 0", nullptr));
    CHECK(on("1", nullptr));
    CHECK(on("1 ", nullptr));
    CHECK(on("2", nullptr));
    CHECK(on("\t1", nullptr));
    CHECK(!on(nullptr, "1"));
    CHECK(!on("1", ""));
    CHECK(!on("1", "1"));

    const uint64_t lo = 0x10000;   // (a pool's guest base, page aligned)

    // A page in the middle of a run is cut whole; the run's parts on either side stay.
    {
        std::vector<Run> runs{{0, 0x3000}};
        CHECK(cut(lo, {0x11}, runs) == 0x1000);
        CHECK(same(runs, {{0, 0x1000}, {0x2000, 0x3000}}));
    }
    // The first and last pages: the rest of the run stays.
    {
        std::vector<Run> runs{{0, 0x3000}};
        CHECK(cut(lo, {0x10}, runs) == 0x1000);
        CHECK(same(runs, {{0x1000, 0x3000}}));
    }
    {
        std::vector<Run> runs{{0, 0x3000}};
        CHECK(cut(lo, {0x12}, runs) == 0x1000);
        CHECK(same(runs, {{0, 0x2000}}));
    }
    // Adjacent pages cut as one: nothing is left but a merged run before them.
    {
        std::vector<Run> runs{{0, 0x4000}};
        CHECK(cut(lo, {0x11, 0x12}, runs) == 0x2000);
        CHECK(same(runs, {{0, 0x1000}, {0x3000, 0x4000}}));
    }
    // Every page of the run: nothing is copied.
    {
        std::vector<Run> runs{{0, 0x2000}};
        CHECK(cut(lo, {0x10, 0x11}, runs) == 0x2000);
        CHECK(runs.empty());
    }
    // A page outside the runs (below or above) is not cut, and the runs are untouched.
    {
        std::vector<Run> runs{{0x1000, 0x2000}};
        CHECK(cut(lo, {0x10, 0x12, 0x13}, runs) == 0);
        CHECK(same(runs, {{0x1000, 0x2000}}));
    }
    // A run that is part of a page: only the overlap is cut.
    {
        std::vector<Run> runs{{0x100, 0x200}};
        CHECK(cut(lo, {0x10}, runs) == 0x100);
        CHECK(runs.empty());
    }
    {
        std::vector<Run> runs{{0x100, 0x1200}};
        CHECK(cut(lo, {0x11}, runs) == 0x200);
        CHECK(same(runs, {{0x100, 0x1000}}));
    }
    // Several runs: a page between them cuts nothing, one over the second cuts only its part.
    {
        std::vector<Run> runs{{0, 0x800}, {0x1800, 0x2000}};
        CHECK(cut(lo, {0x10}, runs) == 0x800);
        CHECK(same(runs, {{0x1800, 0x2000}}));   // (an emptied run is dropped)
    }
    {
        std::vector<Run> runs{{0, 0x800}, {0x1800, 0x2000}};
        CHECK(cut(lo, {0x11}, runs) == 0x800);
        CHECK(same(runs, {{0, 0x800}}));
    }
    // Unordered and repeated pages give the same answer.
    {
        std::vector<Run> runs{{0, 0x3000}};
        CHECK(cut(lo, {0x12, 0x10, 0x10}, runs) == 0x2000);
        CHECK(same(runs, {{0x1000, 0x2000}}));
    }
    // A page below the pool (another pool's) cuts nothing and is not mistaken for offset 0.
    {
        std::vector<Run> runs{{0, 0x1000}};
        CHECK(cut(lo, {0xf}, runs) == 0);
        CHECK(same(runs, {{0, 0x1000}}));
    }
    // Empty input: no pages, no runs.
    {
        std::vector<Run> runs{{0, 0x1000}};
        CHECK(cut(lo, {}, runs) == 0);
        CHECK(same(runs, {{0, 0x1000}}));
    }
    {
        std::vector<Run> runs;
        CHECK(cut(lo, {0x10}, runs) == 0);
        CHECK(runs.empty());
    }

    if (fails) {
        std::printf("%d check(s) failed\n", fails);
        return 1;
    }
    std::printf("ok: mirror write-back CPU page skip\n");
    return 0;
}
