// A SPIR-V module's words in fewer bytes, for the stage store (vk_shader.cpp): most of them are ids near the newest one, so each is kept
// as its distance from that or as it is, whichever is shorter. Any words come back as they were
#pragma once
#include <cstdint>
#include <vector>

namespace agvk {

inline void spv_put(std::vector<uint8_t>& o, uint64_t v) {
    for (; v > 127; v >>= 7) o.push_back((uint8_t)(v | 128));
    o.push_back((uint8_t)v);
}
inline void spv_pack(const std::vector<uint32_t>& in, std::vector<uint8_t>& o) {
    o.clear(), o.reserve(in.size() * 2 + 16);
    spv_put(o, in.size());
    const uint32_t bound = in.size() > 3 ? in[3] : 0;
    uint32_t top = 0;   // (the newest id seen)
    for (size_t at = 0, next = 5; at < in.size(); at++) {
        const uint32_t w = in[at];
        if (at == next) {   // (an instruction: its opcode, its length after it when that is 15 or more)
            const uint32_t n = w >> 16;
            next = n ? at + n : SIZE_MAX;
            spv_put(o, (uint64_t)(w & 0xffff) << 4 | (n < 15 ? n : 15));
            if (n >= 15) spv_put(o, n);
            continue;
        }
        const int64_t d = (int64_t)top + 1 - w;
        const uint64_t plain = (uint64_t)w << 1, back = (uint64_t)(d < 0 ? ~d << 1 | 1 : d << 1) << 1 | 1;
        spv_put(o, back < plain ? back : plain);
        if (at > 3 && w < bound && w > top) top = w;
    }
}
/// False: not what spv_pack writes, or more than max words
inline bool spv_unpack(const uint8_t* p, const uint8_t* end, std::vector<uint32_t>& out, size_t max = 1u << 26) {
    bool bad = false;
    const auto get = [&] {
        uint64_t v = 0;
        for (int s = 0; s < 64; s += 7) {
            if (p == end) return bad = true, uint64_t{0};
            v |= (uint64_t)(*p & 127) << s;
            if (*p++ < 128) return v;
        }
        return bad = true, uint64_t{0};
    };
    const uint64_t n = get();
    if (bad || n > max || n > (uint64_t)(end - p)) return false;
    out.resize((size_t)n);
    uint32_t top = 0;
    for (size_t at = 0, next = 5; at < n && !bad; at++) {
        const uint64_t v = get();
        if (at == next) {
            const uint32_t k = (v & 15) == 15 ? (uint32_t)get() : (uint32_t)(v & 15);
            next = k ? at + k : SIZE_MAX;
            out[at] = (uint32_t)(v >> 4) | k << 16;
            continue;
        }
        const uint64_t z = v >> 2;
        const uint32_t w = v & 1 ? (uint32_t)((int64_t)top + 1 - (int64_t)(v >> 1 & 1 ? ~z : z)) : (uint32_t)(v >> 1);
        out[at] = w;
        if (w < (at > 3 ? out[3] : 0) && w > top) top = w;
    }
    return !bad && p == end;
}

} // namespace agvk
