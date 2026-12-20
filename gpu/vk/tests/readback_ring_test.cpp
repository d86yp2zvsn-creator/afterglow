// Desk test: RX_VK_READ_TEXELS_ASYNC's ring (gpu/vk/readback_ring.h). No renderer, no Vulkan, no GPU: compiled and run
// by tests/test_readback_ring.py.
#include <cstdint>
#include <cstdio>

#include "readback_ring.h"

static int fails;
#define CHECK(x)                                                       \
    do {                                                               \
        if (!(x)) {                                                    \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #x);   \
            fails++;                                                   \
        }                                                              \
    } while (0)

int main() {
    using namespace agvk::rb;

    // On is the default when unset; empty/whitespace/"0" turn it off, non-zero integers turn it on (matches atoi != 0).
    CHECK(on(nullptr));
    CHECK(!on(""));
    CHECK(!on("  "));
    CHECK(!on("0"));
    CHECK(!on(" 0"));
    CHECK(!on("\t0"));
    CHECK(!on("00"));
    CHECK(!on("-0"));
    CHECK(!on("abc"));
    CHECK(on("1"));
    CHECK(on("1 "));
    CHECK(on("2"));
    CHECK(on(" 1"));
    CHECK(on("-1"));
    CHECK(on("01"));

    // The parallel replay (2 or more threads) has no single submission end to copy at: the ring stands down for it.
    CHECK(!parallel(nullptr));
    CHECK(!parallel(""));
    CHECK(!parallel("0"));
    CHECK(!parallel("1"));
    CHECK(!parallel(" 1"));
    CHECK(parallel("2"));
    CHECK(parallel("8"));
    CHECK(parallel(" 3 "));
    CHECK(!parallel("x"));

    // Only a small texture the write-back handles: no bytes, over 4 KiB, or one flushable refuses (ASTC/BC3, sparse, ...).
    CHECK(!wanted(0, true));
    CHECK(wanted(8, true));
    CHECK(wanted(512, true));
    CHECK(wanted(4096, true));
    CHECK(!wanted(4097, true));
    CHECK(!wanted(8, false));
    CHECK(!wanted(1 << 20, true));

    // ---- the exposure ring: 4 slots, one written a frame, each read 3 frames after its write ----
    {
        Ring r;
        Table t;
        uint64_t seq[4] = {0, 0, 0, 0};
        for (uint64_t frame = 1; frame <= 8; frame++) {
            const uint32_t written = (uint32_t)(frame % 4) + 1;   // (the slot this frame writes)
            seq[written - 1]++;
            const int a = r.acquire(frame - 1, t);   // (completed: the submission before this one)
            CHECK(a >= 0);
            r.took(a, written, seq[written - 1], frame);
            t.put(written, a, frame, seq[written - 1]);
            r.reclaim(frame - 1, t);
            // (the slot written 3 frames back is read now)
            if (frame >= 4) {
                const uint32_t read = (uint32_t)((frame - 3) % 4) + 1;
                const Table::Ent* e = t.find(read);
                CHECK(e != nullptr);
                CHECK(r.ready(e->slot, read, seq[read - 1], frame));   // (the copy is done: no submit, no wait)
                if (e) t.erase(read), r.reclaim(frame, t);             // (the CPU read it: its slot comes back)
            }
        }
        // (nothing leaks: every slot a read consumed is back, and the one still a read's answer goes with that read)
        for (uint32_t x = 1; x <= 4; x++) t.erase(x);
        r.reclaim(1000, t);
        CHECK(r.live() == 0);
    }

    // The frame the game writes a slot and reads it back the same frame: not ready (no submission of it completed yet).
    {
        Ring r;
        Table t;
        const int a = r.acquire(0, t);
        CHECK(a >= 0);
        r.took(a, 9, 1, 100);   // (this frame's submission is 100)
        t.put(9, a, 100, 1);
        const Table::Ent* e = t.find(9);
        CHECK(e && !r.ready(e->slot, 9, 1, 99));   // (the caller's fallback: the synchronous read-back)
        CHECK(r.ready(a, 9, 1, 100));
    }

    // A texture written again before its read: the newer copy replaces the older, and the older one's texels are never
    // handed out for the newer write (the seq is the texture's whole write count).
    {
        Ring r;
        Table t;
        const int a = r.acquire(0, t);
        r.took(a, 7, 5, 100);
        t.put(7, a, 100, 5);
        const int b = r.acquire(100, t);   // (the first copy is still a read's answer: another slot)
        CHECK(b >= 0 && b != a);
        r.took(b, 7, 6, 101);
        t.put(7, b, 101, 6);
        const Table::Ent* e = t.find(7);
        CHECK(e && e->slot == b && e->seq == 6);
        CHECK(!r.ready(e->slot, 7, 5, 101));   // (the read of the write before this one)
        CHECK(r.ready(e->slot, 7, 6, 101));
        // (the older copy's slot is free again, and no read can reach it)
        CHECK(r.acquire(101, t) == a);
    }

    // A slot whose copy a read still answers from is not recorded over, even once its submission completed.
    {
        Ring r;
        Table t;
        const int a = r.acquire(0, t);
        r.took(a, 4, 1, 10);
        t.put(4, a, 10, 1);
        for (int k = 0; k < 8; k++) {
            const int x = r.acquire(10, t);   // (the GPU is long done with 10)
            CHECK(x != a);
            r.took(x, (uint32_t)(20 + k), 1, 11 + (uint64_t)k);
            t.put((uint32_t)(20 + k), x, 11 + (uint64_t)k, 1);
        }
        // (and once the read took it, the slot is a candidate again)
        t.erase(4);
        CHECK(r.acquire(10, t) == a);
    }

    // Every slot a read still answers from: the copy is left out (no wrong bytes, no waiting).
    {
        Ring r;
        Table t;
        int n = 0;
        for (;;) {
            const int i = r.acquire(0, t);
            if (i < 0) break;
            r.took(i, (uint32_t)i, 1, 1);
            t.put((uint32_t)i, i, 1, 1);
            CHECK(++n <= (int)slots);
        }
        CHECK(n == (int)entries || n == (int)slots);   // (entries is the smaller: 256 against 128 slots)
        CHECK(n == (int)slots);
        CHECK(r.live() == slots);
        r.reclaim(1000, t);   // (completed, but every one is still a read's answer)
        CHECK(r.acquire(1000, t) < 0);
        t.erase(0);           // (that read came: one slot is free)
        CHECK(r.acquire(1000, t) >= 0);
    }

    // The table keeps one entry per texture, newest copy, and gives a place up when every entry is used.
    {
        Table t;
        CHECK(t.find(7) == nullptr);
        t.put(7, 1, 100, 5);
        const Table::Ent* e = t.find(7);
        CHECK(e && e->slot == 1 && e->value == 100 && e->seq == 5);
        t.put(7, 2, 101, 6);   // (the same texture, a newer copy: in its place, its old slot released)
        e = t.find(7);
        CHECK(e && e->slot == 2 && e->value == 101 && e->seq == 6);
        CHECK(!t.referenced(1) && t.referenced(2));
        t.put(8, 3, 101, 1);
        CHECK(t.find(7) != nullptr && t.find(8) != nullptr);
        t.erase(7);
        CHECK(t.find(7) == nullptr && !t.referenced(2));
        t.erase(7);   // (erasing one that is not there changes nothing)
        CHECK(t.find(8) != nullptr);
        Table full;
        for (uint32_t i = 0; i < entries; i++) full.put(i + 1, (int)(i % slots), 1, 1);
        for (uint32_t i = 0; i < entries; i++) CHECK(full.find(i + 1) != nullptr);
        full.put(1000, 5, 1, 1);   // (the round robin: the one that had gone longest unused gives its place up)
        CHECK(full.find(1000) != nullptr);
        CHECK(full.find(1) == nullptr);
        CHECK(full.find(2) != nullptr);
    }

    // A slot another texture took is not readable as this one's: stale is a fallback, never a wrong answer.
    {
        Ring r;
        Table t;
        const int a = r.acquire(0, t);
        r.took(a, 7, 3, 100);
        t.put(7, a, 100, 3);
        t.erase(7);                 // (its read came and went)
        const int b = r.acquire(100, t);
        CHECK(b == a);
        r.took(b, 9, 1, 101);       // (another texture's copy, into the same slot)
        CHECK(!r.ready(b, 7, 3, 101));
    }

    // ---- the leak (RX_VK_READ_TEXELS_RING_EVICT): textures written once and never read, more than the table holds ----
    // As before: an entry replaced by the round robin keeps its slot counted as held, so the slots run out for good.
    {
        Ring r;
        Table t;
        int got = 0;
        for (uint32_t tex = 1; tex <= entries + slots; tex++) {
            r.reclaim(tex - 1, t);
            const int a = r.acquire(tex - 1, t);
            if (a < 0) continue;
            r.took(a, tex, 1, tex);
            t.put(tex, a, tex, 1);
            got++;
        }
        CHECK(got == (int)slots);   // (the first 128 take every slot; nothing after them is ever copied)
    }
    // With it: the replaced entry gives its slot up, and a full ring gives up its oldest completed copy.
    {
        Ring r;
        Table t;
        int got = 0, evicted = 0;
        for (uint32_t tex = 1; tex <= 4 * entries; tex++) {
            r.reclaim(tex - 1, t);
            int a = r.acquire(tex - 1, t);
            if (a < 0 && t.evict_oldest(tex - 1) >= 0) a = r.acquire(tex - 1, t), evicted++;
            CHECK(a >= 0);
            if (a < 0) break;
            r.took(a, tex, 1, tex);
            t.put(tex, a, tex, 1);
            got++;
        }
        CHECK(got == (int)(4 * entries));
        CHECK(evicted > 0);
        // (the newest copy is still its texture's answer, the oldest is gone: a read of it is the synchronous one)
        const Table::Ent* e = t.find(4 * entries);
        CHECK(e && r.ready(e->slot, 4 * entries, 1, 4 * entries));
        CHECK(!t.find(1));
        uint32_t held = 0;
        for (uint32_t i = 0; i < slots; i++) held += t.referenced((int)i) ? 1 : 0;
        CHECK(held <= slots && r.live() <= slots);
    }
    // An eviction never takes a copy whose submission still runs.
    {
        Table t;
        t.put(7, 3, 100, 1);
        CHECK(t.evict_oldest(99) < 0);
        CHECK(t.find(7) != nullptr);
        CHECK(t.evict_oldest(100) == 3);
        CHECK(t.find(7) == nullptr && !t.referenced(3));
    }

    if (fails) {
        std::printf("%d check(s) failed\n", fails);
        return 1;
    }
    std::printf("ok: async read-back ring\n");
    return 0;
}
