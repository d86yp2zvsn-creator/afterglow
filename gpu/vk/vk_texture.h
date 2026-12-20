// Textures (vk_texture.cpp): one VkImage per texture storage, with every level and layer, the way the GPU sees the
// game's memory. Draws sample views of it, passes render into views of one level and layer, copies and clears
// address it by level and layer. Replaces the first version's image per level and layer (vk_image.cpp), which could
// not sample arrays, cube maps, 3D textures or mip chains.
//
// After totk-pc-recomp's runtime/vk_texture.c (MIT): images keyed by storage address plus descriptor, uploads on first
// use and again when the CPU wrote the storage (page write generations, vk_memory.cpp), no re-upload once the GPU
// wrote the image (it is the content then), every image in GENERAL layout. ASTC, which desktop NVIDIA GPUs do not
// sample, is decoded on the GPU from its block-linear storage by Eden's decoder (host_shaders/astc_decoder.comp,
// with the Switch 2 GOB swizzle); other formats are unswizzled on the CPU straight into the staging memory.
#pragma once

#include <string>
#include <cstdint>
#include <source_location>
#include <unordered_map>
#include <vector>

#include "vk_internal.h"

namespace agvk {

struct Texture {
    VkImage image = VK_NULL_HANDLE;
    VmaAllocation allocation = nullptr;
    VkFormat format = VK_FORMAT_UNDEFINED;   // the image's own format (views may be others of its class)
    VkImageType type = VK_IMAGE_TYPE_2D;
    VkImageAspectFlags aspect = VK_IMAGE_ASPECT_COLOR_BIT;
    VkImageUsageFlags usage = 0;
    uint32_t width = 1, height = 1, depth = 1, levels = 1, layers = 1;   // the image's (after skip)
    uint32_t skip = 0;        // top levels of the texture left out (huge textures: RX_VK_TEX_MAX_DIM, _MAX_MB)
    // (a huge array kept whole as a sparse resident image instead: each layer gets device memory when it is first
    // written, so only what the game streams in costs VRAM. MKW's terrain arrays, 8192 x 8192 x 68 BC6H: 5.8 GB
    // each, written by the GPU's copies into level 0, which a texture with its top level left out lost)
    bool sparse = false;
    std::vector<std::vector<uint8_t>> tiles;    // (per layer and level: which of its sparse blocks have memory)
    std::vector<uint8_t> tail_bound;            // (per layer, or [0] with SINGLE_MIPTAIL: its mip tail has memory)
    std::vector<VkDeviceMemory> sparse_chunks;  // (the device memory blocks are taken from, 64 MB at a time)
    VkDeviceSize chunk_used = 0;
    VkSparseImageMemoryRequirements sparse_req{};
    uint32_t sparse_type = 0;
    VkDeviceSize sparse_align = 0;
    VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT;
    bool cube = false;        // CUBE_COMPATIBLE
    bool astc = false;        // ASTC blocks decoded into RGBA8 (block_w x block_h)
    bool bc = false;          // (and kept as BC3: big ones, re-encoded on the GPU after decoding; vk_texture.cpp)
    bool bc_resized = false;  // (afterglow-amd: its BC3 image is a resized copy, uneven block levels on AMD; vk_texture.cpp)
    int block_w = 1, block_h = 1, bpb = 0;   // the storage's blocks
    // the game's texture
    uint64_t gpu = 0, guest = 0, guest_size = 0;   // storage (GPU address, guest address, bytes)
    nvn_texdesc d{};
    nvn_texlayout L{};
    int nvn_format = 0;       // the format it was made for
    // contents
    bool uploaded = false;    // from guest memory, as of upload_gen
    uint32_t upload_gen = 0;
    uint64_t map_sig = 0;     // (a texture in a virtual pool: its pages' mapping when last uploaded)
    std::vector<uint64_t> page_map;   // (and each 64 KB page's guest address then: what a remap changed)
    struct Run { uint64_t off, guest, n; };   // (and its storage as runs of contiguous guest memory)
    std::vector<Run> runs;
    uint32_t runs_maps_gen = ~0u;             // (the GPU mappings' generation the runs were made at)
    bool gpu_written = false; // the GPU rendered, copied or stored into it: the image is the content
    bool only_cleared = false; // (afterglow) all the GPU did was clear it: what the CPU writes after still counts (a font cache's glyphs)
    uint32_t gpu_gen = 0;     // (the memory generation when the GPU last wrote it: CPU writes after it are taken)
    bool released = false;    // its texture was finalized after the GPU wrote it: CPU writes count again
    uint32_t release_gen = 0;
    uint64_t gpu_wrote_seen = 0;   // (the newest finished GPU write into its storage it was uploaded after)
    uint64_t last_written = 0;     // (the frame the GPU last wrote it: a render target, each frame it is used)
    uint64_t first_written = 0;    // (the frame its GPU contents began: written in that frame alone, a table the game baked)
    uint64_t verify_hash = 0;      // (RX_VK_VERIFY_DIM: its guest memory's hash when last uploaded)
    uint32_t checked_epoch = 0;
    uint64_t unit_checked = 0;   // (RX_VK_UNITS: the unit that last found its memory unwritten)
    uint64_t upload_value = 0;   // (the submission its last upload was recorded in, and the parallel replay's segment
    uint64_t upload_seg = 0;     // that recorded it: one before it in the stream uploads it again)
    uint64_t last_frame = 0;  // the present it was last used in (the cache's age)
    uint64_t first_render_frame = 0;   // the present it was first rendered into in (0: never)
    uint64_t last_value = 0;  // the timeline value of the last submission that used it
    uint64_t write_seq = 0;   // (afterglow) the GPU's writes recorded into it: a copy of its texels is of one of them
                              // (RX_VK_READ_TEXELS_ASYNC: vk_texture.cpp, texture_flush_from_ring)
    uint64_t bytes = 0;       // device memory it holds (the texels', or a sparse image's chunks)
    uint64_t pad = 0;         // (what the allocator gave it beyond that: padding and alignment; counted in the budget with bytes)
    uint32_t id = 0;          // (its creation number: diagnostics tell images at one address apart)
    uint64_t first_seen = 0;  // (the present it was made at)
    uint64_t owned_frame = 0; // (the present its storage was last noted as render targets' (gpu_owned))
    uint64_t prev_render_frame = 0;   // (the present it was rendered into before owned_frame's: RX_VK_PIPE_SKIP_RECENT)
    uint32_t key_layout = 0, key_cls = 0;   // (the key's storage layout and format class)
    bool vw_listed = false;   // (in the list of GPU-written textures of virtual pools: texture_flush_to_guest)
    // (RX_VK_TEX_WARM: made at a recording's start as a guess at what its draws would want. Nothing touched it yet:
    // RX_VK_TEX_WARM_FREE gives it back at the next present when no draw used it)
    bool speculative = false;
    std::unordered_map<uint64_t, VkImageView> views;
};

/// Makes texels [x, x + w) x [y, y + h) of level `level`, layers [first, first + count), of a sparse texture resident
/// (device memory bound to the sparse blocks they fall in) before anything writes them; true when they are (always,
/// for a texture that is not sparse). Without a rectangle: all of those layers, every level.
bool texture_resident(Texture* tex, uint32_t level, uint32_t first, uint32_t count, uint32_t x, uint32_t y, uint32_t w,
                      uint32_t h);
bool texture_resident(Texture* tex, uint32_t first, uint32_t count);
void texture_resident_queue(Texture* tex, uint32_t level, uint32_t layer, uint32_t x, uint32_t y, uint32_t w, uint32_t h);
void texture_resident_flush(Texture* tex);
/// What the replay's recording is: the main command buffer, and the one uploads and new images' layout changes go to
/// (submitted right before it, so nothing has to end a render pass for them)
void texture_begin_recording(VkCommandBuffer upload_cmd, uint64_t value);
void texture_begin_unit(VkCommandBuffer upload_cmd, bool begun);   // (RX_VK_UNITS: this thread's alone, nothing of the submission's)
bool texture_unit_uploads();
void texture_unit_touch(Texture* tex);   // (RX_VK_UNITS: a texture a unit samples, checked and uploaded at its submit)
void texture_cleared(Texture* tex);      // (a transfer clear of it: written, and only cleared when nothing else was drawn)
/// true when anything was recorded into the upload command buffer since texture_begin_recording
bool texture_uploads_recorded();
/// Drains any images created by unit threads into the recording's upload command buffer
void texture_drain_image_inits();
/// The recording's upload command buffer, to record into (its first use orders it after the work before)
VkCommandBuffer upload_command_buffer();
/// A copy of an RGBA8 region (decoded ASTC kept as RGBA8) into a texture kept as BC3: through the encoder
bool texture_copy_into_bc(VkCommandBuffer cmd, Texture* src, uint32_t src_level, uint32_t src_layer, int sx, int sy,
                          Texture* dst, uint32_t dst_level, uint32_t dst_layer, int dx, int dy, uint32_t w, uint32_t h,
                          uint32_t layers);
/// A texture already found used again (its age, and its contents from guest memory when written since: texture_get's
/// second half)
Texture* texture_touch(Texture* tex, bool for_sampling);
/// texture_touch without the lock where it has nothing more to do (its contents up to date for this submission):
/// false when the full texture_touch is needed
bool texture_touch_quick(Texture* tex, bool for_sampling);
/// Whether texture_written and texture_rendered would change nothing this frame (a parallel replay: no lock then)
bool texture_marked(const Texture* tex);
/// The parallel replay's segment this thread records (its order in the submission; uploads and mirror syncs a later
/// segment made are made again by an earlier one that needs them, as each segment's uploads precede it)
void texture_set_segment(uint64_t seg);
uint64_t texture_segment();
/// Changes with every submission (a texture touched in it is not checked again in it)
uint32_t texture_epoch();
/// Changes whenever a texture is destroyed (pointers to textures kept elsewhere go stale)
uint64_t texture_destroy_generation();
/// The texture an NVN texture's storage is (made and uploaded at first use, uploaded again when the CPU wrote its
/// storage since). null for formats and targets that have no image (buffers, unknown formats).
Texture* texture_get(const nvn_tex* t, bool for_sampling);
Texture* texture_find(const nvn_tex* t);   // (the one texture_get returns, if made: none made, none touched)
/// Newest submission value across all textures sharing this GPU address
uint64_t texture_last_value_at(uint64_t gpu);
/// (RX_VK_ROSTER_PROBE_SRC=<0xADDR>) The newest live texture at this GPU address (null: none)
Texture* texture_at_gpu(uint64_t gpu);
/// (RX_VK_ROSTER_PROBE_SRC=auto) The most recently used large cube / square power-of-two colour target: a reflection source
Texture* texture_pick_reflection();
/// A view of it: the view's levels and layers (all when v is null), as view_type, in the view's format
/// (attachment: one level, one layer; storage: one level, every layer, in a storage-capable format)
enum class ViewUse { Sample, Attachment, Storage };
VkImageView texture_view(Texture* tex, const nvn_tex* t, const nvn_view* v, VkImageViewType view_type, ViewUse use,
                         VkFormat* format_out = nullptr, VkFormat force_format = VK_FORMAT_UNDEFINED);
/// The view format an NVN texture and view sample / render in
int view_nvn_format(const nvn_tex* t, const nvn_view* v);
/// The level and layer a view starts at (the texture's levels)
unsigned view_level(const nvn_view* v);
/// The image level of a texture level (the levels a texture left out read as its first)
unsigned image_level(const Texture* tex, unsigned level);
unsigned view_layer(const nvn_view* v);
/// The GPU wrote it (in the submission being recorded)
void texture_written(Texture* tex);
/// The GPU writes [gpu, gpu + size) in the submission being recorded (a storage buffer, a buffer copy): textures over
/// it are uploaded again from guest memory once that submission is done
void texture_gpu_wrote(uint64_t gpu, uint64_t size);
/// The program the replay draws or dispatches with next (RX_VK_WATCH_TEX / RX_VK_WATCH_DIM logs name it)
void texture_watch_prog(uint64_t prog);
/// A pass renders into it (first_render_frame)
void texture_rendered(Texture* tex);
/// The presents so far (the frame number textures are aged by)
uint64_t texture_frame_no();
/// A texel buffer view over guest memory (texture targets of NVN_TEXTURE_TARGET_BUFFER, and image buffers)
VkBufferView texel_buffer_view(const nvn_tex* t, const nvn_view* v, bool storage);
/// The texture whose image was rendered for the window (present): t's own, or one rendered at its storage
Texture* texture_for_present(const nvn_tex* t);
/// Ages the cache by one present; images nothing used for a while go, after the work that last read them
void texture_frame(uint64_t completed_value);
void texture_released(const nvn_tex* t);
/// (diagnostics: what guest memory holds of a texture's storage now, level by level, logged)
void texture_log_guest(const Texture* t);
/// (diagnostics, the replay's lock held) the textures the GPU wrote in [gpu, gpu + size), appended to out
void texture_describe_written(uint64_t gpu, uint64_t size, std::string& out);
/// (a host hook's fast check, any thread) whether a texture the GPU wrote may lie in virtual pages [gpu, gpu + size)
bool texture_gpu_written_in(uint64_t gpu, uint64_t size);
/// Textures the GPU wrote in [gpu, gpu + size) read back and written into their memory, block linear, as the GPU
/// would have left them there: before those virtual pages are unmapped or remapped (the work recorded before is
/// submitted; the replay's lock held). How many were.
int texture_flush_to_guest(uint64_t gpu, uint64_t size, bool own_small = false);
/// (afterglow; WriteTexels, before its CPU write; the replay's lock held, the work that used the texture done) the image of
/// `t` the GPU wrote (a clear, a draw, a copy), when `flush`: read back and written into its memory, block linear, as the
/// console has it there all along, so the upload after the write keeps it (1; -1 when that failed). Without `flush`, or
/// for one that cannot be (ASTC kept as BC3, sparse, over 16 MB ...): only logged (0, as for one the GPU did not write)
/// (afterglow; WriteTexels / ReadTexels before a CPU access; the replay's lock held, the work that used the texture done)
/// the image of `t` the GPU wrote, when `flush`: read back and written into its memory first (1; -1 when that failed).
/// Without `flush`, or for one that cannot be (ASTC kept as BC3, sparse, over 16 MB ...): only logged (0).
int texture_flush_for_cpu(const nvn_tex* t, bool flush, bool read);
/// (afterglow, RX_VK_RECLEAR_TAKE=1) a whole-texture colour clear just went into `t` (clear_tex, its texture_written done):
/// the CPU's writes into it after are taken over the clear, as after a first clear (only_cleared)
void texture_mark_only_cleared(Texture* t);
/// (afterglow; RX_VK_READ_TEXELS_ASYNC=1, with RX_VK_READ_TEXELS_FLUSH) the texels of `t`, which the GPU wrote, from the
/// copy the submission that wrote them made into the ring, when that submission is done and no later write came: its
/// memory holds them now (1). 0 when there is no such copy yet (the caller does the synchronous read-back instead),
/// -1 when writing them into its memory failed. Nothing is submitted and nothing is waited for.
int texture_flush_from_ring(const nvn_tex* t);
/// (afterglow; RX_VK_READ_TEXELS_ASYNC=1) a recording starts: what the one before noted goes (its command buffer may not
/// be the one that gets the copies)
void texture_async_readback_begin();
/// (afterglow; RX_VK_READ_TEXELS_ASYNC=1) a parallel replay's dry pass noted the submission's writes on the replay thread:
/// they stand across the recordings before its end, the one after the segments (submitted after them), which copies them
void texture_async_readback_hold(bool on);
/// (afterglow; RX_VK_READ_TEXELS_ASYNC=1) a recording ends: one copy per small texture the GPU wrote in it, into its slot
/// in the ring, in `cmd`, in the submission `value` (nothing extra is submitted, nothing is waited for)
void texture_async_readback_end(VkCommandBuffer cmd, uint64_t value);
size_t texture_count();
uint64_t texture_made();
void texture_unswizzle_stats(int64_t* bytes, int64_t* ns);
/// (RX_VK_TEX_PREDECODE) the CPU transforms a worker made ahead and upload() used, the blocks it dropped, and the bytes
/// of the ones it used, since the start
void texture_predecode_stats(int64_t* used, int64_t* dropped, int64_t* bytes);
uint64_t texture_bytes();
/// A full memory barrier (all commands, all accesses): what separates dependent work for now
/// (why: its label in RX_VK_PASS_TIMING's barrier lines; at: its call site, counted by barrier_sites_line)
void full_barrier(VkCommandBuffer cmd, const char* why = "barrier (other)",
                  std::source_location at = std::source_location::current());
/// Full barriers recorded and left out (RX_VK_BARRIER_DEDUPE_OFF=1: none), since the start
void barrier_stats(int64_t* made, int64_t* left_out);
/// RX_VK_GAME_BARRIER_NARROW=1 (default off): the game's nvnCommandBufferBarrier as the barrier its bits ask for
/// (game_barrier_map.h)
bool game_barrier_narrow_on();
/// (the switch on) The game's barrier with these NVN bits, in a command buffer with this recording mode
/// (nvnCommandBufferSetRecordingMode's), recorded narrowed, or left out when the barrier recorded right before it on this
/// command buffer (nothing since) orders all it would: true. false: its bits or mode do not narrow, the caller records the full
/// one (counted as kept full).
bool narrow_barrier(VkCommandBuffer cmd, uint32_t nvn_bits, uint32_t rec_mode);
/// The game's barriers since the start: narrowed and recorded, narrowed and left out, kept full, and of those kept full the ones
/// in a recording mode other than 0 / 3 (all 0 with the switch off)
void game_barrier_stats(int64_t* narrowed, int64_t* left_out, int64_t* kept_full, int64_t* kept_mode);
/// A full barrier that only stands in for the game's ordering (a pass start, a dispatch): with the switch on, left out also
/// when a narrowed game barrier came right before it on this command buffer (nothing since), as on the Switch, where the
/// game's barrier is all that orders there. Otherwise full_barrier.
void order_barrier(VkCommandBuffer cmd, const char* why, std::source_location at = std::source_location::current());
/// The full barriers by call site since the last call, made / left out a frame (frames: presents since then), the
/// busiest first: the stats line's (vk_replay.cpp)
std::string barrier_sites_line(double frames);
/// RX_VK_XFER_BARRIER_GATE=1 (default off) is on (the stats line prints with it; the gate itself also needs par, a dump and
/// a probe off, and RX_VK_BARRIER_DEDUPE_OFF unset)
bool xfer_gate_on();
/// A transfer write of a buffer's guest range [lo, hi) or of an image (its texture id): with the gate off, the full barrier
/// the site recorded before; with it on, one barrier at the first reader instead (vk_transfer_gate.h)
void xfer_barrier(VkCommandBuffer cmd, uint64_t lo, uint64_t hi);
void xfer_image_barrier(VkCommandBuffer cmd, uint64_t image_id);
/// If the gate holds a write and nothing before the reader records a full barrier, record its one TRANSFER_WRITE ->
/// ALL_COMMANDS barrier now
void xfer_gate_flush(VkCommandBuffer cmd);
/// A full barrier in this command buffer subsumes the gate: forget it (counted as absorbed). A barrier in another command
/// buffer orders nothing here, so the gate stays armed for its own
void xfer_gate_absorb(VkCommandBuffer cmd);
/// The gate's armed / flushed / absorbed counts since the start (all 0 with the knob off)
void xfer_gate_stats(int64_t* armed, int64_t* flushed, int64_t* absorbed);
void texture_stats(int64_t* uploads, int64_t* astc_gpu, int64_t* bytes_uploaded);
/// RX_VK_DUMP_TEX: the textures uploaded next written to that folder as PPM (diagnostics)
void texture_read_texels(const nvn_tex* t, unsigned level, unsigned layer0, const NVNcopyRegion* r, uint8_t* dst,
                         uint64_t row, uint64_t img, bool write);

} // namespace agvk
