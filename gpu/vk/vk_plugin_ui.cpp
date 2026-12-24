// A plugin's own pictures over the game's, and its settings pages (vk_plugin_ui.h). The plugin (EDEN_NX2_PLUGIN, loaded by
// host/hos_plugin.c) exports what it has: plugin_overlay_frame, plugin_menu_get, plugin_menu_set. One without them is as before.
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

#include "plugin_overlay.h"
#include "vk_menu_hit.h"
#include "vk_plugin_ui.h"
#include "vk_work.h"
#include "shaders/plugin_overlay_frag_spv.h"
#include "shaders/plugin_overlay_vert_spv.h"
#ifdef _WIN32
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <shellapi.h>
#pragma comment(lib, "shell32.lib")
#else
#include <dlfcn.h>
#include <spawn.h>
#include <sys/wait.h>
#include <thread>
extern char** environ;
#endif

namespace agvk {
HWND app_window();

namespace {
const char* env(const char* name) {
    const char* e = getenv(name);
    return e && *e ? e : nullptr;
}
#ifdef _WIN32
std::wstring wide_env(const wchar_t* name) {   // (as the C runtime has it: the path's own characters)
    const wchar_t* e = _wgetenv(name);
    return e ? e : L"";
}
#endif
/// The plugin's library: only the one host/hos_plugin.c loaded (never an unguarded offline load).
void* library(bool) {
    static void* running = nullptr;
#ifdef _WIN32
    if (!running)
        if (const std::wstring p = wide_env(L"EDEN_NX2_PLUGIN"); !p.empty())
            running = GetModuleHandleW(p.substr(p.find_last_of(L"\\/") + 1).c_str());
#else
    if (!running)
        if (const char* p = env("EDEN_NX2_PLUGIN")) running = dlopen(p, RTLD_NOW | RTLD_NOLOAD);
#endif
    return running;
}
template <class Fn> Fn symbol(void* lib, const char* name) {
#ifdef _WIN32
    return lib ? (Fn)(void*)GetProcAddress((HMODULE)lib, name) : nullptr;
#else
    return lib ? (Fn)dlsym(lib, name) : nullptr;
#endif
}

// ---- the overlay: what the plugin drew last (copied, as the pictures are recorded on another thread) ----
struct Picture {
    uint32_t w = 0, h = 0;
    std::vector<uint32_t> px;
    uint64_t theirs = 0, version = 0;   // (the plugin's number, and one of our own that never repeats)
};
std::mutex mu;
Picture pictures[PLUGIN_OVERLAY_MAX_IMAGES];
PluginOverlayLayer layers[PLUGIN_OVERLAY_MAX_LAYERS];
uint32_t layer_n = 0, screen_w = 0, screen_h = 0;
std::atomic<bool> takes_input{false}, shown{false};

/// RX_VK_OVERLAY_SCRIPT (test runs, which never have the focus): "<seconds>:<text>|<seconds>:#<virtual key>|..."
struct Script {
    const char* next = env("RX_VK_OVERLAY_SCRIPT");
    int64_t start = prof_now();
    bool on = next != nullptr;
    void take(PluginOverlayInput& in, std::string& text) {
        char* end = nullptr;
        if (!next) return;
        const double at = strtod(next, &end);
        if (end == next || *end != ':') { next = nullptr; return; }
        if ((prof_now() - start) / 1e9 < at) return;
        const char* what = end + 1;
        const size_t n = strcspn(what, "|");
        if (*what == '#') in.keys[in.key_count++] = (uint32_t)atoi(what + 1);
        else text.assign(what, n);
        next = what[n] ? what + n + 1 : nullptr;
    }
};
} // namespace

bool plugin_overlay_takes_input() { return takes_input.load(std::memory_order_relaxed); }
bool plugin_overlay_possible() {
    static const bool on = env("EDEN_NX2_PLUGIN") != nullptr;
    return on;
}

void plugin_overlay_tick(bool mine, bool host_menu) {
    if (!plugin_overlay_possible()) return;
    static PluginOverlayFrameFn frame = nullptr;
    static int64_t look_at = 0;
    const int64_t now = prof_now();
    if (!frame) {   // (the host loads the plugin at its start: looked for again now and then)
        if (now < look_at) return;
        look_at = now + 1000000000LL;
        frame = symbol<PluginOverlayFrameFn>(library(false), PLUGIN_OVERLAY_FRAME_SYMBOL);
        if (!frame) return;
        logf("vk: the plugin draws an overlay");
    }
    static PluginOverlayOutput out{};
    static bool open = false, letting_go = false, was_menu = false;
    static bool opener_up = false;   // (the key that opened a text box is not typed into it)
    static uint32_t cursor = 0;
    PluginOverlayInput in{};
    in.struct_size = sizeof in;
    in.width = dev.swap_extent.width, in.height = dev.swap_extent.height;
    in.ui_scale = 1.0f;
    if (const HWND w = app_window())
        if (const UINT dpi = GetDpiForWindow(w)) in.ui_scale = (float)dpi / 96.0f;
    static Script script;
    mine = mine || script.on;
    if (mine) in.flags |= PLUGIN_OVERLAY_FOCUSED;
    if (host_menu) in.flags |= PLUGIN_OVERLAY_HOST_MENU;
    std::string text;
    bool any_held = false;
#ifndef _WIN32   // (a plugin asks Windows itself; here the window's keys are only known to the host)
    in.flags |= PLUGIN_OVERLAY_HELD_KEYS;
    for (int vk = 1; mine && !script.on && vk < 255; vk++)
        if (GetAsyncKeyState(vk) & 0x8000) in.held[vk / 32] |= 1u << (vk % 32);
#endif
    if (!script.on) {
        const auto down = [&](int vk) { return mine && vk && (GetAsyncKeyState(vk) & 0x8000) != 0; };
        if (down(VK_SHIFT)) in.mods |= PLUGIN_OVERLAY_SHIFT;
        if (down(VK_CONTROL)) in.mods |= PLUGIN_OVERLAY_CTRL;
        if (down(VK_MENU)) in.mods |= PLUGIN_OVERLAY_ALT;
        // the keys a text box needs, and the one that opens it; held ones repeat as Windows' do
        static const int edit[] = {VK_RETURN, VK_ESCAPE, VK_TAB, VK_BACK, VK_DELETE, VK_PRIOR, VK_NEXT, VK_HOME, VK_END,
                                   VK_UP, VK_DOWN, VK_LEFT, VK_RIGHT, 'V'};
        constexpr int kEdit = (int)(sizeof edit / sizeof edit[0]);
        static bool held[kEdit + 1];
        static int64_t again[kEdit + 1];
        for (int i = 0; i <= kEdit; i++) {
            const int vk = i < kEdit ? edit[i] : (int)out.open_key;
            bool listed = false;
            for (int k = 0; i == kEdit && k < kEdit; k++) listed = listed || edit[k] == vk;
            if (!vk || listed) { held[i] = false; continue; }
            const bool is = down(vk);
            any_held = any_held || is;
            uint32_t key = 0;
            if (is && !held[i]) key = (uint32_t)vk, again[i] = now + 500000000LL;
            else if (is && open && now >= again[i]) key = (uint32_t)vk | PLUGIN_OVERLAY_KEY_REPEAT, again[i] = now + 33000000LL;
            held[i] = is;
            if (key && in.key_count < PLUGIN_OVERLAY_MAX_KEYS) in.keys[in.key_count++] = key;
        }
    } else if (!host_menu) {
        script.take(in, text);
    }
    if (open && !host_menu && host && host->typed_char) {
        if (!(GetAsyncKeyState((int)out.open_key) & 0x8000)) opener_up = true;
        while (const int c = host->typed_char())
            if (c >= 0x20 && c != 0x7f && opener_up) text += (char)c;
    }
    if (!text.empty()) in.text = text.c_str();
    AgVkPointer ptr{};
    if (open && !host_menu && host && host->pointer && host->pointer(&ptr)) {
        int x = 0, y = 0;
        menu_hit::to_image(ptr.x, ptr.y, ptr.width, ptr.height, (int)in.width, (int)in.height, &x, &y);
        in.flags |= PLUGIN_OVERLAY_POINTER;
        in.pointer_x = x, in.pointer_y = y;
        in.buttons_held = ptr.held & HOS_MOUSE_LEFT ? 1u : 0u, in.buttons_pressed = ptr.pressed & HOS_MOUSE_LEFT ? 1u : 0u;
        in.wheel = ptr.wheel;
    }

    out.struct_size = sizeof out;
    if (frame(&in, &out) != 1) out.flags = out.layer_count = out.image_count = out.cursor = 0;
    const bool now_open = (out.flags & PLUGIN_OVERLAY_TAKES_INPUT) != 0;
    if (open && !now_open) letting_go = true;   // (the key that closed it is not the game's either)
    if (now_open || !any_held) letting_go = false;
    if (now_open != open || (open && was_menu && !host_menu)) {   // (the menu's own text rows end the typing too)
        open = now_open, opener_up = false;
        if (host && host->typed_char) while (host->typed_char()) {}
        if (const HWND w = app_window()) PostMessageA(w, WM_APP + 9, open ? 1 : 0, 0);
    }
    was_menu = host_menu;
    takes_input.store(open || letting_go, std::memory_order_relaxed);
    const uint32_t want = open && !host_menu ? out.cursor : 0;
    if (want != cursor) {   // (host/posix/display_sdl.c shows it: PLUGIN_OVERLAY_CURSOR_*)
        cursor = want;
        if (const HWND w = app_window()) PostMessageA(w, WM_APP + 10, cursor, 0);
    }

    std::lock_guard lk(mu);
    static uint64_t versions = 0;
    for (uint32_t i = 0; i < std::min<uint32_t>(out.image_count, PLUGIN_OVERLAY_MAX_IMAGES); i++) {
        const PluginOverlayImage& s = out.images[i];
        Picture& p = pictures[i];
        if (!s.pixels || !s.width || !s.height || s.width > 4096 || s.height > 4096 ||
            (uint64_t)s.width * s.height > 8u * 1024u * 1024u) { p.w = p.h = 0; continue; }
        if (p.w == s.width && p.h == s.height && p.theirs == s.version) continue;
        p.w = s.width, p.h = s.height, p.theirs = s.version, p.version = ++versions;
        p.px.assign(s.pixels, s.pixels + (size_t)s.width * s.height);
    }
    layer_n = 0;
    for (uint32_t i = 0; i < std::min<uint32_t>(out.layer_count, PLUGIN_OVERLAY_MAX_LAYERS); i++)
        if (out.layers[i].image < out.image_count && out.layers[i].image < PLUGIN_OVERLAY_MAX_IMAGES) layers[layer_n++] = out.layers[i];
    screen_w = in.width, screen_h = in.height;
    shown.store(layer_n != 0, std::memory_order_relaxed);
}

// ---- the pictures over the image shown ----
namespace {
struct Push {
    uint64_t pixels;
    uint32_t size[2];
    float rect[4], target[2];
};
VkPipelineLayout layout = VK_NULL_HANDLE;
struct Pipe { VkFormat format; VkPipeline pipeline; };
std::vector<Pipe> pipes;

VkPipeline pipeline_for(VkFormat format) {
    for (const Pipe& p : pipes) if (p.format == format) return p.pipeline;
    if (!layout) {
        const VkPushConstantRange r{VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(Push)};
        VkPipelineLayoutCreateInfo li{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        li.pushConstantRangeCount = 1, li.pPushConstantRanges = &r;
        if (vkCreatePipelineLayout(dev.device, &li, nullptr, &layout) != VK_SUCCESS) return layout = VK_NULL_HANDLE, VkPipeline{};
    }
    VkShaderModuleCreateInfo mi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    VkShaderModule vm = VK_NULL_HANDLE, fm = VK_NULL_HANDLE;
    mi.codeSize = sizeof PLUGIN_OVERLAY_VERT_SPV, mi.pCode = PLUGIN_OVERLAY_VERT_SPV;
    vkCreateShaderModule(dev.device, &mi, nullptr, &vm);
    mi.codeSize = sizeof PLUGIN_OVERLAY_FRAG_SPV, mi.pCode = PLUGIN_OVERLAY_FRAG_SPV;
    vkCreateShaderModule(dev.device, &mi, nullptr, &fm);
    VkPipelineShaderStageCreateInfo st[2]{{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO},
                                          {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO}};
    st[0].stage = VK_SHADER_STAGE_VERTEX_BIT, st[0].module = vm, st[0].pName = "main";
    st[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT, st[1].module = fm, st[1].pName = "main";
    VkPipelineVertexInputStateCreateInfo vi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP;
    VkPipelineViewportStateCreateInfo vp{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    vp.viewportCount = vp.scissorCount = 1;
    VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    rs.polygonMode = VK_POLYGON_MODE_FILL, rs.cullMode = VK_CULL_MODE_NONE, rs.lineWidth = 1.0f;
    VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineColorBlendAttachmentState cb{};   // (premultiplied; the image's own alpha is left alone)
    cb.blendEnable = VK_TRUE;
    cb.srcColorBlendFactor = cb.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
    cb.dstColorBlendFactor = cb.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    cb.colorBlendOp = cb.alphaBlendOp = VK_BLEND_OP_ADD;
    cb.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT;
    VkPipelineColorBlendStateCreateInfo bs{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    bs.attachmentCount = 1, bs.pAttachments = &cb;
    const VkDynamicState dyn[] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo dy{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    dy.dynamicStateCount = 2, dy.pDynamicStates = dyn;
    VkPipelineRenderingCreateInfo ri{VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO};
    ri.colorAttachmentCount = 1, ri.pColorAttachmentFormats = &format;
    VkGraphicsPipelineCreateInfo ci{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    ci.pNext = &ri;
    ci.stageCount = 2, ci.pStages = st;
    ci.pVertexInputState = &vi, ci.pInputAssemblyState = &ia, ci.pViewportState = &vp, ci.pRasterizationState = &rs;
    ci.pMultisampleState = &ms, ci.pColorBlendState = &bs, ci.pDynamicState = &dy;
    ci.layout = layout;
    VkPipeline pl = VK_NULL_HANDLE;
    if (vkCreateGraphicsPipelines(dev.device, VK_NULL_HANDLE, 1, &ci, nullptr, &pl) != VK_SUCCESS) {
        pl = VK_NULL_HANDLE;
        logf("vk: the plugin's overlay has no pipeline for format %d: not drawn", (int)format);
    }
    vkDestroyShaderModule(dev.device, vm, nullptr);
    vkDestroyShaderModule(dev.device, fm, nullptr);
    pipes.push_back({format, pl});
    return pl;
}
struct Copy {   // (one picture's pixels, for one frame in flight)
    VkBuffer buf = VK_NULL_HANDLE;
    VmaAllocation alloc = nullptr;
    void* map = nullptr;
    uint64_t size = 0, version = 0, address = 0;
};
struct Slot {
    Copy copies[PLUGIN_OVERLAY_MAX_IMAGES];
    VkImageView view = VK_NULL_HANDLE;   // (of the image shown then: kept until the frame's work is done)
};
Slot slots[2][3];   // (the window's frames in flight, and a test run's picture)

bool upload(Copy& c, const Picture& p) {
    const uint64_t size = (uint64_t)p.w * p.h * 4;
    if (c.size < size) {
        if (c.buf) destroy_buffer(c.buf, c.alloc);
        c = Copy{};
        if (!create_buffer(size, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT, true, c.buf,
                           c.alloc, &c.map))
            return c = Copy{}, false;
        VkBufferDeviceAddressInfo ai{VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO};
        ai.buffer = c.buf;
        c.address = vkGetBufferDeviceAddress(dev.device, &ai);
        c.size = size;
    }
    if (c.version != p.version) std::memcpy(c.map, p.px.data(), size), c.version = p.version;
    return true;
}
void to_layout(VkCommandBuffer cmd, VkImage image, bool draw) {
    VkImageMemoryBarrier2 b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
    const VkPipelineStageFlags2 copy = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, out = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
    const VkAccessFlags2 blend = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT;
    b.srcStageMask = draw ? copy : out, b.dstStageMask = draw ? out : copy;
    b.srcAccessMask = draw ? VK_ACCESS_2_TRANSFER_WRITE_BIT : VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
    b.dstAccessMask = draw ? blend : VK_ACCESS_2_TRANSFER_WRITE_BIT | VK_ACCESS_2_TRANSFER_READ_BIT;
    b.oldLayout = draw ? VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL : VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    b.newLayout = draw ? VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL : VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = image;
    b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    VkDependencyInfo d{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    d.imageMemoryBarrierCount = 1, d.pImageMemoryBarriers = &b;
    vkCmdPipelineBarrier2(cmd, &d);
}
} // namespace

void plugin_overlay_record(VkCommandBuffer cmd, VkImage dst, VkFormat format, int slot, uint32_t w, uint32_t h, bool shot) {
    if (!shown.load(std::memory_order_relaxed) || slot < 0 || slot > 2) return;
    if (format != VK_FORMAT_R8G8B8A8_UNORM && format != VK_FORMAT_B8G8R8A8_UNORM) {
        static bool logged = false;
        if (!logged) logged = true, logf("vk: plugin overlay skipped for unsupported format %d", (int)format);
        return;
    }
    Slot& s = slots[shot ? 1 : 0][slot];
    std::lock_guard lk(mu);
    if (!layer_n || !screen_w || !screen_h) return;
    const VkPipeline pl = pipeline_for(format);
    if (!pl) return;
    if (s.view) vkDestroyImageView(dev.device, s.view, nullptr), s.view = VK_NULL_HANDLE;   // (its frame's fence was waited for)
    VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    vi.image = dst, vi.viewType = VK_IMAGE_VIEW_TYPE_2D, vi.format = format;
    vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    if (vkCreateImageView(dev.device, &vi, nullptr, &s.view) != VK_SUCCESS) { s.view = VK_NULL_HANDLE; return; }
    to_layout(cmd, dst, true);
    VkRenderingAttachmentInfo at{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
    at.imageView = s.view, at.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    at.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD, at.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    VkRenderingInfo ri{VK_STRUCTURE_TYPE_RENDERING_INFO};
    ri.renderArea = {{0, 0}, {w, h}}, ri.layerCount = 1;
    ri.colorAttachmentCount = 1, ri.pColorAttachments = &at;
    vkCmdBeginRendering(cmd, &ri);
    const VkViewport vp{0, 0, (float)w, (float)h, 0, 1};
    vkCmdSetViewport(cmd, 0, 1, &vp);
    vkCmdSetScissor(cmd, 0, 1, &ri.renderArea);
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pl);
    const float kx = (float)w / (float)screen_w, ky = (float)h / (float)screen_h;   // (1 for the window's own image)
    for (uint32_t i = 0; i < layer_n; i++) {
        const Picture& p = pictures[layers[i].image];
        if (!p.w || !p.h || !upload(s.copies[layers[i].image], p)) continue;
        const Push push{s.copies[layers[i].image].address, {p.w, p.h},
                        {(float)layers[i].x * kx, (float)layers[i].y * ky, (float)p.w * kx, (float)p.h * ky}, {(float)w, (float)h}};
        vkCmdPushConstants(cmd, layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof push, &push);
        vkCmdDraw(cmd, 4, 1, 0, 0);
    }
    vkCmdEndRendering(cmd);
    to_layout(cmd, dst, false);
}

// ---- the settings pages ----
bool plugin_menu_page(uint32_t page, PluginMenuPage& out) {
    static PluginMenuGetFn get = nullptr;
    static void* from = nullptr;
    void* const lib = library(true);
    if (lib != from) from = lib, get = symbol<PluginMenuGetFn>(lib, PLUGIN_MENU_GET_SYMBOL);
    if (!get) return false;
    out = PluginMenuPage{};
    out.struct_size = sizeof out;
    return get(page, &out) == 1 && out.item_size == sizeof(PluginMenuItem) && out.items && out.title;
}
bool plugin_menu_change(uint32_t id, int32_t value, const char* text) {
    const PluginMenuSetFn set = symbol<PluginMenuSetFn>(library(true), PLUGIN_MENU_SET_SYMBOL);
    return set && set(id, value, text) == 1;
}
void plugin_menu_open_link(const char* url) {
    if (!url || strncmp(url, "https://", 8)) return;
    logf("menu: opens %s", url);
#ifdef _WIN32
    ShellExecuteA(nullptr, "open", url, nullptr, nullptr, SW_SHOWNORMAL);
#else
#ifdef __APPLE__
    const char* const opener = "open";
#else
    const char* const opener = "xdg-open";
#endif
    char* const args[] = {const_cast<char*>(opener), const_cast<char*>(url), nullptr};
    pid_t pid = 0;
    if (posix_spawnp(&pid, opener, nullptr, nullptr, args, environ) == 0) std::thread([pid] { waitpid(pid, nullptr, 0); }).detach();
    else logf("menu: %s is not there: the link was not opened", opener);
#endif
}

} // namespace agvk
