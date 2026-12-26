// The Vulkan back end's shared state (gpu/vk).
#pragma once

#include <cstdint>
#include <array>
#include <atomic>
#include <mutex>
#include <string>
#include <vector>

#include "vk_loader.h"
#include "vk_api.h"

#if defined(_MSC_VER) && (defined(_M_X64) || defined(_M_IX86))
#include <intrin.h>
#define AFTERGLOW_RDTSC() ((uint64_t)__rdtsc())
#define AFTERGLOW_PAUSE() _mm_pause()
#elif defined(__x86_64__) || defined(__i386__)
#include <x86intrin.h>
#define AFTERGLOW_RDTSC() ((uint64_t)__rdtsc())
#define AFTERGLOW_PAUSE() _mm_pause()
#elif defined(__aarch64__)
static inline uint64_t afterglow_cntvct() { uint64_t v; __asm__ __volatile__("mrs %0, cntvct_el0" : "=r"(v)); return v; }
#define AFTERGLOW_RDTSC() afterglow_cntvct()
#define AFTERGLOW_PAUSE() __asm__ __volatile__("yield")
#endif

typedef struct VmaAllocation_T* VmaAllocation;   // (vk_mem_alloc.h's handle)

namespace agvk {

extern std::vector<std::string> gpu_device_names;
extern const AgVkHost* host;
void logf(const char* fmt, ...);
void queue_flush_locked();   // (vk_replay.cpp, RX_VK_BATCH: held submits out; dev.present_mu held)
void queue_flush();          // (the same, taking dev.present_mu)

// (RX_VK_SUBMIT_DIAG=1) every vkQueueSubmit2 timed, per call and per reason: the submit-coalescing gate's measurement
// (DESIGN_submit_coalesce.md 2.3). Off, the wrapper is one flag test and the same call through the same pointer.
enum SubmitWhy {
    SUBMIT_WHY_RECORDING = 0,   // a game submission's recording (47 a frame with RX_VK_BATCH=0)
    SUBMIT_WHY_CHUNK,           // RX_VK_CHUNK's split (~7.3 a frame)
    SUBMIT_WHY_SEGMENT,         // RX_VK_PARALLEL's segment recording
    SUBMIT_WHY_PRESENT_COPY,    // do_present's copy recording
    SUBMIT_WHY_FRAMEGEN,        // a made frame's recording
    SUBMIT_WHY_SWAP,            // present_image's swapchain blit
    SUBMIT_WHY_BATCH,           // queue_flush_locked (RX_VK_BATCH / RX_VK_SUBMIT_WORKER)
    SUBMIT_WHY_READBACK,        // a texture's write-back for a CPU read
    SUBMIT_WHY_SPARSE,          // a sparse bind's flush
    SUBMIT_WHY_OTHER,           // a one-off setup submit (coopmat import, ...)
    SUBMIT_WHY_COUNT
};
extern bool submit_diag;   // (RX_VK_SUBMIT_DIAG=1; vk_replay.cpp)
VkResult submit_diag_call(VkQueue queue, uint32_t count, const VkSubmitInfo2* si, VkFence fence, int why);   // (when on)
inline VkResult queue_submit2(VkQueue queue, uint32_t count, const VkSubmitInfo2* si, VkFence fence,
                              int why = SUBMIT_WHY_OTHER) {
    if (!submit_diag) return vkQueueSubmit2(queue, count, si, fence);
    return submit_diag_call(queue, count, si, fence, why);
}

struct Device {
    VkInstance instance = VK_NULL_HANDLE;
    VkPhysicalDevice physical = VK_NULL_HANDLE;
    VkPhysicalDeviceProperties props{};
    VkPhysicalDeviceMemoryProperties memory{};
    VkPhysicalDeviceFeatures features{};
    VkDevice device = VK_NULL_HANDLE;
    uint32_t queue_family = 0;
    VkQueue queue = VK_NULL_HANDLE;
    // extensions in use
    bool mesh_shader = false, external_memory_host = false, external_memory_fd = false, dma_buf_import = false, pipeline_library = false,
         graphics_pipeline_library = false, custom_border_color = false, dynamic_state3 = false,
         depth_clip_control = false, null_descriptor = false, index_uint8 = false, push_descriptor = false,
         conditional_rendering = false, provoking_vertex = false, vertex_divisor = false, stencil_export = false, memory_budget = false,
         portability = false,   // (VK_KHR_portability_subset: MoltenVK)
         checkpoints = false,   // (RX_VK_CHECKPOINTS: VK_NV_device_diagnostic_checkpoints)
         buffer_marker = false, // (RX_VK_CHECKPOINTS=1 without the NV extension: VK_AMD_buffer_marker, AMD and Intel)
         device_fault = false,  // (VK_EXT_device_fault: what a lost device faulted on)
         sparse_images = false, // (sparse resident 2D images on the queue: the terrain's huge arrays)
         sparse_buffers = false, // (sparse-bound buffers on the queue: a pool imported as several dma-bufs)
         view_2d_of_3d = false, // (VK_EXT_image_2d_view_of_3d: a 3D texture a 2D sample instruction reads)
         coop_matrix = false,   // (VK_KHR_cooperative_matrix with its feature)
         pipeline_binary = false, // (VK_KHR_pipeline_binary: compiled shader libraries, kept in afterglow_libraries.bin)
         driver_cache_off = false, // (--prepare-shaders: the driver keeps nothing itself, so nothing is built for its cache alone)
         nvidia_driver = false, // (NVIDIA's own driver, not Mesa's NVK)
         native_mma = false;    // (HMMA on it: the cooperative matrix test passed, vk_coopmat.cpp)
    bool pipeline_robustness = false;   // (M4b) VK_EXT_pipeline_robustness: each pipeline states its own bounds-checking
    bool eds3_polygon = false, eds3_clamp = false, eds3_blend = false, eds3_a2c = false;
    bool mesh_fallback = false;   // (afterglow) no VK_EXT_mesh_shader: task and mesh programs as compute shaders (vk_shader.cpp)
    VkPhysicalDeviceVulkan12Features vk12{};
    VkPhysicalDeviceVulkan13Features vk13{};
    VkShaderStageFlags sg32_stages = 0;   // (stages that run at 32 lanes when asked: the size the translated programs assume)
    uint32_t max_push_descriptors = 0;
    // no window (HOS_HEADLESS): presents go to an image of their own, which RX_VK_SHOTS can write out
    bool offscreen = false;
    // the window
    VkSurfaceKHR surface = VK_NULL_HANDLE;
    VkSwapchainKHR swapchain = VK_NULL_HANDLE;
    VkFormat swap_format = VK_FORMAT_UNDEFINED;
    VkExtent2D swap_extent{};
    std::vector<VkImage> swap_images;
    std::vector<VkSemaphore> swap_rendered;   // present waits belong to acquired images, not frame slots
    std::mutex present_mu;   // (the swapchain: presents and resizes)
    std::atomic<uint64_t> swap_resize{0};   // (a new window size, width << 32 | height: the next present makes the swapchain)
};
extern Device dev;

/// A range of guest memory as the GPU sees it: a buffer (an imported pool), the offset in it, and its device address
struct BufferRef {
    VkBuffer buffer = VK_NULL_HANDLE;
    uint64_t offset = 0, size = 0;
    VkDeviceAddress address = 0;
    explicit operator bool() const {
        return buffer != VK_NULL_HANDLE;
    }
};
bool memory_init();                                   // vk_memory.cpp
void memory_cpu_owned(uint64_t guest, uint64_t size);   // (afterglow: words the replay writes on the CPU, left out of write-backs)
void memory_table_begin();                         // (afterglow: a recording's page table changes held back for its upload commands)
bool memory_table_flush();
uint64_t memory_guest_pages();                        // (afterglow: the device address of guest memory's page table, 0: none)
void memory_sync();                                   // (at each submit: pools the game made or let go)
BufferRef gpu_buffer(uint64_t gpu, uint64_t size);   // (empty when no pool holds the range)
/// A range as a binding of the replay sees it: the pool's VRAM mirror when it has one (vk_memory.cpp), else the
/// imported pool. written: the GPU may write it (copied back to guest memory at the submission's end).
BufferRef gpu_buffer_bind(uint64_t gpu, uint64_t size, bool written);
/// (RX_VK_UNITS) the pool holding a range a unit read: in use until this submission is done
void memory_unit_used(uint64_t guest, uint64_t size);
/// Changes when a read binding remembered earlier must be looked up again (a pool left, a mirror was made, a new submission)
uint64_t gpu_bind_stamp();
/// Around each submission's recording: mirrors wanted since the last one are made (begin), what the GPU wrote into
/// mirrors goes back to guest memory (end, outside any pass, before the closing barrier)
void memory_begin_submission();
void memory_sync_mirrors_before_segments();   // (afterglow: vk_memory.cpp)
bool probe_on();                                // (afterglow: vk_draw.cpp, RX_VK_PROBE)
bool probe_serial();
void probe_dump_all(const char* why);
void probe_log(uint64_t frame);
void memory_end_submission(VkCommandBuffer cmd);
/// The game made a memory pool (gpu address, bytes): imported in the background, before it is used
/// RX_VK_CHECKPOINTS: the draws the GPU reached, logged once the device is lost (vk_draw.cpp)
void checkpoints_report();
/// VK_AMD_buffer_marker's buffer, for RX_VK_CHECKPOINTS on a device without the NV checkpoints (vk_draw.cpp)
void buffer_markers_init();
void coopmat_init();   // vk_coopmat.cpp (once the device is made)
/// RX_VK_MOVIE_BOX=1: a pre-rendered film is one quad across the whole target, so an ultrawide screen
/// stretches it. That draw is put in the target's middle 16:9 (vk_draw.cpp) and the present then takes the picture
/// as it comes (vk_replay.cpp). 0 or unset: as before
uint64_t movie_box_program();
/// how many draws the film's box has been applied to (vk_replay.cpp skips the pillarbox only once it fired)
extern std::atomic<uint64_t> movie_box_draws;
/// A marker of another kind of GPU work (m: mirror sync, b: write-back, u: texture upload, g: GPU unswizzle; key: its
/// pool or texture), RX_VK_CHECKPOINTS
void checkpoint_mark(VkCommandBuffer cmd, uint64_t key, char kind);

/// Parallel replay (vk_replay.cpp, RX_VK_PARALLEL): while segments of a submission are recorded on several threads,
/// what they share (textures and their uploads, programs, pipelines, samplers, pools and memory stamps) is used under
/// one lock; the per-draw caches are each thread's own. State that cannot take that lock (the guest page table and a
/// pool's mirror are made and rewritten per submission, not per draw) is only touched when par_active is clear:
/// sync_vmap_pages and memory_rb_refresh return, and a binding defers its mirror to the next submission (vk_memory.cpp)
extern std::atomic<bool> par_active;
extern std::atomic<int64_t> par_lock_wait_ns, par_locks;   // (contention: the time threads waited for it)
std::recursive_mutex& par_mutex();
/// (M4b) Live robustness (VK_EXT_pipeline_robustness): on a capable device the Robust buffers row applies without a
/// restart; on by default, RX_VK_LIVE_ROBUST=0 puts it back on one. Every pipeline states ROBUST_BUFFER_ACCESS_2 or DISABLED
/// (robust_live(), vk_main.cpp).
bool robust_live();
int robust_state();      ///< (live only) 1 bounds-checked buffers, 0 off: what a pipeline made now gets
void robust_fill(VkPipelineRobustnessCreateInfoEXT* r);   ///< (live only) the create info for robust_state()
/// Splice a pipeline's explicit robustness into a create info's pNext (rb is the caller's storage). A no-op unless live.
inline bool robust_chain(VkPipelineRobustnessCreateInfoEXT& rb, const void*& pnext) {
    if (!robust_live()) return false;
    robust_fill(&rb);
    rb.pNext = pnext;
    pnext = &rb;
    return true;
}
void robust_poll();      ///< (vk_replay.cpp, once a frame) picks up the row's change, logs it

int64_t par_now_ns();
// RX_VK_UNITS (vk_replay.cpp): this thread is a game thread translating a command buffer at its EndRecording. It takes
// the locks a parallel replay's thread takes; what only the replay thread may do fails the unit (unit_fail) or throws.
extern thread_local bool tl_unit;
extern thread_local const char* tl_unit_failed;   // (why the unit cannot be used; null: usable so far)
extern thread_local uint64_t tl_unit_id;
inline void unit_fail(const char* why) {
    if (tl_unit && !tl_unit_failed) tl_unit_failed = why;
}
struct UnitAbandon {};   // (thrown where a unit's thread would wait for the replay or the GPU)
[[noreturn]] inline void unit_abandon(const char* why) {
    unit_fail(why);
    throw UnitAbandon{};
}
// What a unit's translation would have changed for the submits after it, in its order: noted there, done at its submit by
// the replay thread (unit_effects_apply), with a sampled texture's check and upload and a written buffer's binding.
struct Texture;
struct UnitEffect {
    enum Kind : uint8_t { Touch, Written, Rendered, Cleared, ClearedWhole, Bind, Wrote, Stamp, Protect, Use } k;
    int bind = 0;             // (Bind: its mirror2::BindKind)
    Texture* tex = nullptr;
    uint64_t a = 0, n = 0;    // (Bind, Wrote: a GPU address; Stamp, Protect: a guest one)
    VkBuffer buffer = VK_NULL_HANDLE;   // (Bind: what the unit bound, and where)
    uint64_t offset = 0;
};
extern thread_local std::vector<UnitEffect> tl_unit_effects;
/// True when this thread translates a unit: e is noted, and the caller leaves it at that
inline bool unit_effect(const UnitEffect& e) {
    if (!tl_unit) return false;
    tl_unit_effects.push_back(e);
    return true;
}
// A unit starts from the queue's state as it stood at its translation. Every piece of state a draw, dispatch, clear or copy
// in it uses that its own command buffer had not set is noted (unit_state_used), and compared at its submit with the state
// the command buffers before it left: another value, and the unit is not used. loose: only perhaps read (a bank bound whole).
struct NvnState;
struct Program;
void unit_state_set(const NvnState& s, const void* field, size_t n);
void unit_state_used(const NvnState& s, const void* field, size_t n, bool loose = false);
bool unit_check_on();   // (RX_VK_UNITS_CHECK)
/// (RX_VK_UNITS_SPANS=1) up to n bytes at a GPU address a unit's thread may read in place; null: ask the host
const uint8_t* unit_span_bytes(uint64_t gpu, uint64_t n);
bool unit_locks_off();   // (RX_VK_UNITS_LOCKS=1: no lock around what a unit's thread only reads or owns)
size_t unit_deps_noted();   // (the pieces of start state the unit being translated has noted)
bool unit_lean();        // (RX_VK_UNITS_LEAN=1: a unit without the work that comes to nothing)
bool unit_flat();        // (RX_VK_UNITS_FLAT=1: a unit's draws with fewer reads, copies and clock calls for the same descriptors)
bool unit_rejoin();      // (RX_VK_UNITS_REJOIN=1: units go on while the replay is behind: vk_replay.cpp UnitsExclusive::let_in)
bool unit_slots_moved();   // (a slot the unit asked about was registered since it asked)
bool unit_mapped(uint64_t gpu);   // (vk_memory.cpp) whether a GPU address is mapped: host->gpu_guest's answer, from the unit's runs
/// (RX_VK_UNITS_CHECK) an answer a unit remembered (was) against one asked anew (now); the first 8 that differ are logged
extern std::atomic<int64_t> st_unit_memo_checked;
void unit_memo_differs(const char* kind, uint64_t key, uint64_t was_a, uint64_t was_b, uint64_t now_a, uint64_t now_b);
inline void unit_memo_check(bool same, const char* kind, uint64_t key, uint64_t was_a, uint64_t was_b, uint64_t now_a, uint64_t now_b) {
    st_unit_memo_checked.fetch_add(1, std::memory_order_relaxed);
    if (!same) unit_memo_differs(kind, key, was_a, was_b, now_a, now_b);
}
// The runs of the virtual pools a unit used (bytes null: unmapped), asked again when the game remapped any page since (unit_stale).
// tl_unit_maps_any: it used some that are not noted, so any remap drops it. RX_VK_UNITS_MAPS=0: not asked, as before
struct UnitMap {
    uint64_t lo = 0, end = 0;
    const uint8_t* bytes = nullptr;
};
extern thread_local std::vector<UnitMap> tl_unit_maps;
extern thread_local bool tl_unit_maps_any;
/// Guest memory read for a unit being translated, noted: read again at its submit, and other bytes drop the unit
bool unit_memory_read(uint64_t gpu, void* dst, uint64_t n);
/// n bytes at off of a uniform binding of kUnitObjectBind bytes, read for a unit: that size is a buffer object the stream's
/// copies rewrite, its memory not final at the EndRecording. From the last copy into it in this recording, or the unit fails
constexpr uint64_t kUnitObjectBind = 0x10000;
bool unit_object_read(uint64_t addr, uint64_t off, void* dst, uint64_t n);
/// (vk_shader.cpp) what a draw or dispatch with p reads of the bound resources and vertex streams
void program_state_used(const NvnState& s, const Program& p);
/// (vk_bank.cpp) the fields behind n bytes of a stage's driver bank (c0, c2)
void bank_state_used(const NvnState& s, int bank, int stage, uint32_t off, uint32_t n, bool loose);
// (vk_bank.cpp) the texture slots the unit being translated asked about, and whether they hold now what they did
void unit_slots_begin();
void unit_slots_end(std::vector<std::pair<int, uint64_t>>* out);
bool unit_slots_same(const std::vector<std::pair<int, uint64_t>>& slots);
inline bool par_like() { return tl_unit || par_active.load(std::memory_order_relaxed); }
void unit_recorded(uint64_t handle);   // (the host's EndRecording, through the export agvk_nvn_recorded)
uint64_t memory_pools_generation();    // (bumped when a pool or its mirror leaves: a unit's buffers are stale)
struct ParLock {
    bool on;
    explicit ParLock(bool want = true) : on(want && par_like()) {
        if (!on) return;
        par_locks.fetch_add(1, std::memory_order_relaxed);
        if (par_mutex().try_lock()) return;
        const int64_t t0 = par_now_ns();
        par_mutex().lock();
        par_lock_wait_ns.fetch_add(par_now_ns() - t0, std::memory_order_relaxed);
    }
    ~ParLock() {
        if (on) par_mutex().unlock();
    }
    ParLock(const ParLock&) = delete;
    ParLock& operator=(const ParLock&) = delete;
};
/// The window in which a submission's segments are recorded on the worker threads: par_active up for as long as it is,
/// however the block leaves. A plain store pair left it set when the recording threw, and every ParLock after that took
/// the lock for one thread alone (no dedupe, no worker order). end() closes it early, before what follows the segments.
struct ParScope {
    ParScope() { par_active.store(true, std::memory_order_relaxed); }
    void end() { par_active.store(false, std::memory_order_relaxed); }
    ~ParScope() { end(); }
    ParScope(const ParScope&) = delete;
    ParScope& operator=(const ParScope&) = delete;
};
void memory_pool_created(uint64_t gpu, uint64_t size);
/// Whether guest memory in [lo, hi) is in an imported pool, live or retired (the GPU may read or write it)
int memory_guest_imported(uint64_t lo, uint64_t hi);
/// (RX_VK_NOCPU_DEVICE) whether the GPU range lies in CPU_NO_ACCESS pools held in VRAM only: their guest memory holds nothing
bool memory_device_only(uint64_t gpu, uint64_t size);
/// (RX_VK_NOCPU_DEVICE) those pools' bytes [gpu, gpu + n) read from their buffers in VRAM into data (write: written there from
/// it), after the GPU work given before, waited for; unmapped virtual pages read as zero. False: a page in no such pool
bool memory_device_io(uint64_t gpu, void* data, uint64_t n, bool write);
/// (RX_VK_NOCPU_DEVICE) a CPU read of [gpu, gpu + n) to come: CPU_NO_ACCESS pools there are put in VRAM first, as at a GPU use
/// (reading their guest memory would commit it, and the pool would stay imported)
void memory_device_prepare(uint64_t gpu, uint64_t n);
void memory_stats(int64_t* mirrors, uint64_t* mirror_mb, int64_t* sync_bytes, int64_t* sync_copies, int64_t* wb_bytes);
// Page write generations (vk_memory.cpp, after totk-pc-recomp's vk_memory.c): at each submit the guest pages the CPU
// wrote since the last one (the soft write watch) are stamped with a new generation; a texture uploaded at
// generation g is stale when a page of its storage carries a newer one. GPU writes into guest memory that textures
// may be read from (storage buffers, buffer copies) are stamped the same way.
void memory_collect_written();
/// RX_VK_CAPTURE (on with the mirrors; =0 off): at a submit, on the submitting thread, the pages the CPU wrote since the
/// last one, and a copy of them as they are then; the replay stamps them and fills the mirrors from that copy
void memory_capture_submit();
/// The replay of the next submit: its capture (false: none, the pages are collected now as before)
bool memory_take_capture(uint64_t value, uint64_t completed);
bool memory_capture_now(uint64_t value, uint64_t completed);   // (afterglow: made and taken at once)
/// The submission the replay records next (bindings note it: a pool's mirror is in use until it is done)
void memory_recording_value(uint64_t value, uint64_t completed);
/// RX_VK_TEX_CAPTURE (on with the capture; =0 off): the storage of a texture uploaded from guest memory joins the
/// capture (its pool up to 256 MB, else its 2 MB regions), and what the capture took of it is kept for the uploads
void memory_note_texture_upload(uint64_t guest, uint64_t size);
/// Whether [guest, guest + n) has pages kept as a capture took them
bool memory_has_shadow(uint64_t guest, uint64_t n);
/// A read of guest memory by the replay as the submission being recorded had it: the pages a kept capture holds from
/// there (the game writes several submits ahead of the replay), the rest from guest memory. False when unreadable
bool memory_read_as_submitted(uint64_t gpu, void* dst, uint64_t n);
/// (RX_VK_SUBMITTED_PAGE_CACHE) its one-page reads since the start: from a kept copy, from guest memory on a kept
/// answer, made again under the lock; and the reads over two pages, which it leaves alone
void memory_submitted_cache_stats(int64_t* from_copy, int64_t* live, int64_t* miss, int64_t* wide);
void memory_pools_lock_stats(int64_t* waits, int64_t* ns);   // (pools_mu: the times a thread found it held, and its wait)
bool memory_last_read_from_capture();   // (this thread's last memory_read_as_submitted: bytes of a capture's copy)
uint64_t memory_capture_view();          // (bumped when a capture is published or any page is stamped)
uint32_t memory_page_stamp(uint64_t gpu); // (that address's page only)
uint64_t gpu_pool_end(uint64_t gpu);   // (afterglow) where the memory pool holding that address ends, 0: in none (vk_memory.cpp)
uint64_t gpu_pool_start(uint64_t gpu); // (EvilOOT) and where it begins
bool create_buffer_cached(uint64_t size, VkBufferUsageFlags usage, VkBuffer& buffer, VmaAllocation& allocation,
                          void** mapped, bool dedicated = false, const char* tag = nullptr);   // (vk_vma.cpp: cached host memory, mapped)
void flush_mapped(VmaAllocation allocation, uint64_t size);
void invalidate_mapped(VmaAllocation allocation, uint64_t size);   // (the CPU is to read what the GPU wrote: a no-op in coherent memory)
void memory_stamp_gpu(uint64_t guest, uint64_t size);   // (a GPU write: memory_stamp, and the pages noted)
void memory_protect_gpu(uint64_t guest, uint64_t size);  // (RX_VK_PROTECT_BARE=1: pages a shader writes through a table pointer)
/// (vk_replay.cpp) guest memory as the stream's place sees it: as submitted, the stream's uniform updates before it over it
bool ub_read(uint64_t addr, void* dst, uint64_t n);
/// [guest, guest + n) as of the submit being replayed: live itself, or scratch holding it with the kept pages over it
const uint8_t* memory_as_submitted(uint64_t guest, const uint8_t* live, uint64_t n, std::vector<uint8_t>& scratch);
void memory_drop_shadow(uint64_t guest, uint64_t size);   // (a write the capture did not take: the copies go)
/// (EvilBoyce) the newest submission value whose write-back reaches into [guest, guest + size) (0: none ever); *ever set
/// when any write-back ever did
uint64_t memory_writeback_value(uint64_t guest, uint64_t size, bool* ever);
void memory_note_readback(uint64_t guest, uint64_t size);   // (PR 430) a CPU read of GPU results: see memory_rb_refresh
bool memory_rb_refresh(VkCommandBuffer up);
/// (vk_replay.cpp) The GPU's progress on the recordings' timeline, and a wait for it to reach v
uint64_t vk_timeline_completed();
uint64_t vk_timeline_completed_seen();   // (the highest value read so far, no call into the driver: maybe behind)
/// (vk_memory.cpp) The newest value any thread is recording
uint64_t memory_newest_recording();
void vk_timeline_wait(uint64_t v);
uint32_t memory_generation();
/// 1: a page of [guest, guest + size) was written after generation gen; 0: none was
bool memory_written_since(uint64_t guest, uint64_t size, uint32_t gen);
void memory_stamp(uint64_t guest, uint64_t size);   // a write the watch does not see (GPU writes, host writes)
/// The page runs of [guest, guest + size) written after gen, as byte ranges from guest (appended to out)
void memory_written_runs(uint64_t guest, uint64_t size, uint32_t gen, std::vector<std::pair<uint64_t, uint64_t>>& out);
uint64_t memory_pages_collected();                  // (statistics)

/// An NVN format as Vulkan stores it (vk_formats.cpp): ASTC is decoded to RGBA8, block_w x block_h
/// Bytes per block and block size of an NVN format (ASTC blocks are 16 bytes)
int nvn_block_size(int format, int* bw, int* bh);

struct VkFormatInfo {
    VkFormat format;
    bool astc;
    int block_w, block_h;
};
VkFormatInfo vk_format(int nvn_format);
bool is_depth_format(VkFormat f);
bool has_stencil(VkFormat f);

// device memory (vk_vma.cpp, Vulkan Memory Allocator)
bool vma_init(PFN_vkGetInstanceProcAddr gipa);
bool create_image(const VkImageCreateInfo& ci, VkImage& image, VmaAllocation& allocation, bool dedicated = false);
void destroy_image(VkImage image, VmaAllocation allocation);
/// What an allocation really takes (VkMemoryRequirements.size: padding, alignment, the driver's metadata), 0 for none
uint64_t allocation_size(VmaAllocation allocation);
/// (dedicated: its own memory object, not a share of a 64 MB block: for the 16 to 32 MB ones that fit two to a block and leave
/// the rest of it free; RX_VK_BLOCK_BUFFERS=1: as before)
/// (tag: the mapped buffer's name in HOS_MEM_REPORT's report; none: vk-mapped / vk-cached. destroy_buffer takes it back)
bool create_buffer(uint64_t size, VkBufferUsageFlags usage, bool host_visible, VkBuffer& buffer,
                   VmaAllocation& allocation, void** mapped, bool dedicated = false, const char* tag = nullptr);
void destroy_buffer(VkBuffer buffer, VmaAllocation allocation);
/// (HOS_MEM_REPORT set) the exe's hos_mem_tag / hos_mem_untag, found once at vma_init; null otherwise (vk_vma.cpp)
extern void (*mem_tag_fn)(const void* p, uint64_t size, const char* name);
extern void (*mem_untag_fn)(const void* p);
/// Names (or renames) a mapped block in the memory report; unset HOS_MEM_REPORT: the null check only
inline void mem_tag(const void* p, uint64_t size, const char* name) {
    if (mem_tag_fn) mem_tag_fn(p, size, name);
}
/// A buffer in VRAM only (within the driver's budget), or false
bool create_device_buffer(uint64_t size, VkBufferUsageFlags usage, VkBuffer& buffer, VmaAllocation& allocation, bool dedicated = false);
/// Device-local memory this process uses and what the driver allows it now (VK_EXT_memory_budget), summed over the
/// device-local heaps; false when unknown
bool vram_usage(uint64_t* used, uint64_t* budget, uint64_t* block_free = nullptr);
void vma_log_heaps();
PFN_vkGetInstanceProcAddr instance_proc();   // vk_main.cpp

bool create_swapchain(uint32_t width, uint32_t height);
bool replay_start();                          // vk_replay.cpp
bool precompile_wanted();                     // vk_draw.cpp
void precompile_run(void (*progress)(size_t done, size_t total));
std::string seed_path();
std::string translation_settings();   // (vk_shader.cpp: afterglow_shaders.bin, beside the game)
enum class Prepared { Made, Already, Failed };   // (Failed: no seed, or what was made could not be written)
Prepared prepare_run(void (*progress)(size_t done, size_t total), bool background);
void driver_cache_here();   // (before the driver is loaded)
bool library_store_there();
constexpr int kWarmFailed = -2;   // (warm_run: the store does not open or no longer takes what is made)
bool gpl_usable();
int warm_run(void (*progress)(size_t done, size_t total));   // (after prepare_run: the graphics stage libraries, for the driver's cache)
bool prepared_mark(uint64_t archives, int libraries, bool whole);
void program_ahead(const nvn_prog* p);   // (the game made this program: its shader libraries read back before a draw needs them)
constexpr int kStaleOther = 1, kStaleUnread = 2;   // (another driver or translator, until a start fits again; libraries it does not take)
void prepared_stale(int why);   // (0: no longer)
int prepared_libraries();
bool prepare_is_update();
void prepare_background();
void state_list_run();                        // (an update: the state list's pipelines noted before precompile_run)
void predict_run(void (*progress)(size_t done, size_t total));   // (after a prepare_run that prepared: the notes' predictions)
int renderer_idle(uint64_t timeout_ns);   // (RX_VK_EXIT_IDLE: see vk_replay.cpp)
void fill_replay_table(AgVkRenderer& t);     // vk_replay.cpp

} // namespace agvk

// ---- a scoped timer per phase of the replay (logged per frame with the frame statistics) ----
namespace agvk {
enum ProfPhase { PROF_SUBMIT, PROF_PRESENT, PROF_DRAW, PROF_DESC, PROF_TEXGET, PROF_UPLOAD, PROF_PIPE, PROF_PROGRAM,
                 PROF_CMDS, PROF_DISPATCH, PROF_MEMSYNC, PROF_QSUBMIT, PROF_SLOTWAIT,
                 PROF_WAITPROG, PROF_WAITPIPE,   // (inside "draw": its wait for its program's translation, for its pipeline's build)
                 PROF_BARRIER,   // (RX_VK_BARRIER_DIAG=1: the game's barrier ops and full_barrier; vk_texture.cpp)
                 PROF_COUNT };
extern int64_t prof_ns[PROF_COUNT];
extern thread_local int64_t* tl_prof;   // (RX_VK_UNITS_COUNTERS=1: a unit's own sums, added to prof_ticks at its end)
extern const char* const prof_names[PROF_COUNT];   // (vk_main.cpp: the log lines' names)
/// Nanoseconds from a performance-counter reading. An integer number of nanoseconds per tick is a multiply, so a
/// reading past 2^53 does not lose its low bits the way the double divide does.
inline int64_t perf_ticks_to_ns(int64_t ticks, int64_t freq) {
    if (freq > 0 && 1000000000LL % freq == 0)
        return ticks * (1000000000LL / freq);
    if (freq <= 0) return 0;
    return (int64_t)((double)ticks * 1e9 / (double)freq);
}
// A cheap nanosecond clock for the per-phase replay timers. Ten QueryPerformanceCounter reads a draw were ~4% of
// the GPU thread (gpu/render/rx_internal.h). The hot path reads the invariant TSC; the counter calibrates the scale once.
struct ProfScale { double ns_per; bool ok; };   // (ok: the TSC runs, at so many ns a tick)
inline const ProfScale& prof_scale() {
#if defined(AFTERGLOW_RDTSC)
    static const ProfScale scale = [] {
        LARGE_INTEGER f, a, b;
        QueryPerformanceFrequency(&f);
        const uint64_t c0 = AFTERGLOW_RDTSC();
        QueryPerformanceCounter(&a);
        volatile int sink = 0;
        for (int i = 0; i < 400000; i++) { AFTERGLOW_PAUSE(); sink += 1; }
        const uint64_t c1 = AFTERGLOW_RDTSC();
        QueryPerformanceCounter(&b);
        const int64_t dns = perf_ticks_to_ns(b.QuadPart - a.QuadPart, f.QuadPart);
        ProfScale s;
        s.ok = c1 > c0 && dns > 0 && sink > 0;
        s.ns_per = s.ok ? (double)dns / (double)(c1 - c0) : 0.0;
        return s;
    }();
#else
    static const ProfScale scale{0.0, false};
#endif
    return scale;
}
inline int64_t prof_now() {
#if defined(AFTERGLOW_RDTSC)
    if (const ProfScale& scale = prof_scale(); scale.ok) return (int64_t)((double)AFTERGLOW_RDTSC() * scale.ns_per);
#endif
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    static const int64_t freq = [] { LARGE_INTEGER f; QueryPerformanceFrequency(&f); return f.QuadPart; }();
    return perf_ticks_to_ns(t.QuadPart, freq);
}
/// The clock as it is read: ticks, made nanoseconds only where they are reported (nanoseconds without a TSC scale)
inline int64_t prof_ticks_now() {
#if defined(AFTERGLOW_RDTSC)
    if (prof_scale().ok) return (int64_t)AFTERGLOW_RDTSC();
#endif
    return prof_now();
}
inline int64_t prof_ticks[PROF_COUNT];   // (the scopes' sums; prof_ns has what is measured in nanoseconds: the waits, the barriers)
/// A phase's nanoseconds so far
inline int64_t prof_phase_ns(int p) {
    const ProfScale& s = prof_scale();
    return prof_ns[p] + (s.ok ? (int64_t)((double)prof_ticks[p] * s.ns_per) : prof_ticks[p]);
}
struct ProfScope {
    int phase;
    int64_t t0;
    explicit ProfScope(int p) : phase(p), t0(tl_unit && unit_flat() ? INT64_MIN : prof_ticks_now()) {}
    ~ProfScope() {
        if (t0 == INT64_MIN) return;   // (RX_VK_UNITS_FLAT: ten clock reads a draw; a unit's whole time is kept by its thread)
        int64_t* const own = tl_prof;
        (own ? own : prof_ticks)[phase] += prof_ticks_now() - t0;
    }
};
// (RX_VK_BARRIER_DIAG=1) PROF_BARRIER around the barrier paths. Off, no clock is read. A game barrier that calls
// full_barrier is counted once: the inner scope adds nothing while an outer one runs (prof_barrier_nest).
extern bool barrier_diag_on;
extern thread_local int prof_barrier_nest;
struct ProfBarrierScope {
    bool active, outer;
    int64_t t0;
    explicit ProfBarrierScope(bool on) : active(on), outer(false), t0(0) {
        if (active) {
            outer = prof_barrier_nest++ == 0;
            if (outer) t0 = prof_now();
        }
    }
    ~ProfBarrierScope() {
        if (!active) return;
        if (outer) prof_ns[PROF_BARRIER] += prof_now() - t0;
        prof_barrier_nest--;
    }
};
void validation_report();
} // namespace agvk
#define PROF(phase) ::agvk::ProfScope prof_scope_##phase(::agvk::phase)
#define PROF_BARRIER_IF_ON() ::agvk::ProfBarrierScope prof_barrier_scope(::agvk::barrier_diag_on)
