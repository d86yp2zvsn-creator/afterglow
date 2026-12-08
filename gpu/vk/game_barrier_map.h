// (afterglow) RX_VK_GAME_BARRIER_NARROW=1 (default off): the game's nvnCommandBufferBarrier recorded as the Vulkan barrier its
// NVN bits ask for, not as a full one (vk_replay.cpp NOP_BARRIER, vk_texture.cpp narrow_barrier). No Vulkan calls:
// tests/game_barrier_map_test.cpp checks the mapping.
//
// What a bit asks for is what the driver's own nvnCommandBufferBarrier (driver 0x61b570) writes into the command stream for
// it. Source: the driver reading in dusk-recomp hle/nvn/nvn_cmdbuf.cpp Barrier, its words checked in
// hle/nvn/test/test_nvn_cmdbuf.cpp BarrierTests, and the driver run under unicorn (H8 unicorn, sdk 0x61b570: the words of the
// game's five sets, below; dusk-recomp notes SPEED.md). The words depend on the command buffer's recording mode (cmdbuf+0x18,
// stored by nvnCommandBufferSetRecordingMode, 0 from Initialize; the game sets 1 on some buffers):
//   modes 0 and 3: the graphics path below (subchannel 0);
//   modes 1 and 4: the compute path (subchannel 1): bit 0 writes NO WAIT_FOR_IDLE, the driver ends the command segment
//         (a control-memory entry), so the order is a submission split -> kept full; bit 4 0x800024a2, bit 5 0x901125a6;
//   mode 2: the driver writes nothing (the game never sets it) -> kept full.
// The game's five sets, mode 0, between the driver's head (910e0002 a0010e8c (bits << 16 | 0x8014)) and tail (80550e8c
// 91000002), under unicorn: 0x1 80000044; 0x11 and 0x13 80000044 800004a2; 0x21 80000044 90110369; 0x31 80000044 800004a2
// 90110369. Nothing in them depends on pending render targets or draw state. The 3D methods are named as in
// gpu/third_party/suyu/video_core/maxwell_3d_regs.h (byte offset = the method's word index x 4):
//   bit 3 or bit 10 (ORDER_INDIRECT_DATA): a method on subchannel 1, and the command segment closed (flags 7) -> kept full;
//   else bit 0 (ORDER_PRIMITIVES): 0x80000044 = WAIT_FOR_IDLE (0x0110) = 0;
//   else bit 1 (ORDER_FRAGMENTS): 0x80020378 = FRAGMENT_BARRIER (0x0DE0) = 2;
//   else bit 2 (ORDER_FRAGMENTS_TILED): 0x800203df = TILED_CACHE_BARRIER (0x0F7C) = 2;
//   bit 4 (INVALIDATE_TEXTURE): 0x800004a2 = INVALIDATE_TEXTURE_DATA_CACHE_NO_WFI (0x1288) = 0 (all lines). After bit 1 / 2
//         it is 0x800003dd instead (0x0F74, "assumed" in suyu's list);
//   bit 5 (INVALIDATE_SHADER): 0x90110369 = INVALIDATE_SHADER_CACHES_NO_WFI (0x0DA4) = 0x1011: instruction, global data,
//         constant;
//   bit 6 (INVALIDATE_TEXTURE_DESCRIPTOR), bit 9: two words from the driver's tables; bit 8: a flush block from its tables;
//   bit 7 (INVALIDATE_ZCULL): 0x801904b2 (0x12C8) = 0x19;
//   bit 31: the same cache words without the op block (markers only).
// The bits 1 and 2 write nothing when bit 0 is set: the driver takes the first of 3 / 10, 0, 1, 2.
//
// Narrowed, only in recording modes 0 / 3 and only when the driver writes WAIT_FOR_IDLE (bit 0, no bit 3 / 10) and nothing but
// the two invalidates:
// - stages: ALL_COMMANDS -> ALL_COMMANDS. WAIT_FOR_IDLE lets no later method run before every earlier one is done, so the
//   stage scope is the whole queue, as before. The drain stays: it is the Switch's own.
// - source accesses: MEMORY_WRITE (every earlier write).
// - destination accesses: every write, and every read that none of the caches the driver can invalidate here serves:
//   index, vertex attribute, colour / depth-stencil / input attachment and transfer reads. Bit 4 adds the sampled reads
//   (the texture data cache: sampled images, texel buffers). Bit 5 adds the storage reads (global data) and the uniform reads
//   (constant). An indirect command read is never made visible: only bits 3 / 10 order indirect data, and those stay full.
//   Host reads are not either: a WAIT_FOR_IDLE orders the GPU only, the CPU sees GPU writes after a fence / sync (in the
//   replay: the recording end's full barrier, which stays full).
// Everything else stays a full barrier:
// - recording modes other than 0 / 3 (compute: the WAIT_FOR_IDLE is a segment split; mode 2: nothing written, so no reading
//   of what the game relies on there);
// - bits 3 / 10;
// - FRAGMENT_BARRIER / TILED_CACHE_BARRIER without bit 0: what they order is not read;
// - bits 6, 7, 8, 9: table words, or no reading of what they order;
// - any other bit.
// The game's sets seen in runs (0x1, 0x11, 0x13, 0x21, 0x31 a frame) all narrow in mode 0.
//
// What it can save: the stage scope stays ALL_COMMANDS -> ALL_COMMANDS (the drain is the Switch's own) and the source access
// stays every write; only the destination read visibility narrows (no invalidate of the caches the driver does not invalidate
// either). On a desktop GPU most of a barrier's cost is the wait for idle and the write flush, both kept: expect a small gain.
#pragma once
#include <cstdint>

namespace agvk {

// (the Vulkan values: VkPipelineStageFlagBits2 / VkAccessFlagBits2; vk_texture.cpp checks them against vulkan_core.h)
namespace gbar {
constexpr uint64_t kStageAllCommands = 0x10000ull;           // VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT
constexpr uint64_t kIndirectCommandRead = 0x1ull;            // VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT
constexpr uint64_t kIndexRead = 0x2ull;                      // VK_ACCESS_2_INDEX_READ_BIT
constexpr uint64_t kVertexAttributeRead = 0x4ull;            // VK_ACCESS_2_VERTEX_ATTRIBUTE_READ_BIT
constexpr uint64_t kUniformRead = 0x8ull;                    // VK_ACCESS_2_UNIFORM_READ_BIT
constexpr uint64_t kInputAttachmentRead = 0x10ull;           // VK_ACCESS_2_INPUT_ATTACHMENT_READ_BIT
constexpr uint64_t kShaderRead = 0x20ull;                    // VK_ACCESS_2_SHADER_READ_BIT (never in a narrowed one)
constexpr uint64_t kColorAttachmentRead = 0x80ull;           // VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT
constexpr uint64_t kDepthStencilAttachmentRead = 0x200ull;   // VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT
constexpr uint64_t kTransferRead = 0x800ull;                 // VK_ACCESS_2_TRANSFER_READ_BIT
constexpr uint64_t kHostRead = 0x2000ull;                    // VK_ACCESS_2_HOST_READ_BIT
constexpr uint64_t kMemoryRead = 0x8000ull;                  // VK_ACCESS_2_MEMORY_READ_BIT
constexpr uint64_t kMemoryWrite = 0x10000ull;                // VK_ACCESS_2_MEMORY_WRITE_BIT
constexpr uint64_t kShaderSampledRead = 0x100000000ull;      // VK_ACCESS_2_SHADER_SAMPLED_READ_BIT
constexpr uint64_t kShaderStorageRead = 0x200000000ull;      // VK_ACCESS_2_SHADER_STORAGE_READ_BIT

// (NVN's barrier bits)
constexpr uint32_t kOrderPrimitives = 0x1, kOrderFragments = 0x2, kOrderFragmentsTiled = 0x4, kOrderIndirectData = 0x8,
                   kInvalidateTexture = 0x10, kInvalidateShader = 0x20, kInvalidateTextureDescriptor = 0x40,
                   kInvalidateZcull = 0x80, kNoOpWords = 0x80000000u;
constexpr uint32_t kIndirectSegment = 0x408;   // (bits 3 / 10: the driver's subchannel-1 method and segment close)
// (nvnCommandBufferSetRecordingMode's values, as the driver's barrier tells them apart)
constexpr uint32_t kModeGraphics = 0, kModeCompute = 1, kModeNone = 2, kModeGraphics3 = 3, kModeCompute4 = 4;

// (the GPU reads after a WAIT_FOR_IDLE that no cache the driver can invalidate here serves, and every write)
constexpr uint64_t kAfterIdle = kMemoryWrite | kIndexRead | kVertexAttributeRead | kColorAttachmentRead |
                                kDepthStencilAttachmentRead | kInputAttachmentRead | kTransferRead;
}   // namespace gbar

struct GameBarrier {
    bool narrow = false;   // (false: record the full barrier, as with the switch off)
    uint64_t src_stage = gbar::kStageAllCommands, dst_stage = gbar::kStageAllCommands;
    uint64_t src_access = gbar::kMemoryWrite, dst_access = gbar::kMemoryRead | gbar::kMemoryWrite;
    const char* why = "";   // (why it is kept full, or what the narrowed one makes visible)
};

constexpr GameBarrier game_barrier_full(const char* why) {
    GameBarrier b;
    b.why = why;
    return b;
}

/// The Vulkan barrier one nvnCommandBufferBarrier's bits ask for, in a command buffer with that recording mode (see the head)
constexpr GameBarrier game_barrier_map(uint32_t bits, uint32_t mode) {
    using namespace gbar;
    if (mode == kModeCompute || mode == kModeCompute4) return game_barrier_full("compute recording mode (WAIT_FOR_IDLE = segment split)");
    if (mode != kModeGraphics && mode != kModeGraphics3)
        return game_barrier_full(mode == kModeNone ? "recording mode 2 (the driver writes nothing)" : "a recording mode with no reading");
    if (bits & kIndirectSegment) return game_barrier_full("indirect data (bits 3 / 10: segment close)");
    if (!(bits & kOrderPrimitives))
        return game_barrier_full(bits & (kOrderFragments | kOrderFragmentsTiled)
                                     ? "fragment / tiled cache barrier without WAIT_FOR_IDLE (not read)"
                                     : "no WAIT_FOR_IDLE (bit 0 clear)");
    constexpr uint32_t narrowable = kOrderPrimitives | kOrderFragments | kOrderFragmentsTiled | kInvalidateTexture |
                                    kInvalidateShader | kNoOpWords;
    if (bits & ~narrowable)
        return game_barrier_full(bits & (kInvalidateTextureDescriptor | 0x200u | 0x100u)
                                     ? "driver table words (bits 6 / 8 / 9)"
                                     : bits & kInvalidateZcull ? "zcull (bit 7)" : "a bit with no reading");
    GameBarrier b;
    b.narrow = true;
    b.src_stage = b.dst_stage = kStageAllCommands;
    b.src_access = kMemoryWrite;
    b.dst_access = kAfterIdle;
    if (bits & kInvalidateTexture) b.dst_access |= kShaderSampledRead;
    if (bits & kInvalidateShader) b.dst_access |= kShaderStorageRead | kUniformRead;
    b.why = (bits & kInvalidateTexture) && (bits & kInvalidateShader) ? "idle + sampled, storage and uniform reads"
            : (bits & kInvalidateTexture)                               ? "idle + sampled reads"
            : (bits & kInvalidateShader)                                ? "idle + storage and uniform reads"
                                                                        : "idle";
    return b;
}

/// The read bits an access mask stands for (MEMORY_READ: every read; SHADER_READ: the sampled and storage reads too)
constexpr uint64_t game_barrier_reads(uint64_t access) {
    using namespace gbar;
    constexpr uint64_t every_read = kIndirectCommandRead | kIndexRead | kVertexAttributeRead | kUniformRead | kInputAttachmentRead |
                                    kShaderRead | kColorAttachmentRead | kDepthStencilAttachmentRead | kTransferRead | kHostRead |
                                    kMemoryRead | kShaderSampledRead | kShaderStorageRead;
    if (access & kMemoryRead) access |= every_read;
    if (access & kShaderRead) access |= kShaderSampledRead | kShaderStorageRead;
    return access;
}

/// Whether a barrier `have` (recorded, nothing since) already orders everything `want` would: then `want` is left out
constexpr bool game_barrier_covers(const GameBarrier& have, const GameBarrier& want) {
    const uint64_t have_dst = game_barrier_reads(have.dst_access), have_src = game_barrier_reads(have.src_access);
    return (have.src_stage & want.src_stage) == want.src_stage && (have.dst_stage & want.dst_stage) == want.dst_stage &&
           (have_src & want.src_access) == want.src_access && (have_dst & want.dst_access) == want.dst_access;
}

/// Two barriers recorded back to back with nothing between them order what either orders
constexpr GameBarrier game_barrier_union(const GameBarrier& a, const GameBarrier& b) {
    GameBarrier u = a;
    u.narrow = a.narrow && b.narrow;
    u.src_stage |= b.src_stage, u.dst_stage |= b.dst_stage, u.src_access |= b.src_access, u.dst_access |= b.dst_access;
    return u;
}

}   // namespace agvk
