// The bookkeeping of RX_VK_NOCPU_DEVICE (gpu/vk/nocpu_pools.h) without the game or a GPU: the CPU_NO_ACCESS pools of a pool
// list, an import range kept out of them, the committed-bytes scan (a fake query, then VirtualQuery over a real reservation
// with one 64 KB granule committed), and which GPU ranges lie in VRAM-held pools (physical and through a virtual mapping).
// Run by tests/win/nocpu_pools_check.py.
#include <cstdint>
#include <cstdio>
#include <map>
#include <vector>

#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include "nocpu_pools.h"

using namespace agvk_nocpu;

static int fails = 0;
#define CHECK(c, ...)                                        \
    do {                                                     \
        if (!(c)) {                                          \
            fails++;                                         \
            std::printf("FAIL %s:%d: ", __FILE__, __LINE__); \
            std::printf(__VA_ARGS__);                        \
            std::printf("\n");                               \
        }                                                    \
    } while (0)

int main() {
    constexpr uint64_t MB = 1ull << 20, A = 4096;
    // (a Duskbloods list: the four CPU_NO_ACCESS pools, two CPU pools between them, one of size 0, unsorted)
    const uint64_t addr[] = {0x12574a0000, 0x121c350000, 0x1200000000, 0x121dca0000, 0x126a0a0000, 0x1300000000, 0x1310000123};
    const uint64_t size[] = {300 * MB, 25 * MB, 64 * MB, 920 * MB, 150 * MB, 16 * MB, 0};
    const uint32_t flags[] = {0x189, 0xa1, 0x24, 0x189, 0x189, 0x0a, 0x1};
    Ranges r;
    r.from_list(addr, size, flags, 7, A);
    CHECK(r.r.size() == 4, "4 CPU_NO_ACCESS pools, got %zu", r.r.size());
    for (size_t i = 1; i < r.r.size(); i++) CHECK(r.r[i - 1].lo < r.r[i].lo, "sorted by lo");
    CHECK(r.r.size() == 4 && r.r[0].lo == 0x121c350000 && r.r[0].hi == 0x121c350000 + 25 * MB && r.r[0].flags == 0xa1, "first");
    {   // (aligned outwards)
        const uint64_t a2[] = {0x5000100}, s2[] = {0x10};
        const uint32_t f2[] = {0x1};
        Ranges q;
        q.from_list(a2, s2, f2, 1, A);
        CHECK(q.r.size() == 1 && q.r[0].lo == 0x5000000 && q.r[0].hi == 0x5001000, "aligned outwards");
    }
    // find / holds / overlaps
    const uint64_t big = 0x121dca0000, big_hi = big + 920 * MB;
    CHECK(r.find(big) && r.find(big)->lo == big, "find at lo");
    CHECK(r.find(big_hi - 1) && r.find(big_hi - 1)->lo == big, "find at the last byte");
    CHECK(!r.find(big_hi) || r.find(big_hi)->lo != big, "find past hi");
    CHECK(!r.find(0x1200000000), "a CPU pool is not found");
    CHECK(r.holds(big + MB, big + 2 * MB), "holds inside");
    CHECK(!r.holds(big_hi - MB, big_hi + MB), "does not hold across its end");
    CHECK(r.overlaps(big_hi - 1, big_hi + MB), "overlaps its last byte");
    CHECK(!r.overlaps(0x1200000000, 0x1200000000 + 64 * MB), "no overlap with a CPU pool");
    CHECK(!r.overlaps(big_hi, big_hi + 0x1000) || r.find(big_hi), "touching its end is no overlap");
    // clip: a 16 MB chunk around a request in the CPU pool below the 25 MB pool reaches into it: cut at its lo
    {
        const uint64_t p25 = 0x121c350000;
        uint64_t lo = p25 - 8 * MB, hi = p25 + 8 * MB;   // (chunk)
        r.clip(p25 - 0x2000, p25 - 0x1000, lo, hi);
        CHECK(lo == p25 - 8 * MB && hi == p25, "chunk cut at the pool's lo: %llx..%llx", (unsigned long long)lo, (unsigned long long)hi);
        lo = p25 + 24 * MB, hi = p25 + 40 * MB;   // (a request in the 920 MB pool, just after the 25 MB one)
        r.clip(big + 0x1000, big + 0x2000, lo, hi);
        CHECK(lo == p25 + 25 * MB && hi == p25 + 40 * MB, "chunk cut at the pool's hi");
        lo = p25 + 24 * MB, hi = p25 + 40 * MB;   // (a request in the gap between the two: cut on both sides)
        r.clip(p25 + 25 * MB + 0x1000, p25 + 25 * MB + 0x2000, lo, hi);
        CHECK(lo == p25 + 25 * MB && hi == big, "cut in the gap: %llx..%llx", (unsigned long long)lo, (unsigned long long)hi);
        lo = big, hi = big + 16 * MB;   // (a request inside its own pool: left alone)
        r.clip(big + 0x1000, big + 0x2000, lo, hi);
        CHECK(lo == big && hi == big + 16 * MB, "own pool left");
        lo = 0x1200000000, hi = 0x1200000000 + 16 * MB;   // (nowhere near: left)
        r.clip(0x1200000000, 0x1200001000, lo, hi);
        CHECK(lo == 0x1200000000 && hi == 0x1200000000 + 16 * MB, "far chunk left");
        // (between two pools: cut on both sides)
        Ranges two;
        two.add(0x10000000, 0x10100000, 1);
        two.add(0x10300000, 0x10400000, 1);
        lo = 0x10000000, hi = 0x11000000;
        two.clip(0x10180000, 0x10181000, lo, hi);
        CHECK(lo == 0x10100000 && hi == 0x10300000, "cut both sides: %llx..%llx", (unsigned long long)lo, (unsigned long long)hi);
        CHECK(lo <= 0x10180000 && hi >= 0x10181000, "the request stays inside");
    }
    // add / remove keep the order
    {
        Ranges d;
        d.add(0x3000, 0x4000, 1);
        d.add(0x1000, 0x2000, 1);
        d.add(0x5000, 0x6000, 1);
        CHECK(d.r.size() == 3 && d.r[0].lo == 0x1000 && d.r[1].lo == 0x3000 && d.r[2].lo == 0x5000, "add sorted");
        d.remove(0x3000);
        CHECK(d.r.size() == 2 && d.r[1].lo == 0x5000, "remove");
        d.remove(0x9000);
        CHECK(d.r.size() == 2, "remove of none");
    }
    // committed_bytes with a fake query: regions [0,0x10000) reserved, [0x10000,0x30000) committed, [0x30000,..) reserved
    {
        auto q = [](uint64_t a, uint64_t* end, bool* c) {
            if (a < 0x10000) return *end = 0x10000, *c = false, true;
            if (a < 0x30000) return *end = 0x30000, *c = true, true;
            return *end = 0x100000, *c = false, true;
        };
        CHECK(committed_bytes(0, 0x10000, q) == 0, "reserved only");
        CHECK(committed_bytes(0, 0x100000, q) == 0x20000, "the committed part: %llx", (unsigned long long)committed_bytes(0, 0x100000, q));
        CHECK(committed_bytes(0x20000, 0x8000, q) == 0x8000, "inside the committed part");
        auto broken = [](uint64_t a, uint64_t* end, bool* c) { return a < 0x8000 ? (*end = 0x8000, *c = false, true) : false; };
        CHECK(committed_bytes(0, 0x10000, broken) == 0x8000, "past what the query says: counted as committed");
    }
    // committed_bytes over a real reservation: 4 MB reserved, one 64 KB granule committed in the middle
    {
        uint8_t* base = (uint8_t*)VirtualAlloc(nullptr, 4 * MB, MEM_RESERVE, PAGE_NOACCESS);
        CHECK(base != nullptr, "VirtualAlloc reserve");
        if (base) {
            auto vq = [&](uint64_t a, uint64_t* end, bool* c) {
                MEMORY_BASIC_INFORMATION mi{};
                if (VirtualQuery(base + a, &mi, sizeof mi) != sizeof mi) return false;
                *end = (uint64_t)((uint8_t*)mi.BaseAddress + mi.RegionSize - base);
                *c = mi.State == MEM_COMMIT;
                return true;
            };
            CHECK(committed_bytes(0, 4 * MB, vq) == 0, "never committed");
            VirtualAlloc(base + 2 * MB, 0x10000, MEM_COMMIT, PAGE_READWRITE);
            CHECK(committed_bytes(0, 4 * MB, vq) == 0x10000, "one granule: %llx", (unsigned long long)committed_bytes(0, 4 * MB, vq));
            CHECK(committed_bytes(0, 2 * MB, vq) == 0, "the half before it");
            CHECK(committed_bytes(2 * MB + 0x8000, 0x10000, vq) == 0x8000, "a range across its end");
            VirtualFree(base, 0, MEM_RELEASE);
        }
    }
    // in_device_pools: physical addresses, then a virtual range whose 64 KB pages map into a VRAM-held pool or not
    {
        Ranges dev;
        dev.add(0x40000000, 0x40400000, 0x189);   // (4 MB in VRAM)
        auto none = [](uint64_t) { return (uint64_t)0; };
        CHECK(in_device_pools(dev, 0x40001000, 0x1000, none), "physical inside");
        CHECK(!in_device_pools(dev, 0x403ff000, 0x2000, none), "physical across its end");
        CHECK(!in_device_pools(dev, 0x50000000, 0x1000, none), "physical elsewhere");
        CHECK(!in_device_pools(Ranges{}, 0x40001000, 0x1000, none), "no pools in VRAM");
        CHECK(!in_device_pools(dev, 0x40001000, 0, none), "empty range");
        const uint64_t V = kVirtualBase + 0x100000000;
        std::map<uint64_t, uint64_t> pages = {{V, 0x40010000}, {V + kVPage, 0x40030000}, {V + 3 * kVPage, 0x60000000}};
        auto g = [&](uint64_t a) {
            auto it = pages.find(a & ~(kVPage - 1));
            return it == pages.end() ? 0 : it->second + (a & (kVPage - 1));
        };
        CHECK(in_device_pools(dev, V + 0x100, 2 * kVPage - 0x200, g), "two virtual pages, both in VRAM");
        CHECK(in_device_pools(dev, V, 3 * kVPage, g), "with an unmapped page: the mapped ones decide");
        CHECK(!in_device_pools(dev, V, 4 * kVPage, g), "a page mapped elsewhere");
        CHECK(!in_device_pools(dev, V + 2 * kVPage, kVPage, g), "only unmapped pages");
    }
    // committed_runs: the committed regions as runs, neighbours merged
    {
        auto q = [](uint64_t a, uint64_t* end, bool* c) {
            if (a < 0x10000) return *end = 0x10000, *c = false, true;
            if (a < 0x20000) return *end = 0x20000, *c = true, true;   // (two committed regions side by side: one run)
            if (a < 0x30000) return *end = 0x30000, *c = true, true;
            if (a < 0x50000) return *end = 0x50000, *c = false, true;
            if (a < 0x60000) return *end = 0x60000, *c = true, true;
            return *end = 0x100000, *c = false, true;
        };
        std::vector<std::pair<uint64_t, uint64_t>> runs;
        CHECK(committed_runs(0, 0x100000, q, runs) && runs.size() == 2, "two runs, got %zu", runs.size());
        CHECK(runs.size() == 2 && runs[0].first == 0x10000 && runs[0].second == 0x30000, "the first, merged");
        CHECK(runs.size() == 2 && runs[1].first == 0x50000 && runs[1].second == 0x60000, "the second");
        runs.clear();
        CHECK(committed_runs(0x18000, 0x40000, q, runs) && runs.size() == 2 && runs[0].first == 0x18000 && runs[1].second == 0x58000,
              "cut to the range asked");
        runs.clear();
        CHECK(committed_runs(0, 0x10000, q, runs) && runs.empty(), "none committed");
        auto broken = [](uint64_t a, uint64_t* end, bool* c) { return a < 0x8000 ? (*end = 0x8000, *c = false, true) : false; };
        runs.clear();
        CHECK(!committed_runs(0, 0x10000, broken, runs), "past what the query says: false");
    }
    // clamp_run: a contiguous run cut at the edges of pools in VRAM (two side by side, as Duskbloods' 300 and 150 MB ones)
    {
        Ranges dev;
        dev.add(0x40000000, 0x40400000, 0x189);
        dev.add(0x40400000, 0x40500000, 0x189);
        dev.add(0x50000000, 0x50100000, 0x189);
        CHECK(clamp_run(dev, 0x40100000, 0x10000000) == 0x300000, "inside the first: to its end, not into the next");
        CHECK(clamp_run(dev, 0x40100000, 0x1000) == 0x1000, "inside, short: as it was");
        CHECK(clamp_run(dev, 0x40480000, 0x10000000) == 0x80000, "inside the second: to its end");
        CHECK(clamp_run(dev, 0x3ff00000, 0x200000) == 0x100000, "before the first: up to its start");
        CHECK(clamp_run(dev, 0x3ff00000, 0x80000) == 0x80000, "before it, not reaching it: as it was");
        CHECK(clamp_run(dev, 0x40600000, 0x20000000) == 0x50000000 - 0x40600000, "between: up to the next one");
        CHECK(clamp_run(dev, 0x60000000, 0x20000000) == 0x20000000, "past them all: as it was");
        CHECK(clamp_run(Ranges{}, 0x40100000, 0x10000000) == 0x10000000, "no pools in VRAM: as it was");
    }
    // io_parts: buffer 1 holds [0x40000000, 0x40400000), buffer 2 [0x40400000, 0x40500000); virtual pages mapped into them
    {
        auto where = [](uint64_t a, uint64_t k, uint64_t* b, uint64_t* off) {
            if (a >= 0x40000000 && a + k <= 0x40400000) return *b = 1, *off = a - 0x40000000, true;
            if (a >= 0x40400000 && a + k <= 0x40500000) return *b = 2, *off = a - 0x40400000, true;
            return false;
        };
        auto all = [](uint64_t) { return true; };
        std::vector<IoPart> p;
        CHECK(io_parts(0x40001200, 0x30000, all, where, p) && p.size() == 1 && p[0].buffer == 1 && p[0].offset == 0x1200 &&
                  p[0].at == 0 && p[0].n == 0x30000, "one buffer: one part");
        CHECK(io_parts(0x403f8000, 0x10000, all, where, p) && p.size() == 2 && p[0].buffer == 1 && p[0].n == 0x8000 &&
                  p[1].buffer == 2 && p[1].offset == 0 && p[1].at == 0x8000 && p[1].n == 0x8000, "over the edge: a part each");
        CHECK(!io_parts(0x404f8000, 0x10000, all, where, p), "past the second: false");
        const uint64_t V = kVirtualBase + 0x200000000;
        std::map<uint64_t, uint64_t> pages = {{V, 0x40010000}, {V + kVPage, 0x40020000}, {V + 2 * kVPage, 0x40400000},
                                              {V + 4 * kVPage, 0x40030000}};
        auto mapped = [&](uint64_t a) { return pages.count(a & ~(kVPage - 1)) != 0; };
        auto vwhere = [&](uint64_t a, uint64_t k, uint64_t* b, uint64_t* off) {
            return where(pages.at(a & ~(kVPage - 1)) + (a & (kVPage - 1)), k, b, off);
        };
        CHECK(io_parts(V + 0x100, 5 * kVPage - 0x100, mapped, vwhere, p) && p.size() == 3, "virtual: 3 parts, got %zu", p.size());
        CHECK(p.size() == 3 && p[0].buffer == 1 && p[0].offset == 0x10100 && p[0].at == 0 && p[0].n == 2 * kVPage - 0x100,
              "two pages in a row in buffer 1: one part");
        CHECK(p.size() == 3 && p[1].buffer == 2 && p[1].offset == 0 && p[1].at == 2 * kVPage - 0x100 && p[1].n == kVPage,
              "the third page in buffer 2");
        CHECK(p.size() == 3 && p[2].buffer == 1 && p[2].offset == 0x30000 && p[2].at == 4 * kVPage - 0x100 && p[2].n == kVPage,
              "the unmapped fourth left out, the fifth on its own");
        pages[V + 3 * kVPage] = 0x70000000;   // (mapped, but in no buffer)
        CHECK(!io_parts(V, 5 * kVPage, mapped, vwhere, p), "a mapped page in no buffer: false");
    }
    std::printf("nocpu_pools_test: %s\n", fails ? "FAILED" : "ok");
    return fails ? 1 : 0;
}
