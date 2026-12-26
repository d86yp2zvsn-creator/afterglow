#pragma once
#include <cstdint>
#include <cstring>

namespace vkfast {

struct PushCache {
    bool valid = false;
    const void* cmd = nullptr;
    const void* layout = nullptr;
    uint32_t stages = 0;
    uint32_t size = 0;
    uint8_t data[256]{};

    bool same(const void* c, const void* l, uint32_t st, const void* d, uint32_t n) const {
        return valid && cmd == c && layout == l && stages == st && size == n && n <= sizeof data &&
               std::memcmp(data, d, n) == 0;
    }
    void save(const void* c, const void* l, uint32_t st, const void* d, uint32_t n) {
        if (n > sizeof data) {
            valid = false;
            return;
        }
        cmd = c, layout = l, stages = st, size = n;
        std::memcpy(data, d, n);
        valid = true;
    }
    void reset() { valid = false; }
};

struct SampledSeen {
    static constexpr uint32_t kSlots = 256;
    const void* slot[kSlots]{};
    uint32_t tag[kSlots]{};   /* a slot is taken while its tag is gen */
    uint32_t gen = 1;

    void reset() {
        if (++gen) return;
        std::memset(tag, 0, sizeof tag);   /* (gen wrapped: a tag from 2^32 resets ago would read as taken) */
        gen = 1;
    }
    /* 1: new, 0: already here, -1: table full (the caller keeps its linear check) */
    int add(const void* p) {
        const size_t mask = kSlots - 1;
        size_t i = ((uintptr_t)p >> 4) & mask;
        for (uint32_t n = 0; n < kSlots; n++, i = (i + 1) & mask) {
            if (tag[i] != gen) { slot[i] = p, tag[i] = gen; return 1; }
            if (slot[i] == p) return 0;
        }
        return -1;
    }
};

}  // namespace vkfast
