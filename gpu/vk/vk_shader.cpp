// NVN2 programs to SPIR-V with Eden's shader recompiler (gpu/vk/eden). A stage's package is its control section
// (guest memory, 0xd8 bytes: magic 0x98761234, code length +0x38, c1 constants +0x40..+0x44, stage +0x56, workgroup
// size +0x58) and its code area (GPU memory: a graphics stage's 128-byte header, then the Ampere instructions, then
// the c1 constants). The instructions are lowered to Maxwell (frontend/ampere) and translated like any Maxwell
// program, its questions answered from the NVN state: c0 / c2 from the driver banks, c1 from the code area, user
// uniform buffers (c3-c18: slots 0-15) from guest memory, texture types from the registered textures. As the WebGPU
// renderer's gpu/render/rx_shader.cpp does for suyu's recompiler, whose comments say more.
//
// A program's stages are emitted with one Backend::Bindings, so their descriptors share one set in Eden's order
// (per stage: uniform buffers, storage buffers, texture buffers, image buffers, textures, images), which
// vk_pipeline.cpp lays out from the stages' Info the same way.
#ifndef _WIN32
#include <fcntl.h>
#include <sys/file.h>
#endif
#include <io.h>
#include <algorithm>
#include <cctype>
#include <chrono>
#include <stdexcept>
#include <cstdio>
#include <functional>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_set>
#include <unordered_map>
#include <vector>

#include "shader_recompiler/backend/spirv/mma_layout.h"
#include "shader_recompiler/backend/bindings.h"
#include "shader_recompiler/backend/spirv/emit_spirv.h"
#include "shader_recompiler/environment.h"
#include "shader_recompiler/exception.h"
#include "shader_recompiler/frontend/ampere/lower_to_maxwell.h"
#include "shader_recompiler/frontend/ampere/program_address_map.h"
#include "shader_recompiler/frontend/ampere/program_capture.h"
#include "shader_recompiler/frontend/ir/program.h"
#include "shader_recompiler/frontend/ir/ir_emitter.h"
#include "shader_recompiler/frontend/maxwell/control_flow.h"
#include "shader_recompiler/frontend/maxwell/translate_program.h"
#include "shader_recompiler/host_translate_info.h"
#include "shader_recompiler/object_pool.h"
#include "shader_recompiler/profile.h"
#include "shader_recompiler/program_header.h"
#include "shader_recompiler/runtime_info.h"

namespace Shader::Optimization {
inline size_t GuardFragmentOutputs(IR::Program& program, u32 float_targets) {
    if (program.stage != Stage::Fragment) return 0;
    std::vector<std::pair<IR::Block*, IR::Inst*>> writes;
    for (IR::Block* block : program.blocks) {
        for (IR::Inst& inst : block->Instructions()) {
            if (inst.GetOpcode() == IR::Opcode::SetFragColor && inst.Arg(0).IsImmediate() &&
                (float_targets >> inst.Arg(0).U32() & 1) != 0 && !inst.Arg(2).IsImmediate()) {
                writes.emplace_back(block, &inst);
            }
        }
    }
    for (const auto& [block, inst] : writes) {
        IR::IREmitter ir{*block, block->Instructions().iterator_to(*inst)};
        const IR::F32 value{inst->Arg(2)};
        const IR::F32 limited{ir.FPClamp(value, ir.Imm32(-1e30f), ir.Imm32(1e30f))};
        const IR::F32 safe{ir.Select(ir.FPIsNan(value), ir.Imm32(0.0f), limited)};
        inst->SetArg(2, safe);
    }
    return writes.size();
}
} // namespace Shader::Optimization

#include "vk_paths.h"
#include "vk_internal.h"
#include "vk_jobs.h"
#include "vk_draw.h"
#include "guest_page_windows.h"   // (the page table's windows: the shaders' lookup is emitted from them)

// (EvilOOT, RX_VK_PTR_DIAG) the pointer pass's counts for this thread's translations
// (global_memory_to_storage_buffer_pass.cpp, declared by hand so no Eden header changes)
namespace Shader::Optimization {
struct PointerDiag {
    uint32_t tracked, fallback, fallback_table, mixed, split, fallback_split;
};
extern thread_local PointerDiag g_pointer_diag;
// (collect_shader_info_pass.cpp: NVN2 compute's storage buffer table for the program translated on this thread, and
// where its c0 layout ends: a pointer table at 0x880 when it ends before)
extern thread_local uint32_t g_nvn2_compute_ssbo_base;
extern thread_local uint32_t g_nvn2_compute_ssbo_count;
extern thread_local uint32_t g_nvn2_compute_layout_end;
extern thread_local bool g_nvn2_miss_log_this;
extern thread_local bool g_all_global_this;
extern thread_local bool g_nvn2_page_first_this;
extern thread_local bool g_nvn2_lookup_dedup_this;
extern thread_local bool g_nvn2_global_group_this;
extern thread_local bool g_nvn2_global_inline_this;
extern thread_local uint32_t g_nvn2_global_inline_max;
extern thread_local bool g_nvn2_global_hot_this;
extern thread_local uint32_t g_nvn2_global_sites;
extern thread_local uint32_t g_nvn2_global_inlined;
extern thread_local uint32_t g_nvn2_global_hot;
extern thread_local bool g_nvn2_depth_less_this;
extern thread_local uint32_t g_nvn2_depth_less;
}
namespace agvk {
struct NvnState;
uint32_t compute_ssbo_table(const NvnState& s, uint32_t* count, uint32_t* layout_end);   // (vk_bank.cpp)
bool seed_cs_buffer_word(uint32_t offset);   // (vk_bank.cpp)
}
namespace {
bool ptr_diag_on() {
    static const bool on = getenv("RX_VK_PTR_DIAG") && atoi(getenv("RX_VK_PTR_DIAG")) != 0;
    return on;
}
void ptr_diag_reset() { Shader::Optimization::g_pointer_diag = {}; }
/// One line a program whose global memory accesses are not all plain constant buffer pointers
void ptr_diag_log(uint64_t key, const char* kind) {
    if (!ptr_diag_on()) return;
    const auto& d = Shader::Optimization::g_pointer_diag;
    if (!d.fallback && !d.mixed && !d.split) return;
    agvk::logf("vk: pointers %s %016llx: %u bound (%u with memory in the address, %u SPLIT), %u run-time search (%u through a table, "
         "%u split)",
         kind, (unsigned long long)key, d.tracked, d.mixed, d.split, d.fallback, d.fallback_table, d.fallback_split);
}
} // namespace
#include "vk_shader.h"
#include "shader_archive.h"
#include "spv_pack.h"

namespace agvk {
namespace {

constexpr uint32_t kControlMagic = 0x98761234;
constexpr uint32_t kControlSize = 0xd8;
constexpr uint32_t kAmpereHeader = 128;

uint64_t hash_bytes(const void* p, size_t n, uint64_t h = 0xcbf29ce484222325ull) {
    const uint8_t* b = (const uint8_t*)p;
    for (size_t i = 0; i < n; i++) h = (h ^ b[i]) * 0x100000001b3ull;
    return h;
}

/// A stage's package, read from guest memory and lowered to Maxwell
struct Code {
    int stage = -1;   // NVN stage: 0 vertex, 1 fragment, 5 compute
    uint64_t key = 0;
    std::vector<uint64_t> code;   // header (0x50 bytes, zeros for compute), Maxwell instructions, native address map
    std::vector<uint8_t> c1;
    uint32_t local[3]{};
    uint32_t local_memory = 0;    // compute: bytes a thread, from the control section (+0x68; +0x50 is a whole warp's)
    uint32_t shared_memory = 0;   // compute: bytes from the NVN2 control section (+0x64; klimovich008's PR 91)
    uint32_t texture_bound = ~0u;   // the bank native TEX instructions name (~0: none; TEXS take the stage's own)
    bool isbe = false;              // an NVN2 task (stage 6) or mesh (stage 7) program: it writes the internal stage buffer
    // (task / mesh: control section +0x58 threads 15:0, payload bytes 31:16; +0x60 max primitives 15:0, max vertices
    // 31:16; +0x5f the output topology, 1 points, 3 triangles)
    uint32_t mesh_threads = 0, payload_bytes = 0, max_vertices = 0, max_primitives = 0, topology = 0;
    uint32_t tess_mode = 0, tess_spacing = 0, tess_order = 0;   // TES: control +0x58/+0x5c/+0x64, GL enums (0: none)
    bool header_only = false;       // a graphics header and no code (NVN2's per-primitive output map of a mesh program)
    uint8_t sph[sizeof(Shader::ProgramHeader)]{};
    bool ok = false;
};

/// Whether this is a control section, and how much code it says there is
bool control_end(const uint8_t* ctl, uint32_t* end_out) {
    uint32_t magic, len, c1o, end;
    uint16_t st;
    std::memcpy(&magic, ctl, 4);
    std::memcpy(&len, ctl + 0x38, 4);
    std::memcpy(&c1o, ctl + 0x40, 4);
    std::memcpy(&end, ctl + 0x44, 4);
    std::memcpy(&st, ctl + 0x56, 2);
    if (magic != kControlMagic || !len || end > (16u << 20) || c1o > end || len > end || st > 7) return false;
    return *end_out = end, true;
}
uint64_t code_key(const uint8_t* ctl, const uint8_t* area, uint32_t end) {
    return hash_bytes(area, end, hash_bytes(ctl, kControlSize));
}
Code parse_code(const uint8_t* ctl, const std::vector<uint8_t>& area);

Code read_code(const nvn_stage_data& sd) {
    uint8_t ctl[kControlSize];
    uint32_t end = 0;
    if (!sd.control || !sd.data || !host->gpu_read(sd.control, ctl, sizeof ctl) || !control_end(ctl, &end)) return Code{};
    std::vector<uint8_t> area(end);
    if (!host->gpu_read(sd.data, area.data(), end)) return Code{};
    if (const char* dir = getenv("RX_VK_DUMP_STAGES")) {   // (afterglow, RX_VK_DUMP_STAGES=<folder>: control and code as the game has them)
        char path[512];
        snprintf(path, sizeof path, "%s/%016llx.bin", dir, (unsigned long long)code_key(ctl, area.data(), end));
        if (FILE* f = fopen(path, "wb")) fwrite(ctl, 1, sizeof ctl, f), fwrite(area.data(), 1, end, f), fclose(f);
    }
    return parse_code(ctl, area);
}

/// TES domain, spacing and winding from its control section
void tess_from_control(const Code& c, Shader::RuntimeInfo& rt) {
    using P = Shader::TessPrimitive;
    using S = Shader::TessSpacing;
    if (c.tess_mode == 0x7) rt.tess_primitive = P::Quads;   // (GL_QUADS, GL_TRIANGLES, GL_ISOLINES)
    else if (c.tess_mode == 0x4) rt.tess_primitive = P::Triangles;
    else if (c.tess_mode == 0x8E7A) rt.tess_primitive = P::Isolines;
    if (c.tess_spacing == 0x0202) rt.tess_spacing = S::Equal;   // (GL_EQUAL, GL_FRACTIONAL_ODD, GL_FRACTIONAL_EVEN)
    else if (c.tess_spacing == 0x8E7B) rt.tess_spacing = S::FractionalOdd;
    else if (c.tess_spacing == 0x8E7C) rt.tess_spacing = S::FractionalEven;
    if (c.tess_order == 0x0900 || c.tess_order == 0x0901) rt.tess_clockwise = c.tess_order == 0x0900;   // (GL_CW, GL_CCW)
}

/// A control section and its code, from the game's memory or the archives (the seed)
Code parse_code(const uint8_t* ctl, const std::vector<uint8_t>& area) {
    Code c;
    uint32_t len, c1o;
    const uint32_t end = (uint32_t)area.size();
    uint16_t st;
    std::memcpy(&len, ctl + 0x38, 4);
    std::memcpy(&c1o, ctl + 0x40, 4);
    std::memcpy(&st, ctl + 0x56, 2);
    c.key = code_key(ctl, area.data(), end);
    c.stage = st;
    if (st == 6 || st == 7) {
        uint32_t w58, w60;
        std::memcpy(&w58, ctl + 0x58, 4), std::memcpy(&w60, ctl + 0x60, 4);
        c.isbe = true;
        c.mesh_threads = w58 & 0xFFFF, c.payload_bytes = w58 >> 16;
        c.max_primitives = w60 & 0xFFFF, c.max_vertices = w60 >> 16;
        c.topology = ctl[0x5f];
    }
    if (st == 4) {
        std::memcpy(&c.tess_mode, ctl + 0x58, 4), std::memcpy(&c.tess_spacing, ctl + 0x5c, 4);
        std::memcpy(&c.tess_order, ctl + 0x64, 4);
    }
    const bool graphics = st != 5;
    const uint32_t hdr = graphics ? kAmpereHeader : 0;
    if (graphics) std::memcpy(c.sph, area.data(), std::min<size_t>(sizeof c.sph, area.size()));
    if (graphics && len <= hdr + 16) {   // (a header alone)
        c.header_only = true;
        c.ok = true;
        return c;
    }
    using Shader::Ampere::Instruction;
    std::vector<Instruction> native;
    Shader::Ampere::ProgramCaptureState capture;
    for (uint32_t i = 0; hdr + (i + 1) * sizeof(Instruction) <= len; i++) {
        Instruction& insn = native.emplace_back();
        std::memcpy(&insn, area.data() + hdr + i * sizeof(Instruction), sizeof insn);
        const auto r = capture.Observe(insn, i);
        if (r == Shader::Ampere::ProgramCaptureState::Result::InvalidTarget) return c;
        if (r == Shader::Ampere::ProgramCaptureState::Result::Complete) break;
    }
    {   // (afterglow, for bisecting a bad translation) RX_VK_REJECT_STAGES=<n,...> (NVN stages) and RX_VK_REJECT_KEYS=
        // <hex prefix,...>: those programs are taken as untranslatable, as a lowering failure leaves them
        static const std::string stages = getenv("RX_VK_REJECT_STAGES") ? getenv("RX_VK_REJECT_STAGES") : "";
        // (none by default: OoT's mesh program 32423793502c71e7 stayed out while it lost the device; it no longer does)
        static const std::string keys = getenv("RX_VK_REJECT_KEYS") && strcmp(getenv("RX_VK_REJECT_KEYS"), "-") ? getenv("RX_VK_REJECT_KEYS") : "";
        bool reject = false;
        for (size_t at = 0; !reject && at < stages.size();) {
            const size_t e = stages.find(',', at);
            const std::string t = stages.substr(at, e == std::string::npos ? std::string::npos : e - at);
            reject = !t.empty() && (unsigned)atoi(t.c_str()) == st;
            at = e == std::string::npos ? stages.size() : e + 1;
        }
        char hex[24];
        snprintf(hex, sizeof hex, "%016llx", (unsigned long long)c.key);
        for (size_t at = 0; !reject && at < keys.size();) {
            const size_t e = keys.find(',', at);
            const std::string t = keys.substr(at, e == std::string::npos ? std::string::npos : e - at);
            reject = !t.empty() && !strncmp(hex, t.c_str(), t.size());
            at = e == std::string::npos ? keys.size() : e + 1;
        }
        if (reject) return c;
    }
    // (compute only: the host's cooperative matrices are, vk_coopmat.cpp)
    // (afterglow) and only for the programs in RX_VK_NATIVE_MMA_KEYS (key prefixes, default the gameplay TAAU network,
    // whose output vk_draw.cpp's stand-in replaces; "all": every one). The others take the exact expansion: with the
    // cooperative matrices the movie upscaler lost its blue (the title's clip yellow) though the device's fragment
    // layout passes vk_coopmat.cpp's multiply; exact, its colours are right at the same frame rate
    // (default "all": a program left off it is expanded only with EDEN_NX2_TENSOR set, and is otherwise not lowered
    // at all; the per-key default dropped OoT's other gameplay networks, e409733c and others)
    static const std::string native_keys = getenv("RX_VK_NATIVE_MMA_KEYS") ? getenv("RX_VK_NATIVE_MMA_KEYS") : "all";
    bool native_key = native_keys == "all";
    {
        char hex[24];
        snprintf(hex, sizeof hex, "%016llx", (unsigned long long)c.key);
        for (size_t at = 0; !native_key && at < native_keys.size();) {
            const size_t e = native_keys.find(',', at);
            const std::string t = native_keys.substr(at, e == std::string::npos ? std::string::npos : e - at);
            native_key = !t.empty() && !strncmp(hex, t.c_str(), t.size());
            at = e == std::string::npos ? native_keys.size() : e + 1;
        }
    }
    Shader::Ampere::native_matrix_multiply = dev.native_mma && !graphics && native_key;
    Shader::Ampere::LoweringOptions options{};
    options.geometry = (st == 2);
    if (st == 3) options.tessellation_stage = Shader::Ampere::TessellationStage::Control;
    else if (st == 4) options.tessellation_stage = Shader::Ampere::TessellationStage::Evaluation;
    const auto lowered = Shader::Ampere::LowerToMaxwell(native, options);
    if (lowered && lowered.register_map_words) {   // (afterglow) which programs run with extended registers
        static std::atomic<int> logged{0};
        if (logged++ < 64)
            logf("vk: NVN2 program %016llx (stage %u) lowered with extended registers (%u REGMAP words)",
                 (unsigned long long)c.key, st, lowered.register_map_words);
    }
    if (const char* want = getenv("RX_VK_DUMP_NATIVE")) {   // (afterglow) <key prefix,...>: native code of those programs
        char hex[24];
        snprintf(hex, sizeof hex, "%016llx", (unsigned long long)c.key);
        for (const char* q = want; *q;) {
            const char* e = q;
            while (*e && *e != ',') e++;
            if (e > q && !strncmp(hex, q, (size_t)(e - q))) {
                char path[64];
                snprintf(path, sizeof path, "native_%u_%s.bin", st, hex);
                if (FILE* f = fopen(path, "wb")) {
                    fwrite(native.data(), sizeof(Instruction), native.size(), f);
                    fclose(f);
                }
            }
            q = *e ? e + 1 : e;
        }
    }
    if (!lowered) {   // (afterglow: each program once, up to 400, with the native opcode it stopped at)
        static std::mutex mu;
        static std::unordered_set<uint64_t> seen;
        std::lock_guard lk(mu);
        if (seen.size() < 400 && seen.insert(c.key).second) {
            const uint32_t at = lowered.error_offset / (uint32_t)sizeof(Instruction);
            const uint32_t op = at < native.size() ? (uint32_t)native[at].Bits(0, 12) : 0xFFFFFFFFu;
            logf("vk: NVN2 program %016llx (stage %u) does not lower at +%#x: %s (native op %#x, %08x %08x %08x %08x)", (unsigned long long)c.key,
                 st, lowered.error_offset, std::string(lowered.error).c_str(), op, at < native.size() ? native[at].words[0] : 0,
                 at < native.size() ? native[at].words[1] : 0, at < native.size() ? native[at].words[2] : 0, at < native.size() ? native[at].words[3] : 0);
            // (RX_VK_DUMP_FAILED=<folder>: the native code, for nx2/lowering tests: <stage>_<key>.bin, 16-byte words)
            if (const char* dir = getenv("RX_VK_DUMP_FAILED")) {
                char path[512];
                snprintf(path, sizeof path, "%s/%u_%016llx.bin", dir, st, (unsigned long long)c.key);
                if (FILE* f = fopen(path, "wb")) {
                    fwrite(native.data(), sizeof(Instruction), native.size(), f);
                    fclose(f);
                }
            }
        }
        return c;
    }
    c.texture_bound = lowered.required_texture_buffer;
    c.code.assign(sizeof(Shader::ProgramHeader) / 8, 0);
    if (graphics) std::memcpy(c.code.data(), area.data(), sizeof(Shader::ProgramHeader));
    for (const uint64_t instruction : lowered.instructions) {
        if (c.code.size() * 8 % 32 == 0) c.code.push_back(0);   // (the Maxwell scheduling word)
        c.code.push_back(instruction);
    }
    c.code.push_back(0);
    Shader::Ampere::AppendNativeAddressMap(c.code, lowered.source_instruction_offsets);
    c.c1.assign(area.begin() + c1o, area.end());
    if (!graphics) {
        std::memcpy(c.local, ctl + 0x58, 12);
        std::memcpy(&c.shared_memory, ctl + 0x64, 4);
        static const bool comp_lmem = [] { const char* e = getenv("RX_VK_COMPUTE_LOCAL_MEM"); return e && atoi(e) != 0; }();
        if (comp_lmem) {
            std::memcpy(&c.local_memory, ctl + 0x68, 4);
            if (c.local_memory > 0x10000) c.local_memory = 0;
        }
    }
    c.ok = true;
    return c;
}

Shader::TextureType texture_type(int target) {
    switch (target) {
    case NVN_TEXTURE_TARGET_1D: return Shader::TextureType::Color1D;
    case NVN_TEXTURE_TARGET_3D: return Shader::TextureType::Color3D;
    case NVN_TEXTURE_TARGET_1D_ARRAY: return Shader::TextureType::ColorArray1D;
    case NVN_TEXTURE_TARGET_2D_ARRAY: case NVN_TEXTURE_TARGET_2D_MULTISAMPLE_ARRAY: return Shader::TextureType::ColorArray2D;
    case NVN_TEXTURE_TARGET_RECTANGLE: return Shader::TextureType::Color2DRect;
    case NVN_TEXTURE_TARGET_CUBEMAP: return Shader::TextureType::ColorCube;
    case NVN_TEXTURE_TARGET_CUBEMAP_ARRAY: return Shader::TextureType::ColorArrayCube;
    case NVN_TEXTURE_TARGET_BUFFER: return Shader::TextureType::Buffer;
    default: return Shader::TextureType::Color2D;
    }
}

} // namespace

Shader::TextureType handle_texture_type(uint32_t handle) {
    nvn_tex t;
    nvn_view v;
    bool has_view = false;
    if (!handle || !texture_of((int)(handle & 0xFFFFF), &t, &v, &has_view)) return Shader::TextureType::Color2D;
    return texture_type(has_view && v.set_target ? v.target : t.d.target);
}

namespace {

bool handle_is_integer(uint32_t handle) {
    nvn_tex t;
    nvn_view v;
    bool has_view = false;
    if (!handle || !texture_of((int)(handle & 0xFFFFF), &t, &v, &has_view)) return false;
    // on unless RX_VK_STENCIL_VIEW=0
    static const bool stencil_view_enabled = !getenv("RX_VK_STENCIL_VIEW") || atoi(getenv("RX_VK_STENCIL_VIEW")) != 0;
    if (stencil_view_enabled && has_view && v.stencil && has_stencil(vk_format(t.d.format).format)) return true;
    const VkFormat f = vk_format(has_view && v.set_format ? v.format : t.d.format).format;
    switch (f) {
    case VK_FORMAT_R8_UINT: case VK_FORMAT_R8_SINT: case VK_FORMAT_R8G8_UINT: case VK_FORMAT_R8G8_SINT:
    case VK_FORMAT_R8G8B8A8_UINT: case VK_FORMAT_R8G8B8A8_SINT: case VK_FORMAT_R16_UINT: case VK_FORMAT_R16_SINT:
    case VK_FORMAT_R16G16_UINT: case VK_FORMAT_R16G16_SINT: case VK_FORMAT_R16G16B16A16_UINT:
    case VK_FORMAT_R16G16B16A16_SINT: case VK_FORMAT_R32_UINT: case VK_FORMAT_R32_SINT: case VK_FORMAT_R32G32_UINT:
    case VK_FORMAT_R32G32_SINT: case VK_FORMAT_R32G32B32A32_UINT: case VK_FORMAT_R32G32B32A32_SINT:
    case VK_FORMAT_A2B10G10R10_UINT_PACK32: case VK_FORMAT_S8_UINT: return true;
    default: return false;
    }
}

// (afterglow) A compute program's texture variants (seed_compute): translated with nothing bound, every texture question of a compute program
// is asked of handle 0, and which slot asks is not known. Under `forced`, c0's texture and image handles read as tokens of their
// slots, each question is noted once by its handle, and the answer wanted for it is given in place of an unbound slot's
struct Forced {
    uint32_t lo = 0, hi = 0;   // c0's texture and image handles (the program's layout)
    std::vector<std::pair<uint32_t, uint8_t>> asked;   // (handle, 0: its type / 1: whether its format is integer), in order
    std::map<std::pair<uint32_t, uint8_t>, uint8_t> want;
    uint8_t answer(uint32_t handle, uint8_t kind, uint8_t plain) {
        const std::pair<uint32_t, uint8_t> q{handle, kind};
        if (std::find(asked.begin(), asked.end(), q) == asked.end()) asked.push_back(q);
        const auto it = want.find(q);
        return it != want.end() ? it->second : plain;
    }
};
thread_local Forced* forced = nullptr;
thread_local std::vector<std::vector<uint32_t>>* seed_capture = nullptr;   // (the translation's SPIR-V, kept here and not on disk)

// (afterglow) The texture questions of a translation, in the order asked: noted in play (Program::questions), given back in that order
// when the pipeline state list makes the same variant before the game, with nothing bound to ask about
thread_local std::vector<uint8_t>* questions_out = nullptr;
thread_local const std::vector<uint8_t>* questions_in = nullptr;
thread_local size_t questions_at = 0;
uint8_t question_answer(uint8_t live) {
    if (questions_in) return questions_at < questions_in->size() ? (*questions_in)[questions_at++] : live;
    if (questions_out) questions_out->push_back(live);
    return live;
}
struct QuestionsNoted {
    explicit QuestionsNoted(Program& p) {
        p.questions.clear();
        if (questions_in) p.questions = *questions_in;
        else questions_out = &p.questions;
    }
    ~QuestionsNoted() { questions_out = nullptr; }
};
thread_local const std::vector<Program::Answer>* answers_in = nullptr;   // (and the variant's answers then)

class Env final : public Shader::Environment {
public:
    Env(const NvnState& state, const Code& c, Shader::Stage st) : s{state}, nvn{c} {
        stage = st;
        start_address = st == Shader::Stage::Compute ? static_cast<u32>(sizeof(Shader::ProgramHeader)) : 0;
        if (st != Shader::Stage::Compute) {
            std::memcpy(&sph, reinterpret_cast<const uint8_t*>(nvn.code.data()), sizeof sph);
            local_memory = static_cast<uint32_t>(sph.LocalMemorySize()) + sph.common3.shader_local_memory_crs_size;
        } else local_memory = c.local_memory;
        is_proprietary_driver = true;
    }
    u64 ReadInstruction(u32 address) override {
        return address / 8 < nvn.code.size() ? nvn.code[address / 8] : 0;
    }
    u32 TranslateProgramAddress(u32 address) const override {
        if (const auto t = Shader::Ampere::NativeProgramAddress(nvn.code, address)) return *t;
        throw Shader::RuntimeError("indirect branch to native address {:#x}, not in the program", address);
    }
    u32 ReadCbufValue(u32 index, u32 offset) override {
        if (index == 1) {
            uint32_t v = 0;
            if ((size_t)offset + 4 <= nvn.c1.size()) std::memcpy(&v, nvn.c1.data() + offset, 4);
            return v;
        }
        if (forced && index == 0 && nvn.stage == 5 && offset >= forced->lo && offset < forced->hi && !(offset & 7))
            return 0x8000 | offset;   // (a slot's token: nothing is bound in the seed)
        if (index == 0 || index == 2) return driver_bank_word(s, (int)index, nvn.stage, offset);
        if (const int sl = cbuf_to_ubo_slot(nvn.stage, index); sl >= 0) {
            const nvn_p_bind_buf& u = s.ubo[nvn.stage][sl];
            uint32_t v = 0;
            if (u.addr && (nvn.stage == 5 || (uint64_t)offset + 4 <= (uint64_t)u.size)) host->gpu_read(u.addr + offset, &v, 4);
            return v;
        }
        return 0;
    }
    Shader::TextureType ReadTextureType(u32 handle) override {
        texture_questions++;
        if (forced && handle) return (Shader::TextureType)forced->answer(handle, 0, (uint8_t)Shader::TextureType::Color2D);
        return static_cast<Shader::TextureType>(question_answer(static_cast<uint8_t>(handle_texture_type(handle))));
    }
    Shader::TexturePixelFormat ReadTexturePixelFormat(u32) override {
        return Shader::TexturePixelFormat{};   // (only for formatless image loads, which the device has)
    }
    bool IsTexturePixelFormatInteger(u32 handle) override {
        texture_questions++;
        if (forced && handle) return forced->answer(handle, 1, 0) != 0;
        return question_answer(handle_is_integer(handle) ? 1 : 0) != 0;
    }
    int texture_questions = 0;   // (the variant then depends on the bound textures: Program::answers)
    u32 ReadViewportTransformState() override {
        return 1;
    }
    u32 TextureBoundBuffer() const override {
        if (nvn.texture_bound != ~0u) return nvn.texture_bound;   // (as Eden's GraphicsEnvironment: TEX names it)
        return stage == Shader::Stage::Compute ? 0 : 2;   // (NVN2 compute: handles in c0)
    }
    u32 LocalMemorySize() const override {
        return local_memory;
    }
    u32 SharedMemorySize() const override {
        static const bool old = getenv("RX_VK_SHARED_48K") != nullptr;
        if (old) return 48u << 10;
        uint32_t sm = nvn.shared_memory;
        if (sm == 0) sm = 32u << 10;
        else if (sm <= 64) sm <<= 10;
        return sm;
    }
    std::array<u32, 3> WorkgroupSize() const override {
        return {std::max(1u, nvn.local[0]), std::max(1u, nvn.local[1]), std::max(1u, nvn.local[2])};
    }
    // NVN's draw macros put the draw's base vertex, base instance and draw index in the vertex stage's driver bank, at
    // 0x640, 0x644 and 0x648 (Eden's macro.cpp HLE: DrawIndexedInstanced and the indirect forms); a program reads
    // them there for gl_BaseVertex / gl_BaseInstance / gl_DrawID. They are Vulkan's BaseVertex, BaseInstance and
    // DrawIndex, right for indirect draws too. The bank had zeros there: MKW's terrain patches, which pass log2 of
    // their template grid as the base instance (4: 16 x 16, 3: 8 x 8), took a 1 x 1 grid, every vertex on a corner:
    // each patch two triangles, one of them often degenerate (the triangular holes in the far terrain).
    // (RX_VK_NO_DRAW_PARAMS=1: as before)
    bool HasHLEMacroState() const override {
        static const bool off = getenv("RX_VK_NO_DRAW_PARAMS") != nullptr;
        return !off && (stage == Shader::Stage::VertexA || stage == Shader::Stage::VertexB);
    }
    bool HasNativeInstructions() const override { return true; }   // (lowered NVN2 programs: Lichii's passes ask)
    bool IsNativeProgram() const override { return true; }   // (Fritchii's storage buffer pass asks: EDEN_NX2_GM_NATIVE=0 off)
    /// (Fritchii's storage buffer pass) whether the 8 bytes at c<index>+offset are a buffer's address now: in a memory pool
    /// the game made. A texture handle and a float next to it (0x10001c00a, c5+0x60 of OoT's mesh programs) are not; nor is
    /// anything in c1, the program's own constants. Answered once per word (the pass asks per access).
    bool IsCbufStorageBufferPointer(u32 index, u32 offset) override {
        if (index == 1) return false;
        // (#940: the seed's compute programs, before anything is bound: c0's buffer tables, as play has them)
        if (seed_cs_control && stage == Shader::Stage::Compute) return index == 0 && seed_cs_buffer_word(offset);
        const uint64_t key = (uint64_t)index << 32 | offset;
        if (const auto it = pointer_answers.find(key); it != pointer_answers.end()) return it->second;
        const uint64_t v = ReadCbufValue(index, offset) | (uint64_t)ReadCbufValue(index, offset + 4) << 32;
        // (4-byte aligned: a pointer the program reads words through. vk_bank.cpp's pointer table asks the same)
        const bool pointer = v && !(v & 3) && host->gpu_guest(v) && gpu_pool_end(v) > v;
        pointer_answers.emplace(key, pointer);
        return pointer;
    }
    std::optional<Shader::ReplaceConstant> GetReplaceConstBuffer(u32 bank, u32 offset) override {
        if (bank != 0 || !HasHLEMacroState()) return std::nullopt;
        switch (offset) {
        case 0x640: return Shader::ReplaceConstant::BaseVertex;
        case 0x644: return Shader::ReplaceConstant::BaseInstance;
        case 0x648: return Shader::ReplaceConstant::DrawID;
        default: return std::nullopt;
        }
    }
    void Dump(u64, u64) override {}
    /// A task or mesh program's SET_MESH_SHADER_A / B and SET_MESH_INIT_SHADER, and (mesh) the header-only stage whose
    /// output map lists its per-primitive outputs (Eden's GraphicsEnvironment reads the pass-through geometry
    /// program's header for that)
    void set_mesh(const std::array<u32, 3>& registers, const uint8_t* primitive_sph) {
        mesh_registers = registers;
        if (primitive_sph) std::memcpy(&mesh_primitive_header, primitive_sph, sizeof mesh_primitive_header);
    }

private:
    const NvnState& s;
    const Code& nvn;
    uint32_t local_memory = 0;
    std::unordered_map<uint64_t, bool> pointer_answers;   // (IsCbufStorageBufferPointer's)
};

/// Stages that may use subgroup operations: not tessellation evaluation on Metal, which has no SIMD-group functions there
static uint32_t subgroup_stages() {
    uint32_t m = VK_SHADER_STAGE_ALL;
    if (dev.portability) m &= ~(1u << static_cast<uint32_t>(Shader::Stage::TessellationEval));
    return m;
}

Shader::Profile make_profile() {
    Shader::Profile p{};
    p.supported_spirv = 0x00010600;
    p.unified_descriptor_binding = true;
    p.support_descriptor_aliasing = true;
    p.support_int8 = p.support_int16 = p.support_int64 = true;
    p.support_uniform_and_storage_buffer_8bit = p.support_storage_buffer_8bit = true;
    p.support_uniform_and_storage_buffer_16bit = p.support_storage_buffer_16bit = true;
    p.support_vertex_instance_id = false;
    p.support_float_controls = true;
    p.support_separate_denorm_behavior = p.support_separate_rounding_mode = true;
    p.support_fp32_denorm_preserve = p.support_fp32_denorm_flush = true;
    p.support_fp16_signed_zero_nan_preserve = p.support_fp32_signed_zero_nan_preserve = true;
    p.support_vote = true;
    p.supported_subgroup_stages = subgroup_stages();
    p.support_viewport_index_layer_non_geometry = true;
    p.support_typeless_image_loads = true;
    p.support_demote_to_helper_invocation = true;
    p.support_int64_atomics = true;
    p.support_derivative_control = true;
    p.support_native_ndc = false;   // (the vertex stage converts NVN's -1..1 depth: RuntimeInfo::convert_depth_mode)
    p.support_scaled_attributes = false;   // (*_UI2F / *_I2F read as integers, converted in the shader: R32 has no scaled format)
    p.support_multi_viewport = true;
    p.support_sampled_image_array_nonuniform_indexing = true;
    p.warp_size_potentially_larger_than_guest = false;
    p.lower_left_origin_mode = false;
    p.need_declared_frag_colors = false;
    p.max_subgroup_size = 32;
    p.min_ssbo_alignment = dev.props.limits.minStorageBufferOffsetAlignment;
    return p;
}

Shader::HostTranslateInfo host_info() {
    Shader::HostTranslateInfo h{};
    h.support_float64 = true;
    // (RX_VK_NO_F16, a test: the game's f16 math lowered to f32, as a card without f16 shaders would need (GTX 10xx, issue 98). Eden's
    // lowering made a picture of noise of Kokiri on an RTX card, so it is not used by itself)
    h.support_float16 = !getenv("RX_VK_NO_F16");
    h.support_int64 = true;
    h.needs_demote_reorder = false;
    h.support_snorm_render_buffer = true;
    h.support_viewport_index_layer = true;
    h.min_ssbo_alignment = dev.props.limits.minStorageBufferOffsetAlignment;
    h.support_geometry_shader_passthrough = false;
    h.support_conditional_barrier = true;   // (barriers in loops kept: see the WebGPU renderer's 4f5e3e6)
    return h;
}

/// A translated stage: its IR program (kept for the next stage's inputs) and the pools its IR lives in
struct Translation {
    Shader::ObjectPool<Shader::IR::Inst> insts;
    Shader::ObjectPool<Shader::IR::Block> blocks;
    Shader::ObjectPool<Shader::Maxwell::Flow::Block> flow_blocks;
    Shader::IR::Program program;
};

std::unique_ptr<Translation> translate(Env& env, bool graphics, bool one_exit = false) {
    auto t = std::make_unique<Translation>();
    // (NVN2 task / mesh programs get one exit: their counts are set there, as Eden's pipeline cache does)
    Shader::Maxwell::Flow::CFG cfg{env, t->flow_blocks,
                                   env.StartAddress() + (graphics ? static_cast<u32>(sizeof(Shader::ProgramHeader)) : 0u),
                                   one_exit};
    t->program = Shader::Maxwell::TranslateProgram(t->insts, t->blocks, env, cfg, host_info());
    return t;
}

VkShaderModule make_module(Stage& st, const std::vector<uint32_t>& spirv) {
    VkShaderModuleCreateInfo ci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    ci.codeSize = spirv.size() * 4;
    ci.pCode = spirv.data();
    st.module = VK_NULL_HANDLE, st.spirv = 0xcbf29ce484222325ull ^ spirv.size();
    for (const uint32_t w : spirv) st.spirv = (st.spirv ^ w) * 0x9e3779b97f4a7c15ull, st.spirv ^= st.spirv >> 32;
    vkCreateShaderModule(dev.device, &ci, nullptr, &st.module);
    inline_later_note(st.module, ci.pCode, ci.codeSize / 4);   // (RX_VK_INLINE_LATER)
    return st.module;
}

} // namespace

/// A word of a stage's constant bank: c0 / c2 the driver's banks, c1 its own constants, c3.. its uniform buffers
uint32_t stage_cbuf_word(const NvnState& s, const Stage& st, uint32_t index, uint32_t offset) {
    if (index == 1) {
        uint32_t v = 0;
        if ((size_t)offset + 4 <= st.c1.size()) std::memcpy(&v, st.c1.data() + offset, 4);
        return v;
    }
    if (index == 0 || index == 2) return driver_bank_word(s, (int)index, st.nvn_stage, offset);
    const int sl = cbuf_to_ubo_slot(st.nvn_stage, index);
    if (sl >= 0 && st.nvn_stage >= 0 && st.nvn_stage < kNvnStages) {
        const nvn_p_bind_buf& u = s.ubo[st.nvn_stage][sl];
        uint32_t v = 0;
        // (as the stream's place sees it, not the game's memory now: that may be its next frames' already, and a
        // handle read from it sampled their textures, for one frame: MKW's shadows in bands. RX_VK_HANDLES_LIVE=1:
        // as before)
        static const bool live = getenv("RX_VK_HANDLES_LIVE") != nullptr;
        // (EvilOOT: and a binding of no recorded size read as far as asked, as the storage buffer descriptors had it before)
        if (u.addr && (st.nvn_stage == 5 || !u.size || (uint64_t)offset + 4 <= (uint64_t)u.size)) {
            if (live) host->gpu_read(u.addr + offset, &v, 4);
            else if (tl_unit && u.size == kUnitObjectBind) unit_object_read(u.addr, offset, &v, 4);
            else ub_read(u.addr + offset, &v, 4);
        }
        return v;
    }
    return 0;
}

/// Three words in a row: of a uniform buffer in one read (in a unit: with RX_VK_UNITS_FLAT), else word by word. ub_read gives the
/// bytes of the same capture and uniform updates for the twelve as for each four
void stage_cbuf_words3(const NvnState& s, const Stage& st, uint32_t index, uint32_t offset, uint32_t out[3]) {
    const auto each = [&](uint32_t w[3]) {
        for (uint32_t i = 0; i < 3; i++) w[i] = stage_cbuf_word(s, st, index, offset + 4 * i);
    };
    static const bool live = getenv("RX_VK_HANDLES_LIVE") != nullptr;
    const int sl = (!tl_unit || unit_flat()) && !live && index > 2 ? cbuf_to_ubo_slot(st.nvn_stage, index) : -1;
    if (sl < 0 || st.nvn_stage < 0 || st.nvn_stage >= kNvnStages) return each(out);
    const nvn_p_bind_buf& u = s.ubo[st.nvn_stage][sl];
    const bool whole = st.nvn_stage == 5 || !u.size || (uint64_t)offset + 12 <= (uint64_t)u.size;
    if (!u.addr || !whole || (tl_unit && u.size == kUnitObjectBind)) return each(out);
    // (outside a unit, words across two pages one by one: a virtual pool's next page may be mapped elsewhere, and the capture is by page)
    if (!tl_unit && ((u.addr + offset) & 0xfff) > 0x1000 - 12) return each(out);
    if (!ub_read(u.addr + offset, out, 12)) return each(out);
    if (tl_unit && unit_check_on()) {
        uint32_t w[3];
        each(w);
        // (the game's memory read twice: it may have written it in between)
        unit_memo_check(!std::memcmp(w, out, sizeof w), "words of a uniform buffer (read twice)", u.addr + offset,
                        (uint64_t)out[1] << 32 | out[0], out[2], (uint64_t)w[1] << 32 | w[0], w[2]);
    }
}

uint32_t stage_handle(const NvnState& s, const Stage& st, uint32_t program) {
    if (program >= st.info.handle_programs.size()) return 0;
    return Shader::EvaluateHandleProgram(
               st.info.handle_programs[program],
               [&](u32 index, u32 offset) -> u32 { return stage_cbuf_word(s, st, index, offset); },
               [&](u32 binding, u32 offset) -> u32 {
                   if (binding >= st.info.storage_buffers_descriptors.size()) return 0U;
                   const auto& d = st.info.storage_buffers_descriptors[binding];
                   const uint64_t base = stage_cbuf_word(s, st, d.cbuf_index, d.cbuf_offset) |
                                         (uint64_t)stage_cbuf_word(s, st, d.cbuf_index, d.cbuf_offset + 4) << 32;
                   uint32_t v = 0;
                   static const bool live = getenv("RX_VK_HANDLES_LIVE") != nullptr;
                   if (base) {
                       if (live) host->gpu_read(base + offset, &v, 4);
                       else ub_read(base + offset, &v, 4);
                   }
                   return v;
               })
        .value_or(0U);
}

namespace {

/// Whether the textures a variant was translated for still have its types (each texture descriptor's handle word)
/// The handle a texture descriptor reads (its primary word, ORed with the secondary one as Eden's TexturePair does;
/// a handle the shader reads from a storage buffer, its handle program's)
uint32_t descriptor_handle(const NvnState& s, const Stage& st, const Shader::TextureDescriptor& d) {
    if (d.handle_program != ~0U) return stage_handle(s, st, d.handle_program);
    const int stage = st.nvn_stage;
    uint32_t h = driver_bank_word(s, (int)d.cbuf_index, stage, d.cbuf_offset);
    if (d.has_secondary)
        h = h << d.shift_left | driver_bank_word(s, (int)d.secondary_cbuf_index, stage, d.secondary_cbuf_offset)
                                    << d.secondary_shift_left;
    return h;
}
/// (afterglow) a storage image descriptor's handle word (its handle program's, read from a storage buffer)
uint32_t descriptor_handle(const NvnState& s, const Stage& st, const Shader::ImageDescriptor& d) {
    if (d.handle_program != ~0U) return stage_handle(s, st, d.handle_program);
    return driver_bank_word(s, (int)d.cbuf_index, st.nvn_stage, d.cbuf_offset);
}
uint8_t texture_answer(uint32_t handle) {
    if (!handle) return 0xFF;
    // (by the texture slot, until a slot is registered anew: variant checks ask on every draw)
    static thread_local std::unordered_map<uint32_t, std::pair<uint32_t, uint8_t>> known;   // slot -> (version, answer)
    const uint32_t id = handle & 0xFFFFF;
    const uint32_t version = texture_slot_version((int)id);
    if (auto it = known.find(id); it != known.end() && it->second.first == version) return it->second.second;
    const uint8_t a = (uint8_t)((uint8_t)handle_texture_type(handle) | (handle_is_integer(handle) ? 0x80 : 0));
    known[id] = {version, a};
    return a;
}
/// What the bound textures answer now, for a program whose translation asked about them
// (afterglow) storage images too: whether the bound image's format is integer is baked into the translation (Eden's
// is_integer, the SPIR-V image's sampled type). OoT writes R11G11B10 and RGBA8 targets through R32UI views of them,
// packing the bits itself; a variant translated while that slot held a float texture wrote the packed words as
// floats, which the R32UI view converted: the scene went NaN and yellow before the TAAU
uint32_t answer_handle(const NvnState& s, const Program& p, const Program::Answer& a) {
    const Stage& st = p.stages[a.stage];
    return a.image ? descriptor_handle(s, st, st.info.image_descriptors[a.desc])
                   : descriptor_handle(s, st, st.info.texture_descriptors[a.desc]);
}
uint8_t answer_of(uint32_t handle, bool image) {
    return image ? (uint8_t)(handle ? texture_answer(handle) & 0x80 : 0xFF) : texture_answer(handle);
}
// Only ignore an answer bit when the translated module already has the corresponding type.
// Keep the entries themselves: handle/version tracking and binding-stage masks still use them.
uint8_t canonical_answer(const Program& p, const Program::Answer& a, uint8_t type) {
    // Opt-in: computed handles don't ask what is bound (texture_pass.cpp), avoiding duplicate variants.
    static const bool canon_computed = [] { const char* e = getenv("RX_VK_COMPUTED_HANDLE_CANONICAL"); return e && atoi(e) != 0; }();
    if (canon_computed) {
        const auto own = [](const auto& d, uint8_t plain) { return (uint8_t)(plain | (d.is_integer ? 0x80 : 0)); };
        if (const auto& i = p.stages[a.stage].info; a.image ? i.image_descriptors[a.desc].handle_program != ~0U : i.texture_descriptors[a.desc].handle_program != ~0U)
            return a.image ? own(i.image_descriptors[a.desc], 0) : own(i.texture_descriptors[a.desc], (uint8_t)i.texture_descriptors[a.desc].type);
    }
    static const bool strict = [] {
        const char* capture = getenv("RX_VK_CAPTURE");
        return getenv("RX_VK_HANDLES_LIVE") || getenv("RX_VK_REGISTER_AT_ONCE") ||
               (capture && atoi(capture) == 0);
    }();
    if (strict) return type;
    const auto& info = p.stages[a.stage].info;
    if (a.image) {
        const auto& d = info.image_descriptors[a.desc];
        if (d.is_integer) {
            switch (d.format) {
            case Shader::ImageFormat::R8_UINT:
            case Shader::ImageFormat::R16_UINT:
            case Shader::ImageFormat::R32_UINT:
            case Shader::ImageFormat::R32G32_UINT:
            case Shader::ImageFormat::R32G32B32A32_UINT:
                return 0x80;
            default:
                break;
            }
        }
    } else {
        const auto& d = info.texture_descriptors[a.desc];
        if (d.is_depth && !d.is_integer) return type & 0x7f;
    }
    return type;
}

uint64_t answers_hash(const Program& p) {
    uint64_t h = 0;
    for (const Program::Answer& a : p.answers)
        h = (h ^ ((uint64_t)a.stage << 32 | (uint64_t)a.desc << 16 | (uint64_t)a.type << 1 | (uint64_t)a.image)) * 1099511628211ull;
    return h;
}
// (an unbound slot answers what the instruction itself says: nothing to tell the variants apart by, and a program prepared before
// the game, with nothing bound at all, comes out as the plain variant of each of its slots)
void record_answers(Program& p, const NvnState& s) {
    p.answers.clear();
    if (answers_in) {   // (the pipeline state list's variant: the answers it was made with)
        p.answers = *answers_in;
        p.variant = answers_hash(p);
        return;
    }
    for (size_t k = 0; k < p.stages.size(); k++) {
        const auto& list = p.stages[k].info.texture_descriptors;
        for (size_t i = 0; i < list.size(); i++)
            if (list[i].count == 1) {
                const uint32_t h = descriptor_handle(s, p.stages[k], list[i]);
                p.answers.push_back({(uint16_t)k, (uint16_t)i,
                                     h ? texture_answer(h) : (uint8_t)((uint8_t)list[i].type | (list[i].is_integer ? 0x80 : 0))});
            }
        const auto& images = p.stages[k].info.image_descriptors;
        for (size_t i = 0; i < images.size(); i++)
            if (images[i].count == 1) {
                const uint32_t h = descriptor_handle(s, p.stages[k], images[i]);
                p.answers.push_back({(uint16_t)k, (uint16_t)i, h ? answer_of(h, true) : (uint8_t)(images[i].is_integer ? 0x80 : 0), true});
            }
    }
    for (Program::Answer& a : p.answers) a.type = canonical_answer(p, a, a.type);
    p.variant = answers_hash(p);
}
/// Whether the textures bound now answer what the variant's translation was told (a variant whose translation
/// asked nothing stands for any, and an unbound slot takes any)
bool still_valid(const NvnState& s, const Program& p) {
    for (const Program::Answer& a : p.answers) {
        const uint32_t h = answer_handle(s, p, a);
        if (h && canonical_answer(p, a, answer_of(h, a.image)) != canonical_answer(p, a, a.type)) return false;
    }
    return true;
}

std::mutex shader_mu;
std::unordered_map<uint64_t, std::vector<std::unique_ptr<Program>>> programs;   // by the stages' code keys
std::unordered_map<uint64_t, std::vector<Code>> codes;                          // by program serial
const Shader::Profile& profile() {
    static const Shader::Profile p = make_profile();
    return p;
}

const std::vector<Code>& codes_of(const NvnState& s) {
    auto& v = codes[s.prog.serial];
    if (v.empty())
        for (uint32_t i = 0; i < s.prog.nstage && i < 6; i++) {
            Code c = read_code(s.prog.sd[i]);
            if (c.ok) v.push_back(std::move(c));
        }
    return v;
}

std::atomic<int64_t> st_translated, st_failed, st_translate_ns;

} // namespace

Shader::AttributeType attribute_type_of(uint32_t vattr) {
    // (NVN vertex formats: the integer ones read as integers, everything else as float)
    const nvn_va_st a = *reinterpret_cast<const nvn_va_st*>(&vattr);
    switch (a.fmt) {
    case NVN_FORMAT_R8UI: case NVN_FORMAT_RG8UI: case NVN_FORMAT_RGB8UI: case NVN_FORMAT_RGBA8UI:
    case NVN_FORMAT_R16UI: case NVN_FORMAT_RG16UI: case NVN_FORMAT_RGB16UI: case NVN_FORMAT_RGBA16UI:
    case NVN_FORMAT_R32UI: case NVN_FORMAT_RG32UI: case NVN_FORMAT_RGB32UI: case NVN_FORMAT_RGBA32UI:
    case NVN_FORMAT_RGB10A2UI:
        return Shader::AttributeType::UnsignedInt;
    case NVN_FORMAT_R8I: case NVN_FORMAT_RG8I: case NVN_FORMAT_RGB8I: case NVN_FORMAT_RGBA8I: case NVN_FORMAT_R16I:
    case NVN_FORMAT_RG16I: case NVN_FORMAT_RGB16I: case NVN_FORMAT_RGBA16I: case NVN_FORMAT_R32I: case NVN_FORMAT_RG32I:
    case NVN_FORMAT_RGB32I: case NVN_FORMAT_RGBA32I: case NVN_FORMAT_RGB10A2I:
        return Shader::AttributeType::SignedInt;
    case NVN_FORMAT_RGB10A2_UI2F: return Shader::AttributeType::UnsignedScaled;
    case NVN_FORMAT_RGB10A2_I2F: return Shader::AttributeType::SignedScaled;
    default:
        if (a.fmt >= NVN_FORMAT_R8_UI2F && a.fmt <= NVN_FORMAT_RGBA32_I2F)
            return (a.fmt - NVN_FORMAT_R8_UI2F) & 1 ? Shader::AttributeType::SignedScaled : Shader::AttributeType::UnsignedScaled;
        return Shader::AttributeType::Float;
    }
}

namespace {
const Shader::ProgramHeader& header_of(const Code& c) {
    return *reinterpret_cast<const Shader::ProgramHeader*>(c.sph);
}
/// The colour output types a fragment program can tell apart: those of the targets it writes. They were all in the program's key,
/// and the same program drawn with another integer target it never writes was another program
void written_types(const Code* fs, const uint8_t color_types[8], uint8_t out[8]) {
    for (int i = 0; i < 8; i++) out[i] = fs && header_of(*fs).ps.HasOutputComponents(i) ? color_types[i] : 0;
}
/// A graphics program's key: its stage codes, and vertex input and colour output types
uint64_t graphics_key(const Code& vs, const Code* fs, const Code* tcs, const Code* tes, const uint32_t vattr[16], const uint8_t color_types[8]) {
    uint64_t key = vs.key ^ (fs ? fs->key * 31 : 0);
    if (tcs) key = key * 1099511628211ull ^ (tcs->key * 131);
    if (tes) key = key * 1099511628211ull ^ (tes->key * 521);
    for (int i = 0; i < 16; i++) {
        const auto used = header_of(vs).vtg.InputGeneric((size_t)i);
        const bool read = used[0] || used[1] || used[2] || used[3];
        key = key * 1099511628211ull ^ (uint64_t)(read ? attribute_type_of(vattr[i]) : Shader::AttributeType::Float) << i;
    }
    uint8_t written[8];
    written_types(fs, color_types, written);
    return hash_bytes(written, 8, key);
}
inline uint64_t graphics_key(const Code& vs, const Code* fs, const uint32_t vattr[16], const uint8_t color_types[8]) {
    return graphics_key(vs, fs, nullptr, nullptr, vattr, color_types);
}
uint64_t mesh_key(const Code* task, const Code& mesh, const Code* fs, const Code* prim, const uint8_t color_types[8]) {
    uint64_t key = hash_bytes("mesh", 4, mesh.key);
    if (task) key = key * 1099511628211ull ^ task->key;
    if (fs) key = key * 1099511628211ull ^ fs->key;
    if (prim) key = hash_bytes(prim->sph, sizeof prim->sph, key);
    uint8_t written[8];
    written_types(fs, color_types, written);
    return hash_bytes(written, 8, key);
}
} // namespace

void log_program_stages(const NvnState& s, const char* why) {
    char line[1024];
    int n = snprintf(line, sizeof line, "vk: %s: program %llx, %u stages:", why, (unsigned long long)s.prog.serial,
                     s.prog.nstage);
    for (uint32_t i = 0; i < s.prog.nstage && i < 6 && n < (int)sizeof line - 32; i++) {
        uint8_t ctl[0x60]{};
        host->gpu_read(s.prog.sd[i].control, ctl, sizeof ctl);
        uint16_t st = 0;
        uint32_t magic = 0;
        std::memcpy(&magic, ctl, 4);
        std::memcpy(&st, ctl + 0x56, 2);
        const Code c = read_code(s.prog.sd[i]);
        uint32_t sph0 = 0;
        if (c.ok && !c.code.empty()) std::memcpy(&sph0, c.code.data(), 4);
        n += snprintf(line + n, sizeof line - n, " [%u: stage %u%s, code %#llx, sph type %u bits24-25 %u, isbe %d payload %u]",
                      i, st, magic == kControlMagic ? "" : " ?", (unsigned long long)s.prog.sd[i].data,
                      (sph0 >> 10) & 0xf, (sph0 >> 24) & 3, (int)c.isbe, c.payload_bytes);
    }
    logf("%s", line);
}

namespace {

/// RX_VK_IR=<program key>[,...] (hex, a prefix is enough): the stages' Eden IR written to ir_<key>_<stage>.txt in the
/// working folder when the program is translated (diagnostics)
void dump_ir(const Program& p, const char* stage, const Shader::IR::Program& prog, uint64_t code_key = 0) {
    static const char* want = getenv("RX_VK_IR");
    if (!want) return;
    char key[24], alt[24];
    snprintf(key, sizeof key, "%016llx", (unsigned long long)p.key);
    snprintf(alt, sizeof alt, "%016llx", (unsigned long long)code_key);   // (afterglow: or the stage code's own key)
    bool match = false;
    for (const char* q = want; *q;) {
        const char* e = q;
        while (*e && *e != ',') e++;
        if (e > q && (!strncmp("all", q, (size_t)(e - q)) || !strncmp(key, q, (size_t)(e - q)) || (code_key && !strncmp(alt, q, (size_t)(e - q))))) match = true;
        q = *e ? e + 1 : e;
    }
    if (!match) return;
    char path[96];
    snprintf(path, sizeof path, "ir_%s_%s.txt", key, stage);
    if (FILE* f = fopen(path, "w")) {
        const std::string text = Shader::IR::DumpProgram(prog);
        fwrite(text.data(), 1, text.size(), f);
        fclose(f);
        logf("vk: IR of program %s, %s stage, written to %s", key, stage, path);
    }
}

// ---- (afterglow) The program cache, afterglow_programs.bin beside the executable: what translation made, by the key of the
// stages' code and inputs. A program met for the first time stopped the frame for its translation, 9 s of it each run,
// the long stutters when walking somewhere (replay workers in jobs_wait for up to 150 ms). The pipelines themselves were
// already kept (afterglow_vk_pipelines.bin). Written as made; good for this translator (AFTERGLOW_SHADER_STAMP) and these switches only
// (a file made by another starts again). RX_VK_NO_PROGRAM_CACHE=1: off ----
struct DiskRecord { int64_t at; size_t size; uint32_t kind; };
std::mutex disk_mu;
// (read as wanted: with every program of the game in it the file is gigabytes, and it was read into memory whole)
FILE* disk_in = nullptr;
std::string disk_path;   // (afterglow_programs.bin: the precompile opens it once a thread)
std::unordered_map<uint64_t, std::vector<DiskRecord>> disk_records;
FILE* disk_out = nullptr;
// (the records' heads, in the file's order, in afterglow_programs.idx beside it: see disk_init)
FILE* disk_idx = nullptr;
bool disk_listing = false;
bool disk_on = false;
std::atomic<bool> disk_failed{false};   // (a record was cut short: nothing goes after it, and the next start cuts it off)
std::atomic<int64_t> st_cache_hits{0};
constexpr uint32_t kDiskMagic = 0x31505348;
constexpr uint32_t kIdxMagic = 0x58495048;   // ("HPIX", then a version and the cache's stamp; 20 bytes a record: key, size, kind)
constexpr uint32_t kIdxVersion = 1;
constexpr size_t kIdxEntry = 20;

void idx_put(std::vector<uint8_t>& o, uint64_t key, uint64_t size, uint32_t kind) {
    uint8_t e[kIdxEntry];
    std::memcpy(e, &key, 8), std::memcpy(e + 8, &size, 8), std::memcpy(e + 16, &kind, 4);
    o.insert(o.end(), e, e + kIdxEntry);
}
/// (disk_mu held, or at the start) the index made again whole, for these records in the file's order, and left open to add to
void idx_write(const std::string& path, uint64_t stamp, const std::vector<std::pair<uint64_t, DiskRecord>>& order) {
    if (disk_idx) fclose(disk_idx), disk_idx = nullptr;
    std::vector<uint8_t> o;
    o.reserve(16 + order.size() * kIdxEntry);
    const uint32_t h[2] = {kIdxMagic, kIdxVersion};
    o.insert(o.end(), (const uint8_t*)h, (const uint8_t*)h + 8);
    o.insert(o.end(), (const uint8_t*)&stamp, (const uint8_t*)&stamp + 8);
    for (const auto& [key, d] : order) idx_put(o, key, d.size, d.kind);
    FILE* f = fopen(path.c_str(), "wb");
    if (!f) return;
    const bool ok = fwrite(o.data(), 1, o.size(), f) == o.size() && fflush(f) == 0;
    fclose(f);
    if (ok) disk_idx = fopen(path.c_str(), "ab");
    else remove(path.c_str());   // (a short one would only be read as far as it goes, but the next start makes it again anyway)
}

// every env knob that changes emitted SPIR-V; scripts/check_translation_env.py fails when one is missing
static const char* const translation_env[] = {
    "RX_VK_AFTERGLOW", "RX_VK_MMA", "RX_VK_NATIVE", "RX_VK_NAN", "RX_VK_TASK_CAP", "RX_VK_NETWORK", "RX_VK_GP",
    "RX_VK_FOLLOW", "RX_VK_NO_FOLLOW", "RX_VK_NO_F16", "RX_VK_SHARED", "RX_VK_MESH",
    // (exactly the translator's 7 EDEN_ knobs, whole names with "=": a bare "EDEN_" also took the online plugin's
    // EDEN_NX2_DUSK_* settings, new at each sign-in. scripts/check_translation_env.py keeps this set exact)
    "EDEN_NX2_GM_LEGACY=", "EDEN_NX2_GM_SPLIT=", "EDEN_NX2_GM_NATIVE=", "EDEN_NX2_GM_COMPETING=",
    "EDEN_NX2_UNDEF_ZERO=", "EDEN_NX2_LOCAL_ZERO=", "EDEN_F32_ADD_TRACK=",
    "RX_VK_PTR_SPLIT_FALLBACK", "RX_VK_NO_CBUF_LOAD_RULE", "RX_VK_MISS_LOG", "RX_VK_BLOCK_PROBE", "RX_VK_ALL_GLOBAL_PROGS",
    "RX_VK_NO_DRAW_PARAMS", "RX_VK_TESS_DOMAIN", "RX_VK_GLOBAL_PAGE_FIRST", "RX_VK_GLOBAL_LOOKUP_DEDUP", "RX_VK_STENCIL_VIEW",
    "RX_VK_DIRECT_BIND", "RX_VK_GLOBAL_GROUP", "RX_VK_GLOBAL_INLINE",
    "RX_VK_DEPTH_LESS", "RX_VK_COMPUTE_LOCAL_MEM", "RX_VK_COMPUTED_HANDLE_CANONICAL",
};
uint64_t disk_stamp() {
    uint64_t h = 0xCBF29CE484222325ull;
    const auto add = [&h](const void* d, size_t n) {
        for (size_t i = 0; i < n; i++) h = (h ^ ((const uint8_t*)d)[i]) * 1099511628211ull;
    };
    // (build_vk.py hashes the translator's sources into AFTERGLOW_SHADER_STAMP, so only a translator change drops the cache)
    const uint64_t translator = AFTERGLOW_SHADER_STAMP;
    add(&translator, sizeof translator);
    const uint32_t depth = host->depth_minus_w() != 0;   // (d3zessete's PR 54: programs made in either depth mode are kept apart)
    add(&depth, sizeof depth);
    // (the page table's windows: a shader's lookup is emitted from them, and the default grew once without a knob to show it)
    const agvk_gp::Layout& gp = agvk_gp::layout();
    add(&gp.w[0].bytes, sizeof gp.w[0].bytes);
    add(&gp.entries, sizeof gp.entries);
    // (and a GPU's mesh shaders: a file of native task and mesh programs is no use to the compute fallback, nor its to one)
    const uint32_t mesh = (dev.mesh_shader ? 1u : 0u) | (dev.mesh_fallback ? 2u : 0u);
    add(&mesh, sizeof mesh);
    // (the records keep Shader::Info as it lies in memory: a cache written by another C++ library (the MSVC build's, then the
    // llvm-mingw one's libc++) has other layouts, and reading it crashed at start. The library and the sizes, so it starts again)
    const uint32_t abi[] = {(uint32_t)sizeof(Shader::Info), (uint32_t)sizeof(Program), (uint32_t)sizeof(std::vector<uint32_t>),
                            (uint32_t)sizeof(Shader::TextureDescriptor),
#if defined(_LIBCPP_VERSION)
                            1u, (uint32_t)_LIBCPP_VERSION
#elif defined(_MSVC_STL_VERSION)
                            2u, (uint32_t)_MSVC_STL_VERSION
#else
                            3u, 0u
#endif
    };
    add(abi, sizeof abi);
    // backend modes set from outside the translator (coopmat_init): RX_VK_NO_NAN_GUARD/NO_INVARIANT and the card change them
    const uint32_t modes[] = {(uint32_t)Shader::Backend::SPIRV::mma_software, (uint32_t)Shader::Backend::SPIRV::frag_nan_guard,
                              (uint32_t)Shader::Backend::SPIRV::position_invariant};
    add(modes, sizeof modes);
    // (only where it is not every stage, so caches made elsewhere keep their stamp)
    if (const uint32_t stages = subgroup_stages(); stages != VK_SHADER_STAGE_ALL) add(&stages, sizeof stages);
    for (char** e = _environ; e && *e; e++)
        for (const char* pre : translation_env)
            if (!strncmp(*e, pre, strlen(pre))) add(*e, strlen(*e));
    return h;
}

void disk_init() {
    static std::once_flag once;
    std::call_once(once, [] {
        if (getenv("RX_VK_NO_PROGRAM_CACHE")) return;
        char exe[MAX_PATH];
        const DWORD n = game_module_path(exe, MAX_PATH);
        std::string path(exe, n);
        path = path.substr(0, path.find_last_of("\\/") + 1) + "afterglow_programs.bin";
        // (one Afterglow at a time on a cache: a second one, started while the first wrote, took the record being written for one
        // cut short and cut the file there, under the first, whose list of records then named bytes written over since. Held
        // until the process ends)
        {
            uint64_t h = 0xCBF29CE484222325ull;
            for (const char ch : path) h = (h ^ (uint8_t)tolower((unsigned char)ch)) * 1099511628211ull;
            char name[64];
            snprintf(name, sizeof name, "Local\\AfterglowProgramCache_%016llx", (unsigned long long)h);
#ifdef _WIN32
            const HANDLE held = CreateMutexA(nullptr, FALSE, name);
            const bool taken = !held || GetLastError() == ERROR_ALREADY_EXISTS;
#else   // (linux: a lock on a file beside the cache, let go when the process ends)
            const int fd = open((path + ".lock").c_str(), O_CREAT | O_RDWR | O_CLOEXEC, 0644);
            const bool taken = fd >= 0 && flock(fd, LOCK_EX | LOCK_NB) != 0;
#endif
            if (taken) {
                logf("vk: program cache %s: another Afterglow is using it: this one runs without it", path.c_str());
                return;
            }
        }
        const uint64_t stamp = disk_stamp();
        // (afterglow_programs.idx: the records' heads, 20 bytes each, in the file's order. The records follow one another in the
        // file, so finding them was a read of each one's head, 22000 of them over the 4 GB: seconds at every start, each a read
        // somewhere else on the disk (and on a compressed file system a block of 128 KB unpacked for those 20 bytes). The index
        // is taken when its stamp is the cache's, its sizes fit in the file and the last record's head in the file is the one
        // it names; the records past it (written by a build without the index, or after a run that ended between the two
        // writes) are read as before. Anything else: all of them read as before, and the index written again)
        const std::string idx_path = path.substr(0, path.size() - 4) + ".idx";
        std::vector<std::pair<uint64_t, DiskRecord>> order;   // (every record, in the file's order: for the index)
        bool idx_whole = false;   // (the index named every record, and nothing more)
        int64_t good = 0, whole = 0;
        if (FILE* f = fopen(path.c_str(), "rb")) {
            _fseeki64(f, 0, SEEK_END);
            whole = _ftelli64(f);
            _fseeki64(f, 0, SEEK_SET);
            uint32_t head[2]{};
            uint64_t kept = 0;
            const bool head_read = whole >= 16 && fread(head, 4, 2, f) == 2 && fread(&kept, 8, 1, f) == 1;
            // (log a cache from another translator instead of dropping it silently)
            if (head_read && head[0] == kDiskMagic && kept != stamp)
                logf("vk: program cache %s: made by another translator (stamp %016llx, this one %016llx): %lld KB start again",
                     path.c_str(), (unsigned long long)kept, (unsigned long long)stamp, (long long)(whole >> 10));
            if (head_read && head[0] == kDiskMagic && kept == stamp) {
                good = 16;
                size_t idx_n = 0;
                bool idx_short = false;   // (it named records the file does not have whole)
                if (FILE* x = fopen(idx_path.c_str(), "rb")) {
                    std::vector<uint8_t> idx;
                    _fseeki64(x, 0, SEEK_END);
                    const int64_t n = _ftelli64(x);
                    _fseeki64(x, 0, SEEK_SET);
                    if (n >= 16) {
                        idx.resize((size_t)n);
                        if (fread(idx.data(), 1, idx.size(), x) != idx.size()) idx.clear();
                    }
                    fclose(x);
                    uint32_t ih[2]{};
                    uint64_t is = 0;
                    if (idx.size() >= 16) std::memcpy(ih, idx.data(), 8), std::memcpy(&is, idx.data() + 8, 8);
                    if (ih[0] == kIdxMagic && ih[1] == kIdxVersion && is == stamp) {
                        const size_t entries = (idx.size() - 16) / kIdxEntry;
                        int64_t at = 16;
                        for (size_t i = 0; i < entries; i++) {
                            const uint8_t* e = idx.data() + 16 + i * kIdxEntry;
                            uint64_t key, size;
                            uint32_t kind;
                            std::memcpy(&key, e, 8), std::memcpy(&size, e + 8, 8), std::memcpy(&kind, e + 16, 4);
                            if (size > (uint64_t)whole || at + 16 + (int64_t)size > whole) {
                                idx_short = true;
                                break;
                            }
                            order.push_back({key, {at + 16, (size_t)size, kind}});
                            at += 16 + (int64_t)size;
                        }
                        // (the last one's head as the file has it: an index of another file, or of this one before it was cut
                        // or made again, is not taken)
                        bool same = !order.empty();
                        if (same) {
                            const auto& [key, d] = order.back();
                            uint64_t rec[2]{};
                            uint32_t kind = 0;
                            _fseeki64(f, d.at - 16, SEEK_SET);
                            same = fread(rec, 8, 2, f) == 2 && fread(&kind, 4, 1, f) == 1 && rec[0] == key && rec[1] == d.size &&
                                   kind == d.kind;
                        }
                        if (same) {
                            idx_n = order.size();
                            good = at;
                            idx_whole = !idx_short && idx.size() == 16 + entries * kIdxEntry;
                        } else {
                            order.clear();
                        }
                    }
                }
                size_t scanned = 0;
                while (good + 20 <= whole) {
                    uint64_t rec[2];
                    uint32_t kind = 0;
                    _fseeki64(f, good, SEEK_SET);
                    if (fread(rec, 8, 2, f) != 2 || fread(&kind, 4, 1, f) != 1) break;
                    if (good + 16 + (int64_t)rec[1] > whole) break;   // (the run stopped while writing it)
                    order.push_back({rec[0], {good + 16, (size_t)rec[1], kind}});
                    good += 16 + (int64_t)rec[1];
                    scanned++;
                }
                if (scanned) idx_whole = false;
                for (const auto& [key, d] : order) disk_records[key].push_back(d);
                if (idx_n && !idx_whole)
                    logf("vk: program cache index: %zu records from it, %zu more read from the cache", idx_n, scanned);
            }
            fclose(f);
        }
        if (good) {
            if (good != whole) {   // (a record cut short: without it)
                if (FILE* f = fopen(path.c_str(), "r+b")) _chsize_s(_fileno(f), good), fclose(f);
            }
            disk_out = fopen(path.c_str(), "ab");
        } else {
            disk_out = fopen(path.c_str(), "wb");
            if (disk_out) {
                const uint32_t h[2] = {kDiskMagic, 0};
                fwrite(h, 4, 2, disk_out);
                fwrite(&stamp, 8, 1, disk_out);
                fflush(disk_out);
            }
            order.clear();
        }
        if (disk_out) {
            if (idx_whole) disk_idx = fopen(idx_path.c_str(), "ab");
            else idx_write(idx_path, stamp, order);
        }
        disk_in = disk_out ? fopen(path.c_str(), "rb") : nullptr;
        disk_path = path;
        disk_on = disk_out != nullptr && disk_in != nullptr;
        logf("vk: program cache %s: %zu program keys kept, %lld KB", path.c_str(), disk_records.size(), (long long)(good >> 10));
    });
}

void put_bytes(std::vector<uint8_t>& o, const void* d, size_t n) {
    o.insert(o.end(), (const uint8_t*)d, (const uint8_t*)d + n);
}
template <class T> void put(std::vector<uint8_t>& o, const T& v) { put_bytes(o, &v, sizeof v); }
template <class V> void put_list(std::vector<uint8_t>& o, const V& v) {
    put(o, (uint64_t)v.size());
    for (const auto& e : v) put(o, e);
}
// (a record is read within its own bytes: one made wrong, a count that ran past them, read on into the heap until it met an
// unmapped page, a crash in program_cache_load. Past the end, bad is set, the gets give zeros, and the record is left out)
struct Reader {
    const uint8_t* p;
    const uint8_t* end;
    bool bad = false;
    bool has(uint64_t n) {
        if (!bad && n > (uint64_t)(end - p)) bad = true;
        return !bad;
    }
    template <class T> T get() {
        alignas(T) uint8_t b[sizeof(T)]{};
        if (has(sizeof(T))) {
            std::memcpy(b, p, sizeof(T));
            p += sizeof(T);
        }
        return *(T*)b;
    }
    /// a count of elements of size elem, no more than the bytes left could hold (0 when bad)
    uint64_t count(size_t elem) {
        const uint64_t n = get<uint64_t>();
        if (!bad && n > (uint64_t)(end - p) / (elem ? elem : 1)) bad = true;
        return bad ? 0 : n;
    }
    template <class V> void list(V& v) {
        const uint64_t n = count(sizeof(typename V::value_type));
        v.clear();
        v.reserve((size_t)n);
        for (uint64_t i = 0; i < n && !bad; i++) v.push_back(get<typename V::value_type>());
    }
};

/// Shader::Info is plain data but for these members (the boost containers are heap vectors here, static_vector too);
/// they go on their own, the rest as it lies
void put_info(std::vector<uint8_t>& o, const Shader::Info& i) {
    put_bytes(o, &i, sizeof i);
    put_list(o, i.constant_buffer_descriptors);
    put_list(o, i.storage_buffers_descriptors);
    put_list(o, i.texture_buffer_descriptors);
    put_list(o, i.image_buffer_descriptors);
    put_list(o, i.texture_descriptors);
    put_list(o, i.image_descriptors);
    put(o, (uint64_t)i.legacy_stores_mapping.size());
    for (const auto& kv : i.legacy_stores_mapping) put(o, kv.first), put(o, kv.second);
    put(o, (uint64_t)i.handle_programs.size());
    for (const auto& h : i.handle_programs) put_list(o, h);
}
void get_info(Reader& r, Shader::Info& i) {
    if (!r.has(sizeof i)) return;   // (left as constructed: the record is bad, and left out)
    alignas(Shader::Info) static thread_local uint8_t fresh[sizeof(Shader::Info)];
    std::memcpy(fresh, (const void*)&i, sizeof i);   // (those members as constructed, here)
    std::memcpy((void*)&i, r.p, sizeof i);
    r.p += sizeof i;
#define KEEP(m) std::memcpy((void*)&i.m, fresh + ((const uint8_t*)&i.m - (const uint8_t*)&i), sizeof i.m)
    KEEP(constant_buffer_descriptors);
    KEEP(storage_buffers_descriptors);
    KEEP(texture_buffer_descriptors);
    KEEP(image_buffer_descriptors);
    KEEP(texture_descriptors);
    KEEP(image_descriptors);
    KEEP(legacy_stores_mapping);
    KEEP(handle_programs);
#undef KEEP
    r.list(i.constant_buffer_descriptors);
    r.list(i.storage_buffers_descriptors);
    r.list(i.texture_buffer_descriptors);
    r.list(i.image_buffer_descriptors);
    r.list(i.texture_descriptors);
    r.list(i.image_descriptors);
    for (uint64_t n = r.count(2 * sizeof(Shader::IR::Attribute)); n && !r.bad; n--) {
        const auto k = r.get<Shader::IR::Attribute>();
        i.legacy_stores_mapping[k] = r.get<Shader::IR::Attribute>();
    }
    i.handle_programs.resize((size_t)r.count(sizeof(uint64_t)));   // (each at least its own count)
    for (auto& h : i.handle_programs) r.list(h);
}

void program_cache_save(const Program& p, const std::vector<std::vector<uint32_t>>& spirv) {
    disk_init();
    if (!disk_on || spirv.size() != p.stages.size()) return;
    std::vector<uint8_t> o;
    o.reserve(256 << 10);
    put(o, (uint32_t)((p.compute ? 1 : 0) | (p.mesh ? 2 : 0) | (p.fallback ? 4 : 0) |
                      (p.fallback_task ? 8 : 0)));
    put_list(o, p.answers);
    put_list(o, p.questions);
    put(o, p.workgroup);
    put(o, p.shared_memory);
    put(o, (uint32_t)p.fallback_topology);
    put(o, p.fallback_vertices_per_workgroup);
    put(o, p.fallback_record_words);
    put(o, p.fallback_payload_words);
    put(o, p.fallback_task_threads);
    put(o, (uint64_t)p.stages.size());
    for (size_t k = 0; k < p.stages.size(); k++) {
        const Stage& st = p.stages[k];
        put(o, st.nvn_stage);
        put(o, st.vk_stage);
        put_list(o, spirv[k]);
        put_list(o, st.c1);
        put_info(o, st.info);
    }
    const uint64_t head[2] = {p.key, o.size()};
    std::lock_guard lk(disk_mu);
    if (disk_failed) return;
    _fseeki64(disk_out, 0, SEEK_END);
    const int64_t at = _ftelli64(disk_out);
    if (fwrite(head, 8, 2, disk_out) != 2 || fwrite(o.data(), 1, o.size(), disk_out) != o.size() || fflush(disk_out)) {
        disk_failed = true;
        return logf("vk: program cache: a write failed (is the disk full?): no more programs are kept");
    }
    if (disk_idx) {   // (after the record: an index ahead of the file would name a record it does not have)
        std::vector<uint8_t> e;
        idx_put(e, p.key, o.size(), *(const uint32_t*)o.data());
        fwrite(e.data(), 1, e.size(), disk_idx);
        fflush(disk_idx);
    }
    // (the precompile's: nothing holds them but the file, and the game starts on them at once)
    if (disk_listing) disk_records[p.key].push_back({at + 16, o.size(), (uint32_t)((p.compute ? 1 : 0) | (p.mesh ? 2 : 0) | (p.fallback ? 4 : 0))});
}

/// The kept variants of key read from the file (in: a handle on it, used under mu when given) and made ready, to variants
void program_cache_read(FILE* in, std::mutex* mu, uint64_t key, const std::vector<DiskRecord>& recs,
                        std::vector<std::unique_ptr<Program>>& variants) {
    for (const DiskRecord& d : recs) {
        std::vector<uint8_t> data(16 + d.size);   // (with its head, the key and size: the index's word is checked against the file's)
        {
            std::unique_lock<std::mutex> lk;
            if (mu) lk = std::unique_lock<std::mutex>(*mu);
            _fseeki64(in, d.at - 16, SEEK_SET);
            if (fread(data.data(), 1, data.size(), in) != data.size()) continue;
        }
        uint64_t head[2];
        std::memcpy(head, data.data(), 16);
        if (head[0] != key || head[1] != d.size) {
            static std::atomic<int> logged{0};
            if (logged++ < 20)
                logf("vk: program cache: no record of program %016llx at %lld as the index said: translated again", (unsigned long long)key,
                     (long long)d.at);
            continue;
        }
        Reader r{data.data() + 16, data.data() + data.size()};
        auto p = std::make_unique<Program>();
        p->key = key;
        const uint32_t kind = r.get<uint32_t>();
        p->compute = (kind & 1) != 0, p->mesh = (kind & 2) != 0, p->fallback = (kind & 4) != 0,
        p->fallback_task = (kind & 8) != 0;
        r.list(p->answers);
        r.list(p->questions);
        p->variant = answers_hash(*p);
        p->workgroup = r.get<std::array<uint32_t, 3>>();
        p->shared_memory = r.get<uint32_t>();
        p->fallback_topology = (VkPrimitiveTopology)r.get<uint32_t>();
        p->fallback_vertices_per_workgroup = r.get<uint32_t>();
        p->fallback_record_words = r.get<uint32_t>();
        p->fallback_payload_words = r.get<uint32_t>();
        p->fallback_task_threads = r.get<uint32_t>();
        const uint64_t n = r.count(1);
        bool ok = !r.bad && n <= 8;   // (a program has at most a few stages)
        for (uint64_t k = 0; ok && k < n; k++) {
            p->stages.emplace_back();
            Stage& st = p->stages.back();
            st.nvn_stage = r.get<int>();
            st.vk_stage = r.get<VkShaderStageFlagBits>();
            std::vector<uint32_t> spirv;
            r.list(spirv);
            r.list(st.c1);
            get_info(r, st.info);
            if (r.bad || spirv.empty()) {
                ok = false;
                break;
            }
            make_module(st, spirv);
            ok = ok && st.module;
        }
        if (!ok) {
            static std::atomic<int> logged{0};
            if (r.bad && logged++ < 20)
                logf("vk: program cache: the record of program %016llx at %lld (%zu bytes) is not whole: left out, translated again",
                     (unsigned long long)key, (long long)d.at, d.size);
            continue;
        }
        p->ready.store(true, std::memory_order_release);
        variants.push_back(std::move(p));
        st_cache_hits++;
    }
}

/// (shader_mu held) the kept variants of key go to its list, ready, once
void program_cache_load(uint64_t key, std::vector<std::unique_ptr<Program>>& variants, bool keep = false) {
    disk_init();
    if (!disk_on) return;
    std::vector<DiskRecord> recs;
    {
        std::lock_guard lk(disk_mu);
        auto it = disk_records.find(key);
        if (it == disk_records.end()) return;
        if (keep) {   // (borrowed: still on disk for play)
            recs = it->second;
        } else {
            recs = std::move(it->second);
            disk_records.erase(it);
        }
    }
    program_cache_read(disk_in, &disk_mu, key, recs, variants);
}

/// Whether a line a program may still be logged: the first 16, then once that the others are left out (--prepare-shaders makes thousands)
bool program_line(std::atomic<int>& told, const char* what) {
    constexpr int kMost = 16;
    const int n = told.load(std::memory_order_relaxed) > kMost ? kMost + 1 : told.fetch_add(1, std::memory_order_relaxed);
    if (n == kMost) logf("vk: %s: the first %d programs are listed, the others are not", what, kMost);
    return n < kMost;
}

struct ProgramTranslationKnobs {
    ProgramTranslationKnobs(uint64_t key) {
        char hex[24];
        snprintf(hex, sizeof hex, "%016llx", (unsigned long long)key);
        static const char* only = getenv("RX_VK_MISS_LOG_PROG");
        Shader::Optimization::g_nvn2_miss_log_this = !only || !strncmp(hex, only, strlen(only));

        auto knob_matches = [&](const char* name, bool def = false) -> bool {
            const char* val = getenv(name);
            if (!val) return def;
            if (!strcmp(val, "0")) return false;
            if (!strcmp(val, "1") || !strcmp(val, "all")) return true;
            for (const char* q = val; *q;) {
                const char* e = strchr(q, ',');
                const size_t len = e ? (size_t)(e - q) : strlen(q);
                if (len && !strncmp(hex, q, len)) return true;
                q = e ? e + 1 : q + len;
            }
            return false;
        };

        // on unless RX_VK_GLOBAL_LOOKUP_DEDUP=0, implies page-first. RX_VK_DIRECT_BIND=<key prefix>[,...]: the bound
        // buffers searched before the page table, so an address a buffer holds never walks (the dedup goes with the table)
        const bool direct_bind = knob_matches("RX_VK_DIRECT_BIND", false);
        bool page_first = direct_bind ? false : knob_matches("RX_VK_GLOBAL_PAGE_FIRST", false);
        const bool lookup_dedup = direct_bind ? false : knob_matches("RX_VK_GLOBAL_LOOKUP_DEDUP", true);
        if (lookup_dedup) page_first = true;
        Shader::Optimization::g_nvn2_page_first_this = page_first;
        Shader::Optimization::g_nvn2_lookup_dedup_this = lookup_dedup;
        // (the grouping stands on the one-page cache, so it goes where the dedup goes; full inlining is off by default)
        Shader::Optimization::g_nvn2_global_group_this = lookup_dedup && knob_matches("RX_VK_GLOBAL_GROUP", true);
        Shader::Optimization::g_nvn2_global_inline_this = knob_matches("RX_VK_GLOBAL_INLINE", false);
        static const uint32_t inline_max = getenv("RX_VK_GLOBAL_INLINE_MAX") ? (uint32_t)atoi(getenv("RX_VK_GLOBAL_INLINE_MAX")) : 48u;
        Shader::Optimization::g_nvn2_global_inline_max = inline_max;
        Shader::Optimization::g_nvn2_global_hot_this = lookup_dedup && knob_matches("RX_VK_GLOBAL_INLINE_HOT", true);
        Shader::Optimization::g_nvn2_global_sites = 0;
        Shader::Optimization::g_nvn2_global_inlined = 0;
        Shader::Optimization::g_nvn2_global_hot = 0;
        Shader::Optimization::g_nvn2_depth_less_this = knob_matches("RX_VK_DEPTH_LESS", true);
        Shader::Optimization::g_nvn2_depth_less = 0;
        key_ = key;
        if (direct_bind) {
            static std::atomic<int> log_bind{0};
            if (log_bind++ < 64)
                logf("vk: program %s: the bound buffers first, the page table after them (RX_VK_DIRECT_BIND)", hex);
        }
    }
    uint64_t key_ = 0;
    ~ProgramTranslationKnobs() {
        static std::atomic<int> told_loads{0}, told_depth{0};
        // (one line a program that has global loads, while either knob is on: what the limit let through)
        if ((Shader::Optimization::g_nvn2_global_inline_this || Shader::Optimization::g_nvn2_global_hot_this) &&
            Shader::Optimization::g_nvn2_global_sites && program_line(told_loads, "global loads inline"))
            logf("vk: program %016llx: %u global loads, %u stage(s) with the helpers inline, %u with the cached test inline "
                 "(RX_VK_GLOBAL_INLINE, limit %u; RX_VK_GLOBAL_INLINE_HOT)", (unsigned long long)key_, Shader::Optimization::g_nvn2_global_sites,
                 Shader::Optimization::g_nvn2_global_inlined, Shader::Optimization::g_nvn2_global_hot,
                 Shader::Optimization::g_nvn2_global_inline_max);
        if (Shader::Optimization::g_nvn2_depth_less && program_line(told_depth, "RX_VK_DEPTH_LESS"))
            logf("vk: program %016llx: its written depth is never nearer than the triangle's, and the driver is told (RX_VK_DEPTH_LESS)",
                 (unsigned long long)key_);
        Shader::Optimization::g_nvn2_depth_less_this = false;
        Shader::Optimization::g_nvn2_global_hot_this = false;
        Shader::Optimization::g_nvn2_page_first_this = false;
        Shader::Optimization::g_nvn2_lookup_dedup_this = false;
        Shader::Optimization::g_nvn2_global_group_this = false;
        Shader::Optimization::g_nvn2_global_inline_this = false;
    }
};

thread_local uint16_t (*vertex_integers)[3] = nullptr;   // (seed_stage: what integer_inputs finds)
/// The generic attributes a vertex shader reads as integers, unsigned and signed: it counts with their bits, never with their value as a
/// float; and those it only passes on, which could be either
void integer_inputs(const Shader::IR::Program& program, uint16_t out[3]) {
    using Op = Shader::IR::Opcode;
    uint32_t read = 0, bits = 0, value = 0, with_sign = 0, without = 0;
    const auto generic = [](const Shader::IR::Value& v, bool cast) -> uint32_t {   // (cast: through a BitCastU32F32)
        const Shader::IR::Value r = v.Resolve();
        if (r.IsImmediate() || r.IsEmpty() || r.Type() == Shader::IR::Type::Attribute) return 0;
        const Shader::IR::Inst* const i = r.InstRecursive();
        if (cast != (i->GetOpcode() == Op::BitCastU32F32)) return 0;
        const Shader::IR::Value from = cast ? i->Arg(0).Resolve() : r;
        if (from.IsImmediate() || from.InstRecursive()->GetOpcode() != Op::GetAttribute) return 0;
        const Shader::IR::Attribute a = from.InstRecursive()->Arg(0).Attribute();
        return Shader::IR::IsGeneric(a) ? 1u << Shader::IR::GenericAttributeIndex(a) : 0;
    };
    for (const Shader::IR::Block* const block : program.blocks)
        for (const Shader::IR::Inst& inst : block->Instructions()) {
            const Op op = inst.GetOpcode();
            for (size_t k = 0; k < inst.NumArgs(); k++) {
                const bool moves = op == Op::Phi || op == Op::SelectF32 || op == Op::SelectU32 || op == Op::SetAttribute || op == Op::Identity;
                const uint32_t plain = generic(inst.Arg(k), false), g = generic(inst.Arg(k), true);
                read |= plain;
                if (!moves && op != Op::BitCastU32F32) value |= plain;
                const Shader::IR::Value other = g && inst.NumArgs() == 2 ? inst.Arg(1 - k).Resolve() : Shader::IR::Value{};
                const uint32_t mask = !other.IsEmpty() && other.IsImmediate() && other.Type() == Shader::IR::Type::U32 ? other.U32() : 0;
                if ((op == Op::BitwiseXor32 && mask == 0x80000000) || (op == Op::BitwiseAnd32 && mask == 0x7FFFFFFF)) value |= g;   // (-x, |x|)
                else if (!moves && op != Op::BitCastF32U32) bits |= g;
                if (op == Op::ConvertF32S32 || op == Op::ConvertF16S32) with_sign |= g;
                if (op == Op::ConvertF32U32 || op == Op::ConvertF16U32) without |= g;
            }
        }
    out[1] = (uint16_t)(bits & ~value & with_sign & ~without);
    out[0] = (uint16_t)(bits & ~value & ~out[1]);
    out[2] = (uint16_t)(read & ~bits & ~value);
}

void translate_into(Program& p, const NvnState& s, const Code* vsc, const Code* fsc, const Code* csc,
                    const Code* tcsc, const Code* tesc, const uint8_t color_types[8]) {
    const auto t0 = std::chrono::steady_clock::now();
    QuestionsNoted noted{p};
    ptr_diag_reset();
    ProgramTranslationKnobs knobs{p.key};
    try {
        Shader::Backend::Bindings bindings{};
        int questions = 0;
        std::vector<std::vector<uint32_t>> kept;   // (each stage's SPIR-V, for the program cache)
        if (csc) {
            Env env{s, *csc, Shader::Stage::Compute};
            {   // (EvilOOT) where this program's storage buffer table is in c0 (NVN2's layout, not Maxwell's 0x310)
                uint32_t count = 0, end = 0;
                const uint32_t base = compute_ssbo_table(s, &count, &end);
                Shader::Optimization::g_nvn2_compute_ssbo_base = count ? base : 0;   // (no table found: Maxwell's, as before)
                Shader::Optimization::g_nvn2_compute_ssbo_count = count ? count : 16;
                Shader::Optimization::g_nvn2_compute_layout_end = count ? end : 0;
                // (RX_VK_MISS_LOG_PROG=<key prefix>: the miss log for that program only)
                static const char* only = getenv("RX_VK_MISS_LOG_PROG");
                char hex[24];
                snprintf(hex, sizeof hex, "%016llx", (unsigned long long)p.key);
                Shader::Optimization::g_nvn2_miss_log_this = !only || !strncmp(hex, only, strlen(only));
                // (RX_VK_ALL_GLOBAL_PROGS=<key prefix>[,...], a test: no access of those programs bound to a descriptor)
                bool all_global = false;
                if (const char* ag = getenv("RX_VK_ALL_GLOBAL_PROGS"))
                    for (const char* q = ag; *q;) {
                        const char* e = strchr(q, ',');
                        const size_t len = e ? (size_t)(e - q) : strlen(q);
                        if (len && !strncmp(hex, q, len)) all_global = true;
                        q = e ? e + 1 : q + len;
                    }
                Shader::Optimization::g_all_global_this = all_global;
                if (all_global) logf("vk: program %s: every memory access left global (RX_VK_ALL_GLOBAL_PROGS)", hex);
            }
            struct ResetTable {
                ~ResetTable() {
                    Shader::Optimization::g_nvn2_compute_ssbo_base = 0, Shader::Optimization::g_nvn2_compute_ssbo_count = 16;
                    Shader::Optimization::g_nvn2_compute_layout_end = 0;
                    Shader::Optimization::g_all_global_this = false;
                }
            } reset_table;
            auto t = translate(env, false);
            questions += env.texture_questions;
            Shader::RuntimeInfo rt{};
            dump_ir(p, "compute", t->program);   // (before the SPIR-V: the programs it fails on are the ones to read)
            if (getenv("RX_VK_IR"))
                logf("vk: compute %016llx: workgroup %ux%ux%u, shared memory %u bytes, local memory %u", (unsigned long long)p.key,
                     t->program.workgroup_size[0], t->program.workgroup_size[1], t->program.workgroup_size[2],
                     t->program.shared_memory_size, t->program.local_memory_size);
            // (afterglow) The movie upscaler's dozen networks, on a card that cannot run them as the console does: their software matrix multiplies
            // took minutes each for AMD's compiler (the black screen with sound, Hookshot issue 26: JaredEzz's analysis) and the movies ran at 10 fps
            // (issues 38, 43). Left out, the last pass becomes a linear upscale of the movie (upscale_stub in vk_draw.cpp): the same picture at 60
            // fps, a little softer. The gameplay TAAU network stays. RX_VK_NETWORK_KEEP=<key prefixes>, "all": every one runs
            if (t->program.info.uses_cooperative_matrix) {
                static const std::string keep = getenv("RX_VK_NETWORK_KEEP") ? getenv("RX_VK_NETWORK_KEEP") : "fd029a317a9a4b94,9dc98871eb7fc101";   // (two programs of the game this renderer was first written for; no Duskbloods program is known to match them)
                char hex[24];
                snprintf(hex, sizeof hex, "%016llx", (unsigned long long)p.key);
                bool kept_one = keep == "all";
                for (size_t at = 0; !kept_one && at < keep.size();) {
                    const size_t e = keep.find(',', at);
                    const std::string k = keep.substr(at, e == std::string::npos ? std::string::npos : e - at);
                    kept_one = !k.empty() && !strncmp(hex, k.c_str(), k.size());
                    at = e == std::string::npos ? keep.size() : e + 1;
                }
                if ((!kept_one && (Shader::Backend::SPIRV::mma_software || dev.props.vendorID != 0x10DE)) || getenv("RX_VK_NO_F16"))
                    throw std::runtime_error("a network left out on this card");
            }
            const std::vector<uint32_t> spirv = Shader::Backend::SPIRV::EmitSPIRV(profile(), rt, t->program, bindings);
            // (EvilOOT) RX_VK_DUMP_SPV=<folder>: the SPIR-V of the programs RX_VK_MISS_LOG_PROG names (all: unset), for spirv-val
            if (const char* dir = getenv("RX_VK_DUMP_SPV"); dir && Shader::Optimization::g_nvn2_miss_log_this) {
                char path[512];
                snprintf(path, sizeof path, "%s/%016llx.spv", dir, (unsigned long long)p.key);
                if (FILE* f = fopen(path, "wb")) fwrite(spirv.data(), 4, spirv.size(), f), fclose(f);
            }
            if (const char* d = getenv("RX_VK_IR")) {   // (the SPIR-V too, for spirv-val)
                char name[64];
                snprintf(name, sizeof name, "spv_%016llx.spv", (unsigned long long)p.key);
                if (strstr(d, name + 4 > name ? name + 4 : name) || true)
                    if (std::string(d).find(std::string(name + 4, 16)) != std::string::npos)
                        if (FILE* f = fopen(name, "wb")) fwrite(spirv.data(), 4, spirv.size(), f), fclose(f);
            }
            Stage st;
            st.nvn_stage = 5;
            st.info = t->program.info;
            make_module(st, spirv);
            kept.push_back(spirv);
            st.vk_stage = VK_SHADER_STAGE_COMPUTE_BIT;
            st.c1 = csc->c1;
            p.workgroup = {t->program.workgroup_size[0], t->program.workgroup_size[1], t->program.workgroup_size[2]};
            p.shared_memory = t->program.shared_memory_size;
            p.stages.push_back(std::move(st));
        } else {
            // (a stage alone, for the stage store: what is before it is taken to write all that it reads)
            std::unique_ptr<Translation> vs;
            Shader::VaryingState every;
            every.mask.set();
            if (vsc) {
                Env vs_env{s, *vsc, Shader::Stage::VertexB};
                vs = translate(vs_env, true);
                questions += vs_env.texture_questions;
                Shader::RuntimeInfo vrt{};
                if (!vs->program.info.stores[Shader::IR::Attribute::PointSize]) vrt.fixed_state_point_size = 1.0f;
                // (an attribute the draw leaves unset: build_graphics gives it a stream of (0, 0, 0, 1). It took Disabled here, under the
                // same key)
                for (int i = 0; i < 16; i++) vrt.generic_input_types[i] = attribute_type_of(s.vattr[i]);
                vrt.previous_stage_stores.mask.set();
                vrt.convert_depth_mode = (host->depth_minus_w() != 0) && (tesc == nullptr);
                Stage v;
                v.nvn_stage = 0;
                const std::vector<uint32_t> vspirv = Shader::Backend::SPIRV::EmitSPIRV(profile(), vrt, vs->program, bindings);
                dump_ir(p, "vertex", vs->program);
                {   // (the programs that read the draw's parameters from the driver bank, each once)
                    const auto& ld = vs->program.info.loads;
                    const bool bi = ld[Shader::IR::Attribute::BaseInstance], bv = ld[Shader::IR::Attribute::BaseVertex],
                               di = ld[Shader::IR::Attribute::DrawID];
                    static std::atomic<int> logged{0};
                    if ((bi || bv || di) && logged++ < 64)
                        logf("vk: program %016llx reads the draw's%s%s%s", (unsigned long long)p.key, bv ? " base vertex" : "",
                             bi ? " base instance" : "", di ? " draw index" : "");
                }
                if (vertex_integers) integer_inputs(vs->program, *vertex_integers);
                v.info = vs->program.info;
                make_module(v, vspirv);
                kept.push_back(vspirv);
                v.vk_stage = VK_SHADER_STAGE_VERTEX_BIT;
                v.c1 = vsc->c1;
                p.stages.push_back(std::move(v));
            }
            std::unique_ptr<Translation> tcs;
            if (tcsc) {
                Env tcs_env{s, *tcsc, Shader::Stage::TessellationControl};
                tcs = translate(tcs_env, true);
                questions += tcs_env.texture_questions;
                Shader::RuntimeInfo trt{};
                trt.previous_stage_stores = vs ? vs->program.info.stores : every;
                dump_ir(p, "tess_control", tcs->program);
                const std::vector<uint32_t> tspirv = Shader::Backend::SPIRV::EmitSPIRV(profile(), trt, tcs->program, bindings);
                Stage t;
                t.nvn_stage = 3;
                t.info = tcs->program.info;
                make_module(t, tspirv);
                kept.push_back(tspirv);
                t.vk_stage = VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT;
                t.c1 = tcsc->c1;
                p.stages.push_back(std::move(t));
            }
            std::unique_ptr<Translation> tes;
            if (tesc) {
                Env tes_env{s, *tesc, Shader::Stage::TessellationEval};
                tes = translate(tes_env, true);
                questions += tes_env.texture_questions;
                Shader::RuntimeInfo ert{};
                ert.previous_stage_stores = tcs ? tcs->program.info.stores : vs ? vs->program.info.stores : every;
                ert.tess_primitive = s.patch_size == 4 ? Shader::TessPrimitive::Quads : Shader::TessPrimitive::Triangles;
                ert.tess_spacing = Shader::TessSpacing::Equal;
                ert.tess_clockwise = false;
                // (RX_VK_TESS_DOMAIN=0: guess from patch_size as before)
                static const bool tess_domain = !getenv("RX_VK_TESS_DOMAIN") || atoi(getenv("RX_VK_TESS_DOMAIN")) != 0;
                if (tess_domain) tess_from_control(*tesc, ert);
                ert.convert_depth_mode = host->depth_minus_w() != 0;
                dump_ir(p, "tess_eval", tes->program);
                const std::vector<uint32_t> espirv = Shader::Backend::SPIRV::EmitSPIRV(profile(), ert, tes->program, bindings);
                Stage e;
                e.nvn_stage = 4;
                e.info = tes->program.info;
                make_module(e, espirv);
                kept.push_back(espirv);
                e.vk_stage = VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT;
                e.c1 = tesc->c1;
                p.stages.push_back(std::move(e));
            }
            if (fsc) {
                Env fs_env{s, *fsc, Shader::Stage::Fragment};
                auto fs = translate(fs_env, true);
                questions += fs_env.texture_questions;
                Shader::RuntimeInfo frt{};
                frt.previous_stage_stores = tes ? tes->program.info.stores : vs ? vs->program.info.stores : every;
                for (int i = 0; i < 8; i++) frt.color_output_types[i] = static_cast<Shader::AttributeType>(color_types[i]);
                static const bool nan_guard = !getenv("RX_VK_NAN_GUARD") || atoi(getenv("RX_VK_NAN_GUARD")) != 0;
                if (nan_guard) {
                    uint32_t float_targets = 0;
                    for (int i = 0; i < 8; i++)
                        if (frt.color_output_types[i] == Shader::AttributeType::Float) float_targets |= 1u << i;
                    Shader::Optimization::GuardFragmentOutputs(fs->program, float_targets);
                }
                std::vector<uint32_t> fspirv = Shader::Backend::SPIRV::EmitSPIRV(profile(), frt, fs->program, bindings);
                dump_ir(p, "fragment", fs->program);
                // (RX_VK_DUMP_SPV, as for compute above: a graphics program's fragment stage, <key>_fs.spv)
                if (const char* dir = getenv("RX_VK_DUMP_SPV"); dir && Shader::Optimization::g_nvn2_miss_log_this) {
                    char path[512];
                    snprintf(path, sizeof path, "%s/%016llx_fs.spv", dir, (unsigned long long)p.key);
                    if (FILE* f = fopen(path, "wb")) fwrite(fspirv.data(), 4, fspirv.size(), f), fclose(f);
                }
                Stage f;
                f.nvn_stage = 1;
                f.info = fs->program.info;
                make_module(f, fspirv);
                kept.push_back(fspirv);
                f.vk_stage = VK_SHADER_STAGE_FRAGMENT_BIT;
                f.c1 = fsc->c1;
                p.stages.push_back(std::move(f));
            }
        }
        for (const Stage& st : p.stages)
            if (!st.module) throw Shader::LogicError("vkCreateShaderModule failed");
        if (questions || answers_in) record_answers(p, s);
        st_translated++;
        ptr_diag_log(p.key, csc ? "compute" : fsc ? "graphics" : "vertex");
        if (seed_capture) *seed_capture = std::move(kept);
        else program_cache_save(p, kept);
    } catch (const std::exception& e) {
        p.failed = true;
        const bool trial = forced && !forced->want.empty();   // (an answer seed_compute tries: it may well not translate)
        if (!trial) st_failed++;
        static std::atomic<int> logged;
        if (!trial && logged++ < 30) logf("vk: program %016llx not translated: %s", (unsigned long long)p.key, e.what());
    }
    st_translate_ns += std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count();
    p.ready.store(true, std::memory_order_release);
}
inline void translate_into(Program& p, const NvnState& s, const Code* vsc, const Code* fsc, const Code* csc,
                           const uint8_t color_types[8]) {
    translate_into(p, s, vsc, fsc, csc, nullptr, nullptr, color_types);
}

} // namespace

namespace {

/// The mesh registers of an NVN2 task / mesh pair as the Switch 2 driver sets them up (clc597.h SET_MESH_SHADER_A / B,
/// SET_MESH_INIT_SHADER), from their control sections: what Eden's recompiler sizes the stage buffer and outputs by
/// A program translated in play: what it was (the shader precompile leaves none of these to be met)
std::unordered_set<uint64_t> seed_keys;   // (RX_VK_SEED_CHECK=1: the seed's stages, for miss_note)
void miss_note(uint64_t key, const char* what, uint64_t a, uint64_t b, const NvnState& s, const uint8_t color_types[8], size_t others) {
    static std::atomic<int> told{0};
    if (told++ >= 1500) return;
    char attrs[20]{};
    for (int i = 0; i < 16; i++) attrs[i] = (char)('0' + (int)attribute_type_of(s.vattr[i]));
    logf("vk: in play: %s %016llx (%016llx%s %016llx%s), inputs %s, outputs %02x %02x %02x %02x %02x %02x %02x %02x, %zu other variants", what,
         (unsigned long long)key, (unsigned long long)a, seed_keys.count(a) ? "+" : "", (unsigned long long)b, seed_keys.count(b) ? "+" : "", attrs,
         color_types[0], color_types[1], color_types[2],
         color_types[3], color_types[4], color_types[5], color_types[6], color_types[7], others);
}

std::array<u32, 3> mesh_registers_of(const Code* task, const Code& mesh) {
    // (the control section's topology in GL's numbers: 3 triangles; 1 points, not lines. OoT's four mesh programs with a 1 (the grass
    // drawn into the 2400 x 2400 shadow map around Link) write one index byte per primitive, the primitive count = their vertex
    // count, and a point size. Read as lines, each joined vertex 2i to 2i + 1 of its meshlet: a mesh of long thin dark stripes on
    // the ground, the water and Link around him, on AMD; Hookshot issue 302)
    const uint32_t topology = mesh.topology == 3 ? 4 : mesh.topology == 1 ? 0 : mesh.topology;
    const uint32_t lines = task ? (task->payload_bytes + 127) / 128 : 0;
    // (the larger of the two for both: the control section's pair is not always vertices and primitives in that order. The door's
    // says 126 and 64, where its code writes 64 vertices and up to 128 primitives; held to 64, a meshlet's other primitives were
    // never output: holes in models and through the walls of the scene)
    const uint32_t most = std::max(mesh.max_vertices, mesh.max_primitives);
    return {(topology & 0xF) | (std::min(most, 0x100u) << 4) | (std::min(most, 0x100u) << 13),
            std::min(mesh.mesh_threads, 0x3Fu) << 20,
            (task ? std::min(task->mesh_threads, 0x3Fu) : 0) | (std::min(lines, 0x1FFu) << 12) |
                (std::min(lines, 0x1FFu) << 22)};
}

/// The stage whose banks a task / mesh program reads (its control section's stage when it is one of NVN's six)
int bank_stage(const Code& c) {
    return c.stage >= 0 && c.stage < kNvnStages ? c.stage : 0;   // (NVN2: task 6, mesh 7, with their own bindings)
}

void translate_mesh_into(Program& p, const NvnState& s, const Code* task, const Code& mesh, const Code* prim,
                         const Code* fsc, const uint8_t color_types[8]) {
    const auto t0 = std::chrono::steady_clock::now();
    QuestionsNoted noted{p};
    ptr_diag_reset();
    ProgramTranslationKnobs knobs{p.key};
    {   // (EvilOOT, RX_VK_MISS_LOG_PROG=<key prefix>: the miss log for that program only)
        static const char* only = getenv("RX_VK_MISS_LOG_PROG");
        char hex[24];
        snprintf(hex, sizeof hex, "%016llx", (unsigned long long)p.key);
        Shader::Optimization::g_nvn2_miss_log_this = !only || !strncmp(hex, only, strlen(only));
    }
    try {
        Shader::Backend::Bindings bindings{};
        std::vector<std::vector<uint32_t>> kept;   // (each stage's SPIR-V, for the program cache: mesh programs were never kept,
                                                   // so each was translated and its pipeline built in the middle of play, every run)
        const bool fallback{dev.mesh_fallback};   // (no mesh shaders: compute stages and a generated vertex stage)
        std::unique_ptr<Translation> task_t;
        const std::array<u32, 3> mesh_regs = mesh_registers_of(task, mesh);
        if (task) {
            Env env{s, *task, Shader::Stage::Task};
            env.set_mesh(mesh_regs, nullptr);
            task_t = translate(env, true, true);
            dump_ir(p, "task", task_t->program, task->key);
            Shader::RuntimeInfo rt{};
            rt.previous_stage_stores.mask.set();
            rt.mesh_fallback = fallback;
            rt.mesh_fallback_capacity = Shader::Backend::SPIRV::MESH_FALLBACK_CAPACITY;
            const std::vector<uint32_t> spirv = Shader::Backend::SPIRV::EmitSPIRV(profile(), rt, task_t->program, bindings);
            kept.push_back(spirv);
            Stage st;
            st.nvn_stage = bank_stage(*task);
            st.info = task_t->program.info;
            make_module(st, spirv);
            st.vk_stage = fallback ? VK_SHADER_STAGE_COMPUTE_BIT : VK_SHADER_STAGE_TASK_BIT_EXT;
            st.c1 = task->c1;
            p.stages.push_back(std::move(st));
        }
        Env menv{s, mesh, Shader::Stage::Mesh};
        menv.set_mesh(mesh_regs, prim ? prim->sph : nullptr);
        auto mesh_t = translate(menv, true, true);
        dump_ir(p, "mesh", mesh_t->program, mesh.key);
        {
            static std::atomic<int> told{0};
            if (told++ < 400) {
                const auto& mi = mesh_t->program.mesh;
                char l[300];
                int k = snprintf(l, sizeof l, "vk: mesh %016llx: threads %u max v %u p %u payload %u, %zu vertex lines:", (unsigned long long)p.key,
                                 mesh_t->program.workgroup_size[0], mi.max_vertices, mi.max_primitives, mi.payload_words, mi.vertex_lines.size());
                for (const u32 line : mi.vertex_lines)
                    if (k < 270) k += snprintf(l + k, sizeof l - k, " %x", line);
                k += snprintf(l + k, sizeof l - k, "; %zu primitive", mi.primitive_lines.size());
                logf("%s", l);
            }
        }
        int questions = menv.texture_questions;
        Shader::RuntimeInfo mrt{};
        if (task_t) mrt.previous_stage_stores = task_t->program.info.stores;
        else mrt.previous_stage_stores.mask.set();
        mrt.convert_depth_mode = host->depth_minus_w() != 0;
        mrt.mesh_fallback = fallback;
        mrt.mesh_fallback_capacity = Shader::Backend::SPIRV::MESH_FALLBACK_CAPACITY;
        mrt.mesh_fallback_task = task_t != nullptr;
        const std::vector<uint32_t> mspirv = Shader::Backend::SPIRV::EmitSPIRV(profile(), mrt, mesh_t->program, bindings);
        kept.push_back(mspirv);
        Stage ms;
        ms.nvn_stage = bank_stage(mesh);
        ms.info = mesh_t->program.info;
        make_module(ms, mspirv);
        ms.vk_stage = fallback ? VK_SHADER_STAGE_COMPUTE_BIT : VK_SHADER_STAGE_MESH_BIT_EXT;
        ms.c1 = mesh.c1;
        p.stages.push_back(std::move(ms));
        if (fallback) {   // (the ordinary vertex stage that reads the mesh epilogue's records)
            const Shader::MeshInfo& mi = mesh_t->program.mesh;
            Shader::RuntimeInfo vrt{};
            vrt.mesh_fallback = true;
            vrt.mesh_fallback_vertex = true;
            vrt.mesh_fallback_capacity = Shader::Backend::SPIRV::MESH_FALLBACK_CAPACITY;
            vrt.convert_depth_mode = host->depth_minus_w() != 0;
            const Shader::Stage saved_stage{mesh_t->program.stage};
            // (the generated vertex stage has no descriptors of its own: its inputs are the records. Only the stores
            // (the outputs) are kept from the mesh program's info.)
            Shader::Info saved_info{std::move(mesh_t->program.info)};
            mesh_t->program.info = Shader::Info{};
            mesh_t->program.info.stores = saved_info.stores;
            mesh_t->program.stage = Shader::Stage::VertexB;
            for (const u32 line : mi.primitive_lines) {
                const auto attribute = static_cast<Shader::IR::Attribute>(line);
                if (Shader::IR::IsGeneric(attribute))
                    vrt.per_primitive_generics.set(Shader::IR::GenericAttributeIndex(attribute));
            }
            const std::vector<uint32_t> vspirv =
                Shader::Backend::SPIRV::EmitSPIRV(profile(), vrt, mesh_t->program, bindings);
            mesh_t->program.info = std::move(saved_info);
            mesh_t->program.stage = saved_stage;
            kept.push_back(vspirv);
            Stage v;
            v.nvn_stage = 0;
            v.vk_stage = VK_SHADER_STAGE_VERTEX_BIT;
            make_module(v, vspirv);
            v.c1 = mesh.c1;
            p.stages.push_back(std::move(v));
            const u32 topo{mesh.topology == 3 ? 4u : mesh.topology == 1 ? 0u : mesh.topology};
            p.fallback = true;
            p.fallback_task = task_t != nullptr;
            p.fallback_task_threads = task_t ? task_t->program.workgroup_size[0] : 1;
            p.fallback_topology = topo == 0 ? VK_PRIMITIVE_TOPOLOGY_POINT_LIST
                                 : topo == 1 ? VK_PRIMITIVE_TOPOLOGY_LINE_LIST
                                             : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
            p.fallback_vertices_per_workgroup = mi.max_primitives * mi.Corners();
            p.fallback_record_words = 1 + static_cast<u32>(mi.vertex_lines.size()) +
                                      static_cast<u32>(mi.primitive_lines.size());
            p.fallback_payload_words = mi.payload_words;
        }
        if (fsc) {
            Env fenv{s, *fsc, Shader::Stage::Fragment};
            auto fs = translate(fenv, true);
            questions += fenv.texture_questions;
            Shader::RuntimeInfo frt{};
            // (what the mesh program stores, and its per-primitive generics: Eden's MakeRuntimeInfo)
            frt.previous_stage_stores = mesh_t->program.info.stores;
            for (const u32 line : mesh_t->program.mesh.primitive_lines) {
                const auto attribute = static_cast<Shader::IR::Attribute>(line);
                if (!Shader::IR::IsGeneric(attribute)) continue;
                const u32 index = Shader::IR::GenericAttributeIndex(attribute);
                if (fallback)   // (a vertex pipeline has no PerPrimitiveEXT: Flat the same values, as the generated stage writes them)
                    fs->program.info.interpolation[index] = Shader::Interpolation::Flat;
                else
                    frt.per_primitive_generics.set(index);
            }
            // (points: a generic the fragment program reads and the mesh program never writes is the point sprite's coordinate,
            // as the hardware replaces it. OoT's grass shadow reads its alpha mask at generic 5's (s, t): left at (0, 0, 0, 1),
            // each point was a filled square in the shadow map instead of a tuft)
            if (mesh_t->program.mesh.topology == 0)
                for (size_t i = 0; i < Shader::IR::NUM_GENERICS; i++)
                    if (fs->program.info.loads.Generic(i) && !mesh_t->program.info.stores.Generic(i))
                        frt.point_coord_generics.set(i);
            for (int i = 0; i < 8; i++) frt.color_output_types[i] = static_cast<Shader::AttributeType>(color_types[i]);
            const std::vector<uint32_t> fspirv = Shader::Backend::SPIRV::EmitSPIRV(profile(), frt, fs->program, bindings);
            kept.push_back(fspirv);
            Stage f;
            f.nvn_stage = 1;
            f.info = fs->program.info;
            make_module(f, fspirv);
            f.vk_stage = VK_SHADER_STAGE_FRAGMENT_BIT;
            f.c1 = fsc->c1;
            p.stages.push_back(std::move(f));
        }
        for (const Stage& st : p.stages)
            if (!st.module) throw Shader::LogicError("vkCreateShaderModule failed");
        record_answers(p, s);   // (task questions not counted: kept conservative)
        (void)questions;
        ptr_diag_log(p.key, task ? "task+mesh" : "mesh");
        program_cache_save(p, kept);
        // (where its stages read their storage buffers: the driver bank layout of NVN2's stages 6 and 7)
        static std::atomic<int> logged_ssbo;
        for (const Stage& st : p.stages)
            if (!st.info.storage_buffers_descriptors.empty() && logged_ssbo++ < 12)
                logf("vk: mesh program %016llx, NVN stage %d: %zu storage buffers, first in c%u at %#x, base %#x",
                     (unsigned long long)p.key, st.nvn_stage, st.info.storage_buffers_descriptors.size(),
                     st.info.storage_buffers_descriptors[0].cbuf_index, st.info.storage_buffers_descriptors[0].cbuf_offset,
                     st.info.nvn_buffer_base);
        st_translated++;
    } catch (const std::exception& e) {
        p.failed = true;
        st_failed++;
        static std::atomic<int> logged;
        if (logged++ < 30) logf("vk: mesh program %016llx not translated: %s", (unsigned long long)p.key, e.what());
    }
    st_translate_ns += std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count();
    p.ready.store(true, std::memory_order_release);
}

// ---- (afterglow, RX_VK_TRANSLATE_URGENT=1) a translation a draw waits for while it is still queued behind other jobs (the look-ahead's
// later programs and pipelines, ~80 ms a pipeline on 4 workers) is queued again in front; whichever copy runs first translates ----
namespace {
bool translate_urgent_on() {
    static const bool on = [] {
        const bool v = getenv("RX_VK_TRANSLATE_URGENT") && atoi(getenv("RX_VK_TRANSLATE_URGENT")) != 0;
        if (v) logf("vk: RX_VK_TRANSLATE_URGENT on: a translation a draw waits for goes to the front of the queue");
        return v;
    }();
    return on;
}
std::mutex queued_mu;
std::unordered_map<const Program*, std::function<void()>> queued_runs;   // (translations queued, not started: by program)
std::atomic<int64_t> st_promoted{0};
}
/// A program's translation onto the workers' queue (kept findable for program_promote when the switch is on)
static void push_translation(const Program* p, std::function<void()> run) {
    if (!translate_urgent_on()) return jobs_push(std::move(run));
    auto claimed = std::make_shared<std::atomic<bool>>(false);
    std::function<void()> once = [claimed, p, run = std::move(run)] {
        if (claimed->exchange(true)) return;
        {
            std::lock_guard lk(queued_mu);
            queued_runs.erase(p);
        }
        run();
    };
    {
        std::lock_guard lk(queued_mu);
        queued_runs[p] = once;
    }
    jobs_push(std::move(once));
}
void promote_translation(const Program* p) {
    if (!p || !translate_urgent_on() || p->ready.load(std::memory_order_acquire)) return;
    std::function<void()> run;
    {
        std::lock_guard lk(queued_mu);
        auto it = queued_runs.find(p);
        if (it == queued_runs.end()) return;   // (running already, or translated where it was asked for)
        run = std::move(it->second);
        queued_runs.erase(it);
    }
    jobs_push(std::move(run), true);
    const int64_t n = ++st_promoted;
    if (n <= 8 || !(n & (n - 1))) logf("vk: RX_VK_TRANSLATE_URGENT: %lld waited-for translations moved to the front", (long long)n);
}

/// An NVN2 mesh program: the stages that write the internal stage buffer are its task (attribute writes only, when
/// there are two) and mesh programs; a header-only stage, its per-primitive outputs (shader_lock held)
const Program* mesh_program_locked(const NvnState& s, const uint8_t color_types[8]) {
    if (!dev.mesh_shader && !dev.mesh_fallback) return nullptr;
    const std::vector<Code>& cs = codes_of(s);
    const Code *fsc = nullptr, *prim = nullptr, *task = nullptr, *mesh = nullptr;
    for (const Code& c : cs) {
        if (c.header_only) prim = &c;
        else if (c.stage == 6) task = &c;
        else if (c.stage == 7) mesh = &c;
        else if (c.stage == 1) fsc = &c;
    }
    static int logged;
    if (logged++ < 6) log_program_stages(s, "mesh draw");
    if (!mesh) return nullptr;
    const uint64_t key = mesh_key(task, *mesh, fsc, prim, color_types);
    auto& variants = programs[key];
    program_cache_load(key, variants);
    const uint64_t codes[4] = {mesh->key, fsc ? fsc->key : 0, task ? task->key : 0, prim ? prim->key : 0};
    for (auto& p : variants)
        if (!p->codes[0]) std::memcpy(p->codes, codes, sizeof codes);
    for (auto& p : variants) {
        if (p->mesh != dev.mesh_shader || p->fallback != dev.mesh_fallback) continue;   // (another GPU's: native or fallback)
        if (!p->ready.load(std::memory_order_acquire)) return p.get();
        if (p->failed) return nullptr;
        if (still_valid(s, *p)) return p.get();
    }
    miss_note(key, "mesh", mesh->key, fsc ? fsc->key : 0, s, color_types, variants.size());
    auto p = std::make_unique<Program>();
    p->key = key;
    p->cold = true;
    p->mesh = dev.mesh_shader;   // (not a native mesh program: a fallback one is an ordinary graphics pipeline)
    p->fallback = !dev.mesh_shader;   // (the GPU has no mesh shaders: its stages are compute and vertex)
    std::memcpy(p->codes, codes, sizeof codes);
    Program* raw = p.get();
    variants.push_back(std::move(p));
    struct Job {
        Program* p;
        NvnState s;
        Code task, mesh, prim, fs;
        bool has_task, has_prim, has_fs;
        uint8_t ct[8];
    };
    auto job = std::make_shared<Job>();
    job->p = raw, job->s = s;
    job->has_task = task != nullptr, job->has_prim = prim != nullptr, job->has_fs = fsc != nullptr;
    if (task) job->task = *task;
    job->mesh = *mesh;
    if (prim) job->prim = *prim;
    if (fsc) job->fs = *fsc;
    std::memcpy(job->ct, color_types, 8);
    push_translation(raw, [job] {
        translate_mesh_into(*job->p, job->s, job->has_task ? &job->task : nullptr, job->mesh,
                            job->has_prim ? &job->prim : nullptr, job->has_fs ? &job->fs : nullptr, job->ct);
    });
    return raw;
}

const Program* mesh_program_for(const NvnState& s, const uint8_t color_types[8]) {
    std::lock_guard lk(shader_mu);
    return mesh_program_locked(s, color_types);
}

} // namespace

namespace {
/// Picks by program and inputs (the replay thread's): draws mostly use programs seen a moment ago with the same
/// inputs; the variant search runs again only when those changed, and a variant chosen for its textures' types is
/// kept while the handles it was checked against are the same
struct AnswerAt {   // (where in NvnState an answer's handle words are: c2's textures, samplers or images)
    uint32_t a = 0, b = 0;
    uint8_t shift_a = 0, shift_b = 0;
    bool second = false;
};
struct Pick {
    const Program* p = nullptr;
    const Program* at_of = nullptr;   // (pick_handles: the program at was made for)
    std::vector<AnswerAt> at;
    std::vector<uint32_t> handles;   // (at its answers' descriptors: their slots and the slots' versions)
};
thread_local std::unordered_map<uint64_t, Pick> picks;   // (each recording thread's: program_pick has its own lock)
uint64_t pick_inputs(const NvnState& s, const uint8_t color_types[8]) {
    uint64_t h = 0x9E37;
    for (int i = 0; i < 16; i++) h = h * 1099511628211ull ^ (uint64_t)s.vattr[i];
    h = h * 1099511628211ull ^ (uint64_t)s.nvattr;
    uint64_t ct = 0;
    std::memcpy(&ct, color_types, 8);
    return h * 1099511628211ull ^ ct;
}
void answer_handles(const NvnState& s, const Program& p, std::vector<uint32_t>& out) {
    out.clear();
    for (const Program::Answer& a : p.answers) {
        const uint32_t id = answer_handle(s, p, a) & 0xFFFFF;
        out.push_back(id);
        out.push_back(texture_slot_version((int)id));
    }
}
} // namespace

/// (afterglow) the bound program's stages and code keys, as "stage:key" words (RX_VK_SKIP_PROG's log)
/// (for logs) what the program's textures resolve to now
std::string program_textures(const NvnState& s, const Program& p) {
    std::string out;
    for (const Stage& st : p.stages)
        for (const auto& d : st.info.texture_descriptors) {
            const uint32_t h = descriptor_handle(s, st, d);
            nvn_tex t;
            nvn_view v;
            bool has_view = false;
            char b[160];
            const bool known = h && texture_of((int)(h & 0xFFFFF), &t, &v, &has_view);
            if (known)
                snprintf(b, sizeof b, " tex %#x %ux%ux%u fmt %#x target %d view %d", h, (unsigned)t.d.width, (unsigned)t.d.height, (unsigned)t.d.depth,
                         (unsigned)t.d.format, (int)t.d.target, (int)has_view);
            else
                snprintf(b, sizeof b, " tex %#x (not registered)", h);
            out += b;
        }
    return out;
}

std::string program_code_keys(const NvnState& s) {
    std::string out;
    if (!s.has_prog) return out;
    for (const Code& c : codes_of(s)) {
        char b[40];
        snprintf(b, sizeof b, " %u:%016llx", c.stage, (unsigned long long)c.key);
        out += b;
    }
    return out;
}

/// (afterglow) the bound compute program's code key (0: none): what "does not lower" names, for a rejected dispatch
uint64_t compute_code_key(const NvnState& s) {
    if (!s.has_prog) return 0;
    for (const Code& c : codes_of(s))
        if (c.stage == 5 && !c.header_only) return c.key;
    return 0;
}

uint64_t prog_stage_sig(const nvn_prog& p) {
    uint64_t h = (uint64_t)p.nstage << 32 | p.magic;
    for (int i = 0; i < 6; i++) h = h * 1099511628211ull ^ p.sd[i].data ^ (p.sd[i].control << 1);
    return h ^ p.serial;
}
// (afterglow) The stages whose bindings a graphics program's answers are read from, one bit a stage, when each answer is a handle in c2 of the
// stage itself (a handle program reads uniform memory, another bank other state): then the pick stands while those stages' textures,
// samplers and images do (NvnState::tex_gen), whatever else was bound. ~0: not so, the pick stands while nothing at all was bound anew
uint32_t answer_stage_mask(const Program& p) {
    uint32_t mask = 0;
    for (const Program::Answer& a : p.answers) {
        const Stage& st = p.stages[a.stage];
        if (st.nvn_stage < 0 || st.nvn_stage > 4) return ~0u;
        bool c2;
        if (a.image) {
            const auto& d = st.info.image_descriptors[a.desc];
            c2 = d.handle_program == ~0U && d.cbuf_index == 2;
        } else {
            const auto& d = st.info.texture_descriptors[a.desc];
            c2 = d.handle_program == ~0U && d.cbuf_index == 2 && (!d.has_secondary || d.secondary_cbuf_index == 2);
        }
        if (!c2) return ~0u;
        mask |= 1u << st.nvn_stage;
    }
    return mask;
}
struct ProgFast {
    bool on = false;
    int kind = 0;
    uint64_t serial = 0, stages = 0, bind = 0, reg = 0, ub = 0;
    int nvattr = 0;
    uint32_t vattr[16]{};
    uint8_t ct[8]{};
    const Program* p = nullptr;
    uint32_t amask = ~0u;           // (answer_stage_mask of p, ~0 for a compute program)
    uint64_t tex_gen[kNvnStages]{};   // (the stages' tex_gen it was kept at)
    /// Whether it was kept for this program, these stages, vertex inputs and outputs (whatever is bound)
    bool same_inputs(const NvnState& s, int k, uint64_t stage_sig, const uint8_t* color_types) const {
        return serial == s.prog.serial && kind == k && on && stages == stage_sig && nvattr == s.nvattr &&
               !std::memcmp(ct, color_types, sizeof ct) && !std::memcmp(vattr, s.vattr, sizeof vattr);
    }
};
/// The last picks, the latest first in order (the entries themselves stay in place)
struct ProgFastSet {
    static constexpr int kN = 4;
    ProgFast e[kN];
    uint8_t order[kN] = {0, 1, 2, 3};
    void first(int at) {   // (order[at] to the front)
        const uint8_t i = order[at];
        for (; at > 0; at--) order[at] = order[at - 1];
        order[0] = i;
    }
};
thread_local ProgFastSet prog_fast;

/// The offset in NvnState of the handle a graphics stage's c2 holds at off (driver_bank_word's layout), or -1
static int64_t c2_field(const NvnState& s, int stage, uint32_t off) {
    const auto at = [&](const uint64_t& f) { return (int64_t)((const uint8_t*)&f - (const uint8_t*)&s); };
    if (off & 7) return -1;
    if (off >= 0x568 && off < 0x568 + 8 * 128) return at(s.samp[stage][(off - 0x568) / 8]);
    if (off >= 0x168 && off < 0x168 + 8 * 128) return at(s.tex[stage][(off - 0x168) / 8]);
    if (off >= 0x120 && off < 0x120 + 8 * 9) return at(s.img[stage][(off - 0x120) / 8]);
    if (off >= 0x20 && off < 0x20 + 8 * 32) return at(s.tex[stage][(off - 0x20) / 8]);
    return -1;
}
/// answer_handles for a pick's program (from the fields themselves, not through each stage's descriptor lists; in a unit: with RX_VK_UNITS_FLAT)
static void pick_handles(const NvnState& s, const Program& p, Pick& pk, std::vector<uint32_t>& out) {
    if (tl_unit && !unit_flat()) return answer_handles(s, p, out);
    if (pk.at_of != &p) {
        pk.at_of = &p, pk.at.clear();
        const bool c2 = answer_stage_mask(p) != ~0u;
        for (size_t i = 0; c2 && i < p.answers.size(); i++) {
            const Program::Answer& a = p.answers[i];
            const Stage& st = p.stages[a.stage];
            int64_t x, y = 0;
            AnswerAt w;
            if (a.image) {
                x = c2_field(s, st.nvn_stage, st.info.image_descriptors[a.desc].cbuf_offset);
            } else {
                const auto& d = st.info.texture_descriptors[a.desc];
                x = c2_field(s, st.nvn_stage, d.cbuf_offset);
                if (d.has_secondary)
                    y = c2_field(s, st.nvn_stage, d.secondary_cbuf_offset), w.second = true, w.shift_a = (uint8_t)d.shift_left,
                    w.shift_b = (uint8_t)d.secondary_shift_left;
            }
            if (x < 0 || y < 0) break;
            w.a = (uint32_t)x, w.b = (uint32_t)y;
            pk.at.push_back(w);
        }
    }
    if (pk.at.size() != p.answers.size()) return answer_handles(s, p, out);
    out.clear();
    const auto word = [&](uint32_t at) {
        uint64_t v;
        std::memcpy(&v, (const uint8_t*)&s + at, 8);
        return (uint32_t)v;
    };
    for (const AnswerAt& w : pk.at) {
        const uint32_t h = w.second ? word(w.a) << w.shift_a | word(w.b) << w.shift_b : word(w.a);
        const uint32_t id = h & 0xFFFFF;
        out.push_back(id);
        out.push_back(texture_slot_version((int)id));
    }
    if (tl_unit && unit_check_on()) {
        static thread_local std::vector<uint32_t> slow;
        answer_handles(s, p, slow);
        bool same = slow.size() == out.size();
        for (size_t i = 0; same && i < out.size(); i += 2) same = slow[i] == out[i];   // (the versions may move in between)
        unit_memo_check(same, "a pick's handles (how many)", (uint64_t)&p, out.size(), 0, slow.size(), 0);
    }
}

const Program* program_for(const NvnState& s, ProgramKind kind, const uint8_t color_types[8]) {
    if (!s.has_prog) return nullptr;
    if (kind == ProgramKind::Mesh) return mesh_program_for(s, color_types);
    const bool compute = kind == ProgramKind::Compute;
    static int64_t st_hit, st_none, st_differ, st_calls, st_by_tex;   // (logged now and then: how the cache does)
    if (++st_calls % 200000 == 0)
        logf("vk: program picks: %lld kept (%lld by the last picks' textures, a uniform buffer bound since), %lld new, %lld with other textures (of %lld)",
             (long long)st_hit, (long long)st_by_tex, (long long)st_none, (long long)st_differ, (long long)st_calls);
    const uint64_t stages = prog_stage_sig(s.prog);
    const uint64_t bind = s.bind_gen, reg = registrations_generation(), ub = ub_generation();
    // (afterglow) the pair of the last picks stood only while nothing at all was bound anew, and OoT binds a uniform buffer for nearly every
    // draw: a draw of the same program with the same textures found its program through the full pick (the key, the answers' handles, a
    // compare). It stands now while the textures its answers are read from do (answer_stage_mask). RX_VK_PICK_BIND_GEN=1: as before
    static const bool by_bind = getenv("RX_VK_PICK_BIND_GEN") != nullptr;
    for (int n = 0; n < ProgFastSet::kN; n++) {   // (the last picks: draws of a few programs take turns)
        const ProgFast& f = prog_fast.e[prog_fast.order[n]];
        if (!f.same_inputs(s, (int)kind, stages, color_types)) continue;
        // (a program that asked nothing of the textures (amask 0) is the pick for these inputs whatever is bound or registered, as the
        // full pick below has it: answers.empty())
        const bool any_bound = f.amask == 0 && !compute && !by_bind;
        if (!any_bound) {
            if (f.reg != reg || f.ub != ub) continue;
            if (f.bind != bind) {
                if (by_bind || compute || f.amask == ~0u) continue;
                bool by_tex = true;
                for (int k = 0; by_tex && k < kNvnStages; k++)
                    if ((f.amask >> k & 1) && f.tex_gen[k] != s.tex_gen[k]) by_tex = false;
                if (!by_tex) continue;
            }
        }
        if (!f.p || !f.p->ready.load(std::memory_order_acquire) || f.p->failed) continue;
        st_by_tex += f.bind != bind;
        const Program* const p = f.p;
        if (n) prog_fast.first(n);
        return st_hit++, p;
    }
    const uint64_t key = (compute ? 0x5EED : pick_inputs(s, color_types)) * 1099511628211ull ^ s.prog.serial;
    Pick& pk = picks[key];
    auto keep = [&](const Program* p) {
        if (!p || !p->ready.load(std::memory_order_acquire) || p->failed) return p;
        // (over the entry of the same inputs, which other bindings have ended; else over the oldest)
        int at = 0;
        while (at < ProgFastSet::kN - 1 && !prog_fast.e[prog_fast.order[at]].same_inputs(s, (int)kind, stages, color_types)) at++;
        prog_fast.first(at);
        ProgFast& f = prog_fast.e[prog_fast.order[0]];
        f.on = true, f.kind = (int)kind, f.serial = s.prog.serial, f.stages = stages, f.bind = bind, f.reg = reg, f.ub = ub;
        f.nvattr = s.nvattr, f.p = p;
        f.amask = compute ? ~0u : answer_stage_mask(*p);
        std::memcpy(f.tex_gen, s.tex_gen, sizeof f.tex_gen);
        std::memcpy(f.vattr, s.vattr, sizeof f.vattr);
        std::memcpy(f.ct, color_types, sizeof f.ct);
        return p;
    };
    if (pk.p && pk.p->ready.load(std::memory_order_acquire) && !pk.p->failed) {
        if (pk.p->answers.empty()) return st_hit++, keep(pk.p);
        static thread_local std::vector<uint32_t> now;
        pick_handles(s, *pk.p, pk, now);
        if (now == pk.handles) return st_hit++, keep(pk.p);
        st_differ++;
        if (still_valid(s, *pk.p)) {   // (other textures of the same types: the same variant)
            pk.handles.swap(now);
            return keep(pk.p);
        }
    } else {
        st_none++;
    }
    const Program* picked = program_pick(s, kind, color_types);
    if (picked && picked->ready.load(std::memory_order_acquire) && !picked->failed) {
        pk.p = picked;
        pick_handles(s, *picked, pk, pk.handles);
    } else {
        pk.p = nullptr;
    }
    if (picks.size() > 65536) picks.clear();
    return keep(picked);
}

namespace {
// ---- (afterglow) The stage store, afterglow_stages.bin: every graphics stage of the game translated once, alone, with nothing bound
// (prepare_run). A program is its stages one after another: what one of them takes from the others is where its bindings begin and
// whether what it reads is written, so a program is put together from the store when a draw first needs it, whatever stages the game
// pairs. The seed's programs translated whole were 12 GB; its stages are a few hundred MB ----
constexpr char kStagesMagic[9] = "HKSTAGE1";
struct StageEntry {
    uint64_t id = 0, at = 0, layout = 0;   // (layout: its descriptors' types and counts)
    uint32_t size = 0, bindings = 0;
    uint16_t integers[4]{};   // (a vertex stage's: integer_inputs)
};
struct StageStore {
    std::mutex mu;
    FILE* file = nullptr;   // (being written: the .part file; else the whole one, read)
    bool writing = false, failed = false;   // (failed: a write was cut short, and the file is not finished)
    uint64_t end = 0;
    std::unordered_map<uint64_t, StageEntry> index;
} stage_store;
std::string beside_exe(const char* name);
std::string stages_path() { return beside_exe("afterglow_stages.bin"); }

/// A stage and what else its translation takes: a vertex stage its inputs' types, a fragment stage its outputs'
uint64_t stage_id(const Code& c, int stage, const uint32_t vattr[16], const uint8_t color_types[8]) {
    uint64_t id = hash_bytes(&stage, sizeof stage, c.key);
    if (stage == 0)
        for (int i = 0; i < 16; i++) {
            const auto used = header_of(c).vtg.InputGeneric((size_t)i);
            const bool read = used[0] || used[1] || used[2] || used[3];
            id = id * 1099511628211ull ^ (uint64_t)(read ? attribute_type_of(vattr[i]) : Shader::AttributeType::Float) << i;
        }
    if (stage != 1) return id;
    uint8_t written[8];
    written_types(&c, color_types, written);
    return hash_bytes(written, 8, id);
}
template <class Fn> void each_binding(const Shader::Info& i, const Fn& fn) {   // (in the SPIR-V back end's order: ensure_layout)
    for (const auto& d : i.constant_buffer_descriptors) fn(0u, d.count);
    for (const auto& d : i.storage_buffers_descriptors) fn(1u, d.count);
    for (const auto& d : i.texture_buffer_descriptors) fn(2u, d.count);
    for (const auto& d : i.image_buffer_descriptors) fn(3u, d.count);
    for (const auto& d : i.texture_descriptors) fn(4u, d.count);
    for (const auto& d : i.image_descriptors) fn(5u, d.count);
}
/// The stage's bindings moved up by n (decorations come before the first function)
void shift_bindings(std::vector<uint32_t>& spirv, uint32_t n) {
    for (size_t at = 5; n && at < spirv.size();) {
        const uint32_t op = spirv[at] & 0xffff, words = spirv[at] >> 16;
        if (!words || op == 54) return;                                             // (OpFunction)
        if (op == 71 && words == 4 && spirv[at + 2] == 33) spirv[at + 3] += n;      // (OpDecorate Binding)
        at += words;
    }
}
bool stage_store_put(uint64_t id, const Program& p, const std::vector<uint32_t>& spirv, const uint16_t integers[3]) {
    const Stage& st = p.stages[0];
    StageEntry e;
    e.id = id, e.layout = 0xcbf29ce484222325ull;
    std::memcpy(e.integers, integers, 3 * sizeof *integers);
    each_binding(st.info, [&](uint32_t type, uint32_t count) {
        const uint32_t d[2] = {type, count};
        e.layout = hash_bytes(d, sizeof d, e.layout), e.bindings++;
    });
    std::vector<uint8_t> o;
    put(o, st.nvn_stage), put(o, st.vk_stage);
    std::vector<uint8_t> packed;
    spv_pack(spirv, packed);
    put_list(o, p.questions), put_list(o, packed), put_list(o, st.c1);
    put_info(o, st.info);
    std::lock_guard lk(stage_store.mu);
    if (!stage_store.writing || stage_store.failed || stage_store.index.count(id)) return false;
    e.at = stage_store.end, e.size = (uint32_t)o.size();
    if (fwrite(o.data(), 1, o.size(), stage_store.file) != o.size()) return stage_store.failed = true, false;
    stage_store.end += o.size();
    stage_store.index.emplace(id, e);
    return true;
}
bool stage_store_get(const StageEntry& e, Stage& st, std::vector<uint8_t>& questions, std::vector<uint32_t>& spirv) {
    std::vector<uint8_t> data(e.size);
    {
        std::lock_guard lk(stage_store.mu);
        if (!stage_store.file || _fseeki64(stage_store.file, (int64_t)e.at, SEEK_SET) ||
            fread(data.data(), 1, data.size(), stage_store.file) != data.size())
            return false;
    }
    Reader r{data.data(), data.data() + data.size()};
    st.nvn_stage = r.get<int>(), st.vk_stage = r.get<VkShaderStageFlagBits>();
    std::vector<uint8_t> packed;
    r.list(questions), r.list(packed), r.list(st.c1);
    get_info(r, st.info);
    return !r.bad && spv_unpack(packed.data(), packed.data() + packed.size(), spirv) && !spirv.empty();
}
/// p's stages from the store, by the stages' codes (their keys and headers): false when one is not there, or reads what the one before
/// it does not write (such a stage is translated otherwise). kept: their SPIR-V, for afterglow_programs.bin
bool stage_compose(Program& p, const Code* const by_stage[8], const uint32_t vattr[16], const uint8_t color_types[8],
                   std::vector<std::vector<uint32_t>>& kept) {
    if (stage_store.index.empty() || host->depth_minus_w()) return false;
    static const int order[4] = {0, 3, 4, 1};
    uint32_t base = 0;
    int tes = -1;
    for (const int k : order) {
        if (!by_stage[k]) continue;
        const auto it = stage_store.index.find(stage_id(*by_stage[k], k, vattr, color_types));
        if (it == stage_store.index.end()) return false;
        Stage st;
        std::vector<uint8_t> questions;
        std::vector<uint32_t> spirv;
        if (!stage_store_get(it->second, st, questions, spirv)) return false;
        if (!p.stages.empty()) {   // (as translate_into: a fragment stage after the evaluation stage or the vertex stage)
            const Shader::Info& before = p.stages[k == 1 && tes >= 0 ? (size_t)tes : k == 1 ? 0 : p.stages.size() - 1].info;
            for (size_t g = 0; g < 32; g++)
                if (st.info.loads.Generic(g) && !before.stores.Generic(g)) return false;
        }
        if (k == 4) tes = (int)p.stages.size();
        shift_bindings(spirv, base);
        base += it->second.bindings;
        p.questions.insert(p.questions.end(), questions.begin(), questions.end());
        p.stages.push_back(std::move(st));
        kept.push_back(std::move(spirv));
    }
    if (!p.questions.empty() || std::any_of(p.stages.begin(), p.stages.end(), [](const Stage& st) {
            return !st.info.texture_descriptors.empty() || !st.info.image_descriptors.empty();
        })) {
        static const NvnState* const blank = new NvnState{};
        record_answers(p, *blank);
    }
    return !p.stages.empty();
}
void drop_modules(Program& p) {
    for (Stage& st : p.stages)
        if (st.module) inline_later_forget(st.module), vkDestroyShaderModule(dev.device, st.module, nullptr), st.module = VK_NULL_HANDLE;
}
bool make_modules(Program& p, const std::vector<std::vector<uint32_t>>& kept) {
    for (size_t i = 0; i < p.stages.size(); i++)
        if (!make_module(p.stages[i], kept[i])) return drop_modules(p), false;
    return true;
}
std::atomic<int64_t> st_composed{0}, st_composed_us{0};
} // namespace

bool stage_store_open() {
    static bool tried = false;
    std::lock_guard lk(stage_store.mu);
    if (stage_store.file) return !stage_store.writing;
    if (tried) return false;
    tried = true;
    const char* no_stage = getenv("RX_VK_NO_STAGE_STORE");
    FILE* f = (no_stage && atoi(no_stage) != 0) ? nullptr : fopen(stages_path().c_str(), "rb");
    if (!f) return false;
    uint8_t head[32];
    uint64_t v[3]{};
    std::vector<StageEntry> list;
    bool ok = fread(head, 1, sizeof head, f) == sizeof head && !std::memcmp(head, kStagesMagic, 8);
    if (ok) std::memcpy(v, head + 8, 24);   // (stamp, stages, where their list is)
    if (ok && v[0] != disk_stamp()) ok = false, logf("vk: stage store: made by another translator: left out until the shaders are prepared again");
    if (ok && v[1] < 10000000 && !_fseeki64(f, (int64_t)v[2], SEEK_SET)) {
        list.resize((size_t)v[1]);
        ok = fread(list.data(), sizeof(StageEntry), list.size(), f) == list.size();
    }
    if (!ok) return fclose(f), false;
    for (const StageEntry& e : list) stage_store.index.emplace(e.id, e);
    stage_store.file = f;
    logf("vk: stage store: %zu stages, %llu MB", list.size(), (unsigned long long)(v[2] >> 20));
    return true;
}
/// The store made again: stages go to a file of its own (seed_stage), which takes the store's place at stage_store_end
bool stage_store_begin() {
    std::lock_guard lk(stage_store.mu);
    if (stage_store.file) fclose(stage_store.file);
    stage_store.index.clear();
    stage_store.file = fopen((stages_path() + ".part").c_str(), "w+b");
    const uint8_t head[32]{};
    stage_store.writing = stage_store.file && fwrite(head, 1, sizeof head, stage_store.file) == sizeof head;
    stage_store.end = sizeof head, stage_store.failed = false;
    return stage_store.writing;
}
bool stage_store_taking() {
    std::lock_guard lk(stage_store.mu);
    return stage_store.writing && !stage_store.failed;
}
bool stage_store_end() {
    std::lock_guard lk(stage_store.mu);
    if (!stage_store.writing) return false;
    FILE* const f = stage_store.file;
    std::vector<StageEntry> list;
    for (const auto& kv : stage_store.index) list.push_back(kv.second);
    std::sort(list.begin(), list.end(), [](const StageEntry& a, const StageEntry& b) { return a.at < b.at; });
    const uint64_t v[3] = {disk_stamp(), list.size(), stage_store.end};
    bool ok = !stage_store.failed && !ferror(f) && fwrite(list.data(), sizeof(StageEntry), list.size(), f) == list.size() && !_fseeki64(f, 0, SEEK_SET) &&
              fwrite(kStagesMagic, 1, 8, f) == 8 && fwrite(v, 1, sizeof v, f) == sizeof v;
    ok = fclose(f) == 0 && ok;
    stage_store.writing = false, stage_store.file = nullptr;
    const std::string part = stages_path() + ".part";
    if (ok) ok = MoveFileExA(part.c_str(), stages_path().c_str(), MOVEFILE_REPLACE_EXISTING) != 0;
    if (!ok) return remove(part.c_str()), stage_store.index.clear(), logf("vk: stage store: not written (is the disk full?)"), false;
    stage_store.file = fopen(stages_path().c_str(), "rb");
    return stage_store.file != nullptr;
}
void stage_store_stats(size_t* stages, uint64_t* bytes) {
    std::lock_guard lk(stage_store.mu);
    *stages = stage_store.index.size(), *bytes = stage_store.end;
}

const Program* program_pick(const NvnState& s, ProgramKind kind, const uint8_t color_types[8]) {
    const bool compute = kind == ProgramKind::Compute;
    std::lock_guard lk(shader_mu);
    const std::vector<Code>& cs = codes_of(s);
    const Code* stage_code[8]{};
    for (const Code& c : cs)
        if (!c.header_only) stage_code[c.stage] = &c;
    if (compute ? !stage_code[5] : !stage_code[0]) return nullptr;
    if (!compute && stage_code[2]) {
        static int logged;
        if (logged++ < 40) log_program_stages(s, "dropped geometry stage");
    }
    // the variants of these stages, for these vertex input types and colour output types
    const uint64_t key = compute ? stage_code[5]->key : graphics_key(*stage_code[0], stage_code[1], stage_code[3], stage_code[4], s.vattr, color_types);
    auto& variants = programs[key];
    program_cache_load(key, variants);
    const uint64_t codes[4] = {
        stage_code[compute ? 5 : 0]->key,
        !compute && stage_code[1] ? stage_code[1]->key : 0,
        !compute && stage_code[3] ? stage_code[3]->key : 0,
        !compute && stage_code[4] ? stage_code[4]->key : 0
    };
    for (auto& p : variants)
        if (!p->codes[0]) std::memcpy(p->codes, codes, sizeof codes);
    for (auto& p : variants) {
        if (!p->ready.load(std::memory_order_acquire)) return p.get();   // (being translated)
        if (p->failed) return nullptr;
        if (still_valid(s, *p)) return p.get();
    }
    if (!compute && stage_store_open()) {   // (every stage of it prepared: put together here, and the draw goes ahead)
        const auto t0 = std::chrono::steady_clock::now();
        auto p = std::make_unique<Program>();
        auto kept = std::make_shared<std::vector<std::vector<uint32_t>>>();
        p->key = key;
        std::memcpy(p->codes, codes, sizeof codes);
        if (stage_compose(*p, stage_code, s.vattr, color_types, *kept) && still_valid(s, *p) &&
            std::none_of(variants.begin(), variants.end(), [&](const auto& v) { return v->variant == p->variant; }) && make_modules(*p, *kept)) {
            p->ready.store(true, std::memory_order_release);
            Program* const raw = p.get();
            variants.push_back(std::move(p));
            jobs_push([raw, kept] { program_cache_save(*raw, *kept); });   // (as a translated one: the next start's precompile finds it)
            st_composed_us += std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count();
            if (const int64_t n = ++st_composed; n <= 4 || n % 256 == 0)
                logf("vk: %lld programs put together from the stage store, %.2f ms each", (long long)n, st_composed_us.load() / 1000.0 / (double)n);
            return raw;
        }
    }
    miss_note(key, compute ? "compute" : "graphics", stage_code[compute ? 5 : 0]->key, stage_code[1] ? stage_code[1]->key : 0, s, color_types,
              variants.size());
    auto p = std::make_unique<Program>();
    p->key = key;
    p->compute = compute;
    p->cold = true;
    std::memcpy(p->codes, codes, sizeof codes);
    Program* raw = p.get();
    variants.push_back(std::move(p));
    static const bool sync = getenv("RX_VK_SYNC_SHADERS") != nullptr;
    if (compute && tl_unit && !sync) {   // (RX_VK_UNITS: not on the game's thread under the units' lock; the unit is given up)
        auto job = std::make_shared<std::pair<NvnState, Code>>(s, *stage_code[5]);
        jobs_push([raw, job] {
            const uint8_t none[8]{};
            translate_into(*raw, job->first, nullptr, nullptr, &job->second, nullptr, nullptr, none);
        }, true);
        return raw;
    }
    if (compute || sync) {   // (compute: dispatches are never left out, so they are translated where they are)
        translate_into(*raw, s, stage_code[0], stage_code[1], compute ? stage_code[5] : nullptr,
                       stage_code[3], stage_code[4], color_types);
        return raw->failed ? nullptr : raw;
    }
    struct Job {
        Program* p;
        NvnState s;
        Code vs, fs, tcs, tes;
        bool has_fs;
        bool has_tcs;
        bool has_tes;
        uint8_t ct[8];
    };
    auto job = std::make_shared<Job>();
    job->p = raw, job->s = s, job->vs = *stage_code[0];
    job->has_fs = stage_code[1] != nullptr;
    if (job->has_fs) job->fs = *stage_code[1];
    job->has_tcs = stage_code[3] != nullptr;
    if (job->has_tcs) job->tcs = *stage_code[3];
    job->has_tes = stage_code[4] != nullptr;
    if (job->has_tes) job->tes = *stage_code[4];
    std::memcpy(job->ct, color_types, 8);
    push_translation(raw, [job] {
        translate_into(*job->p, job->s, &job->vs, job->has_fs ? &job->fs : nullptr, nullptr,
                       job->has_tcs ? &job->tcs : nullptr, job->has_tes ? &job->tes : nullptr, job->ct);
    });
    return raw;
}

void program_promote(const Program* p) { promote_translation(p); }
void program_wait(const Program* p) {
    if (p && !p->ready.load(std::memory_order_acquire)) {
        promote_translation(p);
        jobs_wait(p->ready);
    }
}

/// (RX_VK_UNITS) the state a draw or dispatch with p reads beyond the fixed-function part, each noted (unit_state_used)
void program_state_used(const NvnState& s, const Program& p) {
    // (RX_VK_UNITS_LEAN: the same program with the same attributes, seen before in this unit: its streams are noted or set)
    struct Attrs { const Program* p; uint64_t unit; int n; uint32_t a[16]; };
    static thread_local Attrs attrs[64];
    const bool vertex = !p.mesh && !p.fallback && !p.compute;
    Attrs* const at = vertex && unit_lean() ? &attrs[((uintptr_t)&p >> 6) & 63] : nullptr;
    const bool known = at && at->p == &p && at->unit == tl_unit_id && at->n == s.nvattr && !std::memcmp(at->a, s.vattr, sizeof at->a);
    const size_t deps = known && unit_check_on() ? unit_deps_noted() : 0;
    if (vertex && (!known || unit_check_on())) {   // (each draw: the attributes may change under one program)
        for (const Stage& st : p.stages) {
            if (st.vk_stage != VK_SHADER_STAGE_VERTEX_BIT) continue;
            unit_state_used(s, &s.nvattr, sizeof s.nvattr);
            for (int i = 0; i < 16; i++) {
                if (!st.info.loads.Generic(i)) continue;
                unit_state_used(s, &s.vattr[i], 4);
                if (i >= s.nvattr) continue;
                const uint32_t stream = reinterpret_cast<const nvn_va_st*>(&s.vattr[i])->stream;
                if (stream >= 15) continue;
                unit_state_used(s, &s.vstream[stream], sizeof s.vstream[stream]);
                unit_state_used(s, &s.vbuf[stream], sizeof s.vbuf[stream]);
            }
        }
    }
    if (known && unit_check_on())
        unit_memo_check(unit_deps_noted() == deps, "a program's streams (pieces of state noted)", (uint64_t)&p, deps, 0, unit_deps_noted(), 0);
    if (at && !known) at->p = &p, at->unit = tl_unit_id, at->n = s.nvattr, std::memcpy(at->a, s.vattr, sizeof at->a);
    // (what is noted once for a unit stays noted or set: a program's resources are walked once a unit)
    static thread_local struct { const Program* p; uint64_t unit; } walked[64];
    auto& w = walked[((uintptr_t)&p >> 6) & 63];
    if (!unit_check_on() && w.p == &p && w.unit == tl_unit_id) return;
    w = {&p, tl_unit_id};
    for (const Stage& st : p.stages) {
        const int ns = st.nvn_stage;
        const auto words = [&](uint32_t index, uint32_t off, uint32_t n, bool loose = false) {
            if (index == 1) return;
            if (index == 0 || index == 2) return bank_state_used(s, (int)index, ns, off, n, loose);
            if (const int sl = cbuf_to_ubo_slot(ns, index); sl >= 0 && ns >= 0 && ns < kNvnStages)
                unit_state_used(s, &s.ubo[ns][sl].addr, 16, loose);
        };
        if (st.vk_stage == VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT || st.vk_stage == VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT)
            unit_state_used(s, &s.patch_size, sizeof s.patch_size);
        const auto& sbs = st.info.storage_buffers_descriptors;
        const auto handles = [&](const auto& list) {
            for (const auto& d : list) {
                if constexpr (requires { d.handle_program; }) {
                    if (d.handle_program != ~0U) {
                        if (d.handle_program >= st.info.handle_programs.size()) continue;
                        (void)Shader::EvaluateHandleProgram(
                            st.info.handle_programs[d.handle_program],
                            [&](u32 index, u32 offset) -> u32 { return words(index, offset, 4), stage_cbuf_word(s, st, index, offset); },
                            [&](u32 binding, u32 offset) -> u32 {
                                if (binding >= sbs.size()) return 0U;
                                const auto& b = sbs[binding];
                                words(b.cbuf_index, b.cbuf_offset, 8);
                                const uint64_t base = stage_cbuf_word(s, st, b.cbuf_index, b.cbuf_offset) |
                                                      (uint64_t)stage_cbuf_word(s, st, b.cbuf_index, b.cbuf_offset + 4) << 32;
                                uint32_t v = 0;
                                if (base) ub_read(base + offset, &v, 4);
                                return v;
                            });
                        continue;
                    }
                }
                for (uint32_t k = 0; k < d.count; k++) {
                    words(d.cbuf_index, d.cbuf_offset + (k << d.size_shift), 4);
                    if constexpr (requires { d.has_secondary; })
                        if (d.has_secondary) words(d.secondary_cbuf_index, d.secondary_cbuf_offset + (k << d.size_shift), 4);
                }
            }
        };
        for (const auto& d : sbs) words(d.cbuf_index, d.cbuf_offset, d.count * 16);
        handles(st.info.texture_buffer_descriptors), handles(st.info.image_buffer_descriptors);
        handles(st.info.texture_descriptors), handles(st.info.image_descriptors);
        for (const auto& d : st.info.constant_buffer_descriptors)
            for (uint32_t i = d.index; i < d.index + d.count; i++) {
                const uint32_t used = i < Shader::Info::MAX_CBUFS ? st.info.constant_buffer_used_sizes[i] : 0;
                words(i, 0, used ? used : 0xA00, i == 0 || i == 2);   // (a driver bank is bound whole: which words, not known)
            }
    }
}

uint64_t program_cache_stamp() { return disk_stamp(); }
bool program_cache_failed() {
    disk_init();
    return disk_failed || (!disk_on && !getenv("RX_VK_NO_PROGRAM_CACHE"));
}
/// The settings the stamp is made of, for a preparation's mark: the launcher compares them with those of the next start
std::string translation_settings() {
    std::vector<std::string> names(std::begin(translation_env), std::end(translation_env)), set;
    names.insert(names.end(), {"RX_VK_NO_NAN_GUARD", "RX_VK_NO_INVARIANT", "RX_VK_INVARIANT"});   // (disk_stamp's modes[])
    std::string out = "knobs=";
    for (const std::string& n : names) out += n + (&n == &names.back() ? "\n" : ",");
    for (char** e = _environ; e && *e; e++)
        if (std::any_of(names.begin(), names.end(), [&](const std::string& n) { return !strncmp(*e, n.c_str(), n.size()); })) set.push_back(*e);
    std::sort(set.begin(), set.end());
    for (const std::string& e : set) out += "knob=" + e + "\n";
    return out;
}
/// (the precompile, before the game: vk_draw.cpp) the kept compute programs and those named, ready, each given to fn. The rest of the
/// game's programs stay on disk until a draw asks for one
size_t program_cache_load_some(const std::unordered_set<uint64_t>& wanted, const std::function<void(Program&)>& fn, bool computes) {
    disk_init();
    // (read and made on several threads, each with a handle of its own on the file: one after the other, the few hundred records
    // (about 200 MB) were a second or more of the start before the first pipeline was built, a CPU or the disk at a time)
    std::vector<std::pair<uint64_t, std::vector<DiskRecord>>> work;
    if (disk_on) {
        std::lock_guard lk(disk_mu);
        for (auto it = disk_records.begin(); it != disk_records.end();) {
            if (wanted.count(it->first) || (computes && !it->second.empty() && (it->second[0].kind & 1))) {
                work.push_back({it->first, std::move(it->second)});
                it = disk_records.erase(it);
            } else {
                ++it;
            }
        }
    }
    std::vector<std::vector<std::unique_ptr<Program>>> made(work.size());
    std::atomic<size_t> next{0};
    const auto worker = [&] {
        FILE* in = fopen(disk_path.c_str(), "rb");
        for (;;) {
            const size_t i = next++;
            if (i >= work.size()) break;
            if (in) program_cache_read(in, nullptr, work[i].first, work[i].second, made[i]);
            else program_cache_read(disk_in, &disk_mu, work[i].first, work[i].second, made[i]);
        }
        if (in) fclose(in);
    };
    {
        const unsigned cpus = std::max(1u, std::thread::hardware_concurrency());
        std::vector<std::thread> threads;
        for (unsigned i = 1; i < std::min({cpus, 16u, (unsigned)work.size()}); i++)
            threads.emplace_back([&worker] { SetThreadDescription(GetCurrentThread(), L"agvk program cache read"); worker(); });
        worker();
        for (std::thread& t : threads) t.join();
    }
    std::lock_guard lk(shader_mu);
    size_t n = 0;
    for (size_t i = 0; i < work.size(); i++) {
        auto& variants = programs[work[i].first];
        for (auto& p : made[i]) variants.push_back(std::move(p));
        for (auto& p : variants) n++, fn(*p);
    }
    return n;
}

/// (afterglow) Program key's kept variants made for fn, then let go (modules and layouts): the records stay for play
void program_cache_borrow(uint64_t key, const std::function<void(Program&)>& fn) {
    std::vector<std::unique_ptr<Program>> variants;
    program_cache_load(key, variants, true);
    for (auto& p : variants) {
        fn(*p);
        program_drop(*p);
    }
}
/// A borrowed program's modules and layouts let go
void program_drop(Program& p) {
    drop_modules(p);
    if (p.layout) vkDestroyPipelineLayout(dev.device, p.layout, nullptr);
    if (p.set_layout) vkDestroyDescriptorSetLayout(dev.device, p.set_layout, nullptr);
}

/// (afterglow, the prediction: vk_predict.cpp) every kept graphics program variant, read without making its modules
void program_cache_each(const std::function<void(const KeptProgram&)>& fn) {
    disk_init();
    if (!disk_on) return;
    std::vector<std::pair<uint64_t, DiskRecord>> all;
    {
        std::lock_guard lk(disk_mu);
        for (const auto& kv : disk_records)
            for (const DiskRecord& d : kv.second)
                if (!(d.kind & 1)) all.push_back({kv.first, d});
    }
    std::sort(all.begin(), all.end(), [](const auto& a, const auto& b) { return a.second.at < b.second.at; });   // (file order)
    KeptProgram k;
    for (const auto& [key, d] : all) {
        std::vector<uint8_t> data(d.size);
        {
            std::lock_guard lk(disk_mu);
            _fseeki64(disk_in, d.at, SEEK_SET);
            if (fread(data.data(), 1, d.size, disk_in) != d.size) continue;
        }
        Reader r{data.data(), data.data() + data.size()};
        Program p;
        p.key = key;
        const uint32_t kind = r.get<uint32_t>();
        r.list(p.answers);
        r.list(p.questions);   // (the state list's, vk_draw.cpp)
        k.key = key, k.variant = answers_hash(p), k.mesh = (kind & 2) != 0;
        r.get<std::array<uint32_t, 3>>();
        r.get<uint32_t>();   // (shared memory)
        const uint64_t n = r.count(1);
        k.stages.resize(n <= 8 ? n : 0);
        for (auto& [stage, spirv] : k.stages) {
            r.get<int>();
            stage = r.get<VkShaderStageFlagBits>();
            r.list(spirv);
            std::vector<uint8_t> c1;
            r.list(c1);
            Shader::Info info;
            get_info(r, info);
        }
        if (!r.bad && !k.stages.empty()) fn(k);
    }
}

// ---- (afterglow) Every shader of the game before it starts, as TotK Recomp's tools/prepare_shaders.py and totk.exe --prepare-shaders: the
// builder writes afterglow_shaders.bin (nx2/shader_census.py) from the archives, each program's stages, and here each is translated
// for the default state (nothing bound, float inputs and outputs) and kept in afterglow_programs.bin. What a draw then asks for is on
// disk, whatever part of the game it is first met in ----
namespace {
struct SeedStage {
    uint64_t key = 0;
    uint32_t stage = 0, end = 0;
    size_t control = 0, code = 0;
    uint8_t sph[sizeof(Shader::ProgramHeader)]{};
};
struct Seed {
    std::vector<uint8_t> blob;
    std::vector<SeedStage> stages;
    std::vector<std::vector<uint32_t>> programs;
    std::unordered_map<uint64_t, uint32_t> index;   // (a stage by its code key: the pipeline state list's programs)
} seed;
std::string beside_exe(const char* name) {
    char exe[MAX_PATH];
    const DWORD n = game_module_path(exe, MAX_PATH);
    std::string dir(exe, n);
    return dir.substr(0, dir.find_last_of("\\/") + 1) + name;
}
Code stage_of_seed(const SeedStage& st) {
    return parse_code(seed.blob.data() + st.control, std::vector<uint8_t>(seed.blob.begin() + (ptrdiff_t)st.code,
                                                                          seed.blob.begin() + (ptrdiff_t)st.code + st.end));
}
} // namespace

std::string seed_path() { return beside_exe("afterglow_shaders.bin"); }

size_t seed_open() {
    if (FILE* f = fopen(seed_path().c_str(), "rb")) {
        _fseeki64(f, 0, SEEK_END);
        seed.blob.resize((size_t)_ftelli64(f));
        _fseeki64(f, 0, SEEK_SET);
        if (fread(seed.blob.data(), 1, seed.blob.size(), f) != seed.blob.size()) seed.blob.clear();
        fclose(f);
    }
    std::vector<SeedSpan> spans;
    if (!seed_layout(seed.blob, spans, seed.programs)) return seed = Seed{}, 0;
    disk_init();
    disk_listing = true;
    seed.stages.resize(spans.size());
    for (size_t i = 0; i < spans.size(); i++) {
        const SeedSpan& s = spans[i];
        SeedStage& st = seed.stages[i];
        st.stage = s.stage, st.control = s.control, st.code = s.code;
        if (s.control_size < kControlSize || !control_end(seed.blob.data() + st.control, &st.end) || st.end > s.bytes) {
            st.end = 0;   // (not one this game's programs can be)
            continue;
        }
        st.key = code_key(seed.blob.data() + st.control, seed.blob.data() + st.code, st.end);
        seed_keys.insert(st.key);
        seed.index.emplace(st.key, (uint32_t)i);
        std::memcpy(st.sph, seed.blob.data() + st.code, std::min<size_t>(sizeof st.sph, st.end));
    }
    return seed.programs.size();
}

void seed_close() {
    seed = Seed{};
    disk_listing = false;
}


std::unique_ptr<Program> seed_translate(const SeedStage* const by_stage[8], const uint32_t attributes[16], const uint8_t color_types[8],
                                        uint64_t* key_out);

// (the game's skinned models read their bone indices as unsigned integers from generic attributes 6 and 7: each vertex program that
// reads those is also made that way)
std::unique_ptr<Program> seed_program(size_t i, int inputs) {
    static const uint8_t no_types[8]{};
    uint32_t attributes[16]{};
    if (inputs) {
        nvn_va_st a{};
        a.fmt = NVN_FORMAT_RGBA8UI;
        std::memcpy(&attributes[6], &a, 4);
        if (inputs == 2) attributes[7] = attributes[6];
    }
    const SeedStage* by_stage[8]{};
    for (const uint32_t k : seed.programs[i]) {
        if (!seed.stages[k].end) return nullptr;
        by_stage[seed.stages[k].stage & 7] = &seed.stages[k];
    }
    const SeedStage* one = by_stage[5] ? by_stage[5] : by_stage[7] ? by_stage[7] : by_stage[0];
    if (!one) return nullptr;
    if (inputs) {   // (a variant only where it changes what the program reads)
        if (by_stage[5] || by_stage[7]) return nullptr;
        const auto read = [&](size_t g) {
            const auto used = reinterpret_cast<const Shader::ProgramHeader*>(by_stage[0]->sph)->vtg.InputGeneric(g);
            return used[0] || used[1] || used[2] || used[3];
        };
        if (!read(6) || (inputs == 2 && !read(7))) return nullptr;
    }
    return seed_translate(by_stage, attributes, no_types, nullptr);
}

/// The program of these seed stages for these vertex inputs and colour outputs, translated and kept (null: kept already, or it does
/// not translate); its key to *key_out
std::unique_ptr<Program> seed_translate(const SeedStage* const by_stage[8], const uint32_t attributes[16], const uint8_t color_types[8],
                                        uint64_t* key_out) {
    // the key first, from what the stages say of themselves: a program kept already is only read back
    Code head[8];   // (the back end's Code is a large object only once parsed)
    for (int k = 0; k < 8; k++)
        if (by_stage[k]) head[k].key = by_stage[k]->key, std::memcpy(head[k].sph, by_stage[k]->sph, sizeof head[k].sph);
    const Code* fs_head = by_stage[1] ? &head[1] : nullptr;
    const Code* tcs_head = by_stage[3] ? &head[3] : nullptr;
    const Code* tes_head = by_stage[4] ? &head[4] : nullptr;
    const uint64_t key = by_stage[5] ? by_stage[5]->key
                         : by_stage[7] ? mesh_key(by_stage[6] ? &head[6] : nullptr, head[7], fs_head, nullptr, color_types)
                                       : graphics_key(head[0], fs_head, tcs_head, tes_head, attributes, color_types);
    if (key_out) *key_out = key;
    bool have;
    {
        std::lock_guard lk(disk_mu);
        have = disk_records.count(key) != 0;
    }
    if (have) return nullptr;
    Code code[8];
    for (int k = 0; k < 8; k++)
        if (by_stage[k]) {
            code[k] = stage_of_seed(*by_stage[k]);
            if (!code[k].ok) return st_failed++, nullptr;
        }
    auto blank = std::make_unique<NvnState>();
    blank->nvattr = 16;
    std::memcpy(blank->vattr, attributes, sizeof blank->vattr);
    auto p = std::make_unique<Program>();
    p->key = key;
    p->compute = by_stage[5] != nullptr;
    p->mesh = by_stage[7] != nullptr;
    if (p->mesh)
        translate_mesh_into(*p, *blank, by_stage[6] ? &code[6] : nullptr, code[7], nullptr, by_stage[1] ? &code[1] : nullptr, color_types);
    else if (p->compute) {
        seed_cs_control = seed.blob.data() + by_stage[5]->control;
        translate_into(*p, *blank, nullptr, nullptr, &code[5], color_types);
        seed_cs_control = nullptr;
    } else
        translate_into(*p, *blank, &code[0], by_stage[1] ? &code[1] : nullptr, nullptr,
                       by_stage[3] ? &code[3] : nullptr, by_stage[4] ? &code[4] : nullptr, color_types);
    return p;
}

/// The attribute types a vertex stage is taken to be drawn with, by its integer_inputs (passed: and integers where it only passes one
/// on). False: all float
bool integer_attributes(const uint16_t integers[3], bool passed, uint32_t vattr[16]) {
    const uint32_t plain = integers[0] | (passed ? integers[2] : 0), with_sign = integers[1];
    std::memset(vattr, 0, 16 * sizeof *vattr);
    for (int g = 0; g < 16; g++) {
        nvn_va_st a{};
        a.fmt = plain >> g & 1 ? NVN_FORMAT_RGBA8UI : NVN_FORMAT_RGBA16I;
        if ((plain | with_sign) >> g & 1) std::memcpy(&vattr[g], &a, 4);
    }
    return (plain | with_sign) != 0;
}
/// A graphics program by its stages' keys and headers alone, as stage_compose takes it
struct SeedHeads {
    Code code[8];
    const Code* by_stage[8]{};
    uint32_t vattr[16]{};
    bool either = false;   // (its vertex stage passes attributes on that may be integers)
    void take(uint32_t stage, uint64_t key, const uint8_t* sph) {
        Code& c = code[stage & 7];
        c.key = key;
        std::memcpy(c.sph, sph, sizeof c.sph);
        by_stage[stage & 7] = &c;
    }
    bool read(size_t i, bool passed) {
        for (const uint32_t n : seed.programs[i]) {
            const SeedStage& st = seed.stages[n];
            if (!st.end) return false;
            take(st.stage, st.key, st.sph);
        }
        return inputs(passed);
    }
    /// The vertex inputs it is drawn with. False: not a graphics program, or its vertex stage is not in the store
    bool inputs(bool passed) {
        static const uint8_t no_types[8]{};
        std::memset(vattr, 0, sizeof vattr);
        if (!by_stage[0] || by_stage[5] || by_stage[7]) return false;
        const auto it = stage_store.index.find(stage_id(code[0], 0, vattr, no_types));
        if (it == stage_store.index.end()) return false;
        const uint16_t integers[3] = {it->second.integers[0], it->second.integers[1], it->second.integers[2]};
        either = integers[2] != 0;
        integer_attributes(integers, passed, vattr);
        return true;
    }
    std::unique_ptr<Program> compose(uint32_t* patch) const {
        static const uint8_t no_types[8]{};
        auto p = std::make_unique<Program>();
        std::vector<std::vector<uint32_t>> kept;
        p->key = graphics_key(code[0], by_stage[1], by_stage[3], by_stage[4], vattr, no_types);
        if (!stage_compose(*p, by_stage, vattr, no_types, kept) || !make_modules(*p, kept)) return nullptr;
        *patch = by_stage[3] ? (uint32_t)header_of(code[3]).common2.threads_per_input_primitive : 0;
        p->ready.store(true, std::memory_order_release);
        return p;
    }
};
/// Each shader library a program of the seed needs, once: a library is its stages and the whole program's descriptors, the pipeline layout
/// being of both parts
std::vector<SeedLibrary> seed_libraries() {
    static const uint8_t no_types[8]{};
    std::vector<SeedLibrary> out;
    std::unordered_set<uint64_t> have;
    for (size_t i = 0; i < seed.programs.size(); i++)
        for (int passed = 0; passed < 2; passed++) {
            SeedHeads h;
            if (!h.read(i, passed != 0) || (passed && !h.either)) break;
            uint64_t ids[5]{}, layouts[5]{};
            bool whole = true;
            for (const int k : {0, 1, 3, 4}) {
                if (!h.by_stage[k]) continue;
                const auto it = stage_store.index.find(stage_id(*h.by_stage[k], k, h.vattr, no_types));
                if (it == stage_store.index.end()) { whole = false; break; }
                ids[k] = it->first, layouts[k] = it->second.layout;
            }
            if (!whole) break;
            const uint64_t front[4] = {ids[0], ids[3], ids[4], layouts[1]}, back[4] = {ids[1], layouts[0], layouts[3], layouts[4]};
            const auto add = [&](const uint64_t (&of)[4], bool fragment) {
                if (const uint64_t id = hash_bytes(of, sizeof of); have.insert(id).second) out.push_back({id, (uint32_t)i, fragment, passed != 0});
            };
            add(front, false);
            if (ids[1]) add(back, true);
        }
    for (size_t i = 0; i < seed.programs.size(); i++) {
        if (!seed_is_mesh(i)) continue;
        Code code[8];
        const Code* by_stage[8]{};
        for (const uint32_t n : seed.programs[i]) {
            const SeedStage& st = seed.stages[n];
            code[st.stage & 7].key = st.key;
            std::memcpy(code[st.stage & 7].sph, st.sph, sizeof st.sph);
            by_stage[st.stage & 7] = &code[st.stage & 7];
        }
        const uint64_t key = mesh_key(by_stage[6], code[7], by_stage[1], nullptr, no_types);
        for (const bool fragment : {false, true})
            if (!fragment || by_stage[1]) out.push_back({key + fragment, (uint32_t)i, fragment, false, key});
    }
    return out;
}
/// The library's program put together from the stage store, its modules yours (null: a stage of it is not there). patch: its patches'
/// control points, 0: not tessellated
std::unique_ptr<Program> seed_compose(const SeedLibrary& l, uint32_t* patch) {
    SeedHeads h;
    return h.read(l.program, l.passed) ? h.compose(patch) : nullptr;
}
std::function<void()> program_borrow(const nvn_prog& g, std::function<void(Program& p, uint32_t patch)> fn) {
    static std::mutex mu;
    static std::unordered_set<uint64_t> seen;
    if (!stage_store_open()) return nullptr;
    const auto h = std::make_shared<SeedHeads>();
    std::vector<uint8_t> area;
    uint64_t all = 0;
    for (uint32_t i = 0; i < g.nstage && i < 6; i++) {   // (as read_code and parse_code, without the code itself)
        uint8_t ctl[kControlSize], sph[sizeof h->code[0].sph]{};
        uint32_t end = 0, len;
        uint16_t stage;
        if (!g.sd[i].control || !g.sd[i].data || !host->gpu_read(g.sd[i].control, ctl, sizeof ctl) || !control_end(ctl, &end)) return nullptr;
        area.resize(end);
        if (!host->gpu_read(g.sd[i].data, area.data(), end)) return nullptr;
        std::memcpy(&len, ctl + 0x38, 4), std::memcpy(&stage, ctl + 0x56, 2);
        if (stage == 5) return nullptr;   // (compute: its pipeline is in the driver's cache)
        if (len <= kAmpereHeader + 16) continue;
        std::memcpy(sph, area.data(), std::min<size_t>(sizeof sph, end));
        h->take(stage, code_key(ctl, area.data(), end), sph);
        all = hash_bytes(&h->code[stage & 7].key, 8, all + stage);
    }
    {
        std::lock_guard lk(mu);
        if (!seen.insert(all).second) return nullptr;
    }
    return [h, fn = std::move(fn)] {
        static const uint8_t no_types[8]{};
        if (h->by_stage[7])
            return program_cache_borrow(mesh_key(h->by_stage[6], h->code[7], h->by_stage[1], nullptr, no_types), [&](Program& p) { fn(p, 0); });
        for (int passed = 0; passed < 2; passed++) {
            uint32_t patch = 0;
            if (!h->inputs(passed != 0) || (passed && !h->either)) return;
            if (const std::unique_ptr<Program> p = h->compose(&patch)) fn(*p, patch), program_drop(*p);
        }
    };
}
size_t seed_stage_count() { return seed.stages.size(); }
/// Seed stage i, a graphics one, translated alone for the stage store: how many were kept (a vertex stage that takes integers from its
/// vertices is made for those as well), -1: it does not translate
int seed_stage(size_t i) {
    static const uint8_t no_types[8]{};
    const SeedStage& st = seed.stages[i];
    const int k = (int)st.stage;
    if (!st.end || (k != 0 && k != 1 && k != 3 && k != 4)) return 0;
    const Code code = stage_of_seed(st);
    if (!code.ok) return -1;
    if (k == 4 && !code.tess_mode) return 0;   // (its domain is the draw's to say)
    auto blank = std::make_unique<NvnState>();
    blank->nvattr = 16;
    uint16_t integers[3]{};
    int made = 0;
    const auto run = [&] {
        Program p;
        std::vector<std::vector<uint32_t>> spirv;
        p.key = st.key;
        seed_capture = &spirv;
        vertex_integers = made ? nullptr : &integers;
        translate_into(p, *blank, k == 0 ? &code : nullptr, k == 1 ? &code : nullptr, nullptr, k == 3 ? &code : nullptr, k == 4 ? &code : nullptr,
                       no_types);
        seed_capture = nullptr, vertex_integers = nullptr;
        const bool ok = !p.failed && !spirv.empty();
        if (ok) made += stage_store_put(stage_id(code, k, blank->vattr, no_types), p, spirv[0], integers);
        drop_modules(p);
        return ok;
    };
    if (!run()) return -1;
    for (int v = 0; k == 0 && v < (integers[2] ? 2 : 1); v++)
        if (integer_attributes(integers, v != 0, blank->vattr)) run();
    return made;
}

bool seed_is_compute(size_t i) {
    for (const uint32_t k : seed.programs[i])
        if ((seed.stages[k].stage & 7) == 5) return true;
    return false;
}

bool seed_is_mesh(size_t i) {
    for (const uint32_t k : seed.programs[i])
        if ((seed.stages[k].stage & 7) == 7) return true;
    return false;
}

// (afterglow) The seed's compute programs, each with its texture variants. A program's texture questions are answered in play by the
// textures bound (Program::answers), which nothing before the game knows; the questions themselves are few, so each is tried with every
// answer it can get, and an answer that changes the SPIR-V makes a variant. Variants of two answers and more are taken fewest first, up
// to cap: one of them is the variant play makes, which still_valid then finds kept. All go to afterglow_programs.bin, as play keeps them,
// and each new one is given to made (its modules live until it returns)
SeedVariants seed_compute(size_t i, size_t cap, const std::function<void(Program&)>& made) {
    static const uint8_t no_types[8]{};
    SeedVariants r;
    const SeedStage* cs = nullptr;
    for (const uint32_t k : seed.programs[i])
        if ((seed.stages[k].stage & 7) == 5) cs = &seed.stages[k];
    if (!cs || !cs->end) return r;
    // (the variants kept already, by play or an earlier prepare: the others are
    // still asked for, as a kept base says nothing of them)
    std::unordered_set<uint64_t> variants;
    {
        std::lock_guard lk(disk_mu);
        if (auto it = disk_records.find(cs->key); it != disk_records.end())
            for (const DiskRecord& d : it->second) {
                std::vector<uint8_t> data(d.size);
                _fseeki64(disk_in, d.at, SEEK_SET);
                if (fread(data.data(), 1, d.size, disk_in) != d.size) continue;
                Reader rd{data.data(), data.data() + data.size()};
                Program q;
                rd.get<uint32_t>();
                rd.list(q.answers);
                if (!rd.bad) variants.insert(answers_hash(q));
            }
    }
    const size_t had = variants.size();
    const Code code = stage_of_seed(*cs);
    if (!code.ok) return st_failed++, r.failed = true, r;
    auto blank = std::make_unique<NvnState>();
    blank->nvattr = 16;
    seed_cs_control = seed.blob.data() + cs->control;
    struct Reset { ~Reset() { seed_cs_control = nullptr, forced = nullptr, seed_capture = nullptr; } } reset;
    Forced f;
    uint32_t count = 0, end = 0;
    f.lo = compute_ssbo_table(*blank, &count, &end) + 16 * count;   // (the texture handles follow the storage buffers)
    f.hi = end;
    struct Try {
        std::unique_ptr<Program> p;
        std::vector<std::vector<uint32_t>> spirv;
        std::vector<std::pair<uint32_t, uint8_t>> asked;
    };
    const auto run = [&](std::map<std::pair<uint32_t, uint8_t>, uint8_t> want) {
        Try t;
        f.asked.clear();
        f.want = std::move(want);
        t.p = std::make_unique<Program>();
        t.p->key = cs->key;
        t.p->compute = true;
        forced = &f, seed_capture = &t.spirv;
        translate_into(*t.p, *blank, nullptr, nullptr, &code, no_types);
        forced = nullptr, seed_capture = nullptr;
        t.asked = f.asked;
        return t;
    };
    const auto drop = [](Try& t) {
        for (Stage& st : t.p->stages)
            if (st.module) inline_later_forget(st.module), vkDestroyShaderModule(dev.device, st.module, nullptr), st.module = VK_NULL_HANDLE;
    };
    std::vector<Try> kept;
    kept.push_back(run({}));
    if (kept[0].p->failed) return drop(kept[0]), r.failed = true, r;
    const auto base_asked = kept[0].asked;
    const auto base_spirv = kept[0].spirv;
    r.questions = base_asked.size();
    // each question alone: the answers that change the SPIR-V
    std::vector<std::vector<uint8_t>> options(base_asked.size());
    for (size_t q = 0; q < base_asked.size(); q++) {
        const uint8_t kind = base_asked[q].second, plain = kind ? 0 : (uint8_t)Shader::TextureType::Color2D;
        for (uint8_t a = 0; a < (kind ? 2 : 9); a++) {
            if (a == plain) continue;
            Try t = run({{base_asked[q], a}});
            if (!t.p->failed && t.asked == base_asked && t.spirv != base_spirv && kept.size() < cap) {
                options[q].push_back(a);
                kept.push_back(std::move(t));
            } else {
                drop(t);
            }
        }
    }
    // then two answers and more, fewest first
    std::vector<size_t> open;
    for (size_t q = 0; q < options.size(); q++)
        if (!options[q].empty()) open.push_back(q);
    for (size_t n = 2; n <= open.size() && kept.size() < cap; n++) {
        std::vector<size_t> pick(n), choice(n);
        for (size_t k = 0; k < n; k++) pick[k] = k;
        for (;;) {   // (each n of the open questions, each answer of each)
            std::fill(choice.begin(), choice.end(), 0);
            for (;;) {
                if (kept.size() >= cap) break;
                std::map<std::pair<uint32_t, uint8_t>, uint8_t> want;
                for (size_t k = 0; k < n; k++) want[base_asked[open[pick[k]]]] = options[open[pick[k]]][choice[k]];
                Try t = run(std::move(want));
                if (!t.p->failed && t.asked == base_asked) kept.push_back(std::move(t));
                else drop(t);
                size_t k = 0;
                while (k < n && ++choice[k] == options[open[pick[k]]].size()) choice[k++] = 0;
                if (k == n) break;
            }
            if (kept.size() >= cap) break;
            size_t k = n;
            while (k > 0 && pick[k - 1] == open.size() - n + k - 1) k--;
            if (k == 0) break;
            pick[k - 1]++;
            for (size_t j = k; j < n; j++) pick[j] = pick[j - 1] + 1;
        }
    }
    r.capped = kept.size() >= cap;
    for (Try& t : kept) {
        if (variants.insert(t.p->variant).second) {
            program_cache_save(*t.p, t.spirv), r.variants++;
            if (made) made(*t.p);
        }
        drop(t);
    }
    r.kept = had && !r.variants;
    return r;
}


/// RX_VK_STATE_LIST_TESS=1 (off by default): the state list makes tessellated programs too. Their third and fourth code keys are the
/// tessellation stages (program_pick); they were taken for a mesh program's task and header-only stage, and the record left for play
bool state_list_tess_on() {
    static const bool on = getenv("RX_VK_STATE_LIST_TESS") && atoi(getenv("RX_VK_STATE_LIST_TESS")) != 0;
    return on;
}
/// The seed's stages with these code keys, by NVN stage; false: one is not in the seed, or not what its place says
static bool seed_stages_of(const uint64_t code[4], bool mesh, const SeedStage* by_stage[8]) {
    const bool tess = !mesh && state_list_tess_on();
    const int want[4] = {mesh ? 7 : 0, 1, mesh ? 6 : tess ? 3 : -1, tess ? 4 : -1};
    for (int k = 0; k < 4; k++) {
        if (!code[k]) continue;
        const auto it = seed.index.find(code[k]);
        if (want[k] < 0 || it == seed.index.end()) return false;
        const SeedStage& st = seed.stages[it->second];
        if ((int)(st.stage & 7) != want[k]) return false;
        by_stage[want[k]] = &st;
    }
    return by_stage[want[0]] && !by_stage[3] == !by_stage[4];   // (a patch pipeline needs both tessellation stages)
}

/// (afterglow) a program of the pipeline state list (vk_draw.cpp): by its stages' code keys (graphics: vertex, fragment, and the
/// tessellation stages; mesh: mesh, fragment, task), as the seed holds them, and the vertex input and colour output types it was drawn with
std::unique_ptr<Program> seed_program_of(const uint64_t code[4], bool mesh, const uint32_t attributes[16], const uint8_t color_types[8],
                                         uint64_t* key_out) {
    *key_out = 0;
    const SeedStage* by_stage[8]{};
    if (!seed_stages_of(code, mesh, by_stage)) return nullptr;
    return seed_translate(by_stage, attributes, color_types, key_out);
}
const Program* seed_variant_of(const uint64_t code[4], bool mesh, const uint32_t attributes[16], const uint8_t color_types[8],
                               const std::vector<uint8_t>& questions, const std::vector<Program::Answer>& answers) {
    const SeedStage* by_stage[8]{};
    if (!seed_stages_of(code, mesh, by_stage)) return nullptr;
    Code code_of[8];
    for (int k = 0; k < 8; k++)
        if (by_stage[k]) {
            code_of[k] = stage_of_seed(*by_stage[k]);
            if (!code_of[k].ok) return nullptr;
        }
    const Code* fs = by_stage[1] ? &code_of[1] : nullptr;
    const Code* tcs = by_stage[3] ? &code_of[3] : nullptr;
    const Code* tes = by_stage[4] ? &code_of[4] : nullptr;
    auto blank = std::make_unique<NvnState>();
    blank->nvattr = 16;
    std::memcpy(blank->vattr, attributes, sizeof blank->vattr);
    auto p = std::make_unique<Program>();
    p->key = mesh ? mesh_key(by_stage[6] ? &code_of[6] : nullptr, code_of[7], fs, nullptr, color_types)
                  : graphics_key(code_of[0], fs, tcs, tes, attributes, color_types);
    p->mesh = mesh && dev.mesh_shader;   // (as play makes it, mesh_program_locked: a fallback one is an ordinary graphics pipeline)
    p->fallback = mesh && !dev.mesh_shader;
    if (mesh && !dev.mesh_shader && !dev.mesh_fallback) return nullptr;
    std::memcpy(p->codes, code, sizeof p->codes);
    questions_in = &questions, questions_at = 0, answers_in = &answers;
    struct Reset { ~Reset() { questions_in = nullptr, answers_in = nullptr; } } reset;
    if (mesh) translate_mesh_into(*p, *blank, by_stage[6] ? &code_of[6] : nullptr, code_of[7], nullptr, fs, color_types);
    else translate_into(*p, *blank, &code_of[0], fs, nullptr, tcs, tes, color_types);
    if (p->failed) return nullptr;
    std::lock_guard lk(shader_mu);
    auto& variants = programs[p->key];
    for (auto& v : variants)
        if (v->variant == p->variant && v->mesh == p->mesh && v->fallback == p->fallback && v->ready.load(std::memory_order_acquire) &&
            !v->failed) {
            for (Stage& st : p->stages)
                if (st.module) inline_later_forget(st.module), vkDestroyShaderModule(dev.device, st.module, nullptr);
            return v.get();
        }
    variants.push_back(std::move(p));
    return variants.back().get();
}

const Program* program_find(uint64_t key, uint64_t variant) {
    std::lock_guard lk(shader_mu);
    auto it = programs.find(key);
    if (it == programs.end()) return nullptr;
    for (auto& p : it->second)
        if (p->variant == variant && p->ready.load(std::memory_order_acquire) && !p->failed) return p.get();
    return nullptr;
}

void shader_stats(int64_t* translated, int64_t* failed) {
    static int64_t hits_logged;
    if (st_cache_hits.load() >= hits_logged + 500) logf("vk: %lld programs from the program cache", (long long)(hits_logged = st_cache_hits.load()));
    *translated = st_translated, *failed = st_failed;
}
double shader_translate_ms() {
    return st_translate_ns.load() / 1e6;
}

void program_released(const nvn_prog* p) {
    if (!p) return;
    std::lock_guard lk(shader_mu);
    codes.erase(p->serial);
}

} // namespace agvk
