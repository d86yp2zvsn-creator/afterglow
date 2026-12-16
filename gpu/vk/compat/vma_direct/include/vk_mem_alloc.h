// (macOS, VMA_DIR unset) The part of the Vulkan Memory Allocator's API gpu/vk/vk_vma.cpp uses, with one memory object
// per resource: MoltenVK allows 2^30 allocations. The budget is VK_EXT_memory_budget's, else 80% of the heap.
#pragma once
#include <vulkan/vulkan.h>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <new>

typedef struct VmaAllocator_T* VmaAllocator;
typedef struct VmaAllocation_T* VmaAllocation;
typedef struct VmaPool_T* VmaPool;

enum VmaAllocatorCreateFlagBits {
    VMA_ALLOCATOR_CREATE_EXT_MEMORY_BUDGET_BIT = 0x8,
    VMA_ALLOCATOR_CREATE_BUFFER_DEVICE_ADDRESS_BIT = 0x20,
};
typedef VkFlags VmaAllocatorCreateFlags;
enum VmaMemoryUsage {
    VMA_MEMORY_USAGE_UNKNOWN = 0,
    VMA_MEMORY_USAGE_AUTO = 7,
    VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE = 8,
    VMA_MEMORY_USAGE_AUTO_PREFER_HOST = 9,
};
enum VmaAllocationCreateFlagBits {
    VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT = 0x1,
    VMA_ALLOCATION_CREATE_MAPPED_BIT = 0x4,
    VMA_ALLOCATION_CREATE_WITHIN_BUDGET_BIT = 0x100,
    VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT = 0x400,
    VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT = 0x800,
};
typedef VkFlags VmaAllocationCreateFlags;

struct VmaVulkanFunctions {
    PFN_vkGetInstanceProcAddr vkGetInstanceProcAddr;
    PFN_vkGetDeviceProcAddr vkGetDeviceProcAddr;
};
struct VmaAllocatorCreateInfo {
    VmaAllocatorCreateFlags flags;
    VkPhysicalDevice physicalDevice;
    VkDevice device;
    VkDeviceSize preferredLargeHeapBlockSize;
    const VkAllocationCallbacks* pAllocationCallbacks;
    const VmaVulkanFunctions* pVulkanFunctions;
    VkInstance instance;
    uint32_t vulkanApiVersion;
};
struct VmaAllocationCreateInfo {
    VmaAllocationCreateFlags flags;
    VmaMemoryUsage usage;
    VkMemoryPropertyFlags requiredFlags;
    VkMemoryPropertyFlags preferredFlags;
    uint32_t memoryTypeBits;
    VmaPool pool;
    void* pUserData;
    float priority;
};
struct VmaPoolCreateInfo {
    uint32_t memoryTypeIndex;
    VkFlags flags;
    VkDeviceSize blockSize;
    size_t minBlockCount, maxBlockCount;
};
struct VmaAllocationInfo {
    uint32_t memoryType;
    VkDeviceMemory deviceMemory;
    VkDeviceSize offset;
    VkDeviceSize size;
    void* pMappedData;
    void* pUserData;
    const char* pName;
};
struct VmaStatistics {
    uint32_t blockCount, allocationCount;
    VkDeviceSize blockBytes, allocationBytes;
};
struct VmaBudget {
    VmaStatistics statistics;
    VkDeviceSize usage, budget;
};

#ifdef VMA_IMPLEMENTATION
struct VmaPool_T { uint32_t type; };
struct VmaAllocation_T { VkDeviceMemory memory; VkDeviceSize size; uint32_t type; void* mapped; };
struct VmaAllocator_T {
    VkPhysicalDevice physical;
    VkDevice device;
    bool budget_ext, bda;
    VkPhysicalDeviceMemoryProperties props;
    std::atomic<uint64_t> heap_bytes[VK_MAX_MEMORY_HEAPS];
    std::atomic<uint32_t> heap_count[VK_MAX_MEMORY_HEAPS];
    PFN_vkGetPhysicalDeviceMemoryProperties2 GetMemoryProperties2;
    PFN_vkAllocateMemory AllocateMemory;
    PFN_vkFreeMemory FreeMemory;
    PFN_vkMapMemory MapMemory;
    PFN_vkFlushMappedMemoryRanges FlushRanges;
    PFN_vkInvalidateMappedMemoryRanges InvalidateRanges;
    PFN_vkCreateBuffer CreateBuffer;
    PFN_vkDestroyBuffer DestroyBuffer;
    PFN_vkCreateImage CreateImage;
    PFN_vkDestroyImage DestroyImage;
    PFN_vkGetBufferMemoryRequirements BufferRequirements;
    PFN_vkGetImageMemoryRequirements ImageRequirements;
    PFN_vkBindBufferMemory BindBuffer;
    PFN_vkBindImageMemory BindImage;
};

inline VkResult vmaCreateAllocator(const VmaAllocatorCreateInfo* ci, VmaAllocator* out) {
    VmaAllocator a = new (std::nothrow) VmaAllocator_T();
    if (!a) return VK_ERROR_OUT_OF_HOST_MEMORY;
    a->physical = ci->physicalDevice, a->device = ci->device;
    a->budget_ext = (ci->flags & VMA_ALLOCATOR_CREATE_EXT_MEMORY_BUDGET_BIT) != 0;
    a->bda = (ci->flags & VMA_ALLOCATOR_CREATE_BUFFER_DEVICE_ADDRESS_BIT) != 0;
    PFN_vkGetInstanceProcAddr gi = ci->pVulkanFunctions->vkGetInstanceProcAddr;
    PFN_vkGetDeviceProcAddr gd = ci->pVulkanFunctions->vkGetDeviceProcAddr;
    auto props = (PFN_vkGetPhysicalDeviceMemoryProperties)gi(ci->instance, "vkGetPhysicalDeviceMemoryProperties");
    a->GetMemoryProperties2 = (PFN_vkGetPhysicalDeviceMemoryProperties2)gi(ci->instance, "vkGetPhysicalDeviceMemoryProperties2");
#define VMA_DIRECT_FN(field, name) a->field = (decltype(a->field))gd(ci->device, name)
    VMA_DIRECT_FN(AllocateMemory, "vkAllocateMemory");
    VMA_DIRECT_FN(FreeMemory, "vkFreeMemory");
    VMA_DIRECT_FN(MapMemory, "vkMapMemory");
    VMA_DIRECT_FN(FlushRanges, "vkFlushMappedMemoryRanges");
    VMA_DIRECT_FN(InvalidateRanges, "vkInvalidateMappedMemoryRanges");
    VMA_DIRECT_FN(CreateBuffer, "vkCreateBuffer");
    VMA_DIRECT_FN(DestroyBuffer, "vkDestroyBuffer");
    VMA_DIRECT_FN(CreateImage, "vkCreateImage");
    VMA_DIRECT_FN(DestroyImage, "vkDestroyImage");
    VMA_DIRECT_FN(BufferRequirements, "vkGetBufferMemoryRequirements");
    VMA_DIRECT_FN(ImageRequirements, "vkGetImageMemoryRequirements");
    VMA_DIRECT_FN(BindBuffer, "vkBindBufferMemory");
    VMA_DIRECT_FN(BindImage, "vkBindImageMemory");
#undef VMA_DIRECT_FN
    if (!props || !a->AllocateMemory || !a->CreateBuffer || !a->CreateImage) { delete a; return VK_ERROR_INITIALIZATION_FAILED; }
    props(a->physical, &a->props);
    *out = a;
    return VK_SUCCESS;
}

// The memory type: every required flag, no lazily allocated (memoryless) memory, then the most preferred flags.
inline bool vma_direct_type(VmaAllocator a, uint32_t bits, const VmaAllocationCreateInfo* ci, uint32_t* out) {
    if (ci->pool) { *out = ci->pool->type; return (bits >> ci->pool->type) & 1; }
    VkMemoryPropertyFlags req = ci->requiredFlags, pref = ci->preferredFlags;
    const bool host = (ci->flags & (VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT |
                                    VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT)) != 0;
    if (host) req |= VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
    if (ci->flags & VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT) pref |= VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
    else if (host) pref |= VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    if (ci->usage != VMA_MEMORY_USAGE_AUTO_PREFER_HOST) pref |= VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
    if (ci->memoryTypeBits) bits &= ci->memoryTypeBits;
    int best = -1, best_score = -1;
    for (uint32_t i = 0; i < a->props.memoryTypeCount; i++) {
        const VkMemoryPropertyFlags f = a->props.memoryTypes[i].propertyFlags;
        if (!((bits >> i) & 1) || (f & req) != req) continue;
        if ((f & VK_MEMORY_PROPERTY_LAZILY_ALLOCATED_BIT) && !(req & VK_MEMORY_PROPERTY_LAZILY_ALLOCATED_BIT)) continue;
        int score = __builtin_popcount(f & pref) * 4;
        if (!host && (f & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)) score -= 1;   // (device-only memory for device-only use)
        if (score > best_score) best = (int)i, best_score = score;
    }
    if (best < 0) return false;
    *out = (uint32_t)best;
    return true;
}
inline void vma_direct_budget(VmaAllocator a, VkDeviceSize* usage, VkDeviceSize* budget) {
    VkPhysicalDeviceMemoryBudgetPropertiesEXT b{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_BUDGET_PROPERTIES_EXT};
    VkPhysicalDeviceMemoryProperties2 p{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PROPERTIES_2, &b};
    const bool ext = a->budget_ext && a->GetMemoryProperties2;
    if (ext) a->GetMemoryProperties2(a->physical, &p);
    for (uint32_t h = 0; h < a->props.memoryHeapCount; h++) {
        const VkDeviceSize ours = a->heap_bytes[h].load(std::memory_order_relaxed);
        usage[h] = ext ? b.heapUsage[h] : ours;
        budget[h] = ext && b.heapBudget[h] ? b.heapBudget[h] : a->props.memoryHeaps[h].size / 10 * 8;
    }
}
inline VkResult vma_direct_allocate(VmaAllocator a, const VkMemoryRequirements& req, const VmaAllocationCreateInfo* ci,
                                    bool device_address, VkBuffer buffer, VkImage image, VmaAllocation* out) {
    uint32_t type = 0;
    if (!vma_direct_type(a, req.memoryTypeBits, ci, &type)) return VK_ERROR_FEATURE_NOT_PRESENT;
    const uint32_t heap = a->props.memoryTypes[type].heapIndex;
    if (ci->flags & VMA_ALLOCATION_CREATE_WITHIN_BUDGET_BIT) {
        VkDeviceSize usage[VK_MAX_MEMORY_HEAPS]{}, budget[VK_MAX_MEMORY_HEAPS]{};
        vma_direct_budget(a, usage, budget);
        if (usage[heap] + req.size > budget[heap]) return VK_ERROR_OUT_OF_DEVICE_MEMORY;
    }
    VkMemoryDedicatedAllocateInfo dedicated{VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO};
    dedicated.buffer = buffer, dedicated.image = image;
    VkMemoryAllocateFlagsInfo flags{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO, &dedicated};
    flags.flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT;
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, device_address && a->bda ? (void*)&flags : (void*)&dedicated};
    ai.allocationSize = req.size, ai.memoryTypeIndex = type;
    VkDeviceMemory mem = VK_NULL_HANDLE;
    VkResult r = a->AllocateMemory(a->device, &ai, nullptr, &mem);
    if (r != VK_SUCCESS) return r;
    VmaAllocation al = new (std::nothrow) VmaAllocation_T{mem, req.size, type, nullptr};
    if (!al) { a->FreeMemory(a->device, mem, nullptr); return VK_ERROR_OUT_OF_HOST_MEMORY; }
    if (ci->flags & VMA_ALLOCATION_CREATE_MAPPED_BIT) {
        r = a->MapMemory(a->device, mem, 0, VK_WHOLE_SIZE, 0, &al->mapped);
        if (r != VK_SUCCESS) { a->FreeMemory(a->device, mem, nullptr); delete al; return r; }
    }
    a->heap_bytes[heap] += req.size;
    a->heap_count[heap] += 1;
    *out = al;
    return VK_SUCCESS;
}
inline void vma_direct_free(VmaAllocator a, VmaAllocation al) {
    if (!al) return;
    const uint32_t heap = a->props.memoryTypes[al->type].heapIndex;
    a->FreeMemory(a->device, al->memory, nullptr);   // (an unmapped memory object: freeing it unmaps it)
    a->heap_bytes[heap] -= al->size;
    a->heap_count[heap] -= 1;
    delete al;
}
inline void vma_direct_info(VmaAllocation al, VmaAllocationInfo* info) {
    if (!info) return;
    *info = VmaAllocationInfo{};
    info->memoryType = al->type, info->deviceMemory = al->memory, info->size = al->size, info->pMappedData = al->mapped;
}

inline VkResult vmaCreateBuffer(VmaAllocator a, const VkBufferCreateInfo* bi, const VmaAllocationCreateInfo* ci,
                                VkBuffer* buffer, VmaAllocation* allocation, VmaAllocationInfo* info) {
    VkResult r = a->CreateBuffer(a->device, bi, nullptr, buffer);
    if (r != VK_SUCCESS) return r;
    VkMemoryRequirements req;
    a->BufferRequirements(a->device, *buffer, &req);
    r = vma_direct_allocate(a, req, ci, (bi->usage & VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT) != 0, *buffer, VK_NULL_HANDLE,
                            allocation);
    if (r == VK_SUCCESS) r = a->BindBuffer(a->device, *buffer, (*allocation)->memory, 0);
    if (r != VK_SUCCESS) {
        a->DestroyBuffer(a->device, *buffer, nullptr);
        *buffer = VK_NULL_HANDLE;
        return r;
    }
    vma_direct_info(*allocation, info);
    return VK_SUCCESS;
}
inline VkResult vmaCreateImage(VmaAllocator a, const VkImageCreateInfo* ii, const VmaAllocationCreateInfo* ci,
                               VkImage* image, VmaAllocation* allocation, VmaAllocationInfo* info) {
    VkResult r = a->CreateImage(a->device, ii, nullptr, image);
    if (r != VK_SUCCESS) return r;
    VkMemoryRequirements req;
    a->ImageRequirements(a->device, *image, &req);
    r = vma_direct_allocate(a, req, ci, false, VK_NULL_HANDLE, *image, allocation);
    if (r == VK_SUCCESS) r = a->BindImage(a->device, *image, (*allocation)->memory, 0);
    if (r != VK_SUCCESS) {
        a->DestroyImage(a->device, *image, nullptr);
        *image = VK_NULL_HANDLE;
        return r;
    }
    vma_direct_info(*allocation, info);
    return VK_SUCCESS;
}
inline void vmaDestroyBuffer(VmaAllocator a, VkBuffer buffer, VmaAllocation al) {
    if (buffer) a->DestroyBuffer(a->device, buffer, nullptr);
    vma_direct_free(a, al);
}
inline void vmaDestroyImage(VmaAllocator a, VkImage image, VmaAllocation al) {
    if (image) a->DestroyImage(a->device, image, nullptr);
    vma_direct_free(a, al);
}
inline void vmaGetAllocationInfo(VmaAllocator, VmaAllocation al, VmaAllocationInfo* info) { vma_direct_info(al, info); }
inline VkResult vma_direct_range(VmaAllocator a, VmaAllocation al, bool flush) {
    if (a->props.memoryTypes[al->type].propertyFlags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) return VK_SUCCESS;
    VkMappedMemoryRange r{VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE};
    r.memory = al->memory, r.offset = 0, r.size = VK_WHOLE_SIZE;
    return flush ? a->FlushRanges(a->device, 1, &r) : a->InvalidateRanges(a->device, 1, &r);
}
inline VkResult vmaFlushAllocation(VmaAllocator a, VmaAllocation al, VkDeviceSize, VkDeviceSize) { return vma_direct_range(a, al, true); }
inline VkResult vmaInvalidateAllocation(VmaAllocator a, VmaAllocation al, VkDeviceSize, VkDeviceSize) { return vma_direct_range(a, al, false); }
inline VkResult vmaFindMemoryTypeIndexForImageInfo(VmaAllocator a, const VkImageCreateInfo* ii,
                                                   const VmaAllocationCreateInfo* ci, uint32_t* type) {
    VkImage image = VK_NULL_HANDLE;
    VkResult r = a->CreateImage(a->device, ii, nullptr, &image);
    if (r != VK_SUCCESS) return r;
    VkMemoryRequirements req;
    a->ImageRequirements(a->device, image, &req);
    a->DestroyImage(a->device, image, nullptr);
    return vma_direct_type(a, req.memoryTypeBits, ci, type) ? VK_SUCCESS : VK_ERROR_FEATURE_NOT_PRESENT;
}
inline VkResult vmaCreatePool(VmaAllocator, const VmaPoolCreateInfo* pi, VmaPool* pool) {
    *pool = new (std::nothrow) VmaPool_T{pi->memoryTypeIndex};
    return *pool ? VK_SUCCESS : VK_ERROR_OUT_OF_HOST_MEMORY;
}
inline void vmaSetCurrentFrameIndex(VmaAllocator, uint32_t) {}
inline void vmaGetHeapBudgets(VmaAllocator a, VmaBudget* out) {
    VkDeviceSize usage[VK_MAX_MEMORY_HEAPS]{}, budget[VK_MAX_MEMORY_HEAPS]{};
    vma_direct_budget(a, usage, budget);
    for (uint32_t h = 0; h < a->props.memoryHeapCount; h++) {
        const VkDeviceSize bytes = a->heap_bytes[h].load(std::memory_order_relaxed);
        const uint32_t n = a->heap_count[h].load(std::memory_order_relaxed);
        out[h].statistics = VmaStatistics{n, n, bytes, bytes};   // (each allocation its own block)
        out[h].usage = usage[h], out[h].budget = budget[h];
    }
}
#endif   // VMA_IMPLEMENTATION
