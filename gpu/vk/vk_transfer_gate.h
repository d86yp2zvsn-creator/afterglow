// (afterglow) RX_VK_XFER_BARRIER_GATE=1: a transfer write need not be followed by a barrier of its own; the gate keeps what
// it wrote until the first reader, and one barrier there orders all of it (DESIGN_barrier_pass_cut.md 5.3). Pure logic, no
// Vulkan, so gpu/vk/tests/xfer_barrier_gate_test.cpp builds it with a plain compiler.
#pragma once

#include <cstdint>

namespace agvk::xgate {

// A transferred range: a buffer's guest address range [lo, hi), or an image by the texture it belongs to.
struct Range {
    uint64_t lo = 0, hi = 0;
    uint64_t image_id = 0;
    bool image = false;
};

inline bool overlaps(const Range& a, const Range& b) {
    if (a.image != b.image) return false;   // (a buffer and an image do not share memory here)
    if (a.image) return a.image_id == b.image_id;
    return a.lo < b.hi && b.lo < a.hi;
}

// The writes a transfer has made that no reader has seen. written() refuses an overlapping range (the caller records a
// barrier first, so two writes into one range stay ordered); disjoint writes batch, which is the saving.
class Gate {
  public:
    static constexpr int kCapacity = 8;
    bool armed() const { return n > 0; }
    /// false: an overlapping range is already dirty, or the gate is full. The caller flushes first.
    bool written(const Range& r) {
        for (int i = 0; i < n; i++)
            if (overlaps(ranges[i], r)) return false;
        if (n == kCapacity) return false;
        ranges[n++] = r;
        return true;
    }
    /// Arm a range the caller knows is disjoint (no overlap test).
    void dirty(const Range& r) {
        if (n < kCapacity) ranges[n++] = r;
    }
    bool need_read() const { return n > 0; }
    /// Empty the gate and say how many ranges it held: the caller records one barrier for all of them.
    int take() {
        const int held = n;
        n = 0;
        return held;
    }
    void clear() { n = 0; }

  private:
    Range ranges[kCapacity];
    int n = 0;
};

} // namespace agvk::xgate
