#pragma once
// (afterglow, RX_VK_NOCPU_DEVICE=1) The game's CPU_NO_ACCESS memory pools (render targets, compressible, the physical pools
// behind its virtual ones): the CPU can never touch them (nvnMemoryPoolMap refuses them), so one the guest never committed
// holds nothing but what the GPU writes. vk_memory.cpp backs such a pool with a buffer in VRAM instead of importing its guest
// range, which committed and pinned every page of it (~1.4 GB a Duskbloods game). The bookkeeping, without Vulkan or Windows:
// tests/win/nocpu_pools_test.cpp.
#include <algorithm>
#include <cstdint>
#include <utility>
#include <vector>

namespace agvk_nocpu {

constexpr uint32_t kCpuNoAccess = 0x1;   // (NVN_MEMORY_POOL_FLAGS_CPU_NO_ACCESS)
constexpr uint64_t kVirtualBase = 1ull << 40, kVPage = 1ull << 16;

struct Range {
    uint64_t lo, hi;
    uint32_t flags;
};

/// Ranges by lo, disjoint (the game's pools are): which one holds an address, and an import range kept out of them
struct Ranges {
    std::vector<Range> r;

    /// The CPU_NO_ACCESS pools of a pool list (hos_nvn_pool_list: guest address, size, NVN flags), aligned outwards as the
    /// pool table's are (vk_memory.cpp memory_sync)
    void from_list(const uint64_t* addr, const uint64_t* size, const uint32_t* flags, int n, uint64_t align) {
        r.clear();
        for (int i = 0; i < n; i++)
            if ((flags[i] & kCpuNoAccess) && size[i])
                r.push_back({addr[i] & ~(align - 1), (addr[i] + size[i] + align - 1) & ~(align - 1), flags[i]});
        std::sort(r.begin(), r.end(), [](const Range& a, const Range& b) { return a.lo < b.lo; });
    }
    const Range* find(uint64_t a) const {
        auto it = std::upper_bound(r.begin(), r.end(), a, [](uint64_t v, const Range& x) { return v < x.lo; });
        if (it == r.begin()) return nullptr;
        --it;
        return a < it->hi ? &*it : nullptr;
    }
    /// [lo, hi) wholly inside one range
    bool holds(uint64_t lo, uint64_t hi) const {
        const Range* x = find(lo);
        return x && hi <= x->hi;
    }
    bool overlaps(uint64_t lo, uint64_t hi) const {
        auto it = std::lower_bound(r.begin(), r.end(), hi, [](const Range& x, uint64_t v) { return x.lo < v; });
        return it != r.begin() && std::prev(it)->hi > lo;
    }
    /// An import [lo, hi) grown around the request [req_lo, req_hi) (16 MB chunks), cut back so it reaches into no range
    /// that does not hold the request: a neighbour's chunk committed the edge of a render-target pool, which then no longer
    /// counted as never committed. The request itself stays inside.
    void clip(uint64_t req_lo, uint64_t req_hi, uint64_t& lo, uint64_t& hi) const {
        for (const Range& x : r) {
            if (x.hi <= lo || x.lo >= hi) continue;
            if (x.lo <= req_lo && req_hi <= x.hi) continue;   // (the request's own)
            if (x.hi <= req_lo) lo = std::max(lo, x.hi);
            else if (x.lo >= req_hi) hi = std::min(hi, x.lo);
        }
    }
    void add(uint64_t lo, uint64_t hi, uint32_t flags) {
        auto it = std::lower_bound(r.begin(), r.end(), lo, [](const Range& x, uint64_t v) { return x.lo < v; });
        r.insert(it, Range{lo, hi, flags});
    }
    void remove(uint64_t lo) {
        r.erase(std::remove_if(r.begin(), r.end(), [&](const Range& x) { return x.lo == lo; }), r.end());
    }
};

/// The bytes of [p, p + n) committed: query(addr, &region_end, &committed) describes the region holding addr (Windows:
/// VirtualQuery) and returns false past what it can say (counted as committed: not a range to keep out)
template <class Query>
uint64_t committed_bytes(uint64_t p, uint64_t n, Query query) {
    uint64_t done = 0;
    for (uint64_t q = p; q < p + n;) {
        uint64_t end = 0;
        bool committed = false;
        if (!query(q, &end, &committed) || end <= q) return done + (p + n - q);
        end = std::min(end, p + n);
        if (committed) done += end - q;
        q = end;
    }
    return done;
}

/// The committed runs of [p, p + n) (query as committed_bytes'), appended to out as [lo, hi). False past what the query can say
template <class Query>
bool committed_runs(uint64_t p, uint64_t n, Query query, std::vector<std::pair<uint64_t, uint64_t>>& out) {
    for (uint64_t q = p; q < p + n;) {
        uint64_t end = 0;
        bool committed = false;
        if (!query(q, &end, &committed) || end <= q) return false;
        end = std::min(end, p + n);
        if (committed) {
            if (!out.empty() && out.back().second == q) out.back().second = end;
            else out.push_back({q, end});
        }
        q = end;
    }
    return true;
}

/// A guest run [g, g + n) the host maps contiguously, cut where it crosses the edge of a range of dev, into one or out of it:
/// each pool in VRAM is a buffer of its own, and no one buffer holds a binding over its edge (gpu_pool_end)
inline uint64_t clamp_run(const Ranges& dev, uint64_t g, uint64_t n) {
    if (const Range* x = dev.find(g)) return std::min(n, x->hi - g);
    auto it = std::upper_bound(dev.r.begin(), dev.r.end(), g, [](uint64_t v, const Range& x) { return v < x.lo; });
    return it != dev.r.end() && it->lo - g < n ? it->lo - g : n;
}

/// A run of [gpu, gpu + n) in one buffer: the buffer (the caller's handle), its offset there, and at = its offset in the range
struct IoPart {
    uint64_t buffer, offset, at, n;
};
/// [gpu, gpu + n) as runs of one buffer each, by 64 KB pages, merged where they follow on. mapped(a): the page holding a is
/// mapped (an unmapped page of a virtual pool is left out: it reads as zero); where(a, k, &buffer, &offset): the buffer holding
/// [a, a + k). False: a mapped page in no buffer
template <class Mapped, class Where>
bool io_parts(uint64_t gpu, uint64_t n, Mapped mapped, Where where, std::vector<IoPart>& out) {
    out.clear();
    for (uint64_t at = 0; at < n;) {
        const uint64_t a = gpu + at, k = std::min(n - at, kVPage - (a & (kVPage - 1)));
        if (mapped(a)) {
            uint64_t b = 0, off = 0;
            if (!where(a, k, &b, &off)) return false;
            IoPart* last = out.empty() ? nullptr : &out.back();
            if (last && last->buffer == b && last->offset + last->n == off && last->at + last->n == at) last->n += k;
            else out.push_back({b, off, at, k});
        }
        at += k;
    }
    return true;
}

/// Whether the GPU range [gpu, gpu + n) lies in VRAM-backed pools (dev): below 1 TB a GPU address is the guest's; above, a
/// virtual pool's 64 KB pages each map to guest memory (guest(gpu): 0 when unmapped). True when every mapped page does
/// and at least one is mapped.
template <class Guest>
bool in_device_pools(const Ranges& dev, uint64_t gpu, uint64_t n, Guest guest) {
    if (dev.r.empty() || !n) return false;
    if (gpu < kVirtualBase) return dev.holds(gpu, gpu + n);
    bool any = false;
    for (uint64_t at = gpu; at < gpu + n;) {
        const uint64_t page_end = std::min((at & ~(kVPage - 1)) + kVPage, gpu + n);
        const uint64_t g = guest(at);
        if (g) {
            if (!dev.holds(g, g + (page_end - at))) return false;
            any = true;
        }
        at = page_end;
    }
    return any;
}

} // namespace agvk_nocpu
