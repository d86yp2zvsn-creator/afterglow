// Guest memory for the GPU: each NVN memory pool imported as host memory (VK_EXT_external_memory_host) with one
// buffer over it. The GPU reads the game's memory where it is and its writes land there: no mirrored copies, no
// write-backs, no upload streams. A GPU address (a guest address for the native pools) maps to (buffer, offset).
//
// Pools are imported the first time something on the GPU touches them, not all at once: MKW has ~2,400 pools at the
// title and importing each is a buffer, a memory object and a device address (tens of seconds taken at one submit,
// on the render thread, in the first frame). The table of pools is cheap to keep current (host->gpu_pools: two
// numbers each) and is refreshed when its generation changes, at a submit.
#include <cstring>
#include <algorithm>
#include <array>
#include <chrono>
#include <map>
#include <set>
#include <memory>
#include <mutex>
#include <vector>
#include <condition_variable>
#include "vk_menu.h"
#include <deque>
#include <unordered_map>
#include <thread>

#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include "vk_internal.h"
#include "common/container_hash.h"   // (Common::FastHash)
#include "vk_texture.h"   // (upload_command_buffer)
#include "vk_gprof.h"      // (RX_VK_PASS_TIMING)
#include "import_hold.h"
#include "guest_page_windows.h"   // (the page table's windows, shared with the shaders' lookup)
#include "nocpu_pools.h"          // (RX_VK_NOCPU_DEVICE: render-target pools in VRAM)
#include "mirror2_policy.h"       // (RX_VK_MIRROR=2: read-only draw-input mirrors)
#include "mirror_skip.h"          // (RX_VK_MIRROR_SKIP_MB: the small UI pools stay direct)
#include "mirror_wb_skip.h"       // (RX_VK_MIRROR_WB_SKIP_CPU: the write-back leaves out pages the CPU wrote)
#ifdef __linux__
#include <cerrno>
#include <dlfcn.h>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>
#endif
#include "vk_work.h"   // (after the others: counts the commands that do GPU work, for full_barrier)

namespace agvk {
namespace {

struct Pool {
    uint64_t lo = 0, hi = 0;   // guest range imported (aligned outwards)
    uint64_t range_lo = 0, range_hi = 0;   // (the game's pool range it was found for: pool_of's last hit)
    VkDeviceMemory memory = VK_NULL_HANDLE;
    std::vector<VkDeviceMemory> pieces;   // (a pool imported as several dma-bufs: the ones after `memory`)
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceAddress address = 0;
    // its VRAM mirror (see "the VRAM mirror" below)
    enum : uint8_t { MIRROR_NONE, MIRROR_WANTED, MIRROR_ON, MIRROR_REFUSED } mstate = MIRROR_NONE;
    VkBuffer mirror = VK_NULL_HANDLE;
    VmaAllocation mirror_alloc = nullptr;
    VkDeviceAddress mirror_address = 0;
    uint32_t synced_gen = 0;     // every page stamped up to this generation is in the mirror
    uint32_t sync_gen = 0;       // gen_now when the mirror was last synced: a capture taken later is not in it
    uint64_t synced_epoch = 0;   // the submission that last brought it up to date
    uint64_t sync_seg = 0;       // (and the parallel replay's segment whose uploads did)
    uint64_t last_value = 0;     // (the newest submission that bound it: its mirror is in use until that one is done)
    uint64_t direct_write_epoch = 0;   // (the part that last wrote it in guest memory, before it had a mirror)
    uint64_t retired_value = 0;  // (retired: the submission that may still use it)
    bool was_mirrored = false;   // (its mirror was given back: its pages stay in the captures, for the next one)
    // (EvilOOT) retired with its mirror on: the pool that took it in copies the GPU's contents from it when its own mirror is
    // made (mirror_make), and until then the mirror stays (mirrors_give_back)
    bool inherit_pending = false;
    uint64_t retired_epoch = 0;
    bool prefetched = false;     // (amd-fix) imported ahead by the background thread, not bound yet
    bool device_only = false;    // (RX_VK_NOCPU_DEVICE) a CPU_NO_ACCESS pool in VRAM, its guest range never imported
    // (RX_VK_MIRROR=2) refused for good at a storage or written binding, a stamp or a copy destination
    bool m2_refused = false;
    bool m2_input = false;
};


uint64_t mem_rec_value = 0, mem_completed = 0;   // (the recording being made, and the GPU's progress)
std::atomic<uint64_t> mem_rec_newest{0};   // (the highest value any thread has begun recording)
static bool memo_stamp_on() {   // (RX_VK_MEMO_STAMP=0 turns off the memo-hit stamp and the retire bound below)
    static const bool on = !getenv("RX_VK_MEMO_STAMP") || atoi(getenv("RX_VK_MEMO_STAMP")) != 0;
    return on;
}

struct GuestPool {
    uint64_t lo = 0, hi = 0;   // (aligned outwards the same way, so an import covers what the lookup found)
};

std::vector<GuestPool> guest_pools;   // by lo, from the host
std::atomic<uint64_t> guest_pools_gen{1};   // (bumped when that table is replaced: a span cached without the lock goes stale)
std::map<uint64_t, Pool> imported;    // by lo, made on first use
Pool* last_pool = nullptr;            // (the last pool_of hit: draws in a row bind buffers of the same pools)
extern Pool* pool_cache[4096];
void retire_pool(std::map<uint64_t, Pool>::iterator it);
Pool* pool_lookup(uint64_t guest, uint64_t size);
Pool* pool_of(uint64_t guest, uint64_t size);
struct SrwMutex {   // (a slim reader/writer lock: half std::mutex's cost, taken for every buffer a draw binds)
    SRWLOCK l = SRWLOCK_INIT;
    std::atomic<int64_t> waits{0}, wait_ns{0};   // (counted only when another thread holds it)
    void lock() {
        if (TryAcquireSRWLockExclusive(&l)) return;
        const int64_t t0 = par_now_ns();
        AcquireSRWLockExclusive(&l);
        wait_ns.fetch_add(par_now_ns() - t0, std::memory_order_relaxed);
        waits.fetch_add(1, std::memory_order_relaxed);
    }
    void unlock() { ReleaseSRWLockExclusive(&l); }
};
SrwMutex pools_mu;
uint32_t generation = ~0u;
uint64_t align = 4096;
uint64_t max_import_size = UINT64_MAX;
int failures = 0;
ImportHolds import_holds;          // (issue 218: a failed import is not tried again for ImportHolds::kGapMs)
std::mutex import_holds_mu;
thread_local bool import_cooling = false;
thread_local VkResult import_result = VK_SUCCESS;

int64_t import_now_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
bool import_on_hold(uint64_t lo, uint64_t hi) {
    std::lock_guard lk(import_holds_mu);
    import_cooling = !import_holds.allow(lo, hi, import_now_ms());
    return import_cooling;
}
void import_remember_failure(uint64_t lo, uint64_t hi) {
    std::lock_guard lk(import_holds_mu);
    import_holds.deny_for(lo, hi, import_now_ms());
}

constexpr VkBufferUsageFlags kUsage =
    VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT |
    VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT |
    VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT |
    VK_BUFFER_USAGE_UNIFORM_TEXEL_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_TEXEL_BUFFER_BIT;

#ifdef __linux__
// Guest memory handed to the GPU as a dma-buf over the game's own pages: the window is a memfd's (host/hos_main.c),
// and /dev/udmabuf makes a dma-buf of a range of it, which the device imports like any other. The pages are the same ones
// the game reads and writes (nothing is copied), pinned once when it is made. A host-pointer import (VK_EXT_external_memory_host)
// is a userptr buffer object to amdgpu, whose pages the kernel looks up again at every command submission, and RADV puts every
// buffer object in every submission: with ~1.5 GB of pools imported that was 15-45 ms a submission in Kokiri Forest,
// 3-8 fps with 11 ms of GPU work. A pool larger than udmabuf's size limit (/sys/module/udmabuf/parameters/size_limit_mb,
// 64 MB unless raised) is made of several dma-bufs of at most that size, bound one after another into a sparse buffer, so the
// pool is still one buffer with one device address and nobody has to raise the limit. RX_VK_NO_DMABUF=1: host pointers only,
// as before; RX_VK_DMABUF_PIECE_MB=<n>: pieces of at most n MB (to try the sparse path with the limit raised)
struct UdmabufCreate { uint32_t memfd, flags; uint64_t offset, size; };
constexpr unsigned long kUdmabufCreate = (1ul << 30) | (sizeof(UdmabufCreate) << 16) | ('u' << 8) | 0x42;   // (_IOW('u', 0x42, ...))
int dmabuf_memfd = -2, dmabuf_dev = -1, dmabuf_failures = 0;
uint64_t dmabuf_limit = 0;

/// The memory of guest [lo, lo + size) as an imported dma-buf; VK_NULL_HANDLE when udmabuf or the import refused it
VkDeviceMemory dma_buf_memory(uint64_t lo, uint64_t size) {
    UdmabufCreate c{(uint32_t)dmabuf_memfd, 1 /* UDMABUF_FLAGS_CLOEXEC */, lo, size};
    const int fd = ioctl(dmabuf_dev, kUdmabufCreate, &c);
    if (fd < 0) {
        if (dmabuf_failures++ < 8)
            logf("vk: guest %#llx..%#llx: no udmabuf (errno %d)", (unsigned long long)lo, (unsigned long long)(lo + size), errno);
        return VK_NULL_HANDLE;
    }
    static uint32_t type = UINT32_MAX;   // (the same for every dma-buf of the window: asked once)
    if (type == UINT32_MAX) {
        VkMemoryFdPropertiesKHR fp{VK_STRUCTURE_TYPE_MEMORY_FD_PROPERTIES_KHR};
        if (vkGetMemoryFdPropertiesKHR(dev.device, VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT, fd, &fp) == VK_SUCCESS) {
            for (uint32_t i = 0; i < dev.memory.memoryTypeCount && type == UINT32_MAX; i++)   // (host visible, coherent, first)
                if ((fp.memoryTypeBits >> i & 1) &&
                    (dev.memory.memoryTypes[i].propertyFlags & (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) ==
                        (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT))
                    type = i;
            for (uint32_t i = 0; i < dev.memory.memoryTypeCount && type == UINT32_MAX; i++)
                if (fp.memoryTypeBits >> i & 1) type = i;
        }
        if (type == UINT32_MAX) {
            close(fd);
            if (dmabuf_failures++ < 8) logf("vk: a dma-buf of guest memory has no memory type");
            return VK_NULL_HANDLE;
        }
    }
    VkImportMemoryFdInfoKHR im{VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR};
    im.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
    im.fd = fd;
    VkMemoryAllocateFlagsInfo fl{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO};
    fl.flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT;
    im.pNext = &fl;
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.pNext = &im;
    ai.allocationSize = size;
    ai.memoryTypeIndex = type;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    const VkResult r = vkAllocateMemory(dev.device, &ai, nullptr, &memory);
    if (r != VK_SUCCESS) {   // (the fd is the caller's again when the import fails)
        close(fd);
        if (dmabuf_failures++ < 8)
            logf("vk: guest %#llx..%#llx: its dma-buf not imported (VkResult %d)", (unsigned long long)lo,
                 (unsigned long long)(lo + size), (int)r);
        return VK_NULL_HANDLE;
    }
    return memory;
}

/// A pool larger than a dma-buf may be: a sparse buffer, each `piece` bytes of it bound to its own dma-buf
bool import_dma_buf_pieces(uint64_t lo, uint64_t hi, uint64_t piece, Pool& p) {
    VkExternalMemoryBufferCreateInfo eb{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO};
    eb.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
    VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bi.pNext = &eb;
    bi.flags = VK_BUFFER_CREATE_SPARSE_BINDING_BIT;
    bi.size = hi - lo;
    bi.usage = kUsage;
    VkBuffer buffer = VK_NULL_HANDLE;
    if (vkCreateBuffer(dev.device, &bi, nullptr, &buffer) != VK_SUCCESS) {
        if (dmabuf_failures++ < 8) logf("vk: pool %#llx..%#llx: no sparse buffer for its dma-bufs", (unsigned long long)lo, (unsigned long long)hi);
        return false;
    }
    VkMemoryRequirements req{};
    vkGetBufferMemoryRequirements(dev.device, buffer, &req);
    // (each piece starts at a multiple of the sparse block size; the last runs to the end of what the buffer needs, past hi
    // when the size rounds up: the window's next pages, which the buffer never reaches)
    const uint64_t align = std::max<uint64_t>(req.alignment, 4096);
    piece = piece / align * align;
    const uint64_t end = lo + req.size;
    if (!piece || (req.size & 4095) || end > host->guest_size()) {
        vkDestroyBuffer(dev.device, buffer, nullptr);
        if (dmabuf_failures++ < 8)
            logf("vk: pool %#llx..%#llx: sparse block %llu, size %llu: not in dma-bufs of %llu", (unsigned long long)lo,
                 (unsigned long long)hi, (unsigned long long)req.alignment, (unsigned long long)req.size, (unsigned long long)piece);
        return false;
    }
    std::vector<VkDeviceMemory> memories;
    std::vector<VkSparseMemoryBind> binds;
    for (uint64_t off = 0; off < req.size; off += piece) {
        const uint64_t n = std::min(piece, req.size - off);
        const VkDeviceMemory m = dma_buf_memory(lo + off, n);
        if (!m) break;
        memories.push_back(m);
        binds.push_back({off, n, m, 0, 0});
    }
    VkResult res = VK_ERROR_UNKNOWN;
    if (binds.size() == (req.size + piece - 1) / piece) {
        VkSparseBufferMemoryBindInfo bb{buffer, (uint32_t)binds.size(), binds.data()};
        VkBindSparseInfo si{VK_STRUCTURE_TYPE_BIND_SPARSE_INFO};
        si.bufferBindCount = 1;
        si.pBufferBinds = &bb;
        static VkFence fence = VK_NULL_HANDLE;   // (the background importer and the recording thread can both import)
        static std::mutex fence_mu;
        std::lock_guard fk(fence_mu);
        if (!fence) {
            VkFenceCreateInfo fi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
            vkCreateFence(dev.device, &fi, nullptr, &fence);
        }
        {   // (on the queue, as the sparse textures' binds: nothing uses the new buffer yet, so no wait for earlier work)
            std::lock_guard qk(dev.present_mu);
            queue_flush_locked();
            res = vkQueueBindSparse(dev.queue, 1, &si, fence);
        }
        if (res == VK_SUCCESS) {
            res = vkWaitForFences(dev.device, 1, &fence, VK_TRUE, UINT64_MAX);
            vkResetFences(dev.device, 1, &fence);
        }
    }
    if (res != VK_SUCCESS) {
        vkDestroyBuffer(dev.device, buffer, nullptr);
        for (VkDeviceMemory m : memories) vkFreeMemory(dev.device, m, nullptr);
        if (dmabuf_failures++ < 8)
            logf("vk: pool %#llx..%#llx: its %zu dma-bufs not bound (VkResult %d)", (unsigned long long)lo, (unsigned long long)hi,
                 memories.size(), (int)res);
        return false;
    }
    p.lo = lo, p.hi = hi, p.buffer = buffer, p.memory = memories[0];
    p.pieces.assign(memories.begin() + 1, memories.end());
    return true;
}

bool import_dma_buf(uint64_t lo, uint64_t hi, Pool& p) {
    static uint64_t piece = 0;
    if (dmabuf_memfd == -2) {
        dmabuf_memfd = -1;
        typedef int (*MemfdFn)(void);
        const MemfdFn fn = getenv("RX_VK_NO_DMABUF") ? nullptr : (MemfdFn)dlsym(RTLD_DEFAULT, "hos_posix_guest_memfd");
        const int fd = fn ? fn() : -1;
        if (fd >= 0 && dev.dma_buf_import && vkGetMemoryFdPropertiesKHR) dmabuf_dev = open("/dev/udmabuf", O_RDWR | O_CLOEXEC);
        if (fd >= 0 && dmabuf_dev >= 0) {
            dmabuf_memfd = fd;
            dmabuf_limit = 64ull << 20;
            if (FILE* f = fopen("/sys/module/udmabuf/parameters/size_limit_mb", "r")) {
                unsigned long long mb = 0;
                if (fscanf(f, "%llu", &mb) == 1 && mb) dmabuf_limit = mb << 20;
                fclose(f);
            }
            piece = dmabuf_limit;
            if (const char* e = getenv("RX_VK_DMABUF_PIECE_MB"))
                if (atoll(e) > 0) piece = std::min<uint64_t>(piece, (uint64_t)atoll(e) << 20);
        }
        logf("vk: guest memory as dma-bufs: %s", dmabuf_memfd >= 0 ? "yes" : !fn ? "no (no memfd window, or RX_VK_NO_DMABUF)"
                 : fd < 0 ? "no (the window is anonymous memory)" : !dev.dma_buf_import ? "no (VK_EXT_external_memory_dma_buf)"
                 : "no (/dev/udmabuf cannot be opened)");
        if (dmabuf_memfd >= 0)
            logf("vk: dma-bufs of at most %llu MB (udmabuf's limit %llu MB); larger pools %s", (unsigned long long)(piece >> 20),
                 (unsigned long long)(dmabuf_limit >> 20),
                 dev.sparse_buffers ? "are several, in a sparse buffer" : "are host-pointer imports (no sparse binding)");
    }
    if (dmabuf_memfd < 0 || (lo & 4095) || (hi & 4095)) return false;
    if (hi - lo > piece) {
        if (!dev.sparse_buffers || !import_dma_buf_pieces(lo, hi, piece, p)) return false;
    } else {
        VkExternalMemoryBufferCreateInfo eb{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO};
        eb.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
        VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        bi.pNext = &eb;
        bi.size = hi - lo;
        bi.usage = kUsage;
        VkBuffer buffer = VK_NULL_HANDLE;
        if (vkCreateBuffer(dev.device, &bi, nullptr, &buffer) != VK_SUCCESS) return false;
        const VkDeviceMemory memory = dma_buf_memory(lo, hi - lo);
        if (!memory) {
            vkDestroyBuffer(dev.device, buffer, nullptr);
            return false;
        }
        vkBindBufferMemory(dev.device, buffer, memory, 0);
        p.lo = lo, p.hi = hi, p.buffer = buffer, p.memory = memory;
    }
    VkBufferDeviceAddressInfo da{VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO};
    da.buffer = p.buffer;
    p.address = vkGetBufferDeviceAddress(dev.device, &da);
    if (getenv("RX_VK_LOG_ADDR"))   // (as import_pool's: which buffer a device fault's address is in)
        logf("vk: addr dma-buf %#llx..%#llx at gpu %#llx..%#llx", (unsigned long long)lo, (unsigned long long)hi,
             (unsigned long long)p.address, (unsigned long long)(p.address + (hi - lo)));
    static int64_t n = 0, bytes = 0, sparse = 0;
    n++, bytes += (int64_t)(hi - lo), sparse += !p.pieces.empty();
    if (n <= 4 || n % 64 == 0 || (!p.pieces.empty() && sparse <= 4))
        logf("vk: pool %#llx..%#llx a dma-buf%s (%lld so, %lld in pieces, %lld MB)", (unsigned long long)lo, (unsigned long long)hi,
             p.pieces.empty() ? "" : "s in a sparse buffer", (long long)n, (long long)sparse, (long long)(bytes >> 20));
    return true;
}
#endif

bool nocpu_in_vram(uint64_t lo, uint64_t hi);   // (RX_VK_NOCPU_DEVICE, below)
bool import_pool(uint64_t lo, uint64_t hi, Pool& p) {
    import_cooling = false;
    import_result = VK_SUCCESS;
    if (import_on_hold(lo, hi)) return false;   // (tried recently and failed: not again until the hold ends)
    if (nocpu_in_vram(lo, hi)) return false;    // (a pool in VRAM is never imported: that would commit its guest range)
    if (hi <= lo || hi - lo > max_import_size) {
        logf("vk: import %#llx..%#llx exceeds the device's allocation/buffer limit", (unsigned long long)lo,
             (unsigned long long)hi);
        import_remember_failure(lo, hi);
        return false;
    }
    p.lo = lo;
    p.hi = hi;
    uint8_t* ptr = host->guest_base() + lo;
    const uint64_t bytes = hi - lo;
    using clk = std::chrono::steady_clock;
    const auto t0 = clk::now();
    clk::time_point t1, t2, t3, t4;
    struct Report {   // (where an import's time goes: logged for slow ones, 12 times)
        const clk::time_point &a, &b, &c, &d, &e;
        ~Report() {
            if (e.time_since_epoch().count() == 0) return;
            const double total = std::chrono::duration<double, std::milli>(e - a).count();
            static int logged;
            if (total < 2.0 || logged++ >= 12) return;
            auto ms = [](clk::time_point x, clk::time_point y) { return std::chrono::duration<double, std::milli>(y - x).count(); };
            logf("vk: import %.1f ms: commit+properties %.1f, buffer %.1f, allocate %.1f, bind+address %.1f", total, ms(a, b),
                 ms(b, c), ms(c, d), ms(d, e));
        }
    } report{t0, t1, t2, t3, t4};
    // (pages the game has not touched yet may be only reserved: committed now, as the pool's memory is usable; a range
    // committed already is left alone: the call took milliseconds in the game's huge reservation)
    {
        for (uint8_t* q = ptr; q < ptr + bytes;) {
            MEMORY_BASIC_INFORMATION mi{};
            if (VirtualQuery(q, &mi, sizeof mi) != sizeof mi) break;
            uint8_t* end = std::min((uint8_t*)mi.BaseAddress + mi.RegionSize, ptr + bytes);
            if (mi.State == MEM_RESERVE) VirtualAlloc(q, (size_t)(end - q), MEM_COMMIT, PAGE_READWRITE);
            q = end;
        }
    }
#ifdef __linux__
    if (import_dma_buf(lo, hi, p)) {
        t1 = t2 = t3 = t4 = clk::now();
        return true;
    }
#endif
    // (the host allocations' memory type: the same for every pointer, asked once)
    static uint32_t type = UINT32_MAX;
    if (type == UINT32_MAX) {
        VkMemoryHostPointerPropertiesEXT hp{VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT};
        if (vkGetMemoryHostPointerPropertiesEXT(dev.device, VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, ptr,
                                                &hp) != VK_SUCCESS) {
            import_remember_failure(lo, hi);
            return false;
        }
        for (uint32_t i = 0; i < dev.memory.memoryTypeCount && type == UINT32_MAX; i++)   // (host visible, coherent)
            if ((hp.memoryTypeBits >> i & 1) &&
                (dev.memory.memoryTypes[i].propertyFlags & (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) ==
                    (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT))
                type = i;
        if (type == UINT32_MAX) {
            import_remember_failure(lo, hi);
            return false;
        }
    }
    t1 = clk::now();
    VkExternalMemoryBufferCreateInfo eb{VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO};
    eb.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT;
    VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bi.pNext = &eb;
    bi.size = bytes;
    bi.usage = kUsage;
    if (vkCreateBuffer(dev.device, &bi, nullptr, &p.buffer) != VK_SUCCESS) {
        import_remember_failure(lo, hi);
        return false;
    }
    t2 = clk::now();
    VkImportMemoryHostPointerInfoEXT im{VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT};
    im.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT;
    im.pHostPointer = ptr;
    VkMemoryAllocateFlagsInfo fl{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO};
    fl.flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT;
    im.pNext = &fl;
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.pNext = &im;
    ai.allocationSize = bytes;
    ai.memoryTypeIndex = type;
    const VkResult allocated = vkAllocateMemory(dev.device, &ai, nullptr, &p.memory);
    if (allocated != VK_SUCCESS) {
        import_result = allocated;
        vkDestroyBuffer(dev.device, p.buffer, nullptr);
        p.buffer = VK_NULL_HANDLE;
        import_remember_failure(lo, hi);
        return false;
    }
    t3 = clk::now();
    vkBindBufferMemory(dev.device, p.buffer, p.memory, 0);
    VkBufferDeviceAddressInfo da{VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO};
    da.buffer = p.buffer;
    p.address = vkGetBufferDeviceAddress(dev.device, &da);
    if (getenv("RX_VK_LOG_ADDR"))   // (diagnostics: which buffer a device fault's address is in)
        logf("vk: addr import %#llx..%#llx at gpu %#llx..%#llx", (unsigned long long)lo, (unsigned long long)hi,
             (unsigned long long)p.address, (unsigned long long)(p.address + (hi - lo)));
    t4 = clk::now();
    return true;
}

// (the page table points at a mirrored pool's mirror, not at stale guest memory. RX_VK_MIRROR_TABLE=0: at guest memory)
bool mirror_table_on() {
    static const bool on = [] { const char* e = getenv("RX_VK_MIRROR_TABLE"); return !e || atoi(e) != 0; }();
    return on;
}
VkDeviceAddress pool_table_address(const Pool& p) {
    return mirror_table_on() && p.mstate == Pool::MIRROR_ON && p.mirror_address ? p.mirror_address : p.address;
}

} // namespace

// (afterglow) guest memory's page table, for the pointers shaders follow (spirv_emit_context.cpp): a page's device address, 0 for none. Written as
// pools come and go, before the submissions that can reach them
uint64_t* guest_pages = nullptr;
uint64_t guest_pages_address = 0;
VkBuffer guest_pages_buffer = VK_NULL_HANDLE;
// (afterglow, 11-07) A change to the table made while a submission is recorded goes into that submission's upload commands, after
// the mirror copies it records there, instead of into the table at once: the table is read by the GPU, and work submitted
// before (still running, or queued) read the new entries early. A pool's range zeroed at its merge read as unmapped (zero
// counts: the culling's foliage gone for a frame), and a mirror made but not yet filled read as garbage: the foliage
// culling 53caac5f looped on a count from it until Windows reset the driver (the device lost of ~1 start in 5, always
// after pool merges, 2 s after the GPU stopped)
struct TableRun { uint64_t first, count, address; };
thread_local std::vector<TableRun> table_pending;
thread_local bool table_defer = false;
void guest_pages_set(uint64_t lo, uint64_t hi, uint64_t address) {
    if (!guest_pages) return;
    // (on by default since 11-08: 14 of 14 starts without the device lost, against ~1 in 7 written at once; one-frame flashes
    // 0-1 bright / 4 dark in two 40 s Kokiri runs, as many as without it, and the same fps. One earlier run with 21 dark ones was
    // the runs' spread, not this. RX_VK_TABLE_NOW=1: written at once, as before)
    static const bool now = getenv("RX_VK_TABLE_NOW") != nullptr;
    // Three windows: the game's memory from 0x1000000000 (16 GB; RX_VK_GP_WINDOW_GB), 4 GB from 0x7f00000000, 4 GB from
    // 0x10000000000. The shaders' lookup reads the same layout (guest_page_windows.h)
    const agvk_gp::Layout& gl = agvk_gp::layout();
    uint64_t covered = 0;
    for (const auto& w : gl.w) {
        const uint64_t a0 = std::max(lo, w.base) & ~0xFFFull, a1 = std::min(hi, w.base + w.bytes);
        if (a0 >= a1) continue;
        covered += a1 - std::max(lo, w.base);
        const uint64_t first = w.first + ((a0 - w.base) >> 12), count = (a1 - a0 + 0xFFF) >> 12;
        const uint64_t at = address ? address + (a0 - lo) : 0;
        if (table_defer && !now) {
            table_pending.push_back({first, count, at});
            continue;
        }
        for (uint64_t i = 0; i < count; i++) guest_pages[first + i] = at ? at + (i << 12) : 0;
    }
    // (a pool, or part of one, no window holds: a pointer a shader follows into it reads 0. Said, as the first window's size
    // is a guess per game: the Duskbloods port's pools reach 0x1273000000, past the old 8 GB first window's 0x1200000000)
    if (address && hi > lo && covered < hi - lo) {
        static uint64_t outside, outside_bytes;
        outside++, outside_bytes += hi - lo - covered;
        if (outside <= 4 || outside % 256 == 0)
            logf("vk: page table: %#llx..%#llx is %llu KB outside its windows (first window %llu GB, RX_VK_GP_WINDOW_GB): "
                 "pointers shaders follow there read 0 (%llu such ranges, %llu MB)",
                 (unsigned long long)lo, (unsigned long long)hi, (unsigned long long)((hi - lo - covered) >> 10),
                 (unsigned long long)(gl.w[0].bytes >> 30), (unsigned long long)outside, (unsigned long long)(outside_bytes >> 20));
    }
}
void sync_vmap_pages_locked() {
    if (!guest_pages || !host || !host->gpu_vmaps) return;
    static uint32_t last_vgen = 0;
    static uint64_t last_pgen = 0;
    const uint32_t vg = host->vmap_generation ? host->vmap_generation() : 0;
    const uint64_t pg = guest_pools_gen.load(std::memory_order_relaxed);
    if (vg == last_vgen && pg == last_pgen) return;
    last_vgen = vg;
    last_pgen = pg;

    AgVkVmap vm[128];
    const int count = host->gpu_vmaps(vm, 128);
    if (count >= 128) {
        static bool logged_trunc = false;
        if (!logged_trunc) {
            logged_trunc = true;
            logf("vk: WARNING: vmaps truncated at 128\n");
        }
    }
    for (int i = 0; i < count; i++) {
        const uint64_t vbase = vm[i].gpu;
        const uint64_t npages = vm[i].size / 0x10000ull;
        uint64_t run_vlo = 0, run_vhi = 0, run_dev = 0;
        for (uint64_t k = 0; k < npages; k++) {
            const uint64_t vlo = vbase + k * 0x10000ull;
            const uint64_t vhi = vlo + 0x10000ull;
            const uint64_t g = vm[i].pages[k];
            uint64_t dev_addr = 0;
            if (g) {
                Pool* p = pool_of(g, 0x10000);
                const VkDeviceAddress base = p ? pool_table_address(*p) : 0;
                if (base && g >= p->lo && g < p->hi) dev_addr = base + (g - p->lo);
            }
            if (run_vhi == vlo && ((run_dev == 0 && dev_addr == 0) || (run_dev != 0 && dev_addr == run_dev + (vlo - run_vlo)))) {
                run_vhi = vhi;
            } else {
                if (run_vhi > run_vlo) guest_pages_set(run_vlo, run_vhi, run_dev);
                run_vlo = vlo; run_vhi = vhi; run_dev = dev_addr;
            }
        }
        if (run_vhi > run_vlo) guest_pages_set(run_vlo, run_vhi, run_dev);
    }
}
void sync_vmap_pages() {
    // (a parallel replay's segments are recorded while the table is read: rewritten under them, a worker's page lookups
    // mix two tables and a pool it is binding reads through the wrong one. The table is brought up to date by the
    // recording after the segments, where sync_vmap_pages runs again with par_active clear)
    if (tl_unit || (mirror_table_on() && par_active.load(std::memory_order_relaxed))) return;
    std::lock_guard pk(pools_mu);
    sync_vmap_pages_locked();
}
void memory_table_begin() {
    if (!table_pending.empty()) {   // (left by a recording that never ended: written now)
        table_defer = false;
        for (const TableRun& r : table_pending)
            for (uint64_t i = 0; i < r.count; i++) guest_pages[r.first + i] = r.address ? r.address + (i << 12) : 0;
        table_pending.clear();
    }
    table_defer = guest_pages != nullptr;
    sync_vmap_pages();
}
// (at the end of the recording's uploads: the changes, the last one for each page, as transfers into the table; the
// upload command buffer's barriers order them after the work submitted before and before this submission's)
bool memory_table_flush() {
    sync_vmap_pages();
    table_defer = false;
    if (table_pending.empty()) return false;
    std::vector<std::pair<uint64_t, uint64_t>> pages;   // (page, value), in the order they were set
    for (const TableRun& r : table_pending)
        for (uint64_t i = 0; i < r.count; i++) pages.push_back({r.first + i, r.address ? r.address + (i << 12) : 0});
    table_pending.clear();
    std::stable_sort(pages.begin(), pages.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    std::vector<uint64_t> run;
    VkCommandBuffer cmd = upload_command_buffer();
    GprofSpan gp(cmd, "ptable update (guest page table)");
    gp.items = 0;
    uint64_t run_first = 0;
    const auto emit = [&] {
        if (!run.empty()) vkCmdUpdateBuffer(cmd, guest_pages_buffer, run_first * 8, run.size() * 8, run.data()), gp.items++, gp.bytes += run.size() * 8;
        run.clear();
    };
    for (size_t i = 0; i < pages.size(); i++) {
        if (i + 1 < pages.size() && pages[i + 1].first == pages[i].first) continue;   // (a later change of the same page wins)
        if (!run.empty() && (pages[i].first != run_first + run.size() || run.size() == 8192)) emit();
        if (run.empty()) run_first = pages[i].first;
        run.push_back(pages[i].second);
    }
    emit();
    return true;
}

uint64_t memory_guest_pages() {
    static std::mutex mu;
    std::lock_guard lk(mu);
    static bool tried = false;
    if (tried) return guest_pages_address;
    tried = true;
    if (getenv("RX_VK_NO_FOLLOW")) return 0;   // (on: Kokiri's lighting. The menus' blank text was the rule in graphics stages, now compute only)
    VkBuffer b = VK_NULL_HANDLE;
    VmaAllocation a = nullptr;
    void* mapped = nullptr;
    const uint64_t bytes = agvk_gp::layout().entries * 8;   // (48 MB with the 16 GB first window; guest_page_windows.h)
    if (!create_buffer(bytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                       true, b, a, &mapped, true, "vk-page-table") || !mapped) {
        logf("vk: no page table of guest memory: pointers in no bound buffer read as 0");
        return 0;
    }
    std::memset(mapped, 0, bytes);
    VkBufferDeviceAddressInfo da{VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO};
    da.buffer = b;
    guest_pages_address = vkGetBufferDeviceAddress(dev.device, &da);
    guest_pages_buffer = b;
    std::lock_guard pk(pools_mu);
    guest_pages = (uint64_t*)mapped;
    for (auto& kv : imported) guest_pages_set(kv.second.lo, kv.second.hi, pool_table_address(kv.second));
    sync_vmap_pages_locked();
    logf("vk: page table of guest memory at %#llx (%zu pools, table size %llu MB, first window %llu GB from %#llx)",
         (unsigned long long)guest_pages_address, imported.size(), (unsigned long long)(bytes >> 20),
         (unsigned long long)(agvk_gp::layout().w[0].bytes >> 30), (unsigned long long)agvk_gp::layout().w[0].base);
    return guest_pages_address;
}

bool memory_init() {
    if (!dev.external_memory_host) {
        logf("vk: no VK_EXT_external_memory_host: the guest memory cannot be imported (needed for now)");
        return false;
    }
    VkPhysicalDeviceExternalMemoryHostPropertiesEXT hp{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_MEMORY_HOST_PROPERTIES_EXT};
    VkPhysicalDeviceProperties2 p2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
    VkPhysicalDeviceVulkan11Properties p11{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_PROPERTIES};
    VkPhysicalDeviceVulkan13Properties p13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_PROPERTIES};
    hp.pNext = &p11;
    p11.pNext = &p13;
    p2.pNext = &hp;
    vkGetPhysicalDeviceProperties2(dev.physical, &p2);
    align = std::max<uint64_t>(hp.minImportedHostPointerAlignment, 4096);
    max_import_size = std::min(p11.maxMemoryAllocationSize, p13.maxBufferSize);
    logf("vk: guest memory imported in place (alignment %llu)", (unsigned long long)align);
    return true;
}

namespace { void nocpu_drop_gone(); }   // (RX_VK_NOCPU_DEVICE, with pool_lookup)
/// Refresh the guest's pool table (no Vulkan work: pools are imported as they are used)
void memory_sync() {
    static std::mutex sync_mu;   // (called from every thread that touches memory)
    std::lock_guard<std::mutex> sync_lk(sync_mu);
    const uint32_t g = host->maps_generation();
    if (g == generation) return;
    generation = g;
    static thread_local std::vector<std::array<uint64_t, 2>> list(8192);
    const int n = host->gpu_pools(reinterpret_cast<uint64_t(*)[2]>(list.data()), (int)list.size());
    std::vector<GuestPool> next;
    next.reserve(n > 0 ? (size_t)n : 0);
    for (int i = 0; i < n; i++) {
        if (!list[i][1]) continue;
        GuestPool p;
        p.lo = list[i][0] & ~(align - 1);
        p.hi = (list[i][0] + list[i][1] + align - 1) & ~(align - 1);
        next.push_back(p);
    }
    std::sort(next.begin(), next.end(), [](const GuestPool& a, const GuestPool& b) { return a.lo < b.lo; });
    std::lock_guard lk(pools_mu);
    guest_pools.swap(next);
    guest_pools_gen.fetch_add(1, std::memory_order_relaxed);
    last_pool = nullptr;
    std::fill(std::begin(pool_cache), std::end(pool_cache), nullptr);
    nocpu_drop_gone();
    static int logged;
    if (logged++ < 8) logf("vk: %zu pools mapped", guest_pools.size());
}

// ---- page write generations ----
// Two levels over the guest's 512 GB (2^27 pages of 4 KB): chunks of 64K page generations made when a page of the
// chunk is first stamped, and the newest generation of each 2 MB region (512 pages), which lets a check skip a big
// texture's clean regions without looking at their pages. 0: never written.
namespace {
constexpr uint64_t kPageShift = 12, kChunkPages = 1u << 16, kRegionPages = 512;
constexpr uint64_t kPages = 1ull << 27;
std::vector<std::unique_ptr<uint32_t[]>> gen_chunks(kPages / kChunkPages);
std::vector<uint32_t> region_gen(kPages / kRegionPages);
// (and the generation every page of a region was written at, at least: a large stamp (a storage buffer a dispatch may
// write, hundreds of MB) marks whole regions, not 512 pages each; it took dispatches 8-150 ms)
std::vector<uint32_t> region_full(kPages / kRegionPages);
inline uint32_t load_u32(uint32_t& x) {
    return std::atomic_ref<uint32_t>(x).load(std::memory_order_acquire);
}
inline void store_u32(uint32_t& x, uint32_t v) {
    std::atomic_ref<uint32_t>(x).store(v, std::memory_order_release);
}
inline uint32_t page_gen(uint64_t p) {
    const auto& c = gen_chunks[p / kChunkPages];
    return std::max(c ? load_u32(c[p % kChunkPages]) : 0u, load_u32(region_full[p / kRegionPages]));
}
uint32_t gen_now = 1;
uint64_t pages_collected = 0;

void stamp_page(uint64_t p, uint32_t g) {
    if (p >= kPages) return;
    auto& c = gen_chunks[p / kChunkPages];
    if (!c) {
        c.reset(new uint32_t[kChunkPages]);
        std::fill(c.get(), c.get() + kChunkPages, 0u);
    }
    store_u32(c[p % kChunkPages], g);
    region_gen[p / kRegionPages] = g;
}
} // namespace

namespace { void cap_view_bump(); }   // (defined with cap_view_gen below, in this file's anonymous namespace)
const std::vector<std::pair<uint64_t, uint64_t>>& capture_ranges_merged();
// RX_VK_COLLECT_LOCK=1 (off by default; for the replay on its own thread, RX_VK_ASYNC). The replay's collection reads
// and clears the write marks of every GPU range and sets the captured ranges' ones again, for the next capture. A
// capture the game's thread makes between the two finds such a page unmarked and leaves it out: its submit's draws read
// the mirror's older page (a draw with the values of an earlier one, for a frame: white frames on the loading screens,
// one-frame triangles in the hub), and the page comes with the next capture. Inline, the capture and the collection are
// one thread's. With it a capture's scan and a collection (or a write-back's cut, which does the same) exclude each
// other. A line every 600 collections: their time, and the captures that waited
struct CollectLock {
    static bool on() {
        static const bool v = getenv("RX_VK_COLLECT_LOCK") && atoi(getenv("RX_VK_COLLECT_LOCK")) != 0;
        return v;
    }
    static std::mutex& mu() {
        static std::mutex m;
        return m;
    }
    std::unique_lock<std::mutex> lk;
    CollectLock() {
        if (on()) lk = std::unique_lock<std::mutex>(mu());
    }
};
std::atomic<int64_t> st_collect_waits{0}, st_collect_wait_us{0};
void memory_collect_written() {
    CollectLock collect_lock;
    struct Timed {   // (the collection's time with the lock held, as a capture may wait that long)
        std::chrono::steady_clock::time_point t0 = std::chrono::steady_clock::now();
        ~Timed() {
            if (!CollectLock::on()) return;
            static int64_t n;
            static double ms, worst;
            const double d = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
            ms += d, worst = std::max(worst, d);
            if (++n % 600 == 0) {
                const int64_t w = st_collect_waits.exchange(0), us = st_collect_wait_us.exchange(0);
                logf("vk: collect lock (600 collections): a collection %.3f ms (worst %.2f); %lld captures waited for one, %.3f ms each",
                     ms / 600, worst, (long long)w, w ? us / 1000.0 / w : 0.0);
                ms = worst = 0;
            }
        }
    } timed;
    uint32_t* pages = nullptr;
    const int64_t n = host->collect_written(&pages);
    if (n > 0) {
        const uint32_t g = ++gen_now;
        // (the captured ranges once a call: a lock, a pool-list refresh and three searches for every dirty page cost the
        // replay thousands of lock cycles a submit, the cost that retired gpu_pages' lock below)
        const auto& owned = capture_ranges_merged();
        const auto in_capture = [&owned](uint64_t guest) {
            auto it = std::upper_bound(owned.begin(), owned.end(), std::make_pair(guest, ~uint64_t(0)));
            return it != owned.begin() && guest < std::prev(it)->second;
        };
        for (int64_t i = 0; i < n; i++) {
            const uint64_t guest = (uint64_t)pages[i] << kPageShift;
            if (!owned.empty() && in_capture(guest)) {   // (written after its submit's capture: the next capture takes it, as it is then)
                uint64_t avail = 0;
                if (const uint8_t* q = host->gpu_ptr(guest, &avail)) host->mark_written(q, 4096);
                continue;
            }
            stamp_page(pages[i], g);
        }
        pages_collected += (uint64_t)n;
        cap_view_bump();
    }
    if (pages) host->free_pages(pages);
}
uint32_t memory_generation() {
    return gen_now;
}
bool memory_written_since(uint64_t guest, uint64_t size, uint32_t gen) {
    if (!size) return false;
    const uint64_t p0 = guest >> kPageShift, p1 = std::min((guest + size - 1) >> kPageShift, kPages - 1);
    for (uint64_t r = p0 / kRegionPages; r <= p1 / kRegionPages; r++) {
        if (region_gen[r] <= gen) continue;
        if (load_u32(region_full[r]) > gen) return true;
        const uint64_t a = std::max(p0, r * kRegionPages), b = std::min(p1, r * kRegionPages + kRegionPages - 1);
        for (uint64_t p = a; p <= b; p++)
            if (page_gen(p) > gen) return true;
    }
    return false;
}
void memory_written_runs(uint64_t guest, uint64_t size, uint32_t gen, std::vector<std::pair<uint64_t, uint64_t>>& out) {
    if (!size) return;
    const uint64_t p0 = guest >> kPageShift, p1 = std::min((guest + size - 1) >> kPageShift, kPages - 1);
    for (uint64_t r = p0 / kRegionPages; r <= p1 / kRegionPages; r++) {
        if (region_gen[r] <= gen) continue;
        const uint64_t a = std::max(p0, r * kRegionPages), b = std::min(p1, r * kRegionPages + kRegionPages - 1);
        for (uint64_t p = a; p <= b; p++) {
            if (page_gen(p) <= gen) continue;
            const uint64_t lo = std::max(p << kPageShift, guest) - guest;
            const uint64_t hi = std::min((p + 1) << kPageShift, guest + size) - guest;
            if (!out.empty() && out.back().second == lo) out.back().second = hi;
            else out.push_back({lo, hi});
        }
    }
}
void memory_drop_shadow(uint64_t guest, uint64_t size);
// (a GPU write: RX_VK_GPU_PAGES=1 notes the pages, and the mirror syncs that copy the CPU's version of one over the
// mirror are counted (the GPU's bytes in that page replaced by what guest memory or a capture held: a page the CPU
// and the GPU both write). ~1M a race, no effect seen; off by default: its lock on every dirty page cost the replay)
std::mutex gpu_pages_mu;
std::unordered_map<uint32_t, uint32_t> gpu_pages;   // page -> the generation of the GPU's last write
std::atomic<bool> gpu_pages_any{false};   // (gpu_pages holds something: asked without its lock)
int64_t st_sync_gpu_pages, st_sync_gpu_live;
bool gpu_pages_on() {
    static const bool v = getenv("RX_VK_GPU_PAGES") != nullptr;
    return v;
}
// (RX_VK_MIRROR=2: defined with the mirror, below)
void m2_refuse_range(uint64_t guest, uint64_t size);

void memory_stamp_gpu(uint64_t guest, uint64_t size) {
    if (!size || unit_effect({UnitEffect::Stamp, 0, nullptr, guest, size})) return;
    m2_refuse_range(guest, size);
    memory_stamp(guest, size);
    if (!gpu_pages_on()) return;
    std::lock_guard lk(gpu_pages_mu);
    const uint64_t p0 = guest >> kPageShift, p1 = (guest + size - 1) >> kPageShift;
    if (p1 - p0 > 4096) return;   // (big copies: not tracked)
    for (uint64_t p = p0; p <= p1; p++) gpu_pages[(uint32_t)p] = gen_now;
    if (gpu_pages.size() > 2000000) gpu_pages.clear();
    gpu_pages_any.store(!gpu_pages.empty(), std::memory_order_release);
}
bool gpu_page(uint64_t page) {
    if (!gpu_pages_on() || !gpu_pages_any.load(std::memory_order_acquire)) return false;
    std::lock_guard lk(gpu_pages_mu);
    return gpu_pages.count((uint32_t)page) != 0;
}

// (RX_VK_PROTECT_BARE=1, an experiment for the one-frame foliage flicker and the floating trees) The ranges a shader writes
// through a table pointer (vk_draw.cpp: a bare entry, only its first 64 bytes marked written) are GPU-written pages the
// mirror syncs know nothing of: a CPU write anywhere on such a page copied the CPU's whole page over the GPU's records
// (NX2navi found the same: "trees drawn from records lost that way stretched into columns reaching the sky", and culled
// foliage drew garbage for a frame). Pages noted here keep the GPU's version when the CPU also wrote them since the
// pool's last sync. Nothing is copied back to guest memory (that overwrote the CPU's own data beside them once).
std::mutex prot_mu;
std::unordered_map<uint32_t, uint32_t> prot_pages;   // page -> gen_now when a shader last wrote through it
std::atomic<int64_t> st_prot_kept{0};
bool protect_bare_on() {
    static const bool v = getenv("RX_VK_PROTECT_BARE") && getenv("RX_VK_PROTECT_BARE")[0] == '1';
    return v;
}
bool prot_page_since(uint64_t page, uint32_t synced) {
    std::lock_guard lk(prot_mu);
    const auto it = prot_pages.find((uint32_t)page);
    return it != prot_pages.end() && it->second >= synced;
}
void memory_protect_gpu(uint64_t guest, uint64_t size) {
    if (unit_effect({UnitEffect::Protect, 0, nullptr, guest, size})) return;
    m2_refuse_range(guest, size);
    if (!size || !protect_bare_on()) return;
    const uint64_t p0 = guest >> kPageShift, p1 = (guest + size - 1) >> kPageShift;
    if (p1 - p0 > 16384) return;   // (64 MB at most: a guess past that is not the GPU's records)
    std::lock_guard lk(prot_mu);
    for (uint64_t p = p0; p <= p1; p++) prot_pages[(uint32_t)p] = gen_now;
    if (prot_pages.size() > 4000000) prot_pages.clear();
}

void memory_stamp(uint64_t guest, uint64_t size) {
    if (!size) return;
    {   // (RX_VK_LOG_STAMP=<lo>:<hi> (hex guest addresses): the stamps there, 300 lines, with their callers)
        static const std::pair<uint64_t, uint64_t> range = [] {
            unsigned long long a = 0, b = 0;
            if (const char* e = getenv("RX_VK_LOG_STAMP")) sscanf(e, "%llx:%llx", &a, &b);
            return std::pair<uint64_t, uint64_t>{a, b};
        }();
        static int logged;
        if (range.second && guest < range.second && guest + size > range.first && logged++ < 300)
            logf("vk: stamp %#llx +%#llx (gen %u) from %p", (unsigned long long)guest, (unsigned long long)size, gen_now + 1,
                 __builtin_return_address(0));
    }
    memory_drop_shadow(guest, size);   // (a write the capture did not take: guest memory is newer than its copy)
    const uint32_t g = ++gen_now;
    const uint64_t p0 = guest >> kPageShift, p1 = std::min((guest + size - 1) >> kPageShift, kPages - 1);
    for (uint64_t p = p0; p <= p1;) {
        if (p % kRegionPages == 0 && p + kRegionPages - 1 <= p1) {   // (a whole region)
            store_u32(region_full[p / kRegionPages], g);
            region_gen[p / kRegionPages] = g;
            p += kRegionPages;
            continue;
        }
        stamp_page(p++, g);
    }
    cap_view_bump();   // (a replay read's cached page is this generation's answer, not the one from before the write)
}
uint64_t memory_pages_collected() {
    return pages_collected;
}

// ---- submit-time capture ----
// MKW writes some of a frame's data in place right after its submit (the console's GPU has read it by then). The
// replay records a submit later, and the mirrors were filled from guest memory as it was then: a frame's terrain
// tiles read the next one's constants and flashed as walls. The pages are now copied as they are at the submit.
namespace {
struct Capture {
    std::vector<uint32_t> pages;     // (written since the last submit)
    std::vector<uint32_t> copied;    // (those copied, in order)
    std::vector<uint32_t> slots;     // (and where each is in the buffer: 4 KB a slot, the page's index in pages)
    // (copied by the submitting thread straight into the buffer the GPU copies the mirrors' pages from, in cached host
    // memory: the replay's own copy of them into one was ~0.6 ms a submit once the game's small pools were captured)
    VkBuffer buffer = VK_NULL_HANDLE;
    VmaAllocation alloc = nullptr;
    void* map = nullptr;
    uint64_t bsize = 0;
    size_t nbytes = 0;
    std::vector<uint32_t> late;      // (indices into pages: copied again by the replay once late_value is done)
    uint64_t late_value = 0;
};
std::mutex cap_mu;
std::deque<std::unique_ptr<Capture>> captures;
std::vector<std::unique_ptr<Capture>> spare;   // (taken ones, their buffers kept)
// ---- the captures' pages, for the mirror syncs ----
// A capture takes the pages written since the last submit; a pool its submission does not bind is synced at a later
// one, whose capture does not have those pages: copied from guest memory as it was at that replay, by when MKW had
// rewritten them for a later frame (it writes several submits ahead of the replay), a frame's objects drew with
// another one's transforms and instance data (the one-frame flashes). Each page a capture took is in a table by page:
// the capture (the generation its take stamped the pages with) and the page's slot in that capture's buffer. The
// entry holds while the page's generation is still that one (a later capture re-takes the page, a write the captures
// did not take (memory_stamp) makes guest memory newer) and the capture's buffer is kept (the last kKeep captures, and
// until the work that copies from it is done); a sync copies a dirty page from there, else from guest memory.
// (A flat table and generations: the hash maps' node allocations took ~0.7 ms a submit, the replay's.)
// (RX_VK_SYNC_LIVE=1: dirty pages not in their submission's capture read from guest memory, as before)
struct CapEntry { uint32_t gen, slot; };
constexpr uint64_t kCapChunkPages = 1u << 16;   // (a chunk of the table: 256 MB of guest memory, made when first used)
std::vector<std::unique_ptr<CapEntry[]>> cap_table;
inline CapEntry cap_entry(uint64_t page) {
    const uint64_t c = page / kCapChunkPages;
    if (c >= cap_table.size() || !cap_table[c]) return {0, 0};
    return cap_table[c][page % kCapChunkPages];
}
inline void cap_entry_set(uint64_t page, CapEntry e) {
    const uint64_t c = page / kCapChunkPages;
    if (c >= cap_table.size()) cap_table.resize(c + 1);
    if (!cap_table[c]) {
        cap_table[c].reset(new CapEntry[kCapChunkPages]);
        std::memset(cap_table[c].get(), 0, kCapChunkPages * sizeof(CapEntry));
    }
    cap_table[c][page % kCapChunkPages] = e;
}
// (each kept capture's copy on the GPU, by its generation)
struct CapBuf { uint64_t value; VkBuffer buffer; VmaAllocation alloc; uint64_t size; void* map; uint64_t last_use = 0; };
std::map<uint32_t, CapBuf> cap_bufs;
uint64_t cap_bytes = 0;
constexpr size_t kKeep = 24;
constexpr uint64_t kCapBytesMax = 768ull << 20;   // (and no more than this in them: loads capture hundreds of MB)
// (retired buffers, for the next captures: making and freeing a 5 MB buffer every submit cost the replay too)
struct FreeBuf { VkBuffer buffer; VmaAllocation alloc; void* map; uint64_t size; };
std::vector<FreeBuf> cap_free;
uint64_t cur_cap_value = 0;   // (the submission being recorded: what its syncs' copies wait for)
uint32_t cur_cap_gen = 0;     // (its capture's generation)
bool sync_live() {
    static const bool v = getenv("RX_VK_SYNC_LIVE") != nullptr;
    return v;
}
std::mutex cap_free_mu;   // (the submitting threads take buffers from cap_free, the replay gives them back)
uint64_t cap_free_bytes = 0;   // (cap_free_mu)
// (the spare buffers: 12 and, on a card of 6 GB or less, 32 MB of them; RX_VK_CAP_SPARE_MB=<n>: that many, 0: as before.
// After a load the retired ones, 40-60 MB each, stayed as spares for good)
uint64_t cap_spare_max() {
    static const uint64_t v = [] {
        if (const char* e = getenv("RX_VK_CAP_SPARE_MB")) return e[0] && atoll(e) ? (uint64_t)atoll(e) << 20 : ~0ull;
        uint64_t used = 0, allowed = 0;
        return vram_usage(&used, &allowed) && allowed <= (6ull << 30) + (512ull << 20) ? 32ull << 20 : ~0ull;
    }();
    return v;
}
void cap_buf_free(VkBuffer buffer, VmaAllocation alloc, void* map, uint64_t size) {
    std::lock_guard lk(cap_free_mu);
    if (cap_free.size() < 12 && size <= (64ull << 20) && cap_free_bytes + size <= cap_spare_max()) {
        cap_free.push_back({buffer, alloc, map, size});
        cap_free_bytes += size;
        mem_tag(map, size, "vk-capture-spare");   // (HOS_MEM_REPORT: a kept spare, renamed back when taken)
    } else {
        destroy_buffer(buffer, alloc);
    }
}
// (RX_VK_SUBMITTED_PAGE_CACHE=2: no kept capture is older than this generation. Captures retire oldest first, pools_mu held)
std::atomic<uint32_t> cap_min_gen{0};
void cap_buf_retire(std::map<uint32_t, CapBuf>::iterator it) {
    cap_bytes -= it->second.size;
    cap_min_gen.store(it->first + 1, std::memory_order_release);   // (before its buffer can be used again)
    cap_buf_free(it->second.buffer, it->second.alloc, it->second.map, it->second.size);
    cap_bufs.erase(it);
}
// (a capture's buffer by its size class: 2, 4, 8, then 16 MB and up to the MB. It was never under 16 MB, for captures of ~1 MB:
// 25 kept ones were 413 MB of host-cached system memory, all resident, and three to a 64 MB block left 14 MB of each unused.
// RX_VK_CAP_MIN_MB=<n>: the smallest (2), 16: as before. From 16 MB each has a memory object of its own: RX_VK_CAP_BLOCKS=1: not)
uint64_t cap_buf_size(uint64_t need) {
    static const uint64_t min = (getenv("RX_VK_CAP_MIN_MB") ? (uint64_t)std::max(1, atoi(getenv("RX_VK_CAP_MIN_MB"))) : 2u) << 20;
    uint64_t s = min;
    while (s < need && s < (16ull << 20)) s <<= 1;
    return s >= need ? s : (need + (1u << 20) - 1) & ~((1ull << 20) - 1);
}
bool cap_buf_get(uint64_t need, VkBuffer& buffer, VmaAllocation& alloc, void*& map, uint64_t& size) {
    std::lock_guard lk(cap_free_mu);
    size_t best = cap_free.size();
    for (size_t i = 0; i < cap_free.size(); i++)
        if (cap_free[i].size >= need && (best == cap_free.size() || cap_free[i].size < cap_free[best].size)) best = i;
    if (best < cap_free.size()) {
        buffer = cap_free[best].buffer, alloc = cap_free[best].alloc, map = cap_free[best].map, size = cap_free[best].size;
        cap_free_bytes -= size;
        cap_free.erase(cap_free.begin() + (ptrdiff_t)best);
        mem_tag(map, size, "vk-capture");
        return map != nullptr;
    }
    size = cap_buf_size(need);
    map = nullptr;
    return create_buffer_cached(size, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, buffer, alloc, &map,
                                size >= (16ull << 20) && !getenv("RX_VK_CAP_BLOCKS"), "vk-capture") && map;
}
std::vector<std::pair<uint64_t, uint64_t>> cap_ranges;   // (the mirrored pools the captures take, as of the last one)
std::mutex cap_ranges_mu;
uint64_t cap_ranges_ver = 1;   // (any of the captures' range lists changed: cap_ranges_mu)
// (and the game's pools up to RX_VK_CAPTURE_POOL_MB (default 64; 0: none) from when they are made, mirrored or not:
// pools are imported, and mirrored, at the replay's first binding of them, two presents behind the game, and the
// captures taken before that left them out. MK World moves its per-frame data to a new pool every so many frames:
// the new pool's mirror was filled and synced from the game's memory as it was at the replay, its next frames' data
// in it already, until a mirror made the slow way published the list again (seconds): shadows dark below a line,
// the picture cyan below one, in bursts every 30 or 60 frames. The bigger pools hold textures, whose storage the
// capture takes anyway.)
// (RX_VK_CAPTURE_EAGER=<n>: only for their first n captures. Off: pools made at the load are bound by the menus much
// later, and they flashed (30 in the main menu); and the pages the captures copy are almost all the mirrored pools'
// anyway)
std::vector<std::pair<uint64_t, uint64_t>> pool_cap_ranges;   // (merged; cap_ranges_mu)
uint32_t pool_cap_gen = 0;
uint64_t captures_made = 0, pool_cap_built = 0;              // (cap_ranges_mu)
std::unordered_map<uint64_t, uint64_t> pool_first_seen;     // (a pool's start -> the capture it was first seen at)
uint64_t capture_pool_max() {
    static const uint64_t v = (getenv("RX_VK_CAPTURE_POOL_MB") ? (uint64_t)atoll(getenv("RX_VK_CAPTURE_POOL_MB")) : 64) << 20;
    return v;
}
uint64_t eager_captures() {
    static const uint64_t v = getenv("RX_VK_CAPTURE_EAGER") ? (uint64_t)atoll(getenv("RX_VK_CAPTURE_EAGER")) : 0;
    return v;
}
void refresh_pool_ranges_locked() {   // (cap_ranges_mu held)
    if (!capture_pool_max()) return;
    const uint32_t g = host->maps_generation();
    if (g == pool_cap_gen && captures_made - pool_cap_built < 64) return;   // (and every 64: the old ones out)
    pool_cap_gen = g, pool_cap_built = captures_made;
    static std::vector<std::array<uint64_t, 2>> list(8192);
    const int n = host->gpu_pools(reinterpret_cast<uint64_t(*)[2]>(list.data()), (int)list.size());
    std::vector<std::pair<uint64_t, uint64_t>> v;
    std::unordered_map<uint64_t, uint64_t> seen;
    seen.reserve((size_t)std::max(n, 0));
    for (int i = 0; i < n; i++) {
        if (!list[i][1] || list[i][1] > capture_pool_max() || list[i][0] >= (1ull << 40)) continue;
        auto it = pool_first_seen.find(list[i][0]);
        const uint64_t first = it != pool_first_seen.end() ? it->second : captures_made;
        seen[list[i][0]] = first;
        if (!eager_captures() || captures_made - first < eager_captures())
            v.push_back({list[i][0] & ~4095ull, (list[i][0] + list[i][1] + 4095) & ~4095ull});
    }
    pool_first_seen.swap(seen);
    cap_ranges_ver++;
    std::sort(v.begin(), v.end());
    std::vector<std::pair<uint64_t, uint64_t>> m;
    for (const auto& r : v) {
        if (!m.empty() && r.first <= m.back().second) m.back().second = std::max(m.back().second, r.second);
        else m.push_back(r);
    }
    pool_cap_ranges.swap(m);
}
bool capture_on() {
    static const bool on = [] {
        const char* e = getenv("RX_VK_CAPTURE");
        const bool v = e ? atoi(e) != 0 : true;
        logf("vk: submit-time capture of written pages %s", v ? "on" : "off");
        return v;
    }();
    return on;
}
std::atomic<bool> captures_seen{false};
std::atomic<uint64_t> cap_view_gen{1};   // (bumped when a capture is published or a page is stamped: cached reads go stale)
void cap_view_bump() { cap_view_gen.fetch_add(1, std::memory_order_release); }
double st_tk_all, st_tk_stamp, st_tk_copy;   // (memory_take_capture's parts, ms)   // (a capture was ever made: the replay thread's; without it nothing owns pages)

// ---- texture storage in the capture ----
// The textures' storage the replay uploads from joins the capture, and what the capture took of it is kept (the
// shadow) for the uploads to read instead of guest memory: the storage as it was at its submit. MKW writes its terrain's
// height tiles (68 x 68 RGBA16, at new addresses every frame) for a frame and then rewrites them right after the
// submit; uploaded when the replay recorded the submit, from guest memory as it was by then, a frame's tiles could take
// another's heights. Measured at a snowy spot it is rare: of 107,000 pages the uploads read from the copies, 13 had
// been rewritten since their submit. In a Grand Prix it is what flashed: ~100 one-frame flashes a minute (giant
// stretched shapes over most of the picture, black or fog-coloured bands, a 30-frame rhythm), 9-18 rewritten pages of
// 800,000, and none with it on. On by default now that the guarded copy holds (a call, not inlined). (A page the game
// wrote and then freed is still marked: the copy commits it again, zeros, on first touch (commit_on_touch), which is
// what the mirrors must see of it; clearing the marks at the free lost that, and a Grand Prix loaded to a black
// screen.) RX_VK_TEX_CAPTURE=0: off.
bool tex_capture_on() {
    static const bool on = [] {
        const char* e = getenv("RX_VK_TEX_CAPTURE");
        const bool v = (e ? atoi(e) != 0 : true) && capture_on();
        logf("vk: texture storage in the submit-time capture %s", v ? "on" : "off");
        return v;
    }();
    return on;
}
std::vector<std::pair<uint64_t, uint64_t>> tex_cap_ranges;   // (texture storage the capture takes, merged; cap_ranges_mu)
std::mutex shadow_mu;   // (after pools_mu, before cap_ranges_mu)
struct ShadowPage {
    std::unique_ptr<uint8_t[]> b;
    uint64_t seq = 0;   // (the capture that took it)
};
std::unordered_map<uint32_t, ShadowPage> shadow;   // guest page -> its 4 KB as the last capture taken had it
std::unordered_map<uint32_t, uint32_t> shadow_regions;   // (2 MB region -> its pages in the shadow)
std::atomic<size_t> shadow_n{0};
uint64_t shadow_seq = 0;   // (captures taken)
// (256 MB: past it the pages no capture took in the last 64 go, the oldest first: those the game rewrites every frame
// stay; if none can go, a page is read from guest memory as before)
constexpr size_t kShadowMax = 65536;
std::map<uint64_t, std::pair<uint64_t, uint64_t>> tex_spans;   // lo -> (hi, the present a texture was last uploaded from it)
std::vector<std::pair<uint64_t, uint64_t>> tex_merged;          // (tex_spans merged; shadow_mu)
bool tex_spans_changed = false;
uint64_t tex_merged_bytes = 0;

bool in_tex_merged(uint64_t guest) {   // (shadow_mu held)
    auto it = std::upper_bound(tex_merged.begin(), tex_merged.end(), std::make_pair(guest, ~uint64_t(0)));
    return it != tex_merged.begin() && guest < std::prev(it)->second;
}
void shadow_erase(uint32_t page) {   // (shadow_mu held)
    if (!shadow.erase(page)) return;
    auto r = shadow_regions.find(page >> 9);
    if (r != shadow_regions.end() && --r->second == 0) shadow_regions.erase(r);
    shadow_n--;
}
void shadow_drop_range(uint64_t lo, uint64_t hi) {   // (shadow_mu held)
    if (hi <= lo) return;
    for (uint64_t r = lo >> 21; r <= (hi - 1) >> 21; r++) {
        if (!shadow_regions.count((uint32_t)r)) continue;
        const uint64_t p0 = std::max(lo >> 12, r << 9), p1 = std::min((hi + 4095) >> 12, (r + 1) << 9);
        for (uint64_t p = p0; p < p1; p++) shadow_erase((uint32_t)p);
    }
}
/// (the spans unused for 1800 presents dropped with their shadow pages; the rest published for the capture)
void publish_tex_spans(uint64_t frame) {
    std::lock_guard lk(shadow_mu);
    for (auto it = tex_spans.begin(); it != tex_spans.end();) {
        if (frame > it->second.second + 1800) {
            shadow_drop_range(it->first, it->second.first);
            it = tex_spans.erase(it);
            tex_spans_changed = true;
        } else {
            ++it;
        }
    }
    if (!tex_spans_changed) return;
    tex_spans_changed = false;
    std::vector<std::pair<uint64_t, uint64_t>> v;
    for (const auto& [lo, e] : tex_spans) {
        if (!v.empty() && lo <= v.back().second) v.back().second = std::max(v.back().second, e.first);
        else v.push_back({lo, e.first});
    }
    tex_merged = v;
    tex_merged_bytes = 0;
    for (const auto& r : v) tex_merged_bytes += r.second - r.first;
    std::lock_guard lk2(cap_ranges_mu);
    tex_cap_ranges.swap(v);
    cap_ranges_ver++;
}
} // namespace

void memory_note_texture_upload(uint64_t guest, uint64_t size) {
    if (!size || guest >= (1ull << 40) || !tex_capture_on()) return;
    uint64_t lo, hi;
    {   // (the pool it is in, when that is at most 256 MB; else the 2 MB regions it spans)
        std::lock_guard lk(pools_mu);
        auto it = std::upper_bound(guest_pools.begin(), guest_pools.end(), guest,
                                   [](uint64_t g, const GuestPool& p) { return g < p.lo; });
        if (it != guest_pools.begin() && guest >= std::prev(it)->lo && guest + size <= std::prev(it)->hi &&
            std::prev(it)->hi - std::prev(it)->lo <= (256ull << 20)) {
            lo = std::prev(it)->lo, hi = std::prev(it)->hi;
        } else {
            lo = guest & ~((2ull << 20) - 1), hi = (guest + size + (2ull << 20) - 1) & ~((2ull << 20) - 1);
        }
    }
    const uint64_t frame = texture_frame_no();
    std::lock_guard lk(shadow_mu);
    auto [it, fresh] = tex_spans.try_emplace(lo, hi, frame);
    if (!fresh) {
        it->second.second = frame;
        if (it->second.first >= hi) return;
        it->second.first = hi;
    }
    tex_spans_changed = true;
}

// ---- the virtual pools' runs, a thread's own ----
// Above 1 TB every address costs the host a pool search and two page lookups, several times a storage buffer. A run found
// once serves the addresses in it while the host's mappings are the ones it was found under (asked at every hit).
std::atomic<uint32_t> nocpu_ver{0};   // (raised after each change of nocpu_dev, under nocpu_dev_mu)
namespace {
uint64_t nocpu_clamp_run(uint64_t guest, uint64_t avail);   // (defined with nocpu_dev, below)
}
struct VirtSpan {
    uint64_t lo = 1, end = 0;           // (the run: GPU addresses)
    uint64_t pool_end = 0;              // (end, short of the edge of a pool in VRAM: gpu_pool_end's answer for lo's side)
    uint64_t guest = 0;                 // (lo's guest address)
    const uint8_t* bytes = nullptr;     // (lo's, in this process)
    uint32_t maps = 0, nocpu = 0;       // (what it was found under)
};
constexpr uint64_t kHostRunMax = 1ull << 30;   // (the host answers no more: such a run may go on, and is not kept)
static thread_local std::unique_ptr<VirtSpan[]> virt_spans;   // (256, by 64 KB page: the host's mapping granularity)
/// The run gpu (at 1 TB or more) is in; null: not mapped. The reference is the thread's until its next call
static const VirtSpan* virt_span(uint64_t gpu) {
    static thread_local VirtSpan once;
    const uint32_t maps = host->vmap_generation ? host->vmap_generation() : 0;   // (before the lookup: a remap meanwhile drops it)
    const uint32_t nocpu = nocpu_ver.load(std::memory_order_acquire);
    if (!virt_spans) virt_spans.reset(new VirtSpan[256]);
    VirtSpan& e = virt_spans[(gpu >> 16) & 255];
    if (e.maps == maps && e.nocpu == nocpu && gpu >= e.lo && gpu < e.pool_end) return &e;
    uint64_t avail = 0;
    const uint8_t* const p = host->gpu_ptr(gpu, &avail);
    const uint64_t guest = p && avail ? host->gpu_guest(gpu) : 0;
    if (!guest) return nullptr;
    once = {gpu, gpu + avail, gpu + nocpu_clamp_run(guest, avail), guest, p, maps, nocpu};
    if (!host->vmap_generation || avail >= kHostRunMax) return &once;
    e = once;
    return &e;
}
/// The guest address of a GPU address (0: not mapped)
static inline uint64_t gpu_guest_of(uint64_t gpu) {
    if (gpu < (1ull << 40)) return gpu;
    if (tl_unit) return host->gpu_guest(gpu);
    const VirtSpan* const e = virt_span(gpu);
    return e ? e->guest + (gpu - e->lo) : 0;
}

/// A replay read of one page can reuse what the last read of that page decided, while the page's write generation and
/// the capture table are the ones that decision was made from.
bool submitted_page_reuse(uint64_t page, uint32_t page_gen, uint64_t view, uint64_t cached_page, uint32_t cached_gen,
                          uint64_t cached_view) {
    return cached_view != 0 && page == cached_page && page_gen == cached_gen && view == cached_view;
}
struct SubmittedPage {
    uint64_t page = ~0ull;
    uint32_t pgen = 0;
    uint64_t view = 0;
    bool overlay = false;   // (bytes is the capture's copy of the page; otherwise guest memory stands)
    uint8_t bytes[4096]{};
};
thread_local SubmittedPage submitted_page;
// (RX_VK_UB_FINAL_CHECK: this thread's last memory_read_as_submitted took bytes from a capture's copy)
static thread_local bool submitted_from_capture = false;
bool memory_last_read_from_capture() { return submitted_from_capture; }

// RX_VK_SUBMITTED_PAGE_CACHE (2 by default, 0: off): memory_read_as_submitted keeps 32 pages a thread, not one, so a draw
// that reads two or three pages in turn does not take pools_mu and copy 4 KB at each change of page. The entries are
// copies, not pointers into the captures' buffers: a retired buffer goes straight to the next capture or is destroyed.
// 1: an entry holds while its page's write generation and the capture view are the ones it was made at (the rule of
// the one-page cache). 2: the view is not asked; an entry of a capture's bytes holds while the page's generation is
// that capture's and the capture is kept (cap_min_gen), one of guest memory while the page's generation is unchanged.
static int submitted_cache_mode() {
    static const int v = getenv("RX_VK_SUBMITTED_PAGE_CACHE") ? atoi(getenv("RX_VK_SUBMITTED_PAGE_CACHE")) : 2;
    return v;
}
constexpr size_t kSubmittedPages = 32;
static thread_local std::unique_ptr<SubmittedPage[]> submitted_pages;   // (made at a thread's first read: 128 KB)
static std::atomic<int64_t> st_subc_copy{0}, st_subc_live{0}, st_subc_miss{0}, st_subc_wide{0};
static inline SubmittedPage& submitted_slot(uint64_t page) {
    if (!submitted_pages) submitted_pages.reset(new SubmittedPage[kSubmittedPages]);
    return submitted_pages[page & (kSubmittedPages - 1)];
}
static inline bool submitted_slot_holds(const SubmittedPage& e, uint64_t page, uint32_t pgen, int mode) {
    if (e.page != page || e.pgen != pgen || !e.view) return false;
    if (mode == 1) return e.view == cap_view_gen.load(std::memory_order_acquire);
    return !e.overlay || pgen >= cap_min_gen.load(std::memory_order_acquire);
}

void memory_pools_lock_stats(int64_t* waits, int64_t* ns) {
    *waits = pools_mu.waits.load(std::memory_order_relaxed), *ns = pools_mu.wait_ns.load(std::memory_order_relaxed);
}
void memory_submitted_cache_stats(int64_t* from_copy, int64_t* live, int64_t* miss, int64_t* wide) {
    *from_copy = st_subc_copy.load(std::memory_order_relaxed), *live = st_subc_live.load(std::memory_order_relaxed);
    *miss = st_subc_miss.load(std::memory_order_relaxed), *wide = st_subc_wide.load(std::memory_order_relaxed);
}

/// n bytes at gpu, all in one guest page and mapped at guest (the caller's lookup)
static bool read_as_submitted_cached(uint64_t gpu, uint64_t guest, void* dst, uint64_t n, int mode) {
    const uint64_t page = guest >> kPageShift;
    SubmittedPage& e = submitted_slot(page);
    if (submitted_slot_holds(e, page, page_gen(page), mode)) {
        if (e.overlay) {
            std::memcpy(dst, e.bytes + (guest & 4095), (size_t)n);
            st_subc_copy.fetch_add(1, std::memory_order_relaxed);
            submitted_from_capture = true;
            return true;
        }
        if (!host->gpu_read(gpu, dst, n)) return false;   // (guest memory stands for this page)
        st_subc_live.fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    st_subc_miss.fetch_add(1, std::memory_order_relaxed);
    {   // (the capture first: nearly every miss is in one, and guest memory was read for nothing)
        std::lock_guard lk(pools_mu);   // (the capture table, the kept buffers and their retirement are under it)
        e.page = page;
        e.pgen = page_gen(page);
        e.view = cap_view_gen.load(std::memory_order_relaxed);
        e.overlay = false;
        const CapEntry ce = cap_entry(page);
        if (ce.gen && ce.gen == e.pgen) {
            auto b = cap_bufs.find(ce.gen);
            if (b != cap_bufs.end() && b->second.map) {
                std::memcpy(e.bytes, (const uint8_t*)b->second.map + (uint64_t)ce.slot * 4096, 4096);
                e.overlay = true;
                std::memcpy(dst, e.bytes + (guest & 4095), (size_t)n);
                submitted_from_capture = true;
                return true;
            }
        }
    }
    if (host->gpu_read(gpu, dst, n)) return true;
    e.view = 0;   // (nothing known of it)
    return false;
}

bool memory_read_as_submitted(uint64_t gpu, void* dst, uint64_t n) {
    submitted_from_capture = false;
    if (tl_unit) return unit_memory_read(gpu, dst, n);   // (RX_VK_UNITS: as it is at the EndRecording, asked again at the submit)
    if (const int mode = submitted_cache_mode(); mode && n && capture_on() && captures_seen.load(std::memory_order_relaxed)) {
        const uint64_t g0 = gpu_guest_of(gpu);
        if (g0 && g0 >> kPageShift == (g0 + n - 1) >> kPageShift) return read_as_submitted_cached(gpu, g0, dst, n, mode);
        st_subc_wide.fetch_add(1, std::memory_order_relaxed);
    }
    // (once a capture exists, every uniform word took pools_mu to ask whether its page was in one. The next words are
    // the same page: the answer is kept until a stamp or a new capture)
    if (n && capture_on() && captures_seen.load(std::memory_order_relaxed)) {
        const uint64_t guest = gpu_guest_of(gpu);
        if (guest) {
            const uint64_t page0 = guest >> kPageShift, page1 = (guest + n - 1) >> kPageShift;
            const uint64_t view = cap_view_gen.load(std::memory_order_acquire);
            if (page0 == page1 && submitted_page_reuse(page0, page_gen(page0), view, submitted_page.page,
                                                       submitted_page.pgen, submitted_page.view) &&
                submitted_page.overlay) {
                std::memcpy(dst, submitted_page.bytes + (guest & 4095), (size_t)n);
                submitted_from_capture = true;
                return true;
            }
        }
    }
    if (!host->gpu_read(gpu, dst, n)) return false;
    if (!n || !capture_on() || !captures_seen.load(std::memory_order_relaxed)) return true;
    const uint64_t guest = gpu < (1ull << 40) ? gpu : host->gpu_guest(gpu);
    if (!guest) return true;
    const uint64_t page0 = guest >> kPageShift, page1 = (guest + n - 1) >> kPageShift;
    const uint64_t view = cap_view_gen.load(std::memory_order_acquire);
    if (page0 == page1 && submitted_page_reuse(page0, page_gen(page0), view, submitted_page.page, submitted_page.pgen,
                                               submitted_page.view))
        return true;
    static std::atomic<int64_t> reads{0}, pages_from{0};
    int64_t from = 0;
    {
        std::lock_guard lk(pools_mu);
        for (uint64_t page = guest >> kPageShift; page < (guest + n + 4095) >> kPageShift; page++) {
            const CapEntry e = cap_entry(page);
            if (!e.gen || e.gen != page_gen(page)) continue;
            auto b = cap_bufs.find(e.gen);
            if (b == cap_bufs.end() || !b->second.map) continue;
            const uint64_t a = std::max(page << kPageShift, guest), z = std::min((page + 1) << kPageShift, guest + n);
            std::memcpy((uint8_t*)dst + (a - guest), (const uint8_t*)b->second.map + (uint64_t)e.slot * 4096 + (a - (page << kPageShift)), z - a);
            from++;
        }
        submitted_from_capture = from != 0;
        if (page0 == page1) {
            submitted_page.page = page0;
            submitted_page.pgen = page_gen(page0);
            submitted_page.view = cap_view_gen.load(std::memory_order_relaxed);
            submitted_page.overlay = false;
            const CapEntry e = cap_entry(page0);
            if (e.gen && e.gen == submitted_page.pgen) {
                auto b = cap_bufs.find(e.gen);
                if (b != cap_bufs.end() && b->second.map) {
                    std::memcpy(submitted_page.bytes, (const uint8_t*)b->second.map + (uint64_t)e.slot * 4096, 4096);
                    submitted_page.overlay = true;
                }
            }
        }
    }
    pages_from += from;
    if (++reads % 20000 == 0)
        logf("vk: replay reads of guest memory as submitted: %lld (%lld pages from the captures)", (long long)reads.load(),
             (long long)pages_from.load());
    return true;
}

uint64_t memory_capture_view() { return cap_view_gen.load(std::memory_order_acquire); }
uint32_t memory_page_stamp(uint64_t gpu) {
    const uint64_t guest = gpu_guest_of(gpu);
    if (!guest) return 0;
    return page_gen(guest >> kPageShift);
}

bool memory_has_shadow(uint64_t guest, uint64_t n) {
    if (!n || !shadow_n.load(std::memory_order_relaxed)) return false;
    std::lock_guard lk(shadow_mu);
    for (uint64_t r = guest >> 21; r <= (guest + n - 1) >> 21; r++) {
        if (!shadow_regions.count((uint32_t)r)) continue;
        const uint64_t p0 = std::max(guest >> 12, r << 9), p1 = std::min((guest + n + 4095) >> 12, (r + 1) << 9);
        for (uint64_t p = p0; p < p1; p++)
            if (shadow.count((uint32_t)p)) return true;
    }
    return false;
}

/// (RX_VK_TEX_CAPTURE_OFF_FILE=<path> (A/B): while that file exists the uploads read guest memory as before)
bool overlay_off() {
    static const char* path = getenv("RX_VK_TEX_CAPTURE_OFF_FILE");
    if (!path) return false;
    static std::atomic<int64_t> next{0};
    static std::atomic<bool> off{false};
    const int64_t now = GetTickCount64();
    if (now >= next.load(std::memory_order_relaxed)) {
        next.store(now + 200, std::memory_order_relaxed);
        const bool v = GetFileAttributesA(path) != INVALID_FILE_ATTRIBUTES;
        if (v != off.exchange(v)) logf("vk: texture storage as submitted: %s (A/B file)", v ? "OFF" : "on");
    }
    return off.load(std::memory_order_relaxed);
}
std::atomic<int64_t> st_overlaid{0}, st_differed{0};   // (pages read from the shadow; of them, ones guest memory had changed)

const uint8_t* memory_as_submitted(uint64_t guest, const uint8_t* live, uint64_t n, std::vector<uint8_t>& scratch) {
    if (!n || !shadow_n.load(std::memory_order_relaxed) || overlay_off()) return live;
    std::lock_guard lk(shadow_mu);
    bool any = false;
    for (uint64_t r = guest >> 21; r <= (guest + n - 1) >> 21; r++) {
        if (!shadow_regions.count((uint32_t)r)) continue;
        const uint64_t p0 = std::max(guest >> 12, r << 9), p1 = std::min((guest + n + 4095) >> 12, (r + 1) << 9);
        for (uint64_t p = p0; p < p1; p++) {
            auto it = shadow.find((uint32_t)p);
            if (it == shadow.end()) continue;
            if (!any) {
                any = true;
                if (scratch.data() != live) scratch.assign(live, live + n);
            }
            const uint64_t a = std::max(p << 12, guest), b = std::min((p + 1) << 12, guest + n);
            st_overlaid++;
            if (std::memcmp(scratch.data() + (a - guest), it->second.b.get() + (a - (p << 12)), b - a)) st_differed++;
            std::memcpy(scratch.data() + (a - guest), it->second.b.get() + (a - (p << 12)), b - a);
        }
    }
    static std::atomic<int64_t> served{0};
    if (any && served.fetch_add(1) % 2000 == 0)
        logf("vk: texture storage read as submitted (%lld times; %lld pages from the copies, %lld of them rewritten in "
             "guest memory since their submit; %zu pages kept, %zu spans, %llu MB)", (long long)served.load(),
             (long long)st_overlaid.load(), (long long)st_differed.load(), shadow.size(), tex_spans.size(),
             (unsigned long long)(tex_merged_bytes >> 20));
    return any ? scratch.data() : live;
}

void memory_drop_shadow(uint64_t guest, uint64_t size) {
    if (!size || !shadow_n.load(std::memory_order_relaxed)) return;
    std::lock_guard lk(shadow_mu);
    shadow_drop_range(guest, guest + size);
}

// ---- (EvilBoyce) GPU results by page: the submission that last wrote a page into guest memory ----
// For invalidate (vk_replay.cpp): a CPU read of GPU results waits until the submission that writes them there is done, as
// the console's coherent memory has them once that work is. Guest page number -> the recording's timeline value (write-backs
// from a mirror, and small bindings written in place). RX_VK_NO_READBACK_WAIT=1: none
namespace {
std::mutex wb_pages_mu;
// (afterglow) by the page number itself (Common::FastHash): std::hash is a byte-wise FNV-1a on MSVC, which scatters the run of pages a
// note writes over the whole bucket array; as they are, neighbouring pages take neighbouring buckets (~40% less a page in an R-stub)
std::unordered_map<uint32_t, uint64_t, Common::FastHash<uint32_t>> wb_pages;
uint64_t wb_pruned_at = 0;
std::atomic<uint64_t> wb_pages_max{0};   // (the highest value noted: with that submission done, no page's write-back is under way)
void wb_pages_note(uint64_t guest_lo, uint64_t guest_hi, uint64_t value) {
    static const bool off = getenv("RX_VK_NO_READBACK_WAIT") != nullptr;
    if (off || !value || guest_hi <= guest_lo) return;
    std::lock_guard lk(wb_pages_mu);
    if (value > wb_pages_max.load(std::memory_order_relaxed)) wb_pages_max.store(value, std::memory_order_release);
    for (uint64_t p = guest_lo >> kPageShift; p <= (guest_hi - 1) >> kPageShift; p++) wb_pages[(uint32_t)p] = value;
    if (wb_pages.size() > 200000 && mem_completed > wb_pruned_at) {   // (the ones done long ago: kept as "ever" with value 1)
        for (auto& kv : wb_pages)
            if (kv.second <= mem_completed) kv.second = 1;
        wb_pruned_at = mem_completed;
    }
}
} // namespace
uint64_t memory_writeback_value(uint64_t guest, uint64_t size, bool* ever) {
    uint64_t v = 0;
    if (ever) *ever = false;
    if (!size) return 0;
    std::lock_guard lk(wb_pages_mu);
    if (wb_pages.empty()) return 0;
    for (uint64_t p = guest >> kPageShift; p <= (guest + size - 1) >> kPageShift; p++) {
        auto it = wb_pages.find((uint32_t)p);
        if (it == wb_pages.end()) continue;
        if (ever) *ever = true;
        v = std::max(v, it->second);
    }
    return v;
}

/// A copy that fails instead of faulting on a page unmapped meanwhile (structured exception handling: the common case
/// costs a memcpy; ReadProcessMemory per page was ~2.3 us each). Not inlined, and the copy a call: without
/// -fasync-exceptions clang catches a fault in a __try block only across a call, and a 4 KB memcpy inlined into the
/// block (the per-page retry) faulted past the handler: the crash that kept the texture storage out of the capture.
void* (*volatile guarded_memcpy)(void*, const void*, size_t) = std::memcpy;
#ifdef _WIN32
__declspec(noinline) bool guarded_copy(void* dst, const void* src, size_t n) {
    __try {
        guarded_memcpy(dst, src, n);
    } __except (GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
        return false;
    }
    return true;
}
#else
// (linux: the guest window is one mapping that stays readable, decommitted pages read as zero: nothing to fault on)
bool guarded_copy(void* dst, const void* src, size_t n) {
    guarded_memcpy(dst, src, n);
    return true;
}
#endif
// ---- a capture's copies: on the submitting thread and two helpers, four from 12 CPU threads (RX_VK_CAPTURE_THREADS=<n>, 0-4): ~9 MB of the
// game's dynamic data a submit, four submits a frame, ~1.4 ms on the game's thread each with one ----
// (a page written and then unmapped before the submit faulted a plain copy: ReadProcessMemory fails on it instead.
// VirtualQuery per page took ~1 ms each in this address space: 22 ms a submit for 18 pages) (runs of adjacent pages
// in one copy each, page by page only where a run fails; page i into slot i)
struct CopyPart { const uint32_t* pages; int64_t i0, i1; uint8_t* out; uint8_t* ok; };
void copy_part(const CopyPart& w) {
    uint8_t* const base = (uint8_t*)host->guest_base();   // (guest addresses: no GPU translation per page)
    const uint64_t gsize = host->guest_size();
    for (int64_t i = w.i0; i < w.i1;) {
        const uint64_t ga = (uint64_t)w.pages[i] << kPageShift;
        if (ga + 4096 > gsize) { i++; continue; }
        int64_t j = i + 1;
        while (j < w.i1 && w.pages[j] == w.pages[j - 1] + 1 && ((uint64_t)w.pages[j] << kPageShift) + 4096 <= gsize) j++;
        if (guarded_copy(w.out + (uint64_t)i * 4096, base + ga, (SIZE_T)(j - i) * 4096)) {
            std::memset(w.ok + i, 1, (size_t)(j - i));
        } else {
            for (int64_t q = i; q < j; q++)
                w.ok[q] = guarded_copy(w.out + (uint64_t)q * 4096, base + ((uint64_t)w.pages[q] << kPageShift), 4096);
        }
        i = j;
    }
}
struct CopyHelpers {
    std::mutex mu;
    std::condition_variable cv, done;
    std::deque<CopyPart> parts;
    int pending = 0;
    bool started = false;
} copy_helpers;
void copy_helper_main() {
    SetThreadDescription(GetCurrentThread(), L"agvk capture copy");
    for (;;) {
        CopyPart w;
        {
            std::unique_lock lk(copy_helpers.mu);
            copy_helpers.cv.wait(lk, [] { return !copy_helpers.parts.empty(); });
            w = copy_helpers.parts.front();
            copy_helpers.parts.pop_front();
        }
        copy_part(w);
        std::lock_guard lk(copy_helpers.mu);
        if (--copy_helpers.pending == 0) copy_helpers.done.notify_all();
    }
}
void copy_pages(const uint32_t* pages, int64_t n, uint8_t* out, uint8_t* ok) {   // (one capture at a time: submit_order_mu)
    static const int helpers = getenv("RX_VK_CAPTURE_THREADS")
        ? std::clamp(atoi(getenv("RX_VK_CAPTURE_THREADS")), 0, 4)
        : (getenv("RX_VK_LOW_SPEC") ? 0 : std::thread::hardware_concurrency() >= 16 ? 4 : 2);   // (four where threads are spare; 6C/12T stays at two)
    if (!helpers || n < 128) return copy_part({pages, 0, n, out, ok});
    const int k = helpers + 1;
    {
        std::lock_guard lk(copy_helpers.mu);
        if (!copy_helpers.started) {
            copy_helpers.started = true;
            for (int i = 0; i < helpers; i++) std::thread(copy_helper_main).detach();
        }
        for (int i = 1; i < k; i++) copy_helpers.parts.push_back({pages, n * i / k, n * (i + 1) / k, out, ok});
        copy_helpers.pending += k - 1;
    }
    copy_helpers.cv.notify_all();
    copy_part({pages, 0, n / k, out, ok});
    std::unique_lock lk(copy_helpers.mu);
    copy_helpers.done.wait(lk, [] { return copy_helpers.pending == 0; });
}

std::unique_ptr<Capture> capture_make();
void memory_capture_submit() {
    std::unique_ptr<Capture> c = capture_make();
    if (!c) return;
    std::lock_guard lk(cap_mu);
    captures.push_back(std::move(c));
}
/// (the pages the CPU wrote since the last capture, copied now: a submit's capture, or memory_capture_now's)
std::unique_ptr<Capture> capture_make() {
    if (!capture_on()) return nullptr;
    const auto t0 = std::chrono::steady_clock::now();
    std::unique_ptr<Capture> c;
    {
        std::lock_guard lk(cap_mu);
        if (!spare.empty()) c = std::move(spare.back()), spare.pop_back();
    }
    if (!c) c = std::make_unique<Capture>();
    c->pages.clear(), c->copied.clear(), c->slots.clear(), c->nbytes = 0, c->late.clear(), c->late_value = 0;
    if (c->map) cap_buf_free(c->buffer, c->alloc, c->map, c->bsize), c->buffer = VK_NULL_HANDLE, c->map = nullptr;
    // (only the pools mirrored in VRAM, the ones the mirrors are filled from, and only their part of the write marks:
    // every written page was taken at first (hundreds of MB a submit where the game streams its world), and the whole
    // collection, over every GPU range, is ~20 ms: 4 of them a frame on the game's thread made it crawl. The replay's
    // collection takes the rest, as before)
    // (the list the replay publishes when it makes mirrors: pools_mu here waited ~40 ms a submit for the replay)
    static thread_local std::vector<std::pair<uint64_t, uint64_t>> mirrored;
    {   // (and the texture storage the replay uploads from: see "texture storage in the capture"; and the small pools)
        std::lock_guard lk(cap_ranges_mu);
        captures_made++;
        refresh_pool_ranges_locked();
        static thread_local uint64_t ver = 0;
        if (ver != cap_ranges_ver) {   // (the three lists overlap: their union, sorted, once each time one changes)
            ver = cap_ranges_ver;
            std::vector<std::pair<uint64_t, uint64_t>> all = cap_ranges;
            all.insert(all.end(), tex_cap_ranges.begin(), tex_cap_ranges.end());
            all.insert(all.end(), pool_cap_ranges.begin(), pool_cap_ranges.end());
            std::sort(all.begin(), all.end());
            mirrored.clear();
            for (const auto& r : all) {
                if (!mirrored.empty() && r.first <= mirrored.back().second)
                    mirrored.back().second = std::max(mirrored.back().second, r.second);
                else
                    mirrored.push_back(r);
            }
        }
    }
    captures_seen.store(true, std::memory_order_relaxed);
    const auto t_lock = std::chrono::steady_clock::now();
    uint32_t* pages = nullptr;
    int64_t n = 0;
    {   // (RX_VK_COLLECT_LOCK: not while the replay holds marks it read and has not set again)
        std::unique_lock<std::mutex> collect_lock;
        if (CollectLock::on()) {
            collect_lock = std::unique_lock<std::mutex>(CollectLock::mu(), std::try_to_lock);
            if (!collect_lock.owns_lock()) {
                const auto w0 = std::chrono::steady_clock::now();
                collect_lock.lock();
                st_collect_waits++;
                st_collect_wait_us += std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - w0).count();
            }
        }
        n = mirrored.empty() || !host->collect_written_in ? 0
          : host->collect_written_in(reinterpret_cast<const uint64_t(*)[2]>(mirrored.data()), (int)mirrored.size(), &pages);
    }
    const auto t_scan = std::chrono::steady_clock::now();
    // (afterglow) A page the CPU wrote that a submission still on the GPU writes back: the copy waits for that write-back.
    // OoT's exposure meter page is written by both: the GPU adds the frame's light into it and the CPU sets the sums back to
    // 0 and fills in the rest. The CPU runs a frame ahead, and a copy taken before the write-back had landed had the GPU's
    // words from the frame before; the mirror sync of the page put them back over the GPU's newer ones, and the exposure
    // stepped for a frame (one-frame flashes, 40-120 a minute in Kokiri Forest). Only the copies of such pages wait, for the
    // last submission writing them back: not every frame's present. That wait held the game's thread (~8% of its time at a
// ~2150-draw scene), so those pages are copied again by the replay, before it uses this capture, once the submission is
// done: the replay waits instead, while the game goes on. RX_VK_CAPTURE_WAIT=1: the game's thread waits, 0: no wait
    if (n > 0) {
        static const int cap_wait = getenv("RX_VK_CAPTURE_WAIT") ? atoi(getenv("RX_VK_CAPTURE_WAIT")) : 2;
        uint64_t v = 0;
        const uint64_t top = wb_pages_max.load(std::memory_order_acquire);
        if (cap_wait && top > vk_timeline_completed_seen()) {   // (else no page has a write-back on its way)
            const uint64_t done = vk_timeline_completed();
            std::lock_guard lk(wb_pages_mu);
            if (top > done)
                for (int64_t i = 0; i < n; i++) {
                    auto it = wb_pages.find(pages[i]);
                    if (it != wb_pages.end() && it->second > done) {
                        v = std::max(v, it->second);
                        if (cap_wait == 2) c->late.push_back((uint32_t)i);
                    }
                }
        }
        if (v && cap_wait == 2) c->late_value = v;
        else if (v) vk_timeline_wait(v);
    }
    if (n > 0) {
        c->pages.assign(pages, pages + n);
        if ((uint64_t)n * 4096 <= (256ull << 20) &&   // (a load writes more: those are read later, as before)
            cap_buf_get((uint64_t)n * 4096, c->buffer, c->alloc, c->map, c->bsize)) {
            static thread_local std::vector<uint8_t> ok;
            ok.assign((size_t)n, 0);
            copy_pages(pages, n, (uint8_t*)c->map, ok.data());
            c->copied.reserve((size_t)n), c->slots.reserve((size_t)n);
            for (int64_t i = 0; i < n; i++)
                if (ok[i]) c->copied.push_back(pages[i]), c->slots.push_back((uint32_t)i);
            c->nbytes = (size_t)n * 4096;
            flush_mapped(c->alloc, c->nbytes);
        }
    }
    if (pages) host->free_pages(pages);
    {   // (what it cost, every 600 submits)
        static int64_t subs, written, copied;
        static double ms, ms_lock, ms_scan;
        static uint64_t span;
        subs++, written += n > 0 ? n : 0, copied += (int64_t)c->copied.size();
        const auto now = std::chrono::steady_clock::now();
        ms += std::chrono::duration<double, std::milli>(now - t0).count();
        ms_lock += std::chrono::duration<double, std::milli>(t_lock - t0).count();
        ms_scan += std::chrono::duration<double, std::milli>(t_scan - t_lock).count();
        if (subs % 600 == 0) {
            span = 0;
            for (const auto& r : mirrored) span += r.second - r.first;
            logf("vk: capture: a submit %.2f ms (lock %.2f, scan %.2f over %zu ranges, %llu MB), %.0f pages written, %.0f "
                 "copied (%.1f MB)", ms / 600, ms_lock / 600, ms_scan / 600, mirrored.size(),
                 (unsigned long long)(span >> 20), written / 600.0, copied / 600.0, copied * 4096.0 / 600 / 1048576);
            ms = ms_lock = ms_scan = 0, written = copied = 0;
        }
    }
    return c;
}

/// The ranges the captures take (the mirrored pools, the texture storage, the small pools): their union, sorted and
/// merged, as of now; empty while no capture was made (memory_collect_written: a page in them written after its
/// submit's capture is left for the next capture). Built again only when one of the three lists changed, as
/// capture_make keeps its own union; the reference is the calling thread's until its next call
const std::vector<std::pair<uint64_t, uint64_t>>& capture_ranges_merged() {
    static const std::vector<std::pair<uint64_t, uint64_t>> none;
    static thread_local std::vector<std::pair<uint64_t, uint64_t>> merged;
    static thread_local uint64_t ver = ~uint64_t(0);
    // (no capture is ever made without the replay thread (RX_VK_ASYNC=0): the mirrored pools' writes were left for one
    // that never came, and the pools kept their first contents: a grey world)
    if (!capture_on() || !captures_seen.load(std::memory_order_relaxed)) return none;
    std::lock_guard lk(cap_ranges_mu);
    refresh_pool_ranges_locked();   // (a pool made since the last capture: the next one takes its pages, not this)
    if (ver != cap_ranges_ver) {
        ver = cap_ranges_ver;
        std::vector<std::pair<uint64_t, uint64_t>> all = cap_ranges;
        all.insert(all.end(), tex_cap_ranges.begin(), tex_cap_ranges.end());
        all.insert(all.end(), pool_cap_ranges.begin(), pool_cap_ranges.end());
        std::sort(all.begin(), all.end());
        merged.clear();
        for (const auto& r : all) {
            if (!merged.empty() && r.first <= merged.back().second)
                merged.back().second = std::max(merged.back().second, r.second);
            else
                merged.push_back(r);
        }
    }
    return merged;
}
void memory_recording_value(uint64_t value, uint64_t completed) {
    mem_rec_value = value;
    uint64_t seen = mem_rec_newest.load(std::memory_order_relaxed);   // (the newest, any thread)
    while (seen < value && !mem_rec_newest.compare_exchange_weak(seen, value, std::memory_order_relaxed)) {}
    if (completed > mem_completed) mem_completed = completed;
}
bool take_capture(std::unique_ptr<Capture> c, uint64_t value, uint64_t completed) {
    const auto tk0 = std::chrono::steady_clock::now();
    if (c->late_value && c->map) {   // (the pages a submission still on the GPU writes back: see capture_make)
        vk_timeline_wait(c->late_value);
        uint8_t* const base = (uint8_t*)host->guest_base();
        for (uint32_t i : c->late)
            guarded_copy((uint8_t*)c->map + (uint64_t)i * 4096, base + ((uint64_t)c->pages[i] << kPageShift), 4096);
        flush_mapped(c->alloc, c->nbytes);
    }
    std::lock_guard lk(pools_mu);
    cur_cap_value = value;
    cur_cap_gen = 0;
    // (captures past the last kKeep, or past the byte budget, retired once the work that read them is done)
    while (!cap_bufs.empty()) {
        auto oldest = cap_bufs.begin();
        const bool over = cap_bufs.size() > kKeep || cap_bytes > kCapBytesMax;
        if (!over || std::max(oldest->second.value, oldest->second.last_use) > completed) break;
        cap_buf_retire(oldest);
    }
    uint32_t g = 0;
    if (!c->pages.empty()) {
        g = ++gen_now;
        for (uint32_t p : c->pages) stamp_page(p, g);
        pages_collected += c->pages.size();
    }
    if (!c->pages.empty() && tex_capture_on()) {   // (the texture storage it took: the shadow, as of this submit)
        std::lock_guard sk(shadow_mu);
        shadow_seq++;
        // (the copies of pages no capture took in the last 256 submits go, over 32 MB of them, every 256 captures: such a page is what guest
        // memory holds (a write drops its copy), and the cap's sweep below came only at 256 MB. RX_VK_SHADOW_SWEEP_OFF=1: the cap's alone)
        static const bool sweep_off = getenv("RX_VK_SHADOW_SWEEP_OFF") != nullptr;
        if (!sweep_off && shadow_seq % 256 == 0 && shadow_n.load(std::memory_order_relaxed) > 8192)
            for (auto it = shadow.begin(); it != shadow.end();) {
                if (it->second.seq + 256 >= shadow_seq) { ++it; continue; }
                auto r = shadow_regions.find(it->first >> 9);
                if (r != shadow_regions.end() && --r->second == 0) shadow_regions.erase(r);
                it = shadow.erase(it);
                shadow_n--;
            }
        if (!tex_merged.empty()) {
            // (every page written since the last capture: its old copy is stale; the ones copied now replace it)
            for (uint32_t p : c->pages)
                if (in_tex_merged((uint64_t)p << 12)) shadow_erase(p);
            bool swept = false;
            for (size_t i = 0; i < c->copied.size(); i++) {
                const uint32_t p = c->copied[i];
                if (!in_tex_merged((uint64_t)p << 12)) continue;
                if (shadow_n.load(std::memory_order_relaxed) >= kShadowMax) {
                    if (swept) break;
                    swept = true;
                    for (auto it = shadow.begin(); it != shadow.end();) {
                        if (it->second.seq + 64 >= shadow_seq) { ++it; continue; }
                        auto r = shadow_regions.find(it->first >> 9);
                        if (r != shadow_regions.end() && --r->second == 0) shadow_regions.erase(r);
                        it = shadow.erase(it);
                        shadow_n--;
                    }
                    if (shadow_n.load(std::memory_order_relaxed) >= kShadowMax) break;
                }
                ShadowPage& slot = shadow[p];
                if (!slot.b) {
                    slot.b.reset(new uint8_t[4096]);
                    shadow_regions[p >> 9]++;
                    shadow_n++;
                }
                slot.seq = shadow_seq;
                std::memcpy(slot.b.get(), (const uint8_t*)c->map + (uint64_t)c->slots[i] * 4096, 4096);
            }
        }
    }
    const auto tk1 = std::chrono::steady_clock::now();
    if (!c->copied.empty() && g && c->map) {   // (its buffer kept with the captures, for the mirror syncs)
        CapBuf b{value, c->buffer, c->alloc, c->bsize, c->map};
        c->buffer = VK_NULL_HANDLE, c->alloc = nullptr, c->map = nullptr, c->bsize = 0;
        cap_bufs.emplace(g, b);
        cap_bytes += b.size;
        cur_cap_gen = g;
        for (size_t i = 0; i < c->copied.size(); i++) cap_entry_set(c->copied[i], CapEntry{g, c->slots[i]});
    }
    cap_view_bump();
    if (c->map) cap_buf_free(c->buffer, c->alloc, c->map, c->bsize), c->buffer = VK_NULL_HANDLE, c->map = nullptr;
    {
        std::lock_guard lk(cap_mu);
        if (spare.size() < 8) spare.push_back(std::move(c));
    }
    {   // (every 600 takes: where a take's time went)
        const auto tk2 = std::chrono::steady_clock::now();
        static int64_t n;
        st_tk_stamp += std::chrono::duration<double, std::milli>(tk1 - tk0).count();
        st_tk_all += std::chrono::duration<double, std::milli>(tk2 - tk0).count();
        if (++n % 600 == 0) {
            logf("vk: a capture taken (ms): all %.3f; retires and stamps %.3f, bytes copied %.3f; %zu kept (%llu MB), %zu "
                 "spare buffers, %zu texture pages copied (%llu MB)", st_tk_all / 600, st_tk_stamp / 600, st_tk_copy / 600, cap_bufs.size(),
                 (unsigned long long)(cap_bytes >> 20), cap_free.size(), shadow_n.load(std::memory_order_relaxed),
                 (unsigned long long)(shadow_n.load(std::memory_order_relaxed) >> 8));
            st_tk_all = st_tk_stamp = st_tk_copy = 0;
        }
    }
    return true;
}
bool memory_take_capture(uint64_t value, uint64_t completed) {
    if (completed > mem_completed) mem_completed = completed;
    if (!capture_on()) return false;
    std::unique_ptr<Capture> c;
    {
        std::lock_guard lk(cap_mu);
        if (captures.empty()) return false;
        c = std::move(captures.front());
        captures.pop_front();
    }
    return take_capture(std::move(c), value, completed);
}
/// (afterglow) A capture made and taken at once, for a submission going on from a wait the CPU's signal met
/// (vk_replay.cpp resume_queue): the CPU's writes up to that signal, which the console's GPU reads after its wait
bool memory_capture_now(uint64_t value, uint64_t completed) {
    if (completed > mem_completed) mem_completed = completed;
    std::unique_ptr<Capture> c = capture_make();
    return c && take_capture(std::move(c), value, completed);
}

namespace {

/// The imported pool holding [guest, guest + size) (imported now if it was not yet); null outside the pools.
/// pools_mu held.
Pool* pool_cache[4096];   // (by 64 KB page: the pools buffer bindings hit lately)
std::atomic<uint64_t> pools_gen{1};   // (bumped when a pool leaves the table: the recording threads' caches go stale)
struct TlPool {
    Pool* p;
    uint64_t gen;
};
thread_local TlPool tl_pools[1024];   // (a parallel replay thread's: by 64 KB page, read without the lock)

Pool* pool_of(uint64_t guest, uint64_t size) {
    if (!size || size > UINT64_MAX - guest) return nullptr;
    if (last_pool && guest >= last_pool->lo && guest + size <= last_pool->hi) return last_pool;
    Pool*& slot = pool_cache[(guest >> 16) & 4095];
    if (slot && guest >= slot->lo && guest + size <= slot->hi) return last_pool = slot;
    Pool* found = pool_lookup(guest, size);
    if (found) slot = found;
    return found;
}

// ---- (afterglow) RX_VK_NOCPU_DEVICE=1: a CPU_NO_ACCESS pool the guest never committed is a buffer in VRAM. Importing it
// committed and pinned all of it (the vmap walk maps every page of the physical pools behind the game's virtual ones: ~1.4 GB
// a Duskbloods game), though the CPU never touches it (nvnMemoryPoolMap refuses such pools): what the GPU writes there is all
// it holds. Its whole range is one buffer, made zeroed at its first GPU use (reserved guest memory reads as zero), never
// imported, mirrored, given back or remade larger; host imports are kept out of it. A pool the guest has committed any of
// keeps the import (RX_VK_NOCPU_COMMITTED_MB: up to that much is copied in). The texture paths read and write it through its
// buffer (memory_device_io). The pool flags come from the exe's export hos_nvn_pool_list (an older exe: off). (pools_mu) ----
typedef int (*PoolListFn)(uint64_t* addr, uint64_t* size, uint32_t* flags, int max);
agvk_nocpu::Ranges nocpu_known;    // (the CPU_NO_ACCESS pools of the last list read)
std::vector<uint64_t> nocpu_listed;   // (every pool's start in that list: a pool not in it has the list read again)
uint32_t nocpu_list_gen = ~0u;
std::vector<uint64_t> nocpu_unlisted;   // (pools the list lacked when read for them at that generation: not read again for them)
std::map<uint64_t, uint64_t> nocpu_refused;   // (pools found committed, or not made in VRAM: lo -> hi; not tried again)
agvk_nocpu::Ranges nocpu_dev;      // (the pools in VRAM; read by other threads under nocpu_dev_mu)
SRWLOCK nocpu_dev_mu = SRWLOCK_INIT;
std::atomic<int> nocpu_dev_count{0};
uint64_t nocpu_clamp_run(uint64_t guest, uint64_t avail) {   // (a pool in VRAM is a buffer of its own: not past its edge, into it or out of it)
    if (!nocpu_dev_count.load(std::memory_order_acquire)) return avail;
    AcquireSRWLockShared(&nocpu_dev_mu);
    avail = agvk_nocpu::clamp_run(nocpu_dev, guest, avail);
    ReleaseSRWLockShared(&nocpu_dev_mu);
    return avail;
}
int64_t st_nocpu_made = 0, st_nocpu_bytes = 0, st_nocpu_copied = 0, st_nocpu_unbound = 0;

PoolListFn nocpu_list_fn() {
    static const PoolListFn fn = []() -> PoolListFn {
        const char* e = getenv("RX_VK_NOCPU_DEVICE");
        if (!e || atoi(e) == 0) return nullptr;
#ifdef _WIN32
        const PoolListFn f = (PoolListFn)(void*)GetProcAddress(GetModuleHandleW(nullptr), "hos_nvn_pool_list");
#elif defined(__linux__)
        const PoolListFn f = (PoolListFn)dlsym(RTLD_DEFAULT, "hos_nvn_pool_list");
#else
        const PoolListFn f = nullptr;
#endif
        logf("vk: RX_VK_NOCPU_DEVICE: %s", f ? "CPU_NO_ACCESS pools the guest never committed go in VRAM, never imported"
                                             : "off (this executable does not export hos_nvn_pool_list)");
        return f;
    }();
    return fn;
}
bool nocpu_on() { return nocpu_list_fn() != nullptr; }

void nocpu_read_list() {
    static std::vector<uint64_t> a(512), s(512);
    static std::vector<uint32_t> f(512);
    const int n = std::clamp(nocpu_list_fn()(a.data(), s.data(), f.data(), (int)a.size()), 0, (int)a.size());
    nocpu_known.from_list(a.data(), s.data(), f.data(), n, align);
    nocpu_listed.assign(a.begin(), a.begin() + n);
    for (uint64_t& x : nocpu_listed) x &= ~(align - 1);
    std::sort(nocpu_listed.begin(), nocpu_listed.end());
    const uint32_t g = host->maps_generation();
    if (g != nocpu_list_gen || nocpu_unlisted.size() >= 1024) nocpu_unlisted.clear();
    nocpu_list_gen = g;
}
/// The list as of now for the game pool at lo: read again when the mappings changed, or once more for a pool it lacks (a
/// mapping that is no NVN pool is not in it: not read again for that one until the mappings change)
void nocpu_list_for(uint64_t lo) {
    if (nocpu_list_gen == host->maps_generation() &&
        (std::binary_search(nocpu_listed.begin(), nocpu_listed.end(), lo) ||
         std::find(nocpu_unlisted.begin(), nocpu_unlisted.end(), lo) != nocpu_unlisted.end()))
        return;
    nocpu_read_list();
    if (!std::binary_search(nocpu_listed.begin(), nocpu_listed.end(), lo)) nocpu_unlisted.push_back(lo);
}

// ---- pools imported in the background: an import took 5-45 ms (the driver locks the pages; the game's threads keep
// the address space busy committing theirs), and the game makes ~13 pools a second. The host says when the game makes
// one (memory_pool_created), a thread of ours imports it, and a lookup that finds one under way waits for it rather
// than importing it again. Imports made are handed over in a list (the lookup holds pools_mu, the thread never). ----
std::mutex bg_mu;
std::condition_variable bg_cv, bg_done_cv;
std::deque<std::pair<uint64_t, uint64_t>> bg_queue;
std::vector<uint64_t> bg_inflight;           // (lo of the ranges queued or being imported)
std::vector<std::pair<uint64_t, Pool>> bg_ready;
int64_t st_bg_imports, st_bg_waits, st_prefetch_sent, st_prefetch_used, st_prefetch_dropped;
void bg_main();
void bg_start() {   // (bg_mu held)
    static bool started;
    if (!started) {
        started = true;
        std::thread(bg_main).detach();
    }
}

void bg_main() {
    SetThreadDescription(GetCurrentThread(), L"agvk imports");
    for (;;) {
        std::pair<uint64_t, uint64_t> r;
        {
            std::unique_lock lk(bg_mu);
            bg_cv.wait(lk, [] { return !bg_queue.empty(); });
            r = bg_queue.front();
            bg_queue.pop_front();
        }
        Pool p;
        const bool ok = import_pool(r.first, r.second, p);
        std::lock_guard lk(bg_mu);
        p.prefetched = true;
        if (ok) bg_ready.push_back({r.first, p}), st_bg_imports++;
        std::erase(bg_inflight, r.first);
        bg_done_cv.notify_all();
    }
}

// (MoltenVK) buffers with device addresses are resident in every in-flight encoder, so freeing one fails those command
// buffers ("Invalid Resource"): they are held and freed with the queue idle. RX_VK_QUIET_FREE=0/1, on by default there
struct Grave {
    VkBuffer buffer = VK_NULL_HANDLE;
    VmaAllocation alloc = nullptr;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    std::vector<VkDeviceMemory> pieces;
};
std::vector<Grave> graves;   // (pools_mu held)
bool quiet_free_on() {
    static const bool on = getenv("RX_VK_QUIET_FREE") ? atoi(getenv("RX_VK_QUIET_FREE")) != 0 : dev.portability;
    return on;
}
void grave_free(Grave& g) {
    if (g.alloc) destroy_buffer(g.buffer, g.alloc);
    else if (g.buffer) vkDestroyBuffer(dev.device, g.buffer, nullptr);
    if (g.memory) vkFreeMemory(dev.device, g.memory, nullptr);
    for (VkDeviceMemory m : g.pieces) vkFreeMemory(dev.device, m, nullptr);
}
void release(Grave g) {   // (pools_mu held)
    if (quiet_free_on()) graves.push_back(std::move(g));
    else grave_free(g);
}

/// The imports the thread made, into the table (pools_mu held); one already there makes the new one redundant
void bg_drain() {
    std::vector<std::pair<uint64_t, Pool>> ready;
    {
        std::lock_guard lk(bg_mu);
        if (bg_ready.empty()) return;
        ready.swap(bg_ready);
    }
    for (auto& [lo, p] : ready) {
        auto imp = imported.find(lo);
        if (imp != imported.end() && imp->second.hi >= p.hi) {
            release({p.buffer, nullptr, p.memory, std::move(p.pieces)});
            continue;
        }
        bool overlap = false;   // (amd-fix: a chunk imported ahead that an import made since covers in part: the pools stay disjoint)
        for (auto o = imported.lower_bound(p.hi); o != imported.begin();) {
            --o;
            if (o == imp) continue;
            if (o->second.hi <= p.lo) {
                if (o->second.hi + (1ull << 30) < p.lo) break;
                continue;
            }
            overlap = true;
            break;
        }
        if (overlap) {
            st_prefetch_dropped++;
            release({p.buffer, nullptr, p.memory, std::move(p.pieces)});
            continue;
        }
        if (imp != imported.end()) retire_pool(imp);
        imported.emplace(lo, p);
        guest_pages_set(p.lo, p.hi, p.address);
    }
}

/// (amd-fix) An import on the replay thread stalled it 20-75 ms on an RX 9060 XT (the driver locks the chunk's pages, the
/// commit of fresh ones), a tiny uniform buffer's binding as long, ~40 times entering Kokiri: hitches. The chunks next to
/// one imported on demand, inside the game's pools, are imported ahead by the background thread; a lookup that needs one
/// still under way waits for it (less than importing it), and a chunk imported ahead and first bound sends for its own
/// neighbours. RX_VK_PREFETCH_CHUNKS: how many on each side (default 0: off, the background imports slowed the replay thread's own to 80-127 ms on AMD). (pools_mu held)
void prefetch_chunks(uint64_t lo, uint64_t hi, uint64_t chunk) {
    static const int n = getenv("RX_VK_PREFETCH_CHUNKS") ? std::max(0, atoi(getenv("RX_VK_PREFETCH_CHUNKS"))) : 0;
    if (n <= 0 || !chunk || !dev.external_memory_host || hi <= lo) return;
    auto in_game_pool = [](uint64_t a, uint64_t b) {
        auto g = std::lower_bound(guest_pools.begin(), guest_pools.end(), b, [](const GuestPool& p, uint64_t v) { return p.lo < v; });
        return g != guest_pools.begin() && std::prev(g)->hi > a;
    };
    auto imported_over = [](uint64_t a, uint64_t b) {
        for (auto o = imported.lower_bound(b); o != imported.begin();) {
            --o;
            if (o->second.hi > a) return true;
            if (o->second.hi + (1ull << 30) < a) break;
        }
        return false;
    };
    std::vector<std::pair<uint64_t, uint64_t>> want;
    for (int k = 0; k < n; k++) {
        const uint64_t up = hi + (uint64_t)k * chunk;
        if (up < UINT64_MAX - chunk) want.push_back({up, up + chunk});
        const uint64_t down = (uint64_t)(k + 1) * chunk;
        if (lo >= down) want.push_back({lo - down, lo - down + chunk});
    }
    if (nocpu_on() && nocpu_list_gen != host->maps_generation()) nocpu_read_list();
    std::lock_guard lk(bg_mu);
    for (const auto& [a, b] : want) {
        if (b > (1ull << 40) || !in_game_pool(a, b) || imported_over(a, b)) continue;
        if (nocpu_on() && nocpu_known.overlaps(a, b)) continue;   // (RX_VK_NOCPU_DEVICE: theirs stay uncommitted)
        if (std::find(bg_inflight.begin(), bg_inflight.end(), a) != bg_inflight.end()) continue;
        if (bg_inflight.size() >= 16) break;
        bg_start();
        bg_inflight.push_back(a);
        bg_queue.push_back({a, b});
        st_prefetch_sent++;
    }
    bg_cv.notify_one();
}

void nocpu_barrier(VkCommandBuffer cmd, VkPipelineStageFlags2 src, VkAccessFlags2 src_access, VkPipelineStageFlags2 dst,
                   VkAccessFlags2 dst_access) {
    VkMemoryBarrier2 b{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
    b.srcStageMask = src, b.srcAccessMask = src_access, b.dstStageMask = dst, b.dstAccessMask = dst_access;
    VkDependencyInfo di{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    di.memoryBarrierCount = 1;
    di.pMemoryBarriers = &b;
    vkCmdPipelineBarrier2(cmd, &di);
}
VkCommandPool nocpu_cpool = VK_NULL_HANDLE;   // (nocpu_run's)
VkCommandBuffer nocpu_cmd = VK_NULL_HANDLE;
VkFence nocpu_fence = VK_NULL_HANDLE;
/// The transfers rec records into a command buffer of their own, submitted after the held submits and waited for; after_all:
/// after everything the queue was given before (the GPU's writes there seen). Its writes before whatever comes next, the
/// host's reads too. (pools_mu held: one at a time)
template <class Rec>
bool nocpu_run(bool after_all, Rec rec) {
    VkCommandPool& cpool = nocpu_cpool;
    VkCommandBuffer& cmd = nocpu_cmd;
    VkFence& fence = nocpu_fence;
    if (!cpool) {
        VkCommandPoolCreateInfo pi{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        pi.queueFamilyIndex = dev.queue_family;
        pi.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
        VkCommandBufferAllocateInfo ci{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        VkFenceCreateInfo fi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        if (vkCreateCommandPool(dev.device, &pi, nullptr, &cpool) == VK_SUCCESS) {
            ci.commandPool = cpool;
            ci.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
            ci.commandBufferCount = 1;
            vkAllocateCommandBuffers(dev.device, &ci, &cmd);
            vkCreateFence(dev.device, &fi, nullptr, &fence);
        }
    }
    if (!cmd || !fence) return false;
    VkCommandBufferBeginInfo cb{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    cb.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkResetCommandPool(dev.device, cpool, 0);
    if (vkBeginCommandBuffer(cmd, &cb) != VK_SUCCESS) return false;
    if (after_all)
        nocpu_barrier(cmd, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_WRITE_BIT, VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT,
                      VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT);
    rec(cmd);
    nocpu_barrier(cmd, VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                  VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_2_HOST_BIT,
                  VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT | VK_ACCESS_2_HOST_READ_BIT);
    if (vkEndCommandBuffer(cmd) != VK_SUCCESS) return false;
    VkCommandBufferSubmitInfo cbi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO};
    cbi.commandBuffer = cmd;
    VkSubmitInfo2 si{VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
    si.commandBufferInfoCount = 1;
    si.pCommandBufferInfos = &cbi;
    VkResult r;
    {
        std::lock_guard qk(dev.present_mu);
        queue_flush_locked();
        r = queue_submit2(dev.queue, 1, &si, fence, SUBMIT_WHY_SPARSE);
    }
    if (r != VK_SUCCESS) return false;
    const bool done = vkWaitForFences(dev.device, 1, &fence, VK_TRUE, UINT64_MAX) == VK_SUCCESS;
    vkResetFences(dev.device, 1, &fence);
    return done;
}

/// Its buffer: device-local memory, zeroed on the queue before anything can use it
bool nocpu_make(uint64_t lo, uint64_t hi, Pool& p) {
    const uint64_t bytes = hi - lo;
    uint64_t used = 0, budget = 0;
    if (vram_usage(&used, &budget) && used + bytes > budget / 10 * 9) {
        logf("vk: pool %#llx..%#llx (%llu MB) not made in VRAM: %llu of %llu MB used; imported as before", (unsigned long long)lo,
             (unsigned long long)hi, (unsigned long long)(bytes >> 20), (unsigned long long)(used >> 20),
             (unsigned long long)(budget >> 20));
        return false;
    }
    VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bi.size = bytes;
    bi.usage = kUsage;
    if (vkCreateBuffer(dev.device, &bi, nullptr, &p.buffer) != VK_SUCCESS) return false;
    VkMemoryRequirements mr{};
    vkGetBufferMemoryRequirements(dev.device, p.buffer, &mr);
    uint32_t type = UINT32_MAX;
    for (int pass = 0; pass < 2 && type == UINT32_MAX; pass++)   // (device-local, not host-visible first: not the BAR's)
        for (uint32_t i = 0; i < dev.memory.memoryTypeCount && type == UINT32_MAX; i++) {
            const VkMemoryPropertyFlags f = dev.memory.memoryTypes[i].propertyFlags;
            if ((mr.memoryTypeBits >> i & 1) && (f & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) &&
                (pass || !(f & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)))
                type = i;
        }
    VkMemoryDedicatedAllocateInfo ded{VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO};
    ded.buffer = p.buffer;
    VkMemoryAllocateFlagsInfo fl{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO};
    fl.flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT;
    fl.pNext = &ded;
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.pNext = &fl;
    ai.allocationSize = mr.size;
    ai.memoryTypeIndex = type;
    if (type == UINT32_MAX || vkAllocateMemory(dev.device, &ai, nullptr, &p.memory) != VK_SUCCESS) {
        vkDestroyBuffer(dev.device, p.buffer, nullptr);
        p.buffer = VK_NULL_HANDLE, p.memory = VK_NULL_HANDLE;
        return false;
    }
    vkBindBufferMemory(dev.device, p.buffer, p.memory, 0);
    const bool zeroed = nocpu_run(false, [&](VkCommandBuffer cmd) { vkCmdFillBuffer(cmd, p.buffer, 0, VK_WHOLE_SIZE, 0); });
    if (!zeroed) {
        vkDestroyBuffer(dev.device, p.buffer, nullptr);
        vkFreeMemory(dev.device, p.memory, nullptr);
        p.buffer = VK_NULL_HANDLE, p.memory = VK_NULL_HANDLE;
        return false;
    }
    VkBufferDeviceAddressInfo da{VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO};
    da.buffer = p.buffer;
    p.address = vkGetBufferDeviceAddress(dev.device, &da);
    p.lo = p.range_lo = lo, p.hi = p.range_hi = hi;
    p.device_only = true;
    p.mstate = Pool::MIRROR_REFUSED;   // (it is in VRAM already, and nothing of it is in guest memory to sync)
    return true;
}

/// The bytes of guest memory [lo, hi) committed (VirtualQuery)
uint64_t nocpu_guest_committed(uint64_t lo, uint64_t hi) {
    uint8_t* base = host->guest_base();
    return agvk_nocpu::committed_bytes(lo, hi - lo, [&](uint64_t a, uint64_t* end, bool* c) {
        MEMORY_BASIC_INFORMATION mi{};
        if (VirtualQuery(base + a, &mi, sizeof mi) != sizeof mi) return false;
        *end = (uint64_t)((uint8_t*)mi.BaseAddress + mi.RegionSize - base);
        *c = mi.State == MEM_COMMIT;
        return true;
    });
}
/// (a pool found committed) its committed runs into runs, and a line: where, and how many of those bytes are not zero
void nocpu_log_committed(uint64_t lo, uint64_t hi, std::vector<std::pair<uint64_t, uint64_t>>& runs) {
    uint8_t* base = host->guest_base();
    runs.clear();
    if (!agvk_nocpu::committed_runs(lo, hi - lo, [&](uint64_t a, uint64_t* end, bool* c) {
            MEMORY_BASIC_INFORMATION mi{};
            if (VirtualQuery(base + a, &mi, sizeof mi) != sizeof mi) return false;
            *end = (uint64_t)((uint8_t*)mi.BaseAddress + mi.RegionSize - base);
            *c = mi.State == MEM_COMMIT;
            return true;
        }, runs))
        runs.clear();
    static int logged;
    if (logged >= 16) return;
    uint64_t bytes = 0, nonzero = 0, scanned = 0;
    char where[400] = "";
    for (size_t i = 0; i < runs.size(); i++) {
        const auto [a, b] = runs[i];
        bytes += b - a;
        for (uint64_t q = a; q + 8 <= b && scanned < (64ull << 20); q += 8, scanned += 8) {   // (committed: read without a fault)
            uint64_t v;
            std::memcpy(&v, base + q, 8);
            for (; v; v >>= 8) nonzero += (v & 0xff) != 0;
        }
        if (i < 8) {
            const size_t at = strlen(where);
            snprintf(where + at, sizeof where - at, " +%#llx..+%#llx", (unsigned long long)(a - lo), (unsigned long long)(b - lo));
        }
    }
    logged++;
    logf("vk: pool %#llx..%#llx CPU_NO_ACCESS: %llu KB of it committed in %zu run(s)%s%s, %llu bytes there not zero%s", (unsigned long long)lo,
         (unsigned long long)hi, (unsigned long long)(bytes >> 10), runs.size(), where, runs.size() > 8 ? " ..." : "",
         (unsigned long long)nonzero, bytes > scanned ? " (in the first 64 MB)" : "");
}
/// (RX_VK_NOCPU_COMMITTED_MB) the committed runs of a pool copied into its new buffer, after its zeroing
bool nocpu_copy_in(Pool& p, const std::vector<std::pair<uint64_t, uint64_t>>& runs) {
    uint64_t bytes = 0;
    for (const auto& [a, b] : runs) bytes += b - a;
    VkBuffer sb = VK_NULL_HANDLE;
    VmaAllocation sa = nullptr;
    void* map = nullptr;
    if (!bytes || !create_buffer_cached(bytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, sb, sa, &map, false, "vk-device-io") || !map)
        return false;
    std::vector<VkBufferCopy> c;
    uint64_t at = 0;
    for (const auto& [a, b] : runs) {
        std::memcpy((uint8_t*)map + at, host->guest_base() + a, b - a);
        c.push_back({at, a - p.lo, b - a});
        at += b - a;
    }
    flush_mapped(sa, bytes);
    const bool ok = nocpu_run(false, [&](VkCommandBuffer cmd) { vkCmdCopyBuffer(cmd, sb, p.buffer, (uint32_t)c.size(), c.data()); });
    destroy_buffer(sb, sa);
    return ok;
}
/// The pool in VRAM for a request inside the game's pool g, made at the first use; null: not one (imported as before)
Pool* nocpu_pool_for(const GuestPool& g) {
    auto imp = imported.find(g.lo);
    if (imp != imported.end() && imp->second.device_only) return imp->second.hi == g.hi ? &imp->second : nullptr;
    if (nocpu_refused.count(g.lo) && nocpu_refused[g.lo] == g.hi) return nullptr;
    nocpu_list_for(g.lo);
    const agvk_nocpu::Range* x = nocpu_known.find(g.lo);
    if (!x || x->lo != g.lo || x->hi != g.hi) return nullptr;   // (not CPU_NO_ACCESS, or not the same range)
    const auto refuse = [&](const char* why, uint64_t mb) {
        nocpu_refused[g.lo] = g.hi;
        static int logged;
        if (logged++ < 16)
            logf("vk: pool %#llx..%#llx (%llu MB, NVN flags %#x) CPU_NO_ACCESS, %s%s%llu MB: imported as before", (unsigned long long)g.lo,
                 (unsigned long long)g.hi, (unsigned long long)((g.hi - g.lo) >> 20), x->flags, why, mb ? " " : "", (unsigned long long)mb);
        return nullptr;
    };
    if (g.hi - g.lo > (1ull << 30)) return refuse("larger than an import may be (1 GB)", 0);   // (the table's scans assume it)
    // (an import there already: its pages are committed, and the GPU may hold what it wrote in them)
    for (auto o = imported.lower_bound(g.hi); o != imported.begin();) {
        --o;
        if (o->second.hi <= g.lo) {
            if (o->second.hi + (1ull << 30) < g.lo) break;
            continue;
        }
        return refuse("an import holds part of it already", 0);
    }
    const uint64_t committed = nocpu_guest_committed(g.lo, g.hi);
    // (RX_VK_NOCPU_COMMITTED_MB=<n>: a pool with up to n MB of it committed moves too, those pages copied into its buffer: what
    // the GPU would find there at its first use)
    static const uint64_t copy_max =
        (uint64_t)(getenv("RX_VK_NOCPU_COMMITTED_MB") ? std::max(0, atoi(getenv("RX_VK_NOCPU_COMMITTED_MB"))) : 0) << 20;
    std::vector<std::pair<uint64_t, uint64_t>> runs;
    if (committed) {
        nocpu_log_committed(g.lo, g.hi, runs);
        if (!copy_max || committed > copy_max || runs.empty())
            return refuse("but the guest committed", committed >> 20 ? committed >> 20 : 1);
    }
    Pool p;
    const auto t0 = std::chrono::steady_clock::now();
    if (!nocpu_make(g.lo, g.hi, p)) return refuse("no VRAM buffer made for it", 0);
    if (!runs.empty() && !nocpu_copy_in(p, runs)) {
        vkDestroyBuffer(dev.device, p.buffer, nullptr);
        vkFreeMemory(dev.device, p.memory, nullptr);
        return refuse("its committed pages not copied into VRAM,", committed >> 20 ? committed >> 20 : 1);
    }
    st_nocpu_made++, st_nocpu_bytes += (int64_t)(g.hi - g.lo), st_nocpu_copied += (int64_t)committed;
    {
        AcquireSRWLockExclusive(&nocpu_dev_mu);
        nocpu_dev.add(g.lo, g.hi, x->flags);
        nocpu_dev_count.store((int)nocpu_dev.r.size(), std::memory_order_release);
        nocpu_ver.fetch_add(1, std::memory_order_release);
        ReleaseSRWLockExclusive(&nocpu_dev_mu);
    }
    logf("vk: pool %#llx..%#llx (%llu MB, NVN flags %#x) CPU_NO_ACCESS, %s: in VRAM, zeroed in %.1f ms (%lld pools, "
         "%lld MB so)", (unsigned long long)g.lo, (unsigned long long)g.hi, (unsigned long long)((g.hi - g.lo) >> 20), x->flags,
         committed ? "its committed pages copied in" : "never committed",
         std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count(), (long long)st_nocpu_made,
         (long long)(st_nocpu_bytes >> 20));
    imp = imported.emplace(g.lo, p).first;
    guest_pages_set(p.lo, p.hi, p.address);
    pools_gen++;
    return &imp->second;
}
/// Whether [lo, hi) reaches into a pool in VRAM (import_pool, any thread): such an import is refused, logged a few times
bool nocpu_in_vram(uint64_t lo, uint64_t hi) {
    if (!nocpu_dev_count.load(std::memory_order_acquire)) return false;
    AcquireSRWLockShared(&nocpu_dev_mu);
    const bool in = nocpu_dev.overlaps(lo, hi);
    ReleaseSRWLockShared(&nocpu_dev_mu);
    static std::atomic<int> logged{0};
    if (in && logged++ < 8)
        logf("vk: import %#llx..%#llx refused: it reaches into a pool held in VRAM", (unsigned long long)lo, (unsigned long long)hi);
    return in;
}
/// (pools_mu held) a buffer binding no pool holds: when it reaches into a pool in VRAM (a range over the edge of one: no one buffer
/// holds it), counted and the first ones logged
void nocpu_note_unbound(uint64_t gpu, uint64_t guest, uint64_t size) {
    if (!nocpu_dev_count.load(std::memory_order_relaxed) || !size || guest > UINT64_MAX - size) return;
    if (!nocpu_dev.overlaps(guest, guest + size)) return;
    st_nocpu_unbound++;
    const agvk_nocpu::Range* x = nocpu_dev.find(guest);
    if (!x) x = nocpu_dev.find(guest + size - 1);
    static int logged;
    if (logged++ < 24)
        logf("vk: binding %#llx +%#llx (guest %#llx) reaches over the edge of a pool held in VRAM (%#llx..%#llx): not bound (%lld so)",
             (unsigned long long)gpu, (unsigned long long)size, (unsigned long long)guest, (unsigned long long)(x ? x->lo : 0),
             (unsigned long long)(x ? x->hi : 0), (long long)st_nocpu_unbound);
}
/// (memory_sync) a pool in VRAM whose game pool is gone or other now leaves the table; its memory goes once the GPU is done
void nocpu_drop_gone() {
    if (!nocpu_on()) return;
    auto game_pool_is = [](uint64_t lo, uint64_t hi) {
        auto g = std::lower_bound(guest_pools.begin(), guest_pools.end(), lo, [](const GuestPool& p, uint64_t v) { return p.lo < v; });
        return g != guest_pools.end() && g->lo == lo && g->hi == hi;
    };
    std::erase_if(nocpu_refused, [&](const auto& kv) { return !game_pool_is(kv.first, kv.second); });
    if (!nocpu_dev_count.load(std::memory_order_relaxed)) return;
    if (nocpu_list_gen != host->maps_generation()) nocpu_read_list();
    std::vector<agvk_nocpu::Range> gone;   // (and one made again over the same range, not CPU_NO_ACCESS now)
    for (const agvk_nocpu::Range& x : nocpu_dev.r) {   // (written only here and in pool_lookup, both under pools_mu)
        const agvk_nocpu::Range* k = nocpu_known.find(x.lo);
        if (!game_pool_is(x.lo, x.hi) || !k || k->lo != x.lo || k->hi != x.hi) gone.push_back(x);
    }
    for (const agvk_nocpu::Range& x : gone) {
        AcquireSRWLockExclusive(&nocpu_dev_mu);
        nocpu_dev.remove(x.lo);
        nocpu_dev_count.store((int)nocpu_dev.r.size(), std::memory_order_release);
        nocpu_ver.fetch_add(1, std::memory_order_release);
        ReleaseSRWLockExclusive(&nocpu_dev_mu);
        logf("vk: pool %#llx..%#llx in VRAM: the game's pool is gone, its buffer goes once the GPU is done with it",
             (unsigned long long)x.lo, (unsigned long long)x.hi);
        auto it = imported.find(x.lo);
        if (it != imported.end() && it->second.device_only) retire_pool(it);
    }
}
} // namespace
/// (RX_VK_NOCPU_DEVICE) whether the GPU range [gpu, gpu + size) lies in pools held in VRAM only: its guest memory holds
/// nothing (reads of it would commit zeros), what the GPU wrote there is in the pool's buffer
bool memory_device_only(uint64_t gpu, uint64_t size) {
    if (!nocpu_dev_count.load(std::memory_order_acquire)) return false;
    static thread_local agvk_nocpu::Ranges dev_now;   // (a copy: the host's translations are not made under the lock)
    AcquireSRWLockShared(&nocpu_dev_mu);
    dev_now.r = nocpu_dev.r;
    ReleaseSRWLockShared(&nocpu_dev_mu);
    return agvk_nocpu::in_device_pools(dev_now, gpu, size, [](uint64_t a) { return host->gpu_guest(a); });
}
bool memory_device_io(uint64_t gpu, void* data, uint64_t n, bool write) {
    if (!n) return true;
    if (!nocpu_dev_count.load(std::memory_order_acquire) || n > UINT64_MAX - gpu) return false;
    ParLock plk;   // (before pools_mu, always)
    std::lock_guard lk(pools_mu);   // (the pools stay while their buffers are read; nocpu_dev is written under it)
    std::vector<Pool*> bufs;
    const auto guest = [](uint64_t a) { return a < agvk_nocpu::kVirtualBase ? a : host->gpu_guest(a); };
    const auto mapped = [&](uint64_t a) { return guest(a) != 0; };
    const auto where = [&](uint64_t a, uint64_t k, uint64_t* b, uint64_t* off) {
        const uint64_t g = guest(a);
        const agvk_nocpu::Range* x = nocpu_dev.find(g);
        if (!x || k > x->hi - g) return false;
        auto it = imported.find(x->lo);
        if (it == imported.end() || !it->second.device_only || !it->second.buffer) return false;
        Pool* p = &it->second;
        auto f = std::find(bufs.begin(), bufs.end(), p);
        *b = (uint64_t)(f - bufs.begin());
        if (f == bufs.end()) bufs.push_back(p);
        *off = g - p->lo;
        return true;
    };
    constexpr uint64_t kChunk = 64ull << 20;   // (the staging buffer's size at most)
    // (4.5A) RX_VK_DEVIO_STAGING_MB=<n>: one host-visible staging buffer of min(n, 64 MB) kept between calls, instead of
    // a buffer made and freed per call (a vkAllocateMemory and a vkFreeMemory of up to 64 MB on the caller's thread, with
    // pools_mu held across them). 0: made and freed per call, as before.
    static const uint64_t staging_keep = []() -> uint64_t {
        const char* e = getenv("RX_VK_DEVIO_STAGING_MB");
        const long mb = e ? strtol(e, nullptr, 10) : 0;
        return (uint64_t)(mb > 0 ? mb : 0) << 20;
    }();
    static VkBuffer kept_buf = VK_NULL_HANDLE;
    static VmaAllocation kept_alloc = nullptr;
    static void* kept_map = nullptr;
    const uint64_t step = staging_keep ? std::min(kChunk, staging_keep) : kChunk;
    VkBuffer sb = kept_buf;
    VmaAllocation sa = kept_alloc;
    void* map = kept_map;
    if (!sb) {
        const uint64_t size = staging_keep ? step : std::min(n, kChunk);   // (the kept one is made at its full size)
        if (!create_buffer_cached(size, VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, sb, sa, &map,
                                  false, "vk-device-io") || !map)
            return false;
        if (staging_keep) {
            kept_buf = sb, kept_alloc = sa, kept_map = map;
            logf("vk: device I/O: a %llu MB staging buffer kept (RX_VK_DEVIO_STAGING_MB)", (unsigned long long)(step >> 20));
        }
    }
    uint8_t* d = (uint8_t*)data;
    if (!write) std::memset(d, 0, n);
    std::vector<agvk_nocpu::IoPart> parts;
    bool ok = true;
    for (uint64_t at = 0; at < n && ok; at += step) {
        const uint64_t len = std::min(step, n - at);
        if (!agvk_nocpu::io_parts(gpu + at, len, mapped, where, parts)) {
            ok = false;
            break;
        }
        if (parts.empty()) continue;
        if (write) {
            for (const auto& p : parts) std::memcpy((uint8_t*)map + p.at, d + at + p.at, p.n);
            flush_mapped(sa, len);
        }
        ok = nocpu_run(true, [&](VkCommandBuffer cmd) {
            for (const auto& p : parts) {
                const VkBufferCopy r = write ? VkBufferCopy{p.at, p.offset, p.n} : VkBufferCopy{p.offset, p.at, p.n};
                vkCmdCopyBuffer(cmd, write ? sb : bufs[p.buffer]->buffer, write ? bufs[p.buffer]->buffer : sb, 1, &r);
            }
        });
        if (ok && !write) {
            invalidate_mapped(sa, len);
            for (const auto& p : parts) std::memcpy(d + at + p.at, (const uint8_t*)map + p.at, p.n);
        }
    }
    if (!staging_keep) destroy_buffer(sb, sa);   // (the kept one lives to the process's end)
    static std::atomic<int64_t> calls{0}, bytes{0};
    const int64_t k = ++calls, b = bytes += (int64_t)n;
    if (k <= 8 || k % 500 == 0)
        logf("vk: pools in VRAM: %s %#llx +%#llx through a staging buffer: %s (%lld so, %lld KB)", write ? "written" : "read",
             (unsigned long long)gpu, (unsigned long long)n, ok ? "done" : "FAILED", (long long)k, (long long)(b >> 10));
    return ok;
}
void memory_device_prepare(uint64_t gpu, uint64_t n) {
    if (!nocpu_on() || !n || n > UINT64_MAX - gpu) return;
    std::vector<std::pair<uint64_t, uint64_t>> runs;   // (the guest ranges, by 64 KB page above 1 TB)
    if (gpu < agvk_nocpu::kVirtualBase) {
        runs.push_back({gpu, gpu + n});
    } else {
        for (uint64_t a = gpu; a < gpu + n;) {
            const uint64_t k = std::min(gpu + n - a, agvk_nocpu::kVPage - (a & (agvk_nocpu::kVPage - 1)));
            if (const uint64_t g = host->gpu_guest(a)) {
                if (!runs.empty() && runs.back().second == g) runs.back().second = g + k;
                else runs.push_back({g, g + k});
            }
            a += k;
        }
    }
    ParLock plk;
    std::lock_guard lk(pools_mu);
    for (const auto& [lo, hi] : runs)
        for (uint64_t a = lo; a < hi;) {   // (each game pool the run reaches: in VRAM now, or refused as at a GPU use; never imported)
            auto it = std::upper_bound(guest_pools.begin(), guest_pools.end(), a, [](uint64_t v, const GuestPool& p) { return v < p.lo; });
            if (it == guest_pools.begin() || (it - 1)->hi <= a) {
                if (it == guest_pools.end()) break;
                a = it->lo;   // (between pools: on to the next)
                continue;
            }
            nocpu_pool_for(*(it - 1));
            a = (it - 1)->hi;
        }
}
namespace {

Pool* pool_lookup(uint64_t guest, uint64_t size) {
    if (guest_pools.empty()) return nullptr;
    bg_drain();
    auto it = std::upper_bound(guest_pools.begin(), guest_pools.end(), guest,
                               [](uint64_t a, const GuestPool& p) { return a < p.lo; });
    if (it == guest_pools.begin()) return nullptr;
    --it;
    if (guest < it->lo || guest >= it->hi || !size || size > it->hi - guest) return nullptr;
    if (nocpu_on())
        if (Pool* d = nocpu_pool_for(*it)) {   // (RX_VK_NOCPU_DEVICE: a CPU_NO_ACCESS pool in VRAM, never imported)
            d->range_lo = guest, d->range_hi = guest + size;
            return last_pool = d;
        }
    // (imports by 16 MB chunk (RX_VK_IMPORT_CHUNK_MB), not by pool: each import cost 5-45 ms in the driver, more as
    // their number grew, and the game makes ~13 pools a second; a chunk covers the pools after it at no cost)
    static const uint64_t chunk = (uint64_t)(getenv("RX_VK_IMPORT_CHUNK_MB") ? std::max(0, atoi(getenv("RX_VK_IMPORT_CHUNK_MB"))) : 16) << 20;
    const GuestPool range = chunk ? GuestPool{guest, guest + size} : *it;
    auto covering = [&]() {
        auto c = imported.upper_bound(range.lo);
        if (c == imported.begin()) return imported.end();
        --c;
        return c->second.lo <= range.lo && c->second.hi >= range.hi ? c : imported.end();
    };
    auto imp = chunk ? covering() : imported.find(range.lo);
    if (chunk && range.hi > UINT64_MAX - (chunk - 1)) return nullptr;
    uint64_t want_lo = chunk ? range.lo / chunk * chunk : range.lo;
    uint64_t want_hi = chunk ? (range.hi + chunk - 1) / chunk * chunk : range.hi;
    if (chunk && nocpu_on()) {   // (a chunk reaches into no CPU_NO_ACCESS pool but its own: theirs stay uncommitted)
        nocpu_list_for(it->lo);
        nocpu_known.clip(range.lo, range.hi, want_lo, want_hi);
    }
    if (chunk && imp == imported.end()) imp = imported.find(want_lo);   // (a smaller one there: made again, larger)
    if (imp == imported.end() || imp->second.hi < range.hi) {   // (under way in the background: waited for)
        bool waited = false;
        {
            std::unique_lock lk(bg_mu);
            auto under_way = [&] {   // (the pool's own import, or a chunk of the range imported ahead)
                for (const uint64_t x : bg_inflight)
                    if (x == range.lo || (chunk && x >= want_lo && x < want_hi)) return true;
                return false;
            };
            if (under_way()) {
                bg_done_cv.wait(lk, [&] { return !under_way(); });
                waited = true;
                st_bg_waits++;
            }
        }
        if (waited) {
            bg_drain();
            imp = chunk ? covering() : imported.find(range.lo);
            if (chunk && imp == imported.end()) imp = imported.find(want_lo);
        }
    }
    if (imp == imported.end() || imp->second.hi < range.hi || imp->second.lo > range.lo) {
        // (the new pool takes in every imported pool its range overlaps, and they are retired: the imported pools stay
        // disjoint. A range crossing a chunk's end made the chunk's pool again, larger, over the next chunk, whose own
        // pool stayed: two mirrors of the same memory. MKW's GPU culling wrote its instance data (a 2.4 MB storage
        // buffer) through one, the draws read it through the other, synced from guest memory before the submission's
        // write-back: the instances of a frame before or older, objects popping in and out, one-frame flashes.)
        uint64_t lo = want_lo, hi = std::max(want_hi, imp != imported.end() ? imp->second.hi : 0);
        std::vector<uint64_t> overlapped;
        for (bool grew = true; grew;) {
            grew = false;
            overlapped.clear();
            auto it = imported.lower_bound(hi);   // (the pools starting below hi, the last ones first)
            while (it != imported.begin()) {
                --it;
                if (it->second.hi <= lo) {
                    if (it->second.hi + (1ull << 30) < lo) break;   // (imports are at most 1 GB: none further down reaches lo)
                    continue;
                }
                overlapped.push_back(it->first);
                if (it->second.lo < lo) lo = it->second.lo, grew = true;
                if (it->second.hi > hi) hi = it->second.hi, grew = true;
            }
        }
        if (hi - lo > (1ull << 30)) {   // (no larger than 1 GB: never leave overlapping pools in `imported`)
            static int logged_big;
            if (logged_big++ < 8)
                logf("vk: pool %#llx..%#llx would take in %zu pools, %llu MB: refused (over 1 GB)", (unsigned long long)lo,
                     (unsigned long long)hi, overlapped.size(), (unsigned long long)((hi - lo) >> 20));
            return nullptr;
        }
        Pool p;
        const auto t0 = std::chrono::steady_clock::now();
        const bool ok = import_pool(lo, hi, p);
        {
            const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
            static double total_ms;
            static int n, logged;
            total_ms += ms, n++;
            if ((ms >= 2.0 && logged++ < 200) || n % 256 == 0)
                logf("vk: pool %#llx+%#llx imported in %.1f ms (%d imports, %.0f ms in all)", (unsigned long long)range.lo,
                     (unsigned long long)(range.hi - range.lo), ms, n, total_ms);
        }
        if (!ok) {
            if (!import_cooling && failures++ < 16) {
                if (import_result != VK_SUCCESS)
                    logf("vk: pool %#llx+%#llx not imported (VkResult %d)", (unsigned long long)range.lo,
                         (unsigned long long)(range.hi - range.lo), (int)import_result);
                else
                    logf("vk: pool %#llx+%#llx not imported", (unsigned long long)range.lo,
                         (unsigned long long)(range.hi - range.lo));
            }
            return nullptr;
        }
        for (uint64_t k : overlapped) {   // (the pools it took in)
            auto o = imported.find(k);
            if (o != imported.end()) retire_pool(o);
        }
        imp = imported.emplace(p.lo, p).first;
        guest_pages_set(p.lo, p.hi, p.address);
        if (chunk) prefetch_chunks(p.lo, p.hi, chunk);
        if (overlapped.size() > 1) {
            static int logged_merge;
            if (logged_merge++ < 16)
                logf("vk: pool %#llx..%#llx took in %zu pools", (unsigned long long)p.lo, (unsigned long long)p.hi,
                     overlapped.size());
        }
        static int logged;
        if (logged++ < 8 || imported.size() % 256 == 0) logf("vk: %zu pools imported", imported.size());
    }
    if (imp->second.prefetched) {   // (first bound: its neighbours ahead in turn)
        imp->second.prefetched = false;
        st_prefetch_used++;
        prefetch_chunks(imp->second.lo, imp->second.hi, chunk);
        static int64_t logged_at;
        if (st_prefetch_used / 16 != logged_at) {
            logged_at = st_prefetch_used / 16;
            logf("vk: chunks imported ahead: %lld sent, %lld bound, %lld dropped; %lld waits", (long long)st_prefetch_sent,
                 (long long)st_prefetch_used, (long long)st_prefetch_dropped, (long long)st_bg_waits);
        }
    }
    imp->second.range_lo = range.lo, imp->second.range_hi = range.hi;
    return last_pool = &imp->second;
}

// ---- the VRAM mirror (after totk-pc-recomp's vk_memory.c) ----
// An imported pool keeps vertices, indices, constants and storage buffers in system memory, so a discrete GPU reads
// them over PCIe on every draw (TOTK measured ~110 ms of GPU time a frame on a 3090 Ti). A pool bound as a buffer
// gets a device-local copy, made at the start of the next submission, and from then on its bindings use the copy at
// the same offsets:
// - CPU -> mirror: at a submission's first use of a mirror, the pages the CPU wrote since its last sync (the page
//   write generations) are copied in, in the recording's upload command buffer (submitted right before it).
// - GPU -> guest: what the submission's shaders and copies may write into a mirror is copied back into the imported
//   pool at the submission's end, so the CPU (and everything that reads guest memory) sees it.
// RX_VK_MIRROR=1: mirrors; =2: read-only draw-input mirrors (mirror2_policy.h); RX_VK_MIRROR_MB: their budget (3072).
// (afterglow) on by default (RX_VK_MIRROR=0 turns it off): with RX_VK_MIRROR_WB_SKIP_CPU its write-back leaves the
// game thread's writes alone, so the HUD's glyphs survive; the mirror is the 5.9x phase-I GPU win.
mirror2::Mode mirror_mode() {
    static const mirror2::Mode m = [] {
        const char* e = getenv("RX_VK_MIRROR");
        const mirror2::Mode v = mirror2::mode_from_value(e ? atoi(e) : 1);
        logf("vk: VRAM mirror of buffer pools %s", v == mirror2::Mode::Full ? "on"
             : v == mirror2::Mode::ReadOnly ? "on (read-only draw inputs)" : "off");
        return v;
    }();
    return m;
}
bool mirror_on() {
    return mirror_mode() != mirror2::Mode::Off;
}
} // namespace
uint64_t device_vram_bytes() {
    uint64_t vram = 0;
    for (uint32_t h = 0; h < dev.memory.memoryHeapCount; h++)
        if (dev.memory.memoryHeaps[h].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) vram = std::max(vram, (uint64_t)dev.memory.memoryHeaps[h].size);
    return vram;
}
bool preset_caps_memory() {
    static const uint64_t nominal_gb[] = {0, 4, 6, 8, 12, 16};
    if (opts.preset <= 0 || opts.preset > 5) return true;   // (Custom: what the file says)
    const uint64_t vram = device_vram_bytes();
    return !vram || vram <= ((nominal_gb[opts.preset] << 30) + (768ull << 20));
}
namespace {
uint64_t mirror_budget() {
    // (a quarter of the card, at most the 3 GB it was for all: on a 6 GB laptop those and the textures were past what the card has)
    static const uint64_t b = [] {
        if (const char* e = getenv("RX_VK_MIRROR_MB")) return (uint64_t)atoi(e) << 20;
        uint64_t vram = 0;
        for (uint32_t h = 0; h < dev.memory.memoryHeapCount; h++)
            if (dev.memory.memoryHeaps[h].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) vram = std::max(vram, (uint64_t)dev.memory.memoryHeaps[h].size);
        // (cards of 4 GB or less: 1/8 of VRAM up to 256 MB; 6 GB cards: 1280 MB so total mirrors stay in VRAM instead of
        // spilling to PCIe; 8 GB+ cards: 1/4 of VRAM up to 3 GB)
        if (vram && vram <= (4ull << 30) + (512ull << 20)) return std::min<uint64_t>(vram / 8, 256ull << 20);
        if (vram && vram <= (6ull << 30) + (512ull << 20)) return (uint64_t)(1280ull << 20);
        return vram ? std::min<uint64_t>(vram / 4, 3072ull << 20) : (uint64_t)(3072ull << 20);
    }();
    // (the Insert menu's quality preset sets one, 256 MB at Minimum (4GB): it was never read, and an 8 GB card kept ~2 GB of
    // mirrors with the 4GB preset on, 2026-11-08)
    // (only on a card the preset is for: preset_caps_memory)
    if (opts.mirror_mb > 0 && !getenv("RX_VK_MIRROR_MB") && preset_caps_memory()) return (uint64_t)opts.mirror_mb << 20;
    return b;
}
// (afterglow, desk) RX_VK_MIRROR_SKIP_MB: pools at most this large stay in system memory (mirror_skip.h). Mode 1's
// write-backs can destroy a CPU write the game made while the submission was being recorded (SPEED.md M5), and the
// HUD's glyphs are written once: a lost first write is missing for the run. RX_VK_MIRROR=1 keeps working.
uint64_t mirror_skip_bytes() {
    static const uint64_t b = [] {
        const char* e = getenv("RX_VK_MIRROR_SKIP_MB");
        const uint64_t v = mirrorskip::limit_bytes(e ? atoi(e) : 0);
        if (v) logf("vk: pools of %llu MB or less stay in system memory (RX_VK_MIRROR_SKIP_MB)", (unsigned long long)(v >> 20));
        return v;
    }();
    return b;
}
uint64_t mirror_bytes = 0, mirror_epoch = 0;
bool mirror_upload = false;   // (a submission is being recorded: its upload command buffer takes the syncs)
std::vector<Pool*> mirror_wanted, mirror_synced;
struct WriteBack {
    Pool* pool;
    uint64_t lo, hi;   // offsets in the pool
};
std::vector<WriteBack> writebacks;
// (afterglow, 11-07) The counter reports the replay writes into guest memory on the CPU (vk_replay.cpp NOP_REPORT_COUNTER), by
// guest address: a mirrored pool's write-back copied the GPU's mirror over them at the end of the submission, the mirror's
// stale words over the replay's newer ones, and the next render condition read those: a lighting pass left out, the whole lit
// scene black for a frame (the one-frame dark flashes, every 15-30 frames; 17 in 40 s of Kokiri, 0 with mirrors off). They are
// left out of the write-back now. RX_VK_WB_REPORTS=1: written back with the rest, as before
std::mutex cpu_words_mu;
// (a sorted vector and the words noted since it was last sorted: a std::set took a node a word, the same report words
// every frame, and freed 65536 of them at once when it filled: ~4% of the replay thread in a Kokiri profile, 11-08)
std::vector<uint64_t> cpu_words, cpu_words_new;
void cpu_words_merge() {   // (holding cpu_words_mu)
    if (cpu_words_new.empty()) return;
    std::sort(cpu_words_new.begin(), cpu_words_new.end());
    cpu_words_new.erase(std::unique(cpu_words_new.begin(), cpu_words_new.end()), cpu_words_new.end());
    // (the words already kept left out first: they are the same report words every frame, and merging them in again was a
    // whole pass over the sorted vector and its temporary buffer on every write-back, ~5% of the replay thread in a heavy
    // Kokiri view, 11-08)
    if (!cpu_words.empty())
        cpu_words_new.erase(std::remove_if(cpu_words_new.begin(), cpu_words_new.end(),
                                           [](uint64_t w) { return std::binary_search(cpu_words.begin(), cpu_words.end(), w); }),
                            cpu_words_new.end());
    if (cpu_words_new.empty()) return;
    const size_t mid = cpu_words.size();
    cpu_words.insert(cpu_words.end(), cpu_words_new.begin(), cpu_words_new.end());
    std::inplace_merge(cpu_words.begin(), cpu_words.begin() + (ptrdiff_t)mid, cpu_words.end());
    cpu_words.erase(std::unique(cpu_words.begin(), cpu_words.end()), cpu_words.end());
    cpu_words_new.clear();
}
} // namespace
void memory_cpu_owned(uint64_t guest, uint64_t size) {
    static const bool off = getenv("RX_VK_WB_REPORTS") != nullptr;
    if (off || !guest) return;
    std::lock_guard lk(cpu_words_mu);
    if (cpu_words.size() + cpu_words_new.size() > 65536) {   // (as before: forgotten when it gets this big)
        cpu_words_merge();
        if (cpu_words.size() > 65536) cpu_words.clear();
        if (cpu_words_new.size() > 65536) cpu_words_new.clear();
    }
    for (uint64_t a = guest & ~7ull; a < guest + size; a += 8) cpu_words_new.push_back(a);
}
namespace {
// (a write-back's runs with the replay's own words cut out of them: runs of p, offsets in the pool)
void cut_cpu_words(const Pool& p, std::vector<VkBufferCopy>& runs) {
    std::lock_guard lk(cpu_words_mu);
    cpu_words_merge();
    if (cpu_words.empty()) return;
    std::vector<VkBufferCopy> out;
    for (const VkBufferCopy& r : runs) {
        uint64_t at = r.srcOffset;
        const uint64_t end = r.srcOffset + r.size;
        // A run can start inside an owned word: include that word when cutting the overlap.
        for (auto it = std::lower_bound(cpu_words.begin(), cpu_words.end(), (p.lo + at) & ~7ull); it != cpu_words.end() && *it < p.lo + end; ++it) {
            const uint64_t w = *it - p.lo;
            if (w > at) out.push_back({at, at, w - at});
            at = std::max(at, w + 8);
        }
        if (end > at) out.push_back({at, at, end - at});
    }
    runs.swap(out);
}

// (RX_VK_MIRROR_WB_SKIP_CPU) On when the write-back leaves out the pages the game's thread wrote while this
// submission was recorded; RX_VK_WB_REPORTS keeps every page written back, as before. On by default (0 turns it off).
bool mirror_wb_skip_on() {
    const char* skip = getenv("RX_VK_MIRROR_WB_SKIP_CPU");
    static const bool v = mirrorwb::on(skip ? skip : "1", getenv("RX_VK_WB_REPORTS"));
    // (announced once: a write-back runs every submission, and this line grew a run's log by 10+ MB)
    static const bool announced = v && (logf("vk: write-backs leave out pages the CPU wrote while a submission was recorded (RX_VK_MIRROR_WB_SKIP_CPU)"), true);
    (void)announced;
    return v;
}
int64_t st_wb_cpu_pages, st_wb_cpu_bytes, st_wb_cpu_subs;
// The pages a capture the game's thread made holds for this pool and the replay has not taken: its marks were read
// and cleared, so the soft write watch no longer has them, and the mirror was not synced from them either. A capture
// keeps its pages in ascending order (collect_in walks ascending ranges).
void queued_capture_pages(const Pool& p, std::vector<uint32_t>& out) {
    std::lock_guard lk(cap_mu);
    const uint32_t p0 = (uint32_t)(p.lo >> kPageShift), p1 = (uint32_t)((p.hi + 4095) >> kPageShift);
    for (const auto& c : captures) {
        auto a = std::lower_bound(c->pages.begin(), c->pages.end(), p0);
        out.insert(out.end(), a, std::lower_bound(a, c->pages.end(), p1));
    }
}
// The pages the CPU wrote into the pool and the mirror does not hold: the soft write watch's marks still set, the
// capture a game thread made meanwhile, and one it took after this pool's sync. Cut whole pages out of `runs`: the
// write-back's mirror copy would put its older page over them. Marked pages stay marked for the next collection.
void cut_submission_cpu_pages(const Pool& p, std::vector<VkBufferCopy>& runs) {
    if (runs.empty() || !host->collect_written_in) return;
    std::vector<std::pair<uint64_t, uint64_t>> ranges;
    ranges.reserve(runs.size());
    for (const VkBufferCopy& r : runs) ranges.push_back({p.lo + r.srcOffset, p.lo + r.srcOffset + r.size});
    uint32_t* pages = nullptr;
    CollectLock collect_lock;   // (its marks are read and set again below: see CollectLock)
    const int64_t n = host->collect_written_in(reinterpret_cast<const uint64_t(*)[2]>(ranges.data()), (int)ranges.size(), &pages);
    std::vector<uint32_t> skip;
    if (n > 0) {
        skip.assign(pages, pages + n);
        for (int64_t i = 0; i < n; i++) {   // (left marked: the next collection stamps them and the next sync copies them in)
            uint64_t avail = 0;
            if (const uint8_t* q = host->gpu_ptr((uint64_t)pages[i] << kPageShift, &avail)) host->mark_written(q, 4096);
        }
    }
    if (pages) host->free_pages(pages);
    queued_capture_pages(p, skip);
    if (capture_on())
        for (const VkBufferCopy& r : runs)
            for (uint64_t page = (p.lo + r.srcOffset) >> kPageShift, end = (p.lo + r.srcOffset + r.size + 4095) >> kPageShift;
                 page < end; page++)
                if (cap_entry(page).gen > p.sync_gen) skip.push_back((uint32_t)page);
    if (skip.empty()) return;
    std::vector<std::pair<uint64_t, uint64_t>> rs;
    rs.reserve(runs.size());
    for (const VkBufferCopy& r : runs) rs.push_back({r.srcOffset, r.srcOffset + r.size});
    const int64_t skipped = (int64_t)skip.size();
    const uint64_t cut = mirrorwb::cut(p.lo, std::move(skip), rs);
    if (cut) st_wb_cpu_pages += skipped, st_wb_cpu_bytes += (int64_t)cut;
    runs.clear();
    for (const auto& r : rs) runs.push_back({r.first, r.first, r.second - r.first});
}

// ---- a pool remade larger (a 16 MB chunk the game's next pool runs past): the old one leaves the table but stays
// alive, as this submission's bindings, its mirror syncs and its write-backs still use it. Erasing it left those
// lists pointing into a freed map node: the write-back copied with garbage handles and the device was lost (the
// daytime title scene, whose pools cross chunk ends). Retired pools are kept (a few, never reused). ----
// (Extracted from the table, not erased: the node, and the Pool in it, stay where they were, so the mirror's lists and
// a parallel replay thread's pool cache still point at a live one.)
std::deque<std::map<uint64_t, Pool>::node_type> retired_pools;

void retire_pool(std::map<uint64_t, Pool>::iterator it) {
    Pool* old = &it->second;
    guest_pages_set(old->lo, old->hi, 0);
    old->retired_value = std::max(old->last_value, memo_stamp_on() ? mem_rec_newest.load(std::memory_order_relaxed) : mem_rec_value);
    std::erase(mirror_wanted, old);   // (the new pool gets the mirror)
    if (old->mstate == Pool::MIRROR_WANTED) old->mstate = Pool::MIRROR_NONE;
    // (EvilOOT, 11-07) what the GPU wrote into its mirror and nowhere else (the culling's bare table entries past their first
    // 64 bytes, stores through the page table) was lost here: the new pool's mirror is filled from guest memory. Kokiri's
    // foliage records, written by the GPU while the scene loaded and its pools were remade larger, came out zero: every
    // count 0, the trees' leaf clusters never drawn. RX_VK_NO_INHERIT=1: as before
    static const bool no_inherit = getenv("RX_VK_NO_INHERIT") != nullptr;
    if (old->mstate == Pool::MIRROR_ON && !no_inherit && mirror_mode() != mirror2::Mode::ReadOnly)
        old->inherit_pending = true, old->retired_epoch = mirror_epoch;
    pools_gen++;
    guest_pools_gen.fetch_add(1, std::memory_order_relaxed);
    retired_pools.push_back(imported.extract(it));
    last_pool = nullptr;
    std::fill(std::begin(pool_cache), std::end(pool_cache), nullptr);
    static int logged;
    if (logged++ < 8 || retired_pools.size() % 64 == 0)
        logf("vk: pool %#llx remade larger (%zu retired)", (unsigned long long)old->lo, retired_pools.size());
}
int64_t st_sync_bytes, st_sync_copies, st_wb_bytes, st_mirrors;
int64_t st_sync_live_pages, st_sync_cap_pages, st_sync_old_pages;   // (mirror syncs' dirty pages: live / this submit's capture / an earlier one's)
std::unordered_map<uint64_t, int64_t> live_by_pool;
std::unordered_map<uint64_t, std::pair<int64_t, int>> direct_by_pool;   // (bindings the GPU reads in guest memory: count, state)
std::unordered_map<uint64_t, uint64_t> direct_bytes_by_pool;           // (and the bytes of those bindings: what the GPU may read over PCIe, a binding's whole range)
int64_t live_seen = 0;   // (pool -> pages its syncs read live, since the last report)
// (RX_VK_MIRROR=2) what the read-only mode refused, and where its bindings were served from, since the process began
int64_t st_m2_refused = 0, st_m2_mirror_binds = 0, st_m2_guest_binds = 0;
uint64_t st_m2_refused_bytes = 0;
std::vector<Pool*> m2_give_back;   // (refused pools whose mirror the next submission gives back)

void transfer_barrier(VkCommandBuffer cmd) {
    full_barrier(cmd, "barrier (write-back or sync)");   // (the same barrier; one right after another is left out)
}

// Captured pages in a run are copied from one buffer to one mirror. Combining only contiguous source and
// destination bytes leaves gaps, overlaps and the order of the remaining regions unchanged.
void append_capture_copy(std::vector<VkBufferCopy>& runs, const VkBufferCopy& next) {
    if (!runs.empty()) {
        VkBufferCopy& last = runs.back();
        if (last.size && next.size && last.size <= UINT64_MAX - last.srcOffset &&
            last.size <= UINT64_MAX - last.dstOffset && next.size <= UINT64_MAX - last.size &&
            next.size <= UINT64_MAX - next.srcOffset && next.size <= UINT64_MAX - next.dstOffset &&
            last.srcOffset + last.size == next.srcOffset && last.dstOffset + last.size == next.dstOffset) {
            last.size += next.size;
            return;
        }
    }
    runs.push_back(next);
}

/// The pages of the pool the CPU wrote since its mirror's sync, copied in (the upload command buffer)
void mirror_sync(Pool& p) {
    p.synced_epoch = mirror_epoch;
    p.sync_seg = texture_segment();
    p.sync_gen = gen_now;
    mirror_synced.push_back(&p);
    // (kept from call to call, under pools_mu: only their capacity)
    struct CapRuns { VkBuffer buffer = VK_NULL_HANDLE; std::vector<VkBufferCopy> r; };
    static thread_local std::vector<VkBufferCopy> runs;   // (from guest memory)
    static thread_local std::vector<CapRuns> cap_runs;    // (from the captures' copies; the first cap_n in use)
    runs.clear();
    size_t cap_n = 0, cap_at = 0;
    uint32_t cap_gen = 0;        // (neighbouring dirty pages are mostly one capture's: its buffer found once)
    CapBuf* cap_buf = nullptr;
    uint64_t run_lo = 0, run_hi = 0;
    for (uint64_t page = p.lo >> kPageShift; page < (p.hi + 4095) >> kPageShift;) {
        if (page % kRegionPages == 0 && region_gen[page / kRegionPages] <= p.synced_gen) {
            page += kRegionPages;   // (a clean 2 MB region)
            continue;
        }
        const uint32_t pg = page_gen(page);
        const bool dirty = pg > p.synced_gen;
        if (dirty && gpu_page(page)) {   // (diagnostic: see memory_stamp_gpu)
            st_sync_gpu_pages++;
            const CapEntry e0 = cap_entry(page);
            const bool live = !(e0.gen && e0.gen == pg && cap_bufs.count(e0.gen));
            st_sync_gpu_live += live;
            static int logged;
            if (logged++ < 40)
                logf("vk: a mirror sync copies the CPU's version of page %#llx over the GPU's (pool %#llx, %s, page gen %u, "
                     "pool synced at %u, gen now %u)", (unsigned long long)(page << kPageShift), (unsigned long long)p.lo,
                     live ? "live" : "from a capture", pg, (unsigned)p.synced_gen, gen_now);
        }
        if (dirty && protect_bare_on() && prot_page_since(page, p.synced_gen)) {   // (the GPU's records kept: see prot_pages)
            st_prot_kept++;
            page++;
            continue;
        }
        if (dirty && !sync_live()) {   // (as a capture took it, if the page was not written since)
            const CapEntry e = cap_entry(page);
            if (e.gen && e.gen == pg) {
                if (e.gen != cap_gen) {
                    const auto b = cap_bufs.find(e.gen);
                    cap_gen = e.gen, cap_buf = b != cap_bufs.end() ? &b->second : nullptr;
                    if (cap_buf) {
                        for (cap_at = 0; cap_at < cap_n && cap_runs[cap_at].buffer != cap_buf->buffer;) cap_at++;
                        if (cap_at == cap_n) {
                            if (cap_n++ == cap_runs.size()) cap_runs.emplace_back();
                            cap_runs[cap_at].buffer = cap_buf->buffer, cap_runs[cap_at].r.clear();
                        }
                    }
                }
                if (cap_buf) {
                    const uint64_t ga = std::max(page << kPageShift, p.lo), gb = std::min((page + 1) << kPageShift, p.hi);
                    append_capture_copy(cap_runs[cap_at].r,
                        {(uint64_t)e.slot * 4096 + (ga - (page << kPageShift)), ga - p.lo, gb - ga});
                    cap_buf->last_use = std::max(cap_buf->last_use, cur_cap_value);
                    (e.gen == cur_cap_gen ? st_sync_cap_pages : st_sync_old_pages)++;
                    page++;
                    continue;
                }
            }
        }
        if (dirty) {
            st_sync_live_pages++;   // (dirty, not in this submit's capture: guest memory as it is now)
            live_by_pool[p.lo]++;
            {   // (RX_VK_LOG_LIVE=1: why, 300 lines: the page's generation, its entry's, the newest capture's)
                static const bool log_live = getenv("RX_VK_LOG_LIVE") != nullptr;
                static int logged;
                if (log_live && logged < 300 && (++live_seen % 97) == 0) {
                    logged++;
                    const CapEntry e = cap_entry(page);
                    logf("vk: live page %#llx: gen %u, entry gen %u (buffer %s), current capture %u, pool synced at %u, gen now %u",
                         (unsigned long long)(page << kPageShift), pg, e.gen,
                         e.gen ? (cap_bufs.count(e.gen) ? "kept" : "gone") : "-", cur_cap_gen, (unsigned)p.synced_gen, gen_now);
                }
            }
            const uint64_t a = std::max(page << kPageShift, p.lo) - p.lo, b = std::min((page + 1) << kPageShift, p.hi) - p.lo;
            if (run_hi == a && run_hi) run_hi = b;
            else {
                if (run_hi) runs.push_back({run_lo, run_lo, run_hi - run_lo});
                run_lo = a, run_hi = b;
            }
        }
        page++;
    }
    if (run_hi) runs.push_back({run_lo, run_lo, run_hi - run_lo});
    for (size_t i = 0; i < cap_n; i++) {
        const VkBuffer buf = cap_runs[i].buffer;
        const std::vector<VkBufferCopy>& rs = cap_runs[i].r;
        GprofSpan gp(upload_command_buffer(), "msync copies (CPU pages from a capture -> mirror)");
        gp.items = (int)rs.size();
        vkCmdCopyBuffer(upload_command_buffer(), buf, p.mirror, (uint32_t)rs.size(), rs.data());
        for (const VkBufferCopy& r : rs) st_sync_bytes += (int64_t)r.size, gp.bytes += r.size;
        st_sync_copies += (int64_t)rs.size();
    }
    if (runs.empty()) return;
    checkpoint_mark(upload_command_buffer(), p.lo, 'm');
    GprofSpan gp(upload_command_buffer(), "msync copies (CPU pages live from guest memory -> mirror)");
    gp.items = (int)runs.size();
    vkCmdCopyBuffer(upload_command_buffer(), p.buffer, p.mirror, (uint32_t)runs.size(), runs.data());
    for (const VkBufferCopy& r : runs) st_sync_bytes += (int64_t)r.size, gp.bytes += r.size;
    st_sync_copies += (int64_t)runs.size();
}

} // namespace

// ---- (from PR 430, YunaraDebugs) Readback pages: GPU results the CPU reads (invalidate) and then writes, as OoT's exposure meter (a
// sum the GPU adds into each frame; the CPU reads it and stores 0 back). On the console the GPU adds into that memory as it is when
// its work runs, the CPU's 0 included. Here it adds into the pool's mirror, which takes the CPU's 0 only at a mirror sync of a submit
// made after it: one made just before (the game's threads overlap) added onto the old sum, the CPU read 2x the next frame and 0 the
// one after, and the exposure stepped (the light dimming or flaring for a frame in Kokiri). So each submission first copies those
// pages from guest memory into the mirror, on the GPU as its work starts, last of the uploads: what the CPU wrote by then is what the
// GPU adds to. RX_VK_NO_RB_REFRESH=1: off ----
namespace {
std::unordered_map<uint32_t, uint64_t> rb_pages;   // (guest page -> mirror_epoch it was last read at)
std::atomic<int64_t> st_rb_refresh{0};
}
void memory_note_readback(uint64_t guest, uint64_t size) {
    static const bool off = getenv("RX_VK_NO_RB_REFRESH") != nullptr;
    if (off || !size || size > 0x4000) return;   // (small results only: meters and counters)
    std::lock_guard lk(pools_mu);
    for (uint64_t pg = guest >> kPageShift; pg <= (guest + size - 1) >> kPageShift; pg++) rb_pages[(uint32_t)pg] = mirror_epoch;
}
/// Records the refresh copies into the submission's upload command buffer; true when it recorded any
bool memory_rb_refresh(VkCommandBuffer up) {
    // (not in a segment's uploads: a later segment's copies would run after the earlier segments' GPU writes, and the
    // pages would be refreshed from a guest memory the GPU has already moved on from. The recording after the segments
    // calls this again with par_active clear, and its copies are ordered after all of them - the same place the whole
    // submission's mirror syncs are put)
    if (tl_unit) return false;
    std::lock_guard lk(pools_mu);
    if (rb_pages.empty() || !up) return false;
    std::map<Pool*, std::vector<VkBufferCopy>> by_pool;
    for (auto it = rb_pages.begin(); it != rb_pages.end();) {
        if (it->second + 600 < mirror_epoch) { it = rb_pages.erase(it); continue; }   // (not read for a while)
        const uint64_t g = (uint64_t)it->first << kPageShift;
        ++it;
        auto pit = imported.upper_bound(g);
        if (pit == imported.begin()) continue;
        --pit;
        Pool& p = pit->second;
        if (g < p.lo || g >= p.hi || p.mstate != Pool::MIRROR_ON || !p.mirror) continue;
        const uint64_t a = g - p.lo, b = std::min(g + 4096, p.hi) - p.lo;
        by_pool[&p].push_back({a, a, b - a});
    }
    if (by_pool.empty()) return false;
    full_barrier(up);   // (after the older submissions' write-backs into guest memory and this one's other uploads)
    GprofSpan gp(up, "rbrefresh copies (readback pages guest -> mirror)");
    gp.items = 0;
    for (auto& [pp, rs] : by_pool) {
        vkCmdCopyBuffer(up, pp->buffer, pp->mirror, (uint32_t)rs.size(), rs.data());
        st_rb_refresh += (int64_t)rs.size();
        gp.items += (int)rs.size(), gp.bytes += rs.size() * 4096;
    }
    static std::atomic<int64_t> n{0};
    if (++n % 3000 == 1) logf("vk: readback pages refreshed from guest memory: %lld pages so far", (long long)st_rb_refresh.load());
    return true;
}

BufferRef gpu_buffer(uint64_t gpu, uint64_t size) {
    uint64_t avail = 0;
    if (!host->gpu_ptr(gpu, &avail) || avail < size) return {};
    const uint64_t guest = host->gpu_guest(gpu);
    std::lock_guard lk(pools_mu);
    Pool* p = pool_of(guest, size);
    if (!p) return nocpu_note_unbound(gpu, guest, size), BufferRef{};
    if (p->last_value < mem_rec_value) p->last_value = mem_rec_value;   // (in use: not given back under it, imports_give_back)
    return {p->buffer, guest - p->lo, size, p->address + (guest - p->lo)};
}

void memory_pool_created(uint64_t gpu, uint64_t size) {
    // (RX_VK_BG_IMPORT=1 only: imported eagerly, every pool the game made, most never used by the GPU, the thread's
    // page locking stalled the game's threads (3-7 fps); chunked imports at first use are the default)
    static const bool on = getenv("RX_VK_BG_IMPORT") != nullptr;
    if (!on || !size || gpu >= (1ull << 40) || !dev.external_memory_host) return;   // (virtual pools are not imported)
    if (nocpu_on()) {   // (RX_VK_NOCPU_DEVICE: a CPU_NO_ACCESS pool waits for its first use, which may put it in VRAM)
        static thread_local std::vector<uint64_t> a(512), sz(512);
        static thread_local std::vector<uint32_t> f(512);
        const int n = std::clamp(nocpu_list_fn()(a.data(), sz.data(), f.data(), (int)a.size()), 0, (int)a.size());
        for (int i = 0; i < n; i++)
            if (a[i] == gpu && (f[i] & agvk_nocpu::kCpuNoAccess)) return;
    }
    const uint64_t lo = gpu & ~(align - 1), hi = (gpu + size + align - 1) & ~(align - 1);
    std::lock_guard lk(bg_mu);
    bg_start();
    if (std::find(bg_inflight.begin(), bg_inflight.end(), lo) != bg_inflight.end()) return;
    bg_inflight.push_back(lo);
    bg_queue.push_back({lo, hi});
    bg_cv.notify_one();
}

int memory_guest_imported(uint64_t lo, uint64_t hi) {
    std::lock_guard lk(pools_mu);
    auto it = imported.upper_bound(hi);   // (pools by lo: those starting below hi, the last ones checked first)
    while (it != imported.begin()) {
        --it;
        if (it->second.hi > lo && !it->second.device_only) return 1;   // (a pool in VRAM: its guest range is not imported)
        if (it->second.hi + (1ull << 30) < lo) break;   // (imports are at most 1 GB: none further down reaches lo)
    }
    for (const auto& nh : retired_pools)
        if (nh.mapped().memory && !nh.mapped().device_only && nh.mapped().lo < hi && lo < nh.mapped().hi) return 1;
    return 0;
}

bool mirror_make(Pool& pool);   // (below)
/// The mirrored pools, for the submit-time capture (memory_capture_submit) (pools_mu held)
void publish_cap_ranges() {
    std::vector<std::pair<uint64_t, uint64_t>> v;
    for (const auto& [lo, pool] : imported)
        if (pool.mstate == Pool::MIRROR_ON || pool.was_mirrored) v.push_back({pool.lo, pool.hi});
    std::lock_guard lk(cap_ranges_mu);
    cap_ranges.swap(v);
    cap_ranges_ver++;
}
// (EvilOOT, 11-07) the game's own memory pool holding a GPU address (below 1 TB, where the address is the guest's), not the
// import that happens to cover it: imports are 16 MB chunks around what was bound, and since upstream 1c7c9c7 only around
// the bound range, so the pool's end was a chunk's end: the pointer tables of the task and mesh stages (whole pools) and the
// bare entries stopped there, the grass's programs read their records 12-18 MB further on as 0 and culled every blade
static bool game_pool_of(uint64_t gpu, uint64_t& lo, uint64_t& hi) {   // (pools_mu held)
    if (gpu >= (1ull << 40) || guest_pools.empty()) return false;
    auto it = std::upper_bound(guest_pools.begin(), guest_pools.end(), gpu, [](uint64_t a, const GuestPool& p) { return a < p.lo; });
    if (it == guest_pools.begin()) return false;
    --it;
    if (gpu < it->lo || gpu >= it->hi) return false;
    lo = it->lo, hi = it->hi;
    return true;
}
/// True when gpu sits in [lo, hi) and that span was cached from the guest-pool table this generation still is.
bool guest_span_covers(uint64_t gpu, uint64_t lo, uint64_t hi, uint64_t cached_gen, uint64_t gen) {
    return cached_gen == gen && lo < hi && gpu >= lo && gpu < hi;
}
struct GuestSpan { uint64_t lo = 1, hi = 0, gen = 0; };
thread_local GuestSpan guest_span;
bool guest_span_cached(uint64_t gpu, uint64_t* lo, uint64_t* hi) {
    static const bool imported_only = getenv("RX_VK_POOL_END_IMPORTED") != nullptr;   // (A/B: the import's end, as before)
    if (imported_only || gpu >= (1ull << 40)) return false;
    const uint64_t gen = guest_pools_gen.load(std::memory_order_relaxed);
    if (!guest_span_covers(gpu, guest_span.lo, guest_span.hi, guest_span.gen, gen)) return false;
    *lo = guest_span.lo;
    *hi = guest_span.hi;
    return true;
}
void guest_span_store(uint64_t lo, uint64_t hi) {   // (pools_mu held: the generation matches the table just read)
    guest_span = {lo, hi, guest_pools_gen.load(std::memory_order_relaxed)};
}
// (RX_VK_UNITS_SPANS=1) A mapped run once found serves every later address in it, for that unit alone. The game may remap a virtual page
// meanwhile, and a unit's own bind may remake a pool (pool_of): its end and its submit ask for both (unit_stale), and drop it
struct UnitSpan {
    uint64_t unit = 0, lo = 0, end = 0;        // (the run: GPU addresses)
    const uint8_t* bytes = nullptr;            // (lo's, in this process)
    uint64_t bind_lo = 0, bind_end = 0;        // (the part of it in one pool, bound for reading)
    VkBuffer buffer = VK_NULL_HANDLE;
    uint64_t offset = 0;                       // (bind_lo's in buffer)
};
static thread_local UnitSpan unit_spans[256];   // (by 64 KB page)
static thread_local UnitSpan unit_mru[4];
static thread_local uint32_t unit_mru_next = 0;
static UnitSpan* unit_span(uint64_t gpu) {
    static const bool on = getenv("RX_VK_UNITS_SPANS") && atoi(getenv("RX_VK_UNITS_SPANS")) != 0;
    static const bool mru_on = getenv("RX_VK_UNIT_SPAN_MRU") && atoi(getenv("RX_VK_UNIT_SPAN_MRU")) != 0;
    if (!tl_unit || gpu < (1ull << 40)) return nullptr;
    if (!on) return tl_unit_maps_any = true, nullptr;
    if (mru_on) {
        for (int i = 0; i < 4; ++i) {
            UnitSpan& m = unit_mru[i];
            if (m.unit == tl_unit_id && gpu >= m.lo && gpu < m.end) return &m;
        }
    }
    UnitSpan& e = unit_spans[(gpu >> 16) & 255];
    if (e.unit == tl_unit_id && gpu >= e.lo && gpu < e.end) return &e;
    uint64_t avail = 0;
    const uint8_t* const p = host->gpu_ptr(gpu, &avail);
    if (!p || !avail) {
        if (tl_unit_maps.empty() || tl_unit_maps.back().lo != gpu) tl_unit_maps.push_back({gpu, gpu, nullptr});
        return nullptr;
    }
    tl_unit_maps.push_back({gpu, gpu + avail, p});
    if (mru_on) {
        UnitSpan& m = unit_mru[unit_mru_next++ & 3];
        m = {tl_unit_id, gpu, gpu + avail, p};
        return &m;
    }
    e = {tl_unit_id, gpu, gpu + avail, p};
    return &e;
}
bool unit_mapped(uint64_t gpu) {
    if (!tl_unit || !unit_span(gpu) || !unit_flat()) return host->gpu_guest(gpu) != 0;
    if (unit_check_on()) unit_memo_check(host->gpu_guest(gpu) != 0, "a span (mapped)", gpu, 1, 0, 0, 0);
    return true;
}
const uint8_t* unit_span_bytes(uint64_t gpu, uint64_t n) {
    const UnitSpan* const e = unit_span(gpu);
    return e && n <= e->end - gpu ? e->bytes + (gpu - e->lo) : nullptr;
}

uint64_t gpu_pool_end(uint64_t gpu) {
    uint64_t lo, hi;
    // (a run as long as the host answers at most, 1 GB, may go on: asked for each address then)
    if (!nocpu_dev_count.load(std::memory_order_acquire))
        if (const UnitSpan* const e = unit_span(gpu); e && e->end - e->lo < (1ull << 30)) {
            if (unit_check_on()) {
                uint64_t avail = 0;
                const uint8_t* const p = host->gpu_ptr(gpu, &avail);
                unit_memo_check(p && gpu + avail == e->end, "a span (bytes, end)", gpu, (uint64_t)(e->bytes + (gpu - e->lo)), e->end, (uint64_t)p, gpu + avail);
            }
            return e->end;
        }
    // (afterglow) above 1 TB (NVN2's pools sit there) the end of the host's contiguous mapping, as gpu_buffer_bind checks it
    if (gpu >= (1ull << 40)) {
        if (!tl_unit) {
            const VirtSpan* const e = virt_span(gpu);
            return e ? e->pool_end : 0;
        }
        uint64_t avail = 0;
        unit_span(gpu);   // (a unit's: the run noted)
        if (!host->gpu_ptr(gpu, &avail) || !avail) return 0;
        const uint64_t g = nocpu_dev_count.load(std::memory_order_acquire) ? host->gpu_guest(gpu) : 0;
        return gpu + (g ? nocpu_clamp_run(g, avail) : avail);   // (RX_VK_NOCPU_DEVICE)
    }
    // (storage-buffer tables ask this per entry, and the entries of one table sit in one pool: the locked lookup of a
    // pool was ~8% of replay time before buffer binds cached it)
    if (guest_span_cached(gpu, &lo, &hi)) return hi;
    ParLock plk;   // (before pools_mu, always)
    std::lock_guard lk(pools_mu);
    static const bool imported_only = getenv("RX_VK_POOL_END_IMPORTED") != nullptr;   // (A/B: the import's end, as before)
    if (!imported_only && game_pool_of(gpu, lo, hi)) {
        guest_span_store(lo, hi);
        return hi;
    }
    const Pool* p = pool_of(gpu, 1);
    return p ? p->hi : 0;
}
uint64_t gpu_pool_start(uint64_t gpu) {   // (EvilOOT) where it begins
    uint64_t lo, hi;
    if (guest_span_cached(gpu, &lo, &hi)) return lo;
    ParLock plk;
    std::lock_guard lk(pools_mu);
    static const bool imported_only = getenv("RX_VK_POOL_END_IMPORTED") != nullptr;
    if (!imported_only && game_pool_of(gpu, lo, hi)) {
        guest_span_store(lo, hi);
        return lo;
    }
    const Pool* p = pool_of(gpu, 1);
    return p ? p->lo : 0;
}

// (pools leaving, a mirror made, or the next submission: a remembered read binding is looked up again)
uint64_t memory_pools_generation() {
    return pools_gen.load(std::memory_order_relaxed);
}
uint64_t gpu_bind_stamp() {
    return pools_gen.load(std::memory_order_relaxed) ^ (mirror_epoch * 0x9E3779B97F4A7C15ull);
}

uint32_t bind_slot(uint64_t guest, uint64_t size) {
    // (a page-aligned range's low bits are zero: fold the rest in, or every one of them lands in one slot)
    uint64_t h = guest ^ (size * 0x9E3779B97F4A7C15ull);
    h *= 0x9E3779B97F4A7C15ull;
    h ^= h >> 32;
    h ^= h >> 16;
    return (uint32_t)(h & 255u);
}

bool bind_memo_hit(uint64_t guest, uint64_t size, uint64_t stamp, uint64_t cached_guest, uint64_t cached_size,
                   uint64_t cached_stamp, int has_buffer) {
    return has_buffer && size && guest == cached_guest && size == cached_size && stamp == cached_stamp;
}

struct BindMemo {
    uint64_t guest = 0, size = 0, stamp = 0;
    Pool* pool = nullptr;   // (the pool it came from: a memo hit stamps its last_value)
    BufferRef ref{};
};
thread_local BindMemo bind_memo[256];

// (RX_VK_MIRROR=2) Refuse a pool for good: a storage or written binding, a stamp or a copy destination.
// A live mirror goes at the next submission (the page table was never pointed at it, mode 2).
void m2_refuse(Pool& p) {   // (pools_mu held)
    if (p.m2_refused) return;
    p.m2_refused = true;
    st_m2_refused++;
    st_m2_refused_bytes += p.hi - p.lo;
    std::erase(mirror_wanted, &p);
    if (p.mstate == Pool::MIRROR_WANTED) p.mstate = Pool::MIRROR_NONE;
    if (p.mirror) m2_give_back.push_back(&p);
    p.mstate = Pool::MIRROR_REFUSED;
    pools_gen.fetch_add(1, std::memory_order_relaxed);   // (a memoized mirror is not served again)
}
void m2_refuse_range(uint64_t guest, uint64_t size) {
    if (mirror_mode() != mirror2::Mode::ReadOnly || !guest || !size) return;
    ParLock plk;   // (before pools_mu, always)
    std::lock_guard lk(pools_mu);
    if (Pool* p = pool_of(guest, size)) m2_refuse(*p);
}

// (RX_VK_UNITS) a unit's bind: the pool's buffer or mirror as they stand, or the unit fails (a bind the replay thread must act on).
// pool_of may import a pool here and retire the ones in its range: pools_gen then drops every unit begun before, this one too
static BufferRef unit_buffer_bind(uint64_t guest, uint64_t size, bool written, mirror2::BindKind kind) {
    TlPool& tl = tl_pools[(guest >> 16) & 1023];
    Pool* p = tl.p && tl.gen == pools_gen.load(std::memory_order_relaxed) && guest >= tl.p->lo && guest + size <= tl.p->hi
                  ? tl.p : nullptr;
    if (!p) {
        std::lock_guard lk(pools_mu);
        p = pool_of(guest, size);
        if (!p) return unit_fail("a buffer outside the pools"), BufferRef{};
        tl = {p, pools_gen.load(std::memory_order_relaxed)};
    }
    static thread_local struct { const Pool* p; uint64_t unit; } noted[64];   // (one note a pool and unit, or nearly)
    auto& nt = noted[((uintptr_t)p >> 6) & 63];
    if (nt.p != p || nt.unit != tl_unit_id) nt = {p, tl_unit_id}, unit_effect({UnitEffect::Use, 0, nullptr, guest, size});
    const uint64_t off = guest - p->lo;
    if (!mirror_on() || p->mstate == Pool::MIRROR_REFUSED) return {p->buffer, off, size, 0};
    const bool ro = mirror_mode() == mirror2::Mode::ReadOnly;
    if (p->mstate == Pool::MIRROR_ON) {
        if (!ro) return {p->mirror, off, size, 0};
        const mirror2::Choice c = mirror2::choose(true, kind, written);
        if (c.refuse) return unit_fail("a mirror this bind refuses"), BufferRef{};
        return {c.mirror ? p->mirror : p->buffer, off, size, 0};
    }
    if (ro && p->mstate == Pool::MIRROR_WANTED) return {p->buffer, off, size, 0};
    return unit_fail("a pool with no mirror yet"), BufferRef{};
}

void memory_unit_used(uint64_t guest, uint64_t size) {
    std::lock_guard lk(pools_mu);
    if (Pool* p = pool_of(guest, size); p && p->last_value < mem_rec_value) p->last_value = mem_rec_value;
}

BufferRef gpu_buffer_bind(uint64_t gpu, uint64_t size, bool written) {
    return gpu_buffer_bind_kind(gpu, size, written, (int)mirror2::BindKind::Unknown);
}

BufferRef gpu_buffer_bind_kind(uint64_t gpu, uint64_t size, bool written, int kind_int) {
    const bool ro = mirror_mode() == mirror2::Mode::ReadOnly;
    const mirror2::BindKind kind = (mirror2::BindKind)kind_int;
    if (written && !tl_unit) texture_gpu_wrote(gpu, size);
    UnitSpan* const span = !written && !ro && size ? unit_span(gpu) : nullptr;
    const bool spanned = span && span->buffer && gpu >= span->bind_lo && gpu < span->bind_end && size <= span->bind_end - gpu;
    if (spanned && !unit_check_on()) return {span->buffer, span->offset + (gpu - span->bind_lo), size, 0};
    // (below 1 TB a GPU address is the guest address itself, and a pool holds the whole range or nothing: the host's
    // two translations are for the virtual pools above)
    uint64_t guest = gpu;
    if (gpu >= (1ull << 40) && !tl_unit) {
        const VirtSpan* const e = virt_span(gpu);
        if (!e || e->end - gpu < size) return {};
        guest = e->guest + (gpu - e->lo);
    } else if (gpu >= (1ull << 40)) {
        uint64_t avail = 0;
        if (!span) unit_span(gpu);   // (a unit's: the run noted)
        if (!host->gpu_ptr(gpu, &avail) || avail < size) return {};
        guest = host->gpu_guest(gpu);
    }
    if (tl_unit) {
        const BufferRef r = unit_buffer_bind(guest, size, written, kind);
        // (a written one is bound again at the submit: the stream's order of writes, the write-back, the stamps)
        if (written && r) unit_effect({UnitEffect::Bind, kind_int, nullptr, gpu, size, r.buffer, r.offset});
        if (spanned)
            unit_memo_check(r.buffer == span->buffer && r.offset == span->offset + (gpu - span->bind_lo), "a span (buffer, offset)", gpu,
                            (uint64_t)span->buffer, span->offset + (gpu - span->bind_lo), (uint64_t)r.buffer, r.offset);
        else if (span && r)   // (unit_buffer_bind left the pool it found in tl_pools)
            if (const Pool* const p = tl_pools[(guest >> 16) & 1023].p; p && guest >= p->lo && guest < p->hi)
                span->bind_lo = gpu, span->bind_end = std::min(span->end, gpu + (p->hi - guest)), span->buffer = r.buffer, span->offset = r.offset;
        return r;
    }
    // (the same read, while that stamp still stands: the buffer and the offset are the ones found before. a miss
    // runs the lookup below, including a mirror sync, and remembers what it returned. a write is not remembered)
    auto remember = [&](BufferRef ref, Pool* pool) {
        if (!written && !ro && ref.buffer != VK_NULL_HANDLE && size)
            bind_memo[bind_slot(guest, size)] = BindMemo{guest, size, gpu_bind_stamp(), pool, ref};
        return ref;
    };
    if (!written && !ro) {   // (mode 2: the memo's key has no kind, and a kind can refuse a pool)
        const BindMemo& m = bind_memo[bind_slot(guest, size)];
        if (bind_memo_hit(guest, size, gpu_bind_stamp(), m.guest, m.size, m.stamp, m.ref.buffer != VK_NULL_HANDLE)) {
            if (memo_stamp_on() && m.pool && m.pool->last_value < mem_rec_value) m.pool->last_value = mem_rec_value;
            return m.ref;
        }
    }
    // (a read binding of a pool this thread found before and whose mirror is in use this submission or that has none,
    // without the lock: every thread's, the replay thread's too (each draw binds several uniform buffers: the pool's
    // lookup under the lock was ~8% of the replay's time in a race); the rest under it, as below)
    const bool par = par_like();
    TlPool& tl = tl_pools[(guest >> 16) & 1023];
    if (!written && !ro && tl.p && tl.gen == pools_gen.load(std::memory_order_relaxed) && guest >= tl.p->lo &&
        guest + size <= tl.p->hi) {
        Pool* p = tl.p;
        const uint64_t off = guest - p->lo;
        if (p->last_value < mem_rec_value) p->last_value = mem_rec_value;
        if (!mirror_on() || !mirror_upload || p->mstate == Pool::MIRROR_REFUSED || p->mstate == Pool::MIRROR_WANTED)
            return remember({p->buffer, off, size, 0}, p);
        if (p->mstate == Pool::MIRROR_ON && p->synced_epoch == mirror_epoch && p->sync_seg <= texture_segment())
            return remember({p->mirror, off, size, 0}, p);
    }
    ParLock plk;   // (before pools_mu, always: a mirror sync records into the shared upload command buffer)
    std::lock_guard lk(pools_mu);
    Pool* p = pool_of(guest, size);
    if (!p) return nocpu_note_unbound(gpu, guest, size), BufferRef{};
    tl = {p, pools_gen.load(std::memory_order_relaxed)};
    if (p->last_value < mem_rec_value) p->last_value = mem_rec_value;
    const uint64_t off = guest - p->lo;
    auto note_direct_write = [&](bool always) {
        if (!written || !mirror_upload || (!always && !mirror_table_on())) return;
        p->direct_write_epoch = mirror_epoch;
        if ((always || !p->device_only) && size <= (1u << 20))   // (EvilBoyce: GPU results written in place; small ones: the readbacks are)
            wb_pages_note(p->lo + off, p->lo + std::min(off + size, p->hi - p->lo), mem_rec_value);
    };
    if (ro) {   // (read-only draw inputs: the pool is mirrored once every binding seen is one of them)
        const mirror2::Choice c = mirror2::choose(p->mstate == Pool::MIRROR_ON, kind, written);
        if (c.refuse) {   // (also outside a recording: the refusal is for the pool's life)
            m2_refuse(*p);
            note_direct_write(false);
            return remember({p->buffer, off, size, 0}, p);
        }
        p->m2_input = true;
        if (!mirror_upload || p->mstate == Pool::MIRROR_REFUSED || !c.mirror) {
            if (p->mstate == Pool::MIRROR_NONE) {   // (made at the next submission's start: a later bind may refuse it)
                p->mstate = Pool::MIRROR_WANTED;
                mirror_wanted.push_back(p);
            }
            st_m2_guest_binds++;
            return remember({p->buffer, off, size, 0}, p);
        }
        if (p->synced_epoch != mirror_epoch || p->sync_seg > texture_segment()) mirror_sync(*p);
        st_m2_mirror_binds++;
        return remember({p->mirror, off, size, 0}, p);
    }
    if (!mirror_on() || !mirror_upload || p->mstate == Pool::MIRROR_REFUSED) {
        if (mirror_on()) { auto& e = direct_by_pool[p->lo]; e.first++, e.second = mirror_upload ? (int)p->mstate : 9; direct_bytes_by_pool[p->lo] += size; }
        note_direct_write(false);
        return remember({p->buffer, off, size, 0}, p);
    }
    // (a pool's mirror is made at its first binding, in this part's uploads: bound in guest memory until the next
    // submission, the GPU read it there while the game's threads wrote it for their next frames, and a pass that drew
    // over the moment a write landed came out in two (shadows dark below a line for a frame, the line moving; a new
    // pool every so many frames as the per-frame data moves on). Not when this part already wrote it in guest memory:
    // the copy at the part's start would miss that. RX_VK_MIRROR_DEFER=1: at the next submission, as before)
    // (not on a parallel replay's segment thread either: a mirror made there copies the whole pool -- 100s of MB -- into
    // one segment's uploads while the segments before and after it already bound the pool in guest memory, so one
    // submission reads the pool from two places, and its write-backs then copy a mirror the GPU never wrote into guest
    // memory over what it did. The pool is wanted instead, and made at the next submission's start, for all of them)
    static const bool defer = getenv("RX_VK_MIRROR_DEFER") != nullptr;
    if (!tl_unit && p->mstate == Pool::MIRROR_NONE && !defer && p->direct_write_epoch != mirror_epoch && mirror_make(*p)) {
        publish_cap_ranges();
        static int64_t made_now;
        if (++made_now % 200 == 1)
            logf("vk: pool %#llx (%llu MB): mirror made at its first binding (%lld so)", (unsigned long long)p->lo,
                 (unsigned long long)((p->hi - p->lo) >> 20), (long long)made_now);
    }
    if (p->mstate == Pool::MIRROR_NONE) {   // (made at the next submission's start)
        p->mstate = Pool::MIRROR_WANTED;
        mirror_wanted.push_back(p);
    }
    if (p->mstate != Pool::MIRROR_ON) {
        auto& e = direct_by_pool[p->lo];
        e.first++, e.second = (int)p->mstate;
        direct_bytes_by_pool[p->lo] += size;
        note_direct_write(true);
        return remember({p->buffer, off, size, 0}, p);
    }
    if (p->synced_epoch != mirror_epoch || p->sync_seg > texture_segment()) mirror_sync(*p);
    if (written) writebacks.push_back({p, off, std::min(off + size, p->hi - p->lo)});
    return remember({p->mirror, off, size, 0}, p);
}

// ---- mirrors given back ----
// A mirror was never freed: the retired pools' stayed (every pool remade larger, or taken in by a larger one, kept
// its VRAM), and pools the game no longer used kept theirs until the mirrors' budget was full; the pools after that
// stayed in system memory for good (the GPU read them over PCIe). Now a retired pool's mirror goes once the GPU is done
// with the submissions that bound it; a mirror not bound for kIdleEpochs submissions goes when a wanted one does not
// fit, or after kLongIdle; and a pool refused for the budget is tried again when it is next bound.
constexpr uint64_t kIdleEpochs = 600, kLongIdle = 6000;
int64_t st_mirrors_freed = 0;
uint64_t st_mirror_bytes_freed = 0;
// (afterglow) A freed mirror's buffer is destroyed only once the GPU is past everything recorded until then. Its pool's
// last_value counts the draws and dispatches that bound it, not the shaders that reach it through the guest page table:
// a culling or fog compute pass already running read a mirror destroyed under it (device lost in 53caac5f and ee7764a6,
// issues 132 and 195, AMD after a scene change). The table goes back to guest memory at once, as before
struct DeadMirror { VkBuffer buffer; VmaAllocation alloc; uint64_t value; };
std::deque<DeadMirror> dead_mirrors;
// (RX_VK_FREE_LATE=0/1, on by default on MoltenVK: a freed mirror or import waits for the newest recording of any thread,
// which may still reach it through the page table)
uint64_t memory_newest_recording() { return std::max(mem_rec_value, mem_rec_newest.load(std::memory_order_relaxed)); }
static uint64_t free_after(uint64_t last_value) {
    static const bool on = getenv("RX_VK_FREE_LATE") ? atoi(getenv("RX_VK_FREE_LATE")) != 0 : dev.portability;
    if (!on) return std::max(mem_rec_value, last_value);
    const uint64_t rec = memo_stamp_on() ? std::max(mem_rec_value, mem_rec_newest.load(std::memory_order_relaxed)) : mem_rec_value;
    return std::max(rec, last_value);
}
// A retired pool's import, given back the same way. Each import is a userptr buffer object to amdgpu, and RADV lists every
// buffer object in every submission (buffer device addresses): the kernel checks every page of every userptr object at each
// DRM_IOCTL_AMDGPU_CS. Retired pools were never given back, so the pages it checked only grew with each pool merge: in Kokiri
// Forest ~1.3 GB of imports, 15-45 ms a submission (3-4 fps on an RX 7800 XT with 11 ms of GPU time; issues 312, 413). Its
// table entries went at its retirement, and its mirror goes before (mstate), so once the GPU is past retired_value nothing
// reaches it. The node stays (pointers to it are kept elsewhere); only its buffer and memory go. RX_VK_KEEP_RETIRED=1: kept
struct DeadImport { VkBuffer buffer; VkDeviceMemory memory; uint64_t value; uint64_t bytes; std::vector<VkDeviceMemory> pieces; };
std::deque<DeadImport> dead_imports;
uint64_t st_retired_imports_freed = 0, st_retired_import_bytes_freed = 0;
void reap_mirrors() {   // (pools_mu held)
    while (!dead_mirrors.empty() && dead_mirrors.front().value <= mem_completed) {
        if (getenv("RX_VK_LOG_ADDR")) {
            VkBufferDeviceAddressInfo da{VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO};
            da.buffer = dead_mirrors.front().buffer;
            logf("vk: addr mirror freed at gpu %#llx (value %llu, completed %llu)", (unsigned long long)vkGetBufferDeviceAddress(dev.device, &da),
                 (unsigned long long)dead_mirrors.front().value, (unsigned long long)mem_completed);
        }
        release({dead_mirrors.front().buffer, dead_mirrors.front().alloc, VK_NULL_HANDLE, {}});
        dead_mirrors.pop_front();
    }
    while (!dead_imports.empty() && dead_imports.front().value <= mem_completed) {
        release({dead_imports.front().buffer, nullptr, dead_imports.front().memory, std::move(dead_imports.front().pieces)});
        st_retired_imports_freed++, st_retired_import_bytes_freed += dead_imports.front().bytes;
        dead_imports.pop_front();
    }
}
void retired_imports_give_back() {   // (pools_mu held)
    // (afterglow) Kept by default on Windows: giving them back is for the Linux amdgpu submit above, and on Windows an Intel Arc
    // B390 lost the device entering Kokiri every time with it and 1 run in 5 without (issue 17, fuxau); the AMD device losses
    // on the Ally X (309) and RX 6600 (571) came right after retired pools went back. RX_VK_KEEP_RETIRED=0 or 1 chooses
#ifdef _WIN32
    static const bool keep = !getenv("RX_VK_KEEP_RETIRED") || getenv("RX_VK_KEEP_RETIRED")[0] != '0';
#else
    static const bool keep = getenv("RX_VK_KEEP_RETIRED") && getenv("RX_VK_KEEP_RETIRED")[0] != '0';
#endif
    uint64_t live_bytes = 0, retired_bytes = 0;
    size_t retired_alive = 0;
    for (auto& [lo, p] : imported) live_bytes += p.hi - p.lo;
    for (auto& nh : retired_pools) {
        Pool& p = nh.mapped();
        if (!p.memory) continue;
        const bool done = p.retired_value <= mem_completed && p.last_value <= mem_completed;
        // (a pool in VRAM is no import: its buffer goes, kept or not)
        if ((p.device_only && done) || (!keep && p.mstate == Pool::MIRROR_NONE && !p.inherit_pending && done)) {
            dead_imports.push_back({p.buffer, p.memory, free_after(p.last_value), p.hi - p.lo, std::move(p.pieces)});
            p.pieces.clear();
            p.buffer = VK_NULL_HANDLE, p.memory = VK_NULL_HANDLE, p.address = 0;
            pools_gen++;
            continue;
        }
        retired_alive++, retired_bytes += p.hi - p.lo;
    }
    static uint64_t logged_epoch;
    if (mirror_epoch - logged_epoch >= 1200) {
        logged_epoch = mirror_epoch;
        logf("vk: imports: %zu live (%llu MB), %zu retired still imported (%llu MB), %llu retired given back (%llu MB)",
             imported.size(), (unsigned long long)(live_bytes >> 20), retired_alive, (unsigned long long)(retired_bytes >> 20),
             (unsigned long long)st_retired_imports_freed, (unsigned long long)(st_retired_import_bytes_freed >> 20));
        if (nocpu_dev_count.load(std::memory_order_relaxed)) {   // (RX_VK_NOCPU_DEVICE: guest memory there committed = a CPU access)
            uint64_t in_vram = 0, touched = 0, used = 0, budget = 0;
            for (const agvk_nocpu::Range& x : nocpu_dev.r) in_vram += x.hi - x.lo, touched += nocpu_guest_committed(x.lo, x.hi);
            vram_usage(&used, &budget);
            logf("vk: pools in VRAM: %zu (%llu MB); their guest memory committed since: %llu KB (%llu KB of it copied in at the "
                 "move); bindings over their edges not bound: %lld; VRAM %llu of %llu MB used", nocpu_dev.r.size(),
                 (unsigned long long)(in_vram >> 20), (unsigned long long)(touched >> 10), (unsigned long long)(st_nocpu_copied >> 10),
                 (long long)st_nocpu_unbound, (unsigned long long)(used >> 20), (unsigned long long)(budget >> 20));
        }
    }
}
void mirror_free(Pool& p) {
    p.was_mirrored = true;
    {   // (the table back to guest memory, for a pool still in use only: a retired one's range is another pool's now, and its
        // address there sent the foliage culling into freed memory, a device lost)
        const auto live = imported.find(p.lo);
        if (live != imported.end() && &live->second == &p) guest_pages_set(p.lo, p.hi, p.address);
    }
    dead_mirrors.push_back({p.mirror, p.mirror_alloc, free_after(p.last_value)});
    p.mirror = VK_NULL_HANDLE, p.mirror_alloc = nullptr, p.mirror_address = 0;
    mirror_bytes -= p.hi - p.lo;
    st_mirror_bytes_freed += p.hi - p.lo;
    st_mirrors_freed++;
    p.mstate = Pool::MIRROR_NONE;
    pools_gen++;   // (a parallel replay thread's pool cache: looked up again)
    if (mirror_table_on()) guest_pools_gen.fetch_add(1, std::memory_order_relaxed);
}
void mirrors_give_back(uint64_t want_bytes) {   // (pools_mu held)
    static const bool keep = getenv("RX_VK_MIRROR_KEEP") != nullptr;   // (A/B: mirrors kept, as before)
    if (keep) return;
    for (auto& nh : retired_pools) {
        Pool& p = nh.mapped();
        // (EvilOOT: kept while the pool that took it in has not made its mirror, for 600 submissions at most)
        if (p.inherit_pending && mirror_epoch - p.retired_epoch > kIdleEpochs) p.inherit_pending = false;
        if (p.mstate == Pool::MIRROR_ON && p.retired_value <= mem_completed && !p.inherit_pending) mirror_free(p);
    }
    std::vector<Pool*> idle;
    for (auto& [lo, p] : imported)
        if (p.mstate == Pool::MIRROR_ON && mirror_epoch - p.synced_epoch > kIdleEpochs && p.last_value <= mem_completed)
            idle.push_back(&p);
    std::sort(idle.begin(), idle.end(), [](const Pool* a, const Pool* b) { return a->synced_epoch < b->synced_epoch; });
    for (Pool* p : idle)
        if (mirror_epoch - p->synced_epoch > kLongIdle || mirror_bytes + want_bytes > mirror_budget()) mirror_free(*p);
    static int64_t logged_at;
    if (st_mirrors_freed / 16 != logged_at) {
        logged_at = st_mirrors_freed / 16;
        logf("vk: %lld mirrors given back (%llu MB in all); %llu MB of mirrors now", (long long)st_mirrors_freed,
             (unsigned long long)(st_mirror_bytes_freed >> 20), (unsigned long long)(mirror_bytes >> 20));
    }
}

// ---- imports given back under pressure (16 GB PCs). The driver pins every imported pool and counts it in the system heap
// the GPU reaches, whose budget is about half the PC's RAM (7.5 GB of 16): imports were kept for the session, the heap
// went past its budget (7758 of 7503 MB on an RTX 3060 with 16 GB) and new imports failed with VK_ERROR_OUT_OF_DEVICE_MEMORY:
// terrain left out, load zones stuck. Past RX_VK_IMPORT_HIGH percent of the budget (85) the pools bound least lately give
// their imports back down to RX_VK_IMPORT_LOW percent (75): only pools without a mirror, not bound for kImportIdle
// submissions and done on the GPU. They leave the table as a retired pool does (the page table's entries 0, the caches
// emptied) and are imported again at their next binding; their memory is freed once everything recorded until now is
// done. On Linux, on by default only where that heap's budget is under 12 GB (where it ran out); off by default on Windows.
// RX_VK_IMPORT_HIGH=0: off, =85: on anywhere. (Caveat: last_value counts bindings, not shaders reaching a pool through the
// page table; a pool only reached that way would read zeros until it is bound again. Not seen in play: the pools given back
// were long unbound.) ----
bool system_heap_usage(uint64_t* used, uint64_t* budget);   // (vk_vma.cpp)
std::deque<std::map<uint64_t, Pool>::node_type> evicted_pools;
int64_t st_imports_evicted = 0;
uint64_t st_import_bytes_evicted = 0;
constexpr uint64_t kImportIdle = 600;

void imports_give_back() {   // (pools_mu held)
    while (!evicted_pools.empty() && evicted_pools.front().mapped().retired_value <= mem_completed) {
        Pool& p = evicted_pools.front().mapped();
        release({p.buffer, nullptr, p.memory, std::move(p.pieces)});
        evicted_pools.pop_front();
    }
    // (on Windows, giving retired imports back caused device losses on Intel Arc and AMD, so keep it opt-in via
    // RX_VK_IMPORT_HIGH=85 until verified on < 12 GB Windows NVIDIA hardware)
    static const char* env_high = getenv("RX_VK_IMPORT_HIGH");
#ifdef _WIN32
    static const int high = env_high ? atoi(env_high) : 0;
#else
    static const int high = env_high ? atoi(env_high) : 85;
#endif
    static const int low = getenv("RX_VK_IMPORT_LOW") ? std::clamp(atoi(getenv("RX_VK_IMPORT_LOW")), 10, 95) : 75;
    static uint64_t calls = 0;
    if (high <= 0 || ++calls % 16) return;   // (the driver asked every 16 submissions)
    uint64_t used = 0, budget = 0;
    if (!system_heap_usage(&used, &budget)) return;
    static const bool small = [&] {   // (on by default where the budget is small: 16 GB of RAM and less)
        const bool on = env_high || budget < (12ull << 30);
        logf("vk: imports given back past %d%% of a %llu MB system heap budget: %s", high, (unsigned long long)(budget >> 20),
             on ? "on" : "off (RX_VK_IMPORT_HIGH=85 turns it on)");
        return on;
    }();
    if (!small || used <= budget / 100 * (uint64_t)high) return;
    const uint64_t target = budget / 100 * (uint64_t)low;
    const uint64_t want = used > target ? used - target : 0;
    std::vector<std::map<uint64_t, Pool>::iterator> idle;
    for (auto it = imported.begin(); it != imported.end(); ++it) {
        const Pool& p = it->second;
        if (p.device_only) continue;   // (in VRAM: what the GPU wrote is only there)
        if ((p.mstate == Pool::MIRROR_NONE || p.mstate == Pool::MIRROR_REFUSED) && p.last_value <= mem_completed &&
            mem_rec_value > p.last_value + kImportIdle)
            idle.push_back(it);
    }
    std::sort(idle.begin(), idle.end(), [](auto a, auto b) { return a->second.last_value < b->second.last_value; });
    uint64_t freed = 0;
    int n = 0;
    for (auto it : idle) {
        if (freed >= want) break;
        Pool& p = it->second;
        guest_pages_set(p.lo, p.hi, 0);
        p.retired_value = mem_rec_value;   // (this submission's recording is being made: freed once it is done)
        freed += p.hi - p.lo;
        n++;
        evicted_pools.push_back(imported.extract(it));
    }
    if (!n) {
        static int logged_none;
        if (logged_none++ < 8)
            logf("vk: system heap %llu of %llu MB: no idle import to give back (%zu imported)", (unsigned long long)(used >> 20),
                 (unsigned long long)(budget >> 20), imported.size());
        return;
    }
    pools_gen++;
    if (mirror_table_on()) guest_pools_gen.fetch_add(1, std::memory_order_relaxed);
    last_pool = nullptr;
    std::fill(std::begin(pool_cache), std::end(pool_cache), nullptr);
    if (mirror_on()) publish_cap_ranges();
    st_imports_evicted += n, st_import_bytes_evicted += freed;
    static int logged;
    if (logged++ < 40 || logged % 64 == 0)
        logf("vk: system heap %llu of %llu MB: %d idle imports given back (%llu MB); %lld (%llu MB) in all",
             (unsigned long long)(used >> 20), (unsigned long long)(budget >> 20), n, (unsigned long long)(freed >> 20),
             (long long)st_imports_evicted, (unsigned long long)(st_import_bytes_evicted >> 20));
}

void quiet_free_flush() {
    if (!quiet_free_on()) return;
    std::vector<Grave> now;
    {
        std::lock_guard lk(pools_mu);
        static uint64_t last_epoch;
        if (graves.empty() || (mirror_epoch - last_epoch < 30 && graves.size() < 64)) return;
        last_epoch = mirror_epoch;
        now.swap(graves);
    }
    const auto t0 = std::chrono::steady_clock::now();
    {
        std::lock_guard qk(dev.present_mu);
        vkQueueWaitIdle(dev.queue);
        for (Grave& g : now) grave_free(g);
    }
    static uint64_t n, freed;
    n++, freed += now.size();
    if (n <= 8 || n % 64 == 0)
        logf("vk: quiet free: %zu buffers destroyed with the queue idle (%.1f ms); %llu in %llu such frees", now.size(),
             std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count(), (unsigned long long)freed,
             (unsigned long long)n);
}

void memory_begin_submission() {
    quiet_free_flush();
    std::lock_guard lk(pools_mu);
    reap_mirrors();
    retired_imports_give_back();
    mirror_epoch++;
    mirror_upload = true;
    mirror_synced.clear();
    writebacks.clear();
    imports_give_back();
    if (tex_capture_on()) publish_tex_spans(texture_frame_no());
    if (!mirror_on()) return;
    for (Pool* p : m2_give_back) {   // (mode 2: refused since the last submission; the page table never pointed at these)
        if (p->mirror) mirror_free(*p);
        p->mstate = Pool::MIRROR_REFUSED;
    }
    m2_give_back.clear();
    {
        uint64_t want = 0;
        for (Pool* p : mirror_wanted) want += p->hi - p->lo;
        if (mirror_epoch % 64 == 0 || mirror_bytes + want > mirror_budget()) mirrors_give_back(want);
    }
    if (mirror_mode() == mirror2::Mode::ReadOnly && mirror_epoch % 600 == 0)
        logf("vk: RX_VK_MIRROR=2: read-only mirrors %llu MB, pools refused by use %lld (%llu MB); binds served from a "
             "mirror %lld, from guest memory %lld", (unsigned long long)(mirror_bytes >> 20), (long long)st_m2_refused,
             (unsigned long long)(st_m2_refused_bytes >> 20), (long long)st_m2_mirror_binds, (long long)st_m2_guest_binds);
    if (mirror_wanted.empty()) return;
    for (Pool* p : mirror_wanted) mirror_make(*p);
    mirror_wanted.clear();
    publish_cap_ranges();
    static uint64_t logged_at;
    if (mirror_bytes >> 28 != logged_at) {
        logged_at = mirror_bytes >> 28;
        logf("vk: %lld pools mirrored in VRAM (%llu MB)", (long long)st_mirrors, (unsigned long long)(mirror_bytes >> 20));
    }
}

/// (afterglow) Before a command buffer's parallel segments: every mirrored pool synced once, into the replay thread's
/// recording, ahead of all of them. Workers record out of order, so a pool a later segment bound first was synced in
/// that segment's upload, which runs after the earlier segments' work, and put the CPU's pages back over what the GPU
/// had just written in them (one frame of wrong lighting or exposure: 5x the flashes of serial replay). A segment
/// finds its pools synced now (synced_epoch, sync_seg 0). RX_VK_NO_PRESYNC=1: as before
void memory_sync_mirrors_before_segments() {
    static const bool off = getenv("RX_VK_NO_PRESYNC") != nullptr;
    if (off || !mirror_on() || !mirror_upload) return;
    std::lock_guard lk(pools_mu);
    for (auto& kv : imported) {
        Pool& p = kv.second;
        if (p.mstate != Pool::MIRROR_ON || p.synced_epoch == mirror_epoch) continue;
        mirror_sync(p);
        p.sync_seg = 0;
    }
}

/// A pool's mirror made, filled in the recording's upload command buffer: all of it, then the pages a capture holds
/// as they were at their submit (pools_mu held). False over the budget (tried again when next bound, as mirrors are
/// given back) or over 1 GB (never)
bool mirror_make(Pool& pool) {
    Pool* p = &pool;
    const bool ro = mirror_mode() == mirror2::Mode::ReadOnly;
    {
        const uint64_t n = p->hi - p->lo;
        if (n == 0) {   // (an empty pool: no buffer to mirror, and it must not be counted)
            p->mstate = Pool::MIRROR_REFUSED;
            return false;
        }
        // (afterglow: RX_VK_MIRROR_TIGHT=1, none while VRAM is 90% full. Off: 8 GB cards sit there all the time, and without their mirrors
        // the GPU read game memory over PCIe)
        static const bool tight_rule = getenv("RX_VK_MIRROR_TIGHT") != nullptr;
        uint64_t used = 0, allowed = 0;
        const bool tight = tight_rule && vram_usage(&used, &allowed) && allowed && used > allowed / 100 * 90;
        const bool too_big = n > (1ull << 30);
        // (afterglow) RX_VK_MIRROR_SKIP_MB: a small pool stays direct, refused for good like one over 1 GB, so its
        // bindings are guest memory and no write-back can overwrite the CPU's newer bytes in it (see mirror_skip.h)
        if (mirrorskip::skips(n, mirror_skip_bytes())) {
            p->mstate = Pool::MIRROR_REFUSED;
            static int logged;
            if (logged++ < 16)
                logf("vk: pool %#llx (%llu MB) stays in system memory: RX_VK_MIRROR_SKIP_MB is %llu",
                     (unsigned long long)p->lo, (unsigned long long)(n >> 20), (unsigned long long)(mirror_skip_bytes() >> 20));
            return false;
        }
        if (p->m2_refused || (ro && !p->m2_input) || mirror_bytes + n > mirror_budget() || too_big || tight) {
            p->mstate = p->m2_refused || too_big ? Pool::MIRROR_REFUSED : Pool::MIRROR_NONE;
            static int logged;
            if (logged++ < 8)
                logf("vk: pool %#llx (%llu MB) stays in system memory: the mirrors have %llu MB of %llu", (unsigned long long)p->lo,
                     (unsigned long long)(n >> 20), (unsigned long long)(mirror_bytes >> 20),
                     (unsigned long long)(mirror_budget() >> 20));
            return false;
        }
        if (!create_device_buffer(n, kUsage, p->mirror, p->mirror_alloc)) {
            p->mstate = Pool::MIRROR_REFUSED;
            return false;
        }
        if (!ro) {   // (mode 2: no page-table redirection; pointer reads keep seeing guest memory)
            // (afterglow) the page table points at the mirror: what the GPU wrote is there, and guest memory has it only after the write-back
            VkBufferDeviceAddressInfo da{VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO};
            da.buffer = p->mirror;
            const uint64_t ma = vkGetBufferDeviceAddress(dev.device, &da);
            p->mirror_address = ma;
            guest_pages_set(p->lo, p->hi, ma);
            if (getenv("RX_VK_LOG_ADDR"))
                logf("vk: addr mirror %#llx..%#llx at gpu %#llx..%#llx", (unsigned long long)p->lo, (unsigned long long)p->hi,
                     (unsigned long long)ma, (unsigned long long)(ma + n));
        }
        const VkBufferCopy all{0, 0, n};
        {
            GprofSpan gp(upload_command_buffer(), "mmake copy (a whole pool -> its new mirror)");
            gp.bytes = n;
            vkCmdCopyBuffer(upload_command_buffer(), p->buffer, p->mirror, 1, &all);   // (all of it, at this generation)
        }
        if (!ro) {   // (EvilOOT) then the mirrors of the pools it took in, over their part: what the GPU wrote there and only there
            // (retire_pool). The captures' pages go over it after, as before: the CPU's newer writes win
            bool barrier_done = false;
            int inherited = 0;
            for (auto& nh : retired_pools) {
                Pool& r = nh.mapped();
                if (!r.inherit_pending || r.mstate != Pool::MIRROR_ON || !r.mirror || r.hi <= p->lo || r.lo >= p->hi) continue;
                if (!barrier_done) {   // (after the full copy, and after the shaders of earlier submissions wrote the old mirror)
                    VkMemoryBarrier2 mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
                    mb.srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
                    mb.srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT;
                    mb.dstStageMask = VK_PIPELINE_STAGE_2_COPY_BIT;
                    mb.dstAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT;
                    VkDependencyInfo di{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
                    di.memoryBarrierCount = 1, di.pMemoryBarriers = &mb;
                    vkCmdPipelineBarrier2(upload_command_buffer(), &di);
                    barrier_done = true;
                }
                const uint64_t a = std::max(r.lo, p->lo), b = std::min(r.hi, p->hi);
                std::vector<VkBufferCopy> parts;
                if (r.synced_epoch == mirror_epoch) {
                    parts.push_back({a - r.lo, a - p->lo, b - a});   // current this submission
                } else {
                    for (uint64_t pg = a >> kPageShift; pg < (b + 4095) >> kPageShift; pg++) {
                        if (page_gen(pg) > r.synced_gen && !(protect_bare_on() && prot_page_since(pg, r.synced_gen))) continue;   // CPU is newer: keep the guest copy
                        const uint64_t x = std::max(pg << kPageShift, a);
                        const uint64_t y = std::min((pg + 1) << kPageShift, b);
                        append_capture_copy(parts, {x - r.lo, x - p->lo, y - x});
                    }
                }
                if (!parts.empty())
                    vkCmdCopyBuffer(upload_command_buffer(), r.mirror, p->mirror, (uint32_t)parts.size(), parts.data());
                r.inherit_pending = false;
                r.retired_value = std::max(r.retired_value, mem_rec_value);   // (in use by this upload until it is done)
                inherited++;
            }
            if (inherited) {
                static int logged;
                if (logged++ < 16)
                    logf("vk: pool %#llx..%#llx: mirror made with the GPU's contents of %d retired pool(s)", (unsigned long long)p->lo,
                         (unsigned long long)p->hi, inherited);
            }
        }
        {   // (then the pages a capture holds as they were at their submit: guest memory is the game's frame ahead)
            std::map<VkBuffer, std::vector<VkBufferCopy>> over;
            for (uint64_t page = p->lo >> kPageShift; page < (p->hi + 4095) >> kPageShift; page++) {
                const CapEntry e = cap_entry(page);
                if (!e.gen || e.gen != page_gen(page)) continue;
                auto b = cap_bufs.find(e.gen);
                if (b == cap_bufs.end()) continue;
                const uint64_t ga = std::max(page << kPageShift, p->lo), gb = std::min((page + 1) << kPageShift, p->hi);
                over[b->second.buffer].push_back({(uint64_t)e.slot * 4096 + (ga - (page << kPageShift)), ga - p->lo, gb - ga});
                b->second.last_use = std::max(b->second.last_use, mem_rec_value);
            }
            if (!over.empty()) {
                VkMemoryBarrier2 mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};   // (after the full copy)
                mb.srcStageMask = mb.dstStageMask = VK_PIPELINE_STAGE_2_COPY_BIT;
                mb.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
                mb.dstAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
                VkDependencyInfo di{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
                di.memoryBarrierCount = 1;
                di.pMemoryBarriers = &mb;
                vkCmdPipelineBarrier2(upload_command_buffer(), &di);
                for (const auto& [buf, rs] : over)
                    vkCmdCopyBuffer(upload_command_buffer(), buf, p->mirror, (uint32_t)rs.size(), rs.data());
            }
        }
        p->mstate = Pool::MIRROR_ON;
        pools_gen.fetch_add(1, std::memory_order_relaxed);   // (the binding's buffer changes: guest memory, then this mirror)
        if (mirror_table_on() && !ro) guest_pools_gen.fetch_add(1, std::memory_order_relaxed);
        p->synced_gen = gen_now;
        p->sync_gen = gen_now;
        p->synced_epoch = mirror_epoch;
        p->sync_seg = texture_segment();
        mirror_synced.push_back(p);
        mirror_bytes += n;
        st_mirrors++;
        st_sync_bytes += (int64_t)n;
    }
    return true;
}

void memory_end_submission(VkCommandBuffer cmd) {
    std::lock_guard lk(pools_mu);
    if (mirror_mode() == mirror2::Mode::ReadOnly) writebacks.clear();   // (mode 2 binds no mirror for a write)
    {   // (every 600 submissions: how the mirror syncs' dirty pages were read)
        static int64_t n, l_live, l_cap;
        if (++n % 600 == 0) {
            static int64_t l_old;
            logf("vk: mirror syncs (600 submits): %lld dirty pages from their submits' captures, %lld from earlier ones', "
                 "%lld from guest memory as it was at the replay; %zu captures kept; %lld pages the GPU wrote copied over "
                 "(%lld live); %lld kept for the GPU (RX_VK_PROTECT_BARE)", (long long)(st_sync_cap_pages - l_cap),
                 (long long)(st_sync_old_pages - l_old), (long long)(st_sync_live_pages - l_live), cap_bufs.size(),
                 (long long)st_sync_gpu_pages, (long long)st_sync_gpu_live, (long long)st_prot_kept.load());
            l_cap = st_sync_cap_pages, l_live = st_sync_live_pages, l_old = st_sync_old_pages;
            std::vector<std::pair<int64_t, uint64_t>> top;
            for (const auto& [lo, k] : live_by_pool) top.push_back({k, lo});
            std::sort(top.rbegin(), top.rend());
            std::string s;
            for (size_t i = 0; i < top.size() && i < 8; i++) {
                const auto it = imported.find(top[i].second);
                char b[160];
                bool captured = false;
                {
                    std::lock_guard ck(cap_ranges_mu);
                    for (const auto& r : cap_ranges) captured |= top[i].second >= r.first && top[i].second < r.second;
                }
                snprintf(b, sizeof b, " %#llx (%llu MB%s, state %d): %lld;", (unsigned long long)top[i].second,
                         it != imported.end() ? (unsigned long long)((it->second.hi - it->second.lo) >> 20) : 0ull,
                         captured ? ", captured" : ", NOT captured", it != imported.end() ? (int)it->second.mstate : -1,
                         (long long)top[i].first);
                s += b;
            }
            logf("vk:   read live, by pool:%s", s.c_str());
            live_by_pool.clear();
            // (and the bindings the GPU read in guest memory itself: pools with no mirror yet, or none (state 9: bound
            // outside a recording))
            std::vector<std::pair<int64_t, uint64_t>> dtop;
            for (const auto& [lo, e] : direct_by_pool) dtop.push_back({e.first, lo});
            std::sort(dtop.rbegin(), dtop.rend());
            std::string ds;
            for (size_t i = 0; i < dtop.size() && i < 8; i++) {
                const auto it = imported.find(dtop[i].second);
                char b[160];
                snprintf(b, sizeof b, " %#llx (%llu MB, state %d): %lld binds, %.0f MB;", (unsigned long long)dtop[i].second,
                         it != imported.end() ? (unsigned long long)((it->second.hi - it->second.lo) >> 20) : 0ull,
                         direct_by_pool[dtop[i].second].second, (long long)dtop[i].first,
                         direct_bytes_by_pool[dtop[i].second] / 1048576.0);
                ds += b;
            }
            if (!dtop.empty()) {
                double all = 0;
                for (const auto& [lo, bytes] : direct_bytes_by_pool) all += (double)bytes;
                logf("vk:   bound in guest memory, by pool (the GPU reads these over PCIe; binds and the bytes of their ranges over these 600 submits, "
                     "%.1f MB in all, a range counted once a submit): %s", all / 1048576.0, ds.c_str());
            }
            direct_by_pool.clear(), direct_bytes_by_pool.clear();
        }
    }
    static const bool no_writeback = getenv("RX_VK_NO_WRITEBACK") != nullptr;   // (an experiment: none)
    if (no_writeback) writebacks.clear();
    if (!writebacks.empty()) {
        // (RX_VK_MIRROR_WB_SKIP_CPU) Pages the game thread wrote while this submission was recorded: their write-back
        // would put the older mirror page over them.
        const bool skip_cpu = mirror_wb_skip_on();
        // per pool, the ranges merged, one copy each (mirror -> the guest's pool)
        std::sort(writebacks.begin(), writebacks.end(), [](const WriteBack& a, const WriteBack& b) {
            return a.pool != b.pool ? a.pool < b.pool : a.lo < b.lo;
        });
        GprofSpan gp(cmd, "wb copies (mirror -> guest memory, with its two barriers)");   // (RX_VK_PASS_TIMING)
        gp.items = 0;
        transfer_barrier(cmd);
        std::vector<VkBufferCopy> runs;
        for (size_t i = 0; i < writebacks.size();) {
            Pool* p = writebacks[i].pool;
            runs.clear();
            for (; i < writebacks.size() && writebacks[i].pool == p; i++) {
                const WriteBack& w = writebacks[i];
                if (!runs.empty() && w.lo <= runs.back().srcOffset + runs.back().size)
                    runs.back().size = std::max(runs.back().size, w.hi - runs.back().srcOffset);
                else
                    runs.push_back({w.lo, w.lo, w.hi - w.lo});
            }
            cut_cpu_words(*p, runs);
            if (skip_cpu) cut_submission_cpu_pages(*p, runs);
            if (runs.empty()) continue;
            checkpoint_mark(cmd, p->lo, 'b');
            vkCmdCopyBuffer(cmd, p->mirror, p->buffer, (uint32_t)runs.size(), runs.data());
            for (const VkBufferCopy& r : runs) st_wb_bytes += (int64_t)r.size, gp.bytes += r.size;
            gp.items += (int)runs.size();
            for (const VkBufferCopy& r : runs) wb_pages_note(p->lo + r.dstOffset, p->lo + r.dstOffset + r.size, mem_rec_value);   // (EvilBoyce)
            {   // (afterglow) RX_VK_LOG_WRITEBACK=1: the pools written back the most, every 600 write-back submissions
                static const bool log_wb = getenv("RX_VK_LOG_WRITEBACK") != nullptr;
                if (log_wb) {
                    static std::unordered_map<uint64_t, std::pair<uint64_t, uint64_t>> by_pool;   // lo -> bytes, runs
                    static int64_t subs;
                    auto& e = by_pool[p->lo];
                    for (const VkBufferCopy& r : runs) e.first += r.size;
                    e.second += runs.size();
                    if (i == writebacks.size() && ++subs % 600 == 0) {
                        std::vector<std::pair<uint64_t, std::pair<uint64_t, uint64_t>>> v(by_pool.begin(), by_pool.end());
                        std::sort(v.begin(), v.end(), [](const auto& a, const auto& b) { return a.second.first > b.second.first; });
                        std::string s;
                        for (size_t k = 0; k < v.size() && k < 8; k++) {
                            char b[120];
                            const auto it = imported.find(v[k].first);
                            snprintf(b, sizeof b, " %#llx (%llu MB pool): %.1f MB in %.0f runs;", (unsigned long long)v[k].first,
                                     it != imported.end() ? (unsigned long long)((it->second.hi - it->second.lo) >> 20) : 0ull,
                                     v[k].second.first / 600.0 / 1048576.0, v[k].second.second / 600.0);
                            s += b;
                        }
                        logf("vk: write-back a submission, by pool:%s", s.c_str());
                        by_pool.clear();
                    }
                }
            }
        }
        transfer_barrier(cmd);
        writebacks.clear();
        if (skip_cpu && ++st_wb_cpu_subs % 600 == 0) {
            logf("vk: write-back left out %lld pages the CPU wrote while recording (%.2f MB a submission)",
                 (long long)st_wb_cpu_pages, st_wb_cpu_bytes / 600.0 / 1048576.0);
            st_wb_cpu_pages = st_wb_cpu_bytes = 0;
        }
    }
    // (what this submission synced is current as of now: the GPU's own writes, stamped while it was recorded, are
    // in the mirror and written back; CPU writes collected at the next submission get a newer generation)
    for (Pool* p : mirror_synced) p->synced_gen = gen_now;
    mirror_synced.clear();
    mirror_upload = false;
}

void memory_stats(int64_t* mirrors, uint64_t* mirror_mb, int64_t* sync_bytes, int64_t* sync_copies, int64_t* wb_bytes) {
    *mirrors = st_mirrors, *mirror_mb = mirror_bytes >> 20, *sync_bytes = st_sync_bytes, *sync_copies = st_sync_copies;
    *wb_bytes = st_wb_bytes;
}
} // namespace agvk
