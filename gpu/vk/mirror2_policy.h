#pragma once
#include <cstdint>

namespace agvk {
struct BufferRef;
/// (RX_VK_MIRROR=2) A bind that names its kind; modes 0 and 1 ignore it (vk_memory.cpp). kind: mirror2::BindKind
BufferRef gpu_buffer_bind_kind(uint64_t gpu, uint64_t size, bool written, int kind);

// (afterglow, desk) RX_VK_MIRROR=2: read-only mirrors of draw-input ranges only (SPEED.md "the smallest safe form").
namespace mirror2 {
enum class Mode : int { Off = 0, Full = 1, ReadOnly = 2 };
enum class BindKind : int {
    Unknown = 0,
    Vertex,
    Index,
    Uniform,
    Indirect,     // (the four draw inputs: read-only by the draw's contract)
    StorageRead,
    StorageWrite,
    InlineUniform,
    CopyDst,
};

inline Mode mode_from_value(int v) { return v == 2 ? Mode::ReadOnly : v == 1 ? Mode::Full : Mode::Off; }

inline bool draws_input(BindKind k) {
    return k == BindKind::Vertex || k == BindKind::Index || k == BindKind::Uniform || k == BindKind::Indirect;
}

/// A read-only storage binding reads and never writes, so it is a draw input for the mirror's purpose (SPEED.md 4).
inline bool read_only_input(BindKind k) { return draws_input(k) || k == BindKind::StorageRead; }

/// Mode 2 refuses the pool at the first binding that may write, or that is not a read-only input.
inline bool refuses(BindKind k, bool written) { return written || !read_only_input(k); }

struct Use {
    bool input = false;
    bool refused = false;
};
inline Use note(Use u, BindKind k, bool written) {
    if (refuses(k, written)) u.refused = true;
    else u.input = true;
    return u;
}
inline bool eligible(const Use& u) { return u.input && !u.refused; }

struct Choice {
    bool mirror = false;   // (bind the mirror)
    bool refuse = false;   // (refuse the pool for the life of the pool)
};
inline Choice choose(bool has_mirror, BindKind k, bool written) {
    Choice c;
    c.refuse = refuses(k, written);
    c.mirror = has_mirror && !c.refuse;
    return c;
}
} // namespace mirror2
} // namespace agvk
