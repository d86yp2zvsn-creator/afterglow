#pragma once
#include <cstdint>

// (afterglow, desk) RX_VK_MIRROR_SKIP_MB: the small CPU-written pools (Gameface's UI and font data) stay in system
// memory while the 3D pools are mirrored. Under RX_VK_MIRROR=1 a write-back copies a mirror page over the CPU's
// bytes when the game wrote them after the pool's sync: a glyph's first write is lost that way, and never rewritten
// (SPEED.md, "The VRAM mirror made safe", M5). Off (0): no pool is skipped, today's mode 1.
namespace agvk::mirrorskip {
/// The limit in bytes; mb <= 0 is off.
inline uint64_t limit_bytes(int mb) { return mb > 0 ? (uint64_t)mb << 20 : 0; }

/// True when a pool of `bytes` stays out of the mirror under `limit` (off when the limit is 0 or the pool is empty).
inline bool skips(uint64_t bytes, uint64_t limit) { return limit != 0 && bytes != 0 && bytes <= limit; }
} // namespace agvk::mirrorskip
