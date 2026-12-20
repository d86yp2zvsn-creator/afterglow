#pragma once
#include <cstdint>

// (afterglow, desk) RX_VK_READ_TEXELS_ASYNC: the texels of a texture of 4 KiB or less that the GPU wrote are copied into
// a host-visible ring with the submission that wrote them, so a CPU read a few frames later finds them in the mapping and
// does not pay flush_texture's vkQueueSubmit2 + vkWaitForFences (2.2-3.0 ms a frame here). This is the bookkeeping: the
// ring of slots, the newest copy per texture, and which of them may be read. No Vulkan, no renderer, no environment.
namespace agvk::rb {

/// One texture's whole texels, at most (the synchronous read-back writes back the same thing, so more would buy nothing)
inline constexpr uint32_t max_texture = 4096;
/// The ring's slot size (a texture's bytes at their offsets in it: vk_texture.cpp, flush_parts)
inline constexpr uint32_t slot_bytes = 4096;
/// Copies that may wait on their submission at once (a frame writes a handful; the rest fall back)
inline constexpr uint32_t slots = 128;
/// Textures the newest copy is remembered for (a texture that drops out falls back to the synchronous read-back)
inline constexpr uint32_t entries = 256;

/// RX_VK_READ_TEXELS_{ASYNC,RING_EVICT,FLUSH,OWN}: on by default when unset; "" / whitespace / "0" turn it off,
/// non-zero integers ("1", " 1", "-1", "01", ...) turn it on (matches !v || atoi(v) != 0).
inline bool on(const char* v) {
    if (!v) return true;
    for (; *v == ' ' || *v == '\t'; v++) {}
    if (*v == '+' || *v == '-') v++;
    bool nonzero = false;
    for (; *v >= '0' && *v <= '9'; v++)
        if (*v != '0') nonzero = true;
    return nonzero;
}

/// RX_VK_PARALLEL: 2 or more records a submission on several threads. Its segments are all recorded and submitted before
/// the recording that follows them, so the copies go in that one, on the replay thread (vk_texture.cpp); the notes come
/// from the dry pass, which runs there in stream order.
inline bool parallel(const char* v) {
    if (!v) return false;
    for (; *v == ' ' || *v == '\t'; v++) {}
    int n = 0;
    for (; *v >= '0' && *v <= '9' && n < 100; v++) n = n * 10 + (*v - '0');
    return n >= 2;
}

/// A texture this road is for: small, and of the kind the write-back handles (`flushable` in vk_texture.cpp: no ASTC/BC3,
/// not sparse, colour, not a widened 3-byte format, one level of a linear texture)
inline bool wanted(uint64_t guest_size, bool flushable) {
    return flushable && guest_size && guest_size <= max_texture;
}

/// The newest copy recorded for each texture: a texture's texels change, so an older copy is never the answer. An entry
/// holds its slot (the ring does not hand a referenced slot out again) until the copy is read or made older by another.
struct Table {
    struct Ent {
        uint32_t tex = 0;
        int slot = -1;
        uint64_t value = 0;   // (the submission the copy is in)
        uint64_t seq = 0;     // (the texture's write count it is of)
    };
    Ent e[entries];
    uint32_t next = 0;        // (round robin: the entry that has gone longest unused gives its place up)
    uint8_t refs[slots]{};    // (per slot: entries holding it, so a slot in use is never recorded over)

    bool referenced(int slot) const { return slot >= 0 && (uint32_t)slot < slots && refs[slot] != 0; }

    void ref(int slot, int d) {
        if (slot >= 0 && (uint32_t)slot < slots) refs[slot] = (uint8_t)(refs[slot] + d);
    }

    void put(uint32_t tex, int slot, uint64_t value, uint64_t seq) {
        for (uint32_t i = 0; i < entries; i++)
            if (e[i].slot >= 0 && e[i].tex == tex) {
                if (e[i].slot != slot) ref(e[i].slot, -1), ref(slot, +1);
                e[i] = Ent{tex, slot, value, seq};
                return;
            }
        // Always release the overwritten entry's slot so slots never leak even without RX_VK_READ_TEXELS_RING_EVICT.
        if (e[next].slot >= 0) ref(e[next].slot, -1);
        e[next] = Ent{tex, slot, value, seq};
        next = (next + 1) % entries;
        ref(slot, +1);
    }

    /// RX_VK_READ_TEXELS_RING_EVICT: every slot is held by an entry, most of them copies of textures no CPU read ever
    /// asks for (a texture written once and never read keeps its slot for good, and after 128 of those nothing is copied:
    /// every read-back is the synchronous one again). The entry whose copy is of the oldest completed submission gives its
    /// slot up; a read of that texture, should one come, is the synchronous read-back, as with no copy. Returns the slot
    /// freed, or -1 when no entry's submission is done.
    int evict_oldest(uint64_t completed) {
        int best = -1;
        for (uint32_t i = 0; i < entries; i++)
            if (e[i].slot >= 0 && e[i].value <= completed && (best < 0 || e[i].value < e[best].value)) best = (int)i;
        if (best < 0) return -1;
        const int slot = e[best].slot;
        ref(slot, -1);
        e[best] = Ent{};
        return referenced(slot) ? -1 : slot;
    }

    const Ent* find(uint32_t tex) const {
        for (uint32_t i = 0; i < entries; i++)
            if (e[i].slot >= 0 && e[i].tex == tex) return &e[i];
        return nullptr;
    }

    void erase(uint32_t tex) {
        for (uint32_t i = 0; i < entries; i++)
            if (e[i].slot >= 0 && e[i].tex == tex) {
                ref(e[i].slot, -1);
                e[i] = Ent{};
            }
    }
};

/// A slot a copy was recorded into stays taken until the submission that recorded it completed: the GPU may still be
/// writing it when the next one is recorded (a copy the GPU has not finished would be read half done).
struct Ring {
    struct Slot {
        uint64_t value;   // (the submission its copy was recorded in)
        uint64_t seq;     // (the texture's write count when it was recorded: a later write makes it stale)
        uint32_t tex;     // (the texture's id)
        bool used;
    };
    Slot s[slots]{};

    /// A slot to record into: one no entry holds, and whose own copy the GPU is done with. -1 when there is none (the copy
    /// is left out, and the CPU read is the synchronous one, as before).
    int acquire(uint64_t completed, const Table& t) {
        for (uint32_t i = 0; i < slots; i++) {
            if (t.referenced((int)i)) continue;                  // (its texels are still a read's answer)
            if (s[i].used && s[i].value > completed) continue;    // (a copy the GPU may still be making)
            s[i] = Slot{};
            return (int)i;
        }
        return -1;
    }

    /// The copy is recorded in submission `value`: the slot stays taken until that completes
    void took(int i, uint32_t tex, uint64_t seq, uint64_t value) {
        if (i < 0 || (uint32_t)i >= slots) return;
        s[i] = Slot{value, seq, tex, true};
    }

    /// The slot holds `tex`'s texels as of its write `seq`, and the submission that copied them completed: the mapping is
    /// the texture's content now. False: not copied, older than a later write, or its submission still runs.
    bool ready(int i, uint32_t tex, uint64_t seq, uint64_t completed) const {
        if (i < 0 || (uint32_t)i >= slots) return false;
        const Slot& x = s[i];
        return x.used && x.tex == tex && x.seq == seq && x.value <= completed;
    }

    /// Slots whose submission completed and that no entry holds come back (once a recording: the search stays short)
    void reclaim(uint64_t completed, const Table& t) {
        for (uint32_t i = 0; i < slots; i++)
            if (s[i].used && s[i].value <= completed && !t.referenced((int)i)) s[i] = Slot{};
    }

    /// Slots a copy was recorded into and that are not yet given back (diagnostics)
    uint32_t live() const {
        uint32_t n = 0;
        for (uint32_t i = 0; i < slots; i++) n += s[i].used ? 1 : 0;
        return n;
    }
};

} // namespace agvk::rb
