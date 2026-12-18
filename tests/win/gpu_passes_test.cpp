// RX_VK_GPU_PASSES without the game: gpu/vk/vk_gprof.cpp as it is, on a real Vulkan device without a window (nothing on
// screen), fed a made-up frame the way the replay feeds it (vk_replay.cpp): a ring of 3 recording slots, each with its upload
// command buffer, gprof_collect after the slot's own fence wait, gprof_present after each frame's submit, and a window present
// in a ring of its own. tests/win/gpu_passes.py builds and runs it and reads the lines with scripts/win/gpu_passes_read.py.
// usage: gpu_passes_test <step>
//   off       RX_VK_GPU_PASSES unset: nothing is timed (no query pool, no line)
//   on S      frames for S seconds; the report every RX_VK_GPU_PASSES seconds (the caller sets it). A frame: upload command
//             buffer "msync" (a 16 MB fill), then in the recording "heavy" (6 clears of a 4096x4096 rgba16f image), "light"
//             (1 clear of 256x256 rgba8), a buffer copy; the window present (2 clears of the small image)
//   nowait    a slot's results read while its work still runs: gprof_collect returns at once (no wait of its own)
// Lines: the logf lines as game.log has them ("[hos GXRenderThread] vk: ..."), checks as "  ok ..." / "  FAIL ...".
// Exit: 0 all checks passed, 1 a check failed, 2 no device to test on (skipped).
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#undef min
#undef max
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "vk_gprof.cpp"

namespace vkx {
#define DEF(f) PFN_##f f;
DEF(vkGetInstanceProcAddr) DEF(vkCreateInstance) DEF(vkDestroyInstance) DEF(vkEnumeratePhysicalDevices)
DEF(vkGetPhysicalDeviceProperties) DEF(vkGetPhysicalDeviceQueueFamilyProperties) DEF(vkGetPhysicalDeviceMemoryProperties)
DEF(vkCreateDevice) DEF(vkGetDeviceProcAddr) DEF(vkDestroyDevice) DEF(vkGetDeviceQueue) DEF(vkCreateCommandPool)
DEF(vkAllocateCommandBuffers) DEF(vkBeginCommandBuffer) DEF(vkEndCommandBuffer) DEF(vkResetCommandBuffer) DEF(vkQueueSubmit)
DEF(vkCreateFence) DEF(vkWaitForFences) DEF(vkResetFences) DEF(vkGetFenceStatus) DEF(vkCreateImage)
DEF(vkGetImageMemoryRequirements) DEF(vkAllocateMemory) DEF(vkBindImageMemory) DEF(vkCreateBuffer)
DEF(vkGetBufferMemoryRequirements) DEF(vkBindBufferMemory) DEF(vkCmdClearColorImage) DEF(vkCmdFillBuffer) DEF(vkCmdCopyBuffer)
DEF(vkCmdPipelineBarrier) DEF(vkDeviceWaitIdle) DEF(vkCreateQueryPool) DEF(vkCmdResetQueryPool) DEF(vkCmdWriteTimestamp2)
DEF(vkGetQueryPoolResults) DEF(vkDestroyQueryPool)
#undef DEF
}  // namespace vkx

namespace agvk {
Device dev;
static int lines_logged = 0;
void logf(const char* fmt, ...) {
    char b[2048];
    va_list a;
    va_start(a, fmt);
    vsnprintf(b, sizeof b, fmt, a);
    va_end(a);
    lines_logged++;
    printf("[hos GXRenderThread] %s\n", b);
    fflush(stdout);
}
}  // namespace agvk

using namespace agvk;

static int failures = 0;
static void expect(const char* what, bool ok) {
    printf("  %-4s %s\n", ok ? "ok" : "FAIL", what);
    fflush(stdout);
    if (!ok) failures++;
}

// ---- a Vulkan device without a window ----
static VkQueue queue = VK_NULL_HANDLE;
static uint32_t family = 0;
static VkPhysicalDeviceMemoryProperties mem{};

static bool gpu() {
    HMODULE vk = LoadLibraryA("vulkan-1.dll");
    if (!vk) return printf("gpu: no vulkan-1.dll\n"), false;
    vkGetInstanceProcAddr = (PFN_vkGetInstanceProcAddr)(void*)GetProcAddress(vk, "vkGetInstanceProcAddr");
    vkCreateInstance = (PFN_vkCreateInstance)vkGetInstanceProcAddr(nullptr, "vkCreateInstance");
    VkApplicationInfo ai{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    ai.pApplicationName = "gpu_passes_test";
    ai.apiVersion = VK_API_VERSION_1_3;
    VkInstanceCreateInfo ii{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ii.pApplicationInfo = &ai;
    if (vkCreateInstance(&ii, nullptr, &dev.instance) != VK_SUCCESS) return printf("gpu: no instance\n"), false;
#define I(f) f = (PFN_##f)vkGetInstanceProcAddr(dev.instance, #f);
    I(vkDestroyInstance) I(vkEnumeratePhysicalDevices) I(vkGetPhysicalDeviceProperties) I(vkGetPhysicalDeviceQueueFamilyProperties)
    I(vkGetPhysicalDeviceMemoryProperties) I(vkCreateDevice) I(vkGetDeviceProcAddr)
#undef I
    uint32_t n = 0;
    vkEnumeratePhysicalDevices(dev.instance, &n, nullptr);
    std::vector<VkPhysicalDevice> pds(n);
    vkEnumeratePhysicalDevices(dev.instance, &n, pds.data());
    if (!n) return printf("gpu: no physical device\n"), false;
    dev.physical = pds[0];
    for (VkPhysicalDevice pd : pds) {   // (a discrete GPU first, as the game's choice usually is)
        VkPhysicalDeviceProperties pr;
        vkGetPhysicalDeviceProperties(pd, &pr);
        if (pr.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU) {
            dev.physical = pd;
            break;
        }
    }
    vkGetPhysicalDeviceProperties(dev.physical, &dev.props);
    if (VK_API_VERSION_MAJOR(dev.props.apiVersion) == 1 && VK_API_VERSION_MINOR(dev.props.apiVersion) < 3)
        return printf("gpu: %s has Vulkan %u.%u (vkCmdWriteTimestamp2 needs 1.3)\n", dev.props.deviceName,
                      VK_API_VERSION_MAJOR(dev.props.apiVersion), VK_API_VERSION_MINOR(dev.props.apiVersion)), false;
    vkGetPhysicalDeviceMemoryProperties(dev.physical, &mem);
    uint32_t qn = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(dev.physical, &qn, nullptr);
    std::vector<VkQueueFamilyProperties> qs(qn);
    vkGetPhysicalDeviceQueueFamilyProperties(dev.physical, &qn, qs.data());
    family = 0;
    while (family < qn && !(qs[family].queueFlags & VK_QUEUE_GRAPHICS_BIT)) family++;
    if (family == qn) return printf("gpu: no graphics queue\n"), false;
    if (!qs[family].timestampValidBits) return printf("gpu: its graphics queue has no timestamps\n"), false;
    const float prio = 1.0f;
    VkDeviceQueueCreateInfo qi{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    qi.queueFamilyIndex = family, qi.queueCount = 1, qi.pQueuePriorities = &prio;
    VkPhysicalDeviceVulkan13Features f13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
    f13.synchronization2 = VK_TRUE;
    VkDeviceCreateInfo di{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    di.pNext = &f13;
    di.queueCreateInfoCount = 1, di.pQueueCreateInfos = &qi;
    if (vkCreateDevice(dev.physical, &di, nullptr, &dev.device) != VK_SUCCESS) return printf("gpu: no device\n"), false;
#define D(f) f = (PFN_##f)vkGetDeviceProcAddr(dev.device, #f);
    D(vkDestroyDevice) D(vkGetDeviceQueue) D(vkCreateCommandPool) D(vkAllocateCommandBuffers) D(vkBeginCommandBuffer)
    D(vkEndCommandBuffer) D(vkResetCommandBuffer) D(vkQueueSubmit) D(vkCreateFence) D(vkWaitForFences) D(vkResetFences)
    D(vkGetFenceStatus) D(vkCreateImage) D(vkGetImageMemoryRequirements) D(vkAllocateMemory) D(vkBindImageMemory) D(vkCreateBuffer)
    D(vkGetBufferMemoryRequirements) D(vkBindBufferMemory) D(vkCmdClearColorImage) D(vkCmdFillBuffer) D(vkCmdCopyBuffer)
    D(vkCmdPipelineBarrier) D(vkDeviceWaitIdle) D(vkCreateQueryPool) D(vkCmdResetQueryPool) D(vkCmdWriteTimestamp2)
    D(vkGetQueryPoolResults)
#undef D
    if (!vkCmdWriteTimestamp2) return printf("gpu: no vkCmdWriteTimestamp2\n"), false;
    vkGetDeviceQueue(dev.device, family, 0, &queue);
    printf("gpu: %s (vendor %04x, Vulkan %u.%u, timestamp period %.2f ns)\n", dev.props.deviceName, dev.props.vendorID,
           VK_API_VERSION_MAJOR(dev.props.apiVersion), VK_API_VERSION_MINOR(dev.props.apiVersion), dev.props.limits.timestampPeriod);
    return true;
}

static uint32_t memory_type(uint32_t bits) {
    for (uint32_t i = 0; i < mem.memoryTypeCount; i++)
        if ((bits & (1u << i)) && (mem.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) return i;
    for (uint32_t i = 0; i < mem.memoryTypeCount; i++)
        if (bits & (1u << i)) return i;
    return 0;
}
static VkImage make_image(uint32_t w, uint32_t h, VkFormat f) {
    VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ci.imageType = VK_IMAGE_TYPE_2D, ci.format = f, ci.extent = {w, h, 1}, ci.mipLevels = ci.arrayLayers = 1;
    ci.samples = VK_SAMPLE_COUNT_1_BIT, ci.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    VkImage im = VK_NULL_HANDLE;
    if (vkCreateImage(dev.device, &ci, nullptr, &im) != VK_SUCCESS) return VK_NULL_HANDLE;
    VkMemoryRequirements r;
    vkGetImageMemoryRequirements(dev.device, im, &r);
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.allocationSize = r.size, ai.memoryTypeIndex = memory_type(r.memoryTypeBits);
    VkDeviceMemory m;
    if (vkAllocateMemory(dev.device, &ai, nullptr, &m) != VK_SUCCESS) return VK_NULL_HANDLE;
    vkBindImageMemory(dev.device, im, m, 0);
    return im;
}
static VkBuffer make_buffer(VkDeviceSize n) {
    VkBufferCreateInfo ci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    ci.size = n, ci.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    VkBuffer b = VK_NULL_HANDLE;
    if (vkCreateBuffer(dev.device, &ci, nullptr, &b) != VK_SUCCESS) return VK_NULL_HANDLE;
    VkMemoryRequirements r;
    vkGetBufferMemoryRequirements(dev.device, b, &r);
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.allocationSize = r.size, ai.memoryTypeIndex = memory_type(r.memoryTypeBits);
    VkDeviceMemory m;
    if (vkAllocateMemory(dev.device, &ai, nullptr, &m) != VK_SUCCESS) return VK_NULL_HANDLE;
    vkBindBufferMemory(dev.device, b, m, 0);
    return b;
}
static void transfer_barrier(VkCommandBuffer cmd) {   // (transfers in order, as the replay's barriers order its passes)
    VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    mb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, mb.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &mb, 0, nullptr, 0, nullptr);
}
static void to_general(VkCommandBuffer cmd, VkImage im) {
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = im, b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    b.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
}
static void clears(VkCommandBuffer cmd, VkImage im, int n) {
    const VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    for (int i = 0; i < n; i++) {
        const VkClearColorValue c{{0.1f * i, 0.2f, 0.3f, 1.0f}};
        vkCmdClearColorImage(cmd, im, VK_IMAGE_LAYOUT_GENERAL, &c, 1, &range);
        transfer_barrier(cmd);
    }
}

struct Ring {
    VkCommandBuffer cmd = VK_NULL_HANDLE, upload = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
};
static VkCommandPool pool_ = VK_NULL_HANDLE;
static VkImage heavy = VK_NULL_HANDLE, light = VK_NULL_HANDLE;
static VkBuffer buf_a = VK_NULL_HANDLE, buf_b = VK_NULL_HANDLE;

static bool setup() {
    VkCommandPoolCreateInfo pi{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    pi.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, pi.queueFamilyIndex = family;
    if (vkCreateCommandPool(dev.device, &pi, nullptr, &pool_) != VK_SUCCESS) return false;
    heavy = make_image(4096, 4096, VK_FORMAT_R16G16B16A16_SFLOAT);
    light = make_image(256, 256, VK_FORMAT_R8G8B8A8_UNORM);
    buf_a = make_buffer(16u << 20), buf_b = make_buffer(16u << 20);
    if (!heavy || !light || !buf_a || !buf_b) return printf("gpu: images / buffers not made\n"), false;
    VkCommandBuffer c;
    VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    ai.commandPool = pool_, ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, ai.commandBufferCount = 1;
    vkAllocateCommandBuffers(dev.device, &ai, &c);
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    vkBeginCommandBuffer(c, &bi);
    to_general(c, heavy), to_general(c, light);
    vkEndCommandBuffer(c);
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = 1, si.pCommandBuffers = &c;
    vkQueueSubmit(queue, 1, &si, VK_NULL_HANDLE);
    vkDeviceWaitIdle(dev.device);
    return true;
}
static Ring make_ring_entry() {
    Ring r;
    VkCommandBuffer cbs[2];
    VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    ai.commandPool = pool_, ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, ai.commandBufferCount = 2;
    vkAllocateCommandBuffers(dev.device, &ai, cbs);
    r.cmd = cbs[0], r.upload = cbs[1];
    VkFenceCreateInfo fi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    fi.flags = VK_FENCE_CREATE_SIGNALED_BIT;
    vkCreateFence(dev.device, &fi, nullptr, &r.fence);
    return r;
}
static void begin(VkCommandBuffer c) {
    vkResetCommandBuffer(c, 0);
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(c, &bi);
}
static void submit(const VkCommandBuffer* cbs, uint32_t n, VkFence fence) {
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = n, si.pCommandBuffers = cbs;
    vkQueueSubmit(queue, 1, &si, fence);
}

/// One frame of the replay, as vk_replay.cpp records it: the slot's wait, then its collect, its recording, the submit, the present
static void frame(Ring& r, int slot, int heavy_clears) {
    vkWaitForFences(dev.device, 1, &r.fence, VK_TRUE, UINT64_MAX);   // (the ring's own wait: recording_wait)
    gprof_collect(slot);                                              // (begin_recording)
    vkResetFences(dev.device, 1, &r.fence);
    begin(r.cmd), begin(r.upload);
    gprof_begin_recording(slot, r.cmd, r.upload);
    {
        GprofSpan gp(r.upload, "msync copies (test: a 16 MB fill)");
        gp.bytes = 16u << 20;
        vkCmdFillBuffer(r.upload, buf_a, 0, VK_WHOLE_SIZE, 0x01020304u);
    }
    {
        GprofSpan gp(r.cmd, "pass heavy");
        gp.set("pass 4096x4096 %s, 5-32 draws, 1 clear, first prog %016llx, last prog %016llx", gprof_format(VK_FORMAT_R16G16B16A16_SFLOAT),
               0x1111ull, 0x2222ull);
        gp.items = heavy_clears;
        clears(r.cmd, heavy, heavy_clears);
    }
    {
        GprofSpan gp(r.cmd, "pass light");
        gp.set("pass 256x256 %s, 1-4 draws, 1 clear, first prog %016llx, last prog %016llx", gprof_format(VK_FORMAT_R8G8B8A8_UNORM),
               0x3333ull, 0x3333ull);
        clears(r.cmd, light, 1);
    }
    {
        GprofSpan gp(r.cmd, "copy buffer->buffer (with its barriers)");
        gp.bytes = 8u << 20;
        const VkBufferCopy c{0, 0, 8u << 20};
        vkCmdCopyBuffer(r.cmd, buf_a, buf_b, 1, &c);
        transfer_barrier(r.cmd);
    }
    vkEndCommandBuffer(r.upload), vkEndCommandBuffer(r.cmd);
    gprof_submitted(slot, true);
    const VkCommandBuffer both[2] = {r.upload, r.cmd};
    submit(both, 2, r.fence);
    gprof_present();   // (do_present: after the frame's submit)
}
/// The window present (present_image): its own ring, the collect after the frame's fence
static void window(Ring& w, int slot) {
    vkWaitForFences(dev.device, 1, &w.fence, VK_TRUE, UINT64_MAX);
    gprof_window_collect(slot);
    vkResetFences(dev.device, 1, &w.fence);
    begin(w.cmd);
    gprof_window_begin(slot, w.cmd);
    clears(w.cmd, light, 2);
    gprof_window_end(slot, w.cmd, "window present 256x256 -> 256x256 window 256x256 (blit)");
    vkEndCommandBuffer(w.cmd);
    submit(&w.cmd, 1, w.fence);
}

int main(int argc, char** argv) {
    setvbuf(stdout, nullptr, _IONBF, 0);
    const std::string step = argc > 1 ? argv[1] : "on";
    if (step == "off") {
        const char* e = getenv("RX_VK_GPU_PASSES");
        if (e && *e) return printf("off: RX_VK_GPU_PASSES is set (%s): run without it\n", e), 1;
        expect("off: gprof_on() is false", !gprof_on());
        expect("off: gprof_every_s() is 0", gprof_every_s() == 0);
        // (with the switch off nothing below records or logs: every call returns at its first test)
        gprof_begin_recording(0, (VkCommandBuffer)(uintptr_t)0x10, (VkCommandBuffer)(uintptr_t)0x20);
        gprof_present();
        gprof_window_begin(0, (VkCommandBuffer)(uintptr_t)0x30);
        gprof_window_collect(0);
        gprof_report(600);
        expect("off: no query pool, no line", pool == VK_NULL_HANDLE && win_pool == VK_NULL_HANDLE && lines_logged == 0);
        return failures ? 1 : 0;
    }
    if (!gpu()) return 2;
    if (!setup()) return 2;
    if (step == "nowait") {
        expect("nowait: the switch is on", gprof_on());
        Ring r = make_ring_entry();
        vkWaitForFences(dev.device, 1, &r.fence, VK_TRUE, UINT64_MAX);
        vkResetFences(dev.device, 1, &r.fence);
        begin(r.cmd), begin(r.upload);
        gprof_begin_recording(0, r.cmd, r.upload);
        {
            GprofSpan gp(r.cmd, "pass long");
            clears(r.cmd, heavy, 120);   // (some 15 GB of writes: long enough to still run when it is read)
        }
        vkEndCommandBuffer(r.upload), vkEndCommandBuffer(r.cmd);
        gprof_submitted(0, false);
        submit(&r.cmd, 1, r.fence);
        const bool running = vkGetFenceStatus(dev.device, r.fence) == VK_NOT_READY;
        const auto t0 = std::chrono::steady_clock::now();
        gprof_collect(0);   // (its timestamps not written yet: left out, never waited for)
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        const bool still = vkGetFenceStatus(dev.device, r.fence) == VK_NOT_READY;
        printf("nowait: gprof_collect took %.3f ms; the work was %s before it and %s after it\n", ms, running ? "running" : "done",
               still ? "still running" : "done");
        if (!running || !still) printf("nowait: inconclusive on this GPU (the work ended too soon): only the time is checked\n");
        expect("nowait: gprof_collect returns at once (under 20 ms) while the slot's work runs", ms < 20.0);
        vkWaitForFences(dev.device, 1, &r.fence, VK_TRUE, UINT64_MAX);
        vkDeviceWaitIdle(dev.device);
        return failures ? 1 : 0;
    }
    if (step == "on") {
        const double secs = argc > 2 ? atof(argv[2]) : 1.5;
        expect("on: the switch is on (RX_VK_GPU_PASSES)", gprof_on() && gprof_every_s() > 0);
        Ring slots[3] = {make_ring_entry(), make_ring_entry(), make_ring_entry()};
        Ring win[3] = {make_ring_entry(), make_ring_entry(), make_ring_entry()};
        const auto t0 = std::chrono::steady_clock::now();
        int frames = 0;
        while (std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count() < secs) {
            frame(slots[frames % 3], frames % 3, 6);
            window(win[frames % 3], frames % 3);
            frames++;
        }
        vkDeviceWaitIdle(dev.device);
        printf("on: %d frames in %.2f s\n", frames, secs);
        expect("on: some frames ran", frames > 6);
        return failures ? 1 : 0;
    }
    printf("unknown step %s\n", step.c_str());
    return 1;
}
