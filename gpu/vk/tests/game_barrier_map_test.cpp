// Game-free test of game_barrier_map.h (RX_VK_GAME_BARRIER_NARROW): the game's NVN barrier bits and its command buffer's
// recording mode -> the Vulkan barrier they ask for. The mapping must follow the driver's own words, so the test carries those
// words per bit and mode (driver_words below: the driver reading in dusk-recomp hle/nvn/nvn_cmdbuf.cpp Barrier, words checked by
// its BarrierTests; the game's five sets and the compute path as the driver wrote them under unicorn, H8 unicorn, sdk 0x61b570)
// and checks the mapping against them for every combination of bits 0-11 and 31 in modes 0-5: it narrows only when the driver
// writes WAIT_FOR_IDLE and nothing but the two cache invalidates, and it makes the sampled / storage / uniform reads visible
// exactly when the driver invalidates the cache that serves them.
// Build: clang++ -std=c++20 -O1 gpu/vk/tests/game_barrier_map_test.cpp; tests\win\game_barrier_map.cmd on Windows.
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <vector>

#include "../game_barrier_map.h"

namespace {
using namespace agvk;
using namespace agvk::gbar;
int failures = 0, checks = 0;
#define CHECK(c, ...)                                                                                                              \
    do {                                                                                                                           \
        checks++;                                                                                                                  \
        if (!(c)) {                                                                                                                \
            failures++;                                                                                                            \
            std::fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #c);                                                     \
            std::fprintf(stderr, __VA_ARGS__);                                                                                     \
            std::fprintf(stderr, "\n");                                                                                            \
        }                                                                                                                          \
    } while (0)

// (the driver's cache words for these bits between its head and tail words; a table word stands as 0x7ab... with its bit: the
// reading does not give its value; the op block and the markers are left out: they order nothing)
constexpr uint32_t kWaitForIdle = 0x80000044, kFragmentBarrier = 0x80020378, kTiledBarrier = 0x800203df,
                   kTexInvalidateNoWfi = 0x800004a2, kTexInvalidateAlt = 0x800003dd, kShaderInvalidate = 0x90110369,
                   kSub1Method = 0x80002040, kZcull = 0x801904b2, kTable6 = 0x7ab00006, kTable9 = 0x7ab00009,
                   kFlush8 = 0x7ab00008, kSegmentClose = 0x7ab0000c;
// (compute path, modes 1 / 4, subchannel 1, under unicorn: bit 0 ends the command segment (a control-memory entry, no word);
// bit 4 / bit 5 the compute invalidates; bit 1 alone nothing)
constexpr uint32_t kComputeSegmentCut = 0x7ab10001, kComputeTexInvalidate = 0x800024a2, kComputeShaderInvalidate = 0x901125a6;
std::vector<uint32_t> driver_words(uint32_t bits, uint32_t mode) {
    std::vector<uint32_t> w;
    if (mode == 2) return w;   // (the driver writes nothing)
    if (mode == 1 || mode == 4) {
        if (bits & 1) w.push_back(kComputeSegmentCut);
        if (bits & 0x10) w.push_back(kComputeTexInvalidate);
        if (bits & 0x20) w.push_back(kComputeShaderInvalidate);
        return w;
    }
    bool alt = false;
    if (bits & 0x408) w.push_back(kSub1Method);
    else if (bits & 1) w.push_back(kWaitForIdle);
    else if (bits & 2) w.push_back(kFragmentBarrier), alt = true;
    else if (bits & 4) w.push_back(kTiledBarrier), alt = true;
    if (bits & 0x10) w.push_back(alt ? kTexInvalidateAlt : kTexInvalidateNoWfi);
    if (bits & 0x20) w.push_back(kShaderInvalidate);
    if (bits & 0x40) w.push_back(kTable6);
    if (bits & 0x80) w.push_back(kZcull);
    if (bits & 0x200) w.push_back(kTable9);
    if (bits & 0x100) w.push_back(kFlush8);
    if (bits & 0x408) w.push_back(kSegmentClose);
    return w;
}
bool has(const std::vector<uint32_t>& w, uint32_t x) {
    return std::find(w.begin(), w.end(), x) != w.end();
}

// (full_barrier's barrier in vk_texture.cpp)
constexpr uint64_t kFullDst = kMemoryRead | kMemoryWrite;

void unicorn_words() {
    // (the driver's words for the game's five sets, mode 0, between head and tail: H8 unicorn, sdk 0x61b570)
    struct {
        uint32_t bits;
        std::vector<uint32_t> words;
    } const seen[] = {
        {0x01, {0x80000044}},
        {0x11, {0x80000044, 0x800004a2}},
        {0x13, {0x80000044, 0x800004a2}},
        {0x21, {0x80000044, 0x90110369}},
        {0x31, {0x80000044, 0x800004a2, 0x90110369}},
    };
    for (const auto& s : seen) {
        CHECK(driver_words(s.bits, 0) == s.words, "%#x: the test's driver words are the unicorn run's", s.bits);
        CHECK(driver_words(s.bits, 3) == s.words, "%#x: mode 3 writes as mode 0", s.bits);
    }
    // (compute path: bit 0 a segment split, never WAIT_FOR_IDLE; 0x10 / 0x20 the compute invalidates; bit 1 alone nothing)
    CHECK(driver_words(0x1, 1) == std::vector<uint32_t>{kComputeSegmentCut}, "mode 1, 0x1: segment split only");
    CHECK(driver_words(0x31, 1) == (std::vector<uint32_t>{kComputeSegmentCut, 0x800024a2, 0x901125a6}), "mode 1, 0x31");
    CHECK(driver_words(0x2, 1).empty() && driver_words(0x31, 2).empty(), "mode 1 bit 1 alone, mode 2: nothing");
}

void game_sets() {
    // (the sets the game's frames carry, offline and online: 0x1, 0x11, 0x13, 0x21, 0x31; mode 0 and mode 3)
    for (uint32_t mode : {0u, 3u})
    for (uint32_t bits : {0x1u, 0x11u, 0x13u, 0x21u, 0x31u, 0x80000001u}) {
        const GameBarrier b = game_barrier_map(bits, mode);
        CHECK(b.narrow, "%#x narrows", bits);
        CHECK(b.src_stage == kStageAllCommands && b.dst_stage == kStageAllCommands, "%#x: WAIT_FOR_IDLE keeps the whole queue", bits);
        CHECK(b.src_access == kMemoryWrite, "%#x: every earlier write", bits);
        CHECK((b.dst_access & kAfterIdle) == kAfterIdle, "%#x: attachments, vertices, indices, transfers, host, writes", bits);
        CHECK(!(b.dst_access & (kMemoryRead | kShaderRead | kIndirectCommandRead)), "%#x: no catch-all read, no indirect", bits);
    }
    CHECK(game_barrier_map(0x1, 0).dst_access == kAfterIdle, "0x1: idle only");
    CHECK(game_barrier_map(0x11, 0).dst_access == (kAfterIdle | kShaderSampledRead), "0x11: + sampled");
    CHECK(game_barrier_map(0x13, 0).dst_access == game_barrier_map(0x11, 0).dst_access, "0x13 = 0x11: bit 1 writes nothing after bit 0");
    CHECK(game_barrier_map(0x21, 0).dst_access == (kAfterIdle | kShaderStorageRead | kUniformRead), "0x21: + storage, uniform");
    CHECK(game_barrier_map(0x31, 0).dst_access == (kAfterIdle | kShaderSampledRead | kShaderStorageRead | kUniformRead), "0x31: + all three");
    CHECK(game_barrier_map(0x80000001, 0).dst_access == game_barrier_map(0x1, 0).dst_access, "bit 31: the same cache words");
}

void other_modes() {
    // (compute modes 1 / 4: the WAIT_FOR_IDLE is a segment split -> full; mode 2 writes nothing -> full; unknown modes -> full)
    for (uint32_t mode : {1u, 2u, 4u, 5u, 0xffffffffu})
    for (uint32_t bits : {0x1u, 0x11u, 0x13u, 0x21u, 0x31u}) {
        const GameBarrier b = game_barrier_map(bits, mode);
        CHECK(!b.narrow && b.dst_access == kFullDst && b.why && *b.why, "mode %u, %#x stays full", mode, bits);
    }
}

void kept_full() {
    for (uint32_t bits : {0x0u, 0x2u, 0x4u, 0x8u, 0x9u, 0x10u, 0x12u, 0x14u, 0x20u, 0x41u, 0x81u, 0x101u, 0x201u, 0x400u,
                          0x401u, 0x419u, 0x800u, 0x1001u, 0x40000001u, 0x80000000u}) {
        const GameBarrier b = game_barrier_map(bits, 0);
        CHECK(!b.narrow, "%#x stays full", bits);
        CHECK(b.src_stage == kStageAllCommands && b.dst_stage == kStageAllCommands && b.src_access == kMemoryWrite &&
                  b.dst_access == kFullDst,
              "%#x: full_barrier's masks", bits);
        CHECK(b.why && *b.why, "%#x: says why", bits);
    }
}

void every_combination() {
    // (bits 0-11 and 31, modes 0-5: the driver's words decide)
    for (uint32_t mode = 0; mode < 6; mode++)
    for (uint32_t k = 0; k < (1u << 13); k++) {
        const uint32_t bits = (k & 0xfff) | (k & 0x1000 ? 0x80000000u : 0);
        const std::vector<uint32_t> w = driver_words(bits, mode);
        bool only_idle_and_invalidates = has(w, kWaitForIdle);
        for (uint32_t x : w) only_idle_and_invalidates &= x == kWaitForIdle || x == kTexInvalidateNoWfi || x == kShaderInvalidate;
        // (bit 11 and above, other than 31, have no reading: they keep it full whatever the words)
        const bool unread = (bits & 0x7ffff800u) != 0;
        // (mode 5 has no reading: driver_words gives it the graphics words, the mapping keeps it full)
        const GameBarrier b = game_barrier_map(bits, mode);
        CHECK(b.narrow == (only_idle_and_invalidates && !unread && mode != 5), "mode %u, %#x: narrows only on WAIT_FOR_IDLE + invalidates",
              mode, bits);
        if (!b.narrow) continue;
        CHECK(mode == 0 || mode == 3, "mode %u, %#x: only graphics modes narrow", mode, bits);
        CHECK(!!(b.dst_access & kShaderSampledRead) == has(w, kTexInvalidateNoWfi), "%#x: sampled reads <-> texture invalidate", bits);
        CHECK(!!(b.dst_access & kShaderStorageRead) == has(w, kShaderInvalidate), "%#x: storage reads <-> shader invalidate", bits);
        CHECK(!!(b.dst_access & kUniformRead) == has(w, kShaderInvalidate), "%#x: uniform reads <-> shader invalidate (constant)", bits);
        CHECK(game_barrier_covers(game_barrier_full("x"), b), "%#x: a full barrier covers it", bits);
        CHECK(!game_barrier_covers(b, game_barrier_full("x")), "%#x: it does not cover a full one", bits);
    }
}

void covers_and_union() {
    const GameBarrier i = game_barrier_map(0x1, 0), t = game_barrier_map(0x11, 0), s = game_barrier_map(0x21, 0),
                      all = game_barrier_map(0x31, 0);
    CHECK(game_barrier_covers(all, i) && game_barrier_covers(all, t) && game_barrier_covers(all, s), "0x31 covers 0x1 / 0x11 / 0x21");
    CHECK(game_barrier_covers(t, i) && game_barrier_covers(s, i), "0x11 and 0x21 cover 0x1");
    CHECK(!game_barrier_covers(t, s) && !game_barrier_covers(s, t) && !game_barrier_covers(i, t), "0x11 / 0x21 / 0x1 do not cover more");
    const GameBarrier u = game_barrier_union(t, s);
    CHECK(u.narrow && game_barrier_covers(u, all) && game_barrier_covers(all, u), "0x11 then 0x21 = 0x31");
    CHECK(!game_barrier_union(t, game_barrier_full("x")).narrow, "with a full one: full");
    static_assert(game_barrier_map(0x31, 0).narrow && !game_barrier_map(0x31, 1).narrow, "constexpr");
}
}   // namespace

int main() {
    unicorn_words();
    game_sets();
    other_modes();
    kept_full();
    every_combination();
    covers_and_union();
    if (failures) {
        std::fprintf(stderr, "game_barrier_map: %d of %d checks failed\n", failures, checks);
        return 1;
    }
    std::printf("game_barrier_map: all %d checks passed\n", checks);
    return 0;
}
