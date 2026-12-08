// The pipeline cache's persistence without the game: gpu/vk/vk_pcache.cpp as it is, on a real Vulkan device without a
// window (nothing on screen), and pipeline_cache_file.h's checks and policy alone. tests/win/pipeline_cache_check.py
// builds and runs it. One process = one start of the game, the cache file beside this exe as beside the game.
// usage: pipeline_cache_test <step>...
//   unit                     pipeline_cache_file.h alone (no device)
//   gpu                      a Vulkan device, no window (prints its name)
//   init                     pcache_init (loads the file, starts the saver thread)
//   build A B                compute pipelines A..B-1 (each its own shader) into the cache; prints how many hit it
//   wait-save S              until the next "pipeline cache saved" log line, S seconds at most
//   nudge | force | exit     pipeline_cache_save(false) | pipeline_cache_save(true) | pipeline_cache_exit_save()
//   sleep MS | die           wait | the process is killed here (TerminateProcess, as a kill from outside)
//   stress MB                no device: writes a MB-sized cache file again and again (two contents in turn) through
//                            vk_pcache.cpp's writer, printing each one begun and done, until killed
//   verify-stress MB         no device: the file is absent, or whole and one of the two contents
//   clean                    no device: vk_pcache.cpp's removal of the temporary files of saves a kill cut short
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#undef min
#undef max
#include <atomic>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "vk_pcache.cpp"

namespace vkx {
#define DEF(f) PFN_##f f;
DEF(vkGetInstanceProcAddr) DEF(vkCreateInstance) DEF(vkEnumeratePhysicalDevices) DEF(vkGetPhysicalDeviceProperties)
DEF(vkGetPhysicalDeviceQueueFamilyProperties) DEF(vkCreateDevice) DEF(vkGetDeviceProcAddr) DEF(vkEnumerateDeviceExtensionProperties)
DEF(vkCreateShaderModule) DEF(vkDestroyShaderModule) DEF(vkCreatePipelineLayout) DEF(vkCreateComputePipelines)
DEF(vkDestroyPipeline) DEF(vkCreatePipelineCache) DEF(vkGetPipelineCacheData)
#undef DEF
}  // namespace vkx

namespace agvk {
Device dev;
const AgVkHost* host = nullptr;
std::vector<std::string> gpu_device_names;
std::atomic<int> saves_logged{0};
void logf(const char* fmt, ...) {
    char b[1024];
    va_list a;
    va_start(a, fmt);
    vsnprintf(b, sizeof b, fmt, a);
    va_end(a);
    if (strstr(b, "vk: pipeline cache saved")) saves_logged++;
    printf("log: %s\n", b);
    fflush(stdout);
}
}  // namespace agvk

using namespace agvk;

static int failures = 0;
static void expect(const char* what, bool ok) {
    printf("  %-4s %s\n", ok ? "ok" : "FAIL", what);
    if (!ok) failures++;
}

// ---- unit: pipeline_cache_file.h ----
static std::vector<uint8_t> vk_payload(const PcacheDevice& d, size_t n, uint8_t seed) {
    std::vector<uint8_t> p(n);
    for (size_t i = 0; i < n; i++) p[i] = (uint8_t)(seed + i * 31);
    const uint32_t length = 32, version = 1;
    memcpy(p.data(), &length, 4);
    memcpy(p.data() + 4, &version, 4);
    memcpy(p.data() + 8, &d.vendor, 4);
    memcpy(p.data() + 12, &d.device, 4);
    memcpy(p.data() + 16, d.uuid, 16);
    return p;
}
static std::vector<uint8_t> wrapped(const std::vector<uint8_t>& p) {
    std::vector<uint8_t> f(kPcacheEnvelope + p.size());
    pcache_envelope(f.data(), p.data(), p.size());
    memcpy(f.data() + kPcacheEnvelope, p.data(), p.size());
    return f;
}
static PcacheVerdict verdict(const std::vector<uint8_t>& f, const PcacheDevice& d, uint64_t max = 1ull << 30) {
    const uint8_t* p;
    size_t n;
    return pcache_check(f.data(), f.size(), d, max, &p, &n);
}
static PcacheDevice fake_device() {
    PcacheDevice d;
    d.vendor = 0x1234, d.device = 0x5678;
    for (int i = 0; i < 16; i++) d.uuid[i] = (uint8_t)(i * 7 + 1);
    return d;
}
static const char* knob_env[16][2];
static const char* knob_get(const char* n) {
    for (auto& kv : knob_env)
        if (kv[0] && !strcmp(kv[0], n)) return kv[1];
    return nullptr;
}

static void unit() {
    const PcacheDevice d = fake_device();
    const std::vector<uint8_t> p = vk_payload(d, 5000, 3);
    std::vector<uint8_t> f = wrapped(p);
    {
        const uint8_t* got;
        size_t n;
        expect("an envelope of this device is taken whole",
               pcache_check(f.data(), f.size(), d, 1 << 20, &got, &n) == PcacheVerdict::Envelope && n == p.size() &&
                   !memcmp(got, p.data(), n));
    }
    expect("bare driver data of this device is taken (the format before the envelope)", verdict(p, d) == PcacheVerdict::Legacy);
    expect("no bytes: none", verdict({}, d) == PcacheVerdict::Empty);
    std::vector<uint8_t> g = f;
    g[kPcacheEnvelope + 2000] ^= 0x40;
    expect("one flipped payload bit: damaged", verdict(g, d) == PcacheVerdict::BadHash);
    g = f;
    g.resize(g.size() - 1);
    expect("one byte short: cut short", verdict(g, d) == PcacheVerdict::Truncated);
    g = f;
    g.resize(20);
    expect("cut inside the envelope: cut short", verdict(g, d) == PcacheVerdict::Truncated);
    g = f;
    g.push_back(0);
    expect("one byte too many: not a cache of this build", verdict(g, d) == PcacheVerdict::BadFormat);
    g = f;
    g[8] = 2;
    expect("another envelope format: not a cache of this build", verdict(g, d) == PcacheVerdict::BadFormat);
    PcacheDevice other = d;
    other.uuid[15] ^= 1;
    expect("another driver (its UUID): dropped", verdict(f, other) == PcacheVerdict::OtherDevice);
    other = d, other.vendor++;
    expect("another vendor: dropped", verdict(f, other) == PcacheVerdict::OtherDevice);
    other = d, other.device++;
    expect("another device: dropped", verdict(f, other) == PcacheVerdict::OtherDevice);
    expect("bare data of another driver: dropped", verdict(p, other) == PcacheVerdict::OtherDevice);
    std::vector<uint8_t> q = vk_payload(d, 5000, 3);
    q[4] = 2;
    expect("a Vulkan header version other than 1: not a cache", verdict(wrapped(q), d) == PcacheVerdict::BadFormat);
    q = vk_payload(d, 5000, 3);
    q[0] = 16;
    expect("a Vulkan header length under 32: not a cache", verdict(q, d) == PcacheVerdict::BadFormat);
    expect("text: not a cache", verdict(std::vector<uint8_t>(64, 'x'), d) == PcacheVerdict::BadFormat);
    expect("over the limit: not read", verdict(f, d, 4000) == PcacheVerdict::TooBig && verdict(p, d, 4000) == PcacheVerdict::TooBig);
    expect("the hash sees the length", pcache_hash(p.data(), 100) != pcache_hash(p.data(), 101));

    expect("knobs: defaults", [] {
        const PcacheKnobs k = pcache_knobs(knob_get);
        return k.on && k.quiet_ms == 2000 && k.batch == 256 && k.max_wait_ms == 60000 && k.min_gap_ms == 10000 &&
               k.exit_ms == 3000 && k.max_bytes == (1024ull << 20);
    }());
    knob_env[0][0] = "RX_VK_PIPECACHE_SAVE", knob_env[0][1] = "0";
    knob_env[1][0] = "RX_VK_PIPECACHE_QUIET_MS", knob_env[1][1] = "500";
    knob_env[2][0] = "RX_VK_PIPECACHE_MAX_MB", knob_env[2][1] = "64";
    knob_env[3][0] = "RX_VK_PIPECACHE_BATCH", knob_env[3][1] = "0";   // (below 1: ignored)
    knob_env[4][0] = "RX_VK_PIPECACHE_EXIT_MS", knob_env[4][1] = "x";  // (not a number: ignored)
    expect("knobs: set, and bad values ignored", [] {
        const PcacheKnobs k = pcache_knobs(knob_get);
        return !k.on && k.quiet_ms == 500 && k.max_bytes == (64ull << 20) && k.batch == 256 && k.exit_ms == 3000;
    }());
    knob_env[0][1] = "1";
    expect("knobs: RX_VK_PIPECACHE_SAVE=1 is on", pcache_knobs(knob_get).on);

    PcacheKnobs k;   // (quiet 2 s, batch 256, max wait 60 s, gap 10 s)
    PcachePolicy pol;
    pol.observe(0, 0);
    expect("policy: nothing new, nothing due", !pol.due(100000, k));
    pol.observe(8, 1000);   // (the boot's pipelines)
    expect("policy: new ones, not yet quiet", !pol.due(2500, k));
    expect("policy: then 2 s quiet: due (quiet)", pol.due(3000, k) && !strcmp(pol.due(3000, k), "quiet"));
    pol.saved(8, 3000);
    expect("policy: saved, nothing due", !pol.due(60000, k));
    pol.observe(9, 4000);
    expect("policy: one new within the gap: not due", !pol.due(12000, k));
    expect("policy: after the gap and quiet: due", pol.due(13000, k) != nullptr);
    pol.saved(9, 13000);
    int64_t t = 13000, c = 9;
    const char* why = nullptr;
    for (; t < 200000 && !why; t += 500) {   // (a steady stream, one new every 0.5 s: never 2 s quiet)
        pol.observe(++c, t);
        why = pol.due(t, k);
    }
    expect("policy: a steady trickle is saved at the max wait", why && !strcmp(why, "max wait") && t - 13000 <= 60000 + 1000);
    pol.saved(c, t);
    for (int i = 0; i < 300 && !(why = pol.due(t, k)); i++) pol.observe(c += 10, t += 100);
    expect("policy: a burst is saved at the batch (after the gap)", why && !strcmp(why, "batch"));
    PcachePolicy p2;
    p2.observe(5, 0);
    p2.saved(3, 100);   // (two came while the save fetched: still unsaved)
    expect("policy: pipelines that came during a save stay unsaved", p2.unsaved() && p2.first_unsaved_ms == 100);
}

// ---- a Vulkan device without a window ----
static bool feedback = false;
static VkPipelineLayout layout = VK_NULL_HANDLE;

static bool gpu() {
    HMODULE vk = LoadLibraryA("vulkan-1.dll");
    if (!vk) return printf("gpu: no vulkan-1.dll\n"), false;
    vkGetInstanceProcAddr = (PFN_vkGetInstanceProcAddr)(void*)GetProcAddress(vk, "vkGetInstanceProcAddr");
    vkCreateInstance = (PFN_vkCreateInstance)vkGetInstanceProcAddr(nullptr, "vkCreateInstance");
    VkApplicationInfo ai{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    ai.pApplicationName = "pipeline_cache_test";
    ai.apiVersion = VK_API_VERSION_1_3;
    VkInstanceCreateInfo ii{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ii.pApplicationInfo = &ai;
    if (vkCreateInstance(&ii, nullptr, &dev.instance) != VK_SUCCESS) return printf("gpu: no instance\n"), false;
#define I(f) f = (PFN_##f)vkGetInstanceProcAddr(dev.instance, #f);
    I(vkEnumeratePhysicalDevices) I(vkGetPhysicalDeviceProperties) I(vkGetPhysicalDeviceQueueFamilyProperties) I(vkCreateDevice)
    I(vkGetDeviceProcAddr) I(vkEnumerateDeviceExtensionProperties)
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
    uint32_t qn = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(dev.physical, &qn, nullptr);
    std::vector<VkQueueFamilyProperties> qs(qn);
    vkGetPhysicalDeviceQueueFamilyProperties(dev.physical, &qn, qs.data());
    uint32_t family = 0;
    while (family < qn && !(qs[family].queueFlags & VK_QUEUE_COMPUTE_BIT)) family++;
    const float prio = 1.0f;
    VkDeviceQueueCreateInfo qi{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    qi.queueFamilyIndex = family, qi.queueCount = 1, qi.pQueuePriorities = &prio;
    VkDeviceCreateInfo di{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    di.queueCreateInfoCount = 1, di.pQueueCreateInfos = &qi;
    const char* fb_ext = "VK_EXT_pipeline_creation_feedback";
    feedback = VK_API_VERSION_MINOR(dev.props.apiVersion) >= 3 || VK_API_VERSION_MAJOR(dev.props.apiVersion) > 1;
    if (!feedback) {
        uint32_t en = 0;
        vkEnumerateDeviceExtensionProperties(dev.physical, nullptr, &en, nullptr);
        std::vector<VkExtensionProperties> es(en);
        vkEnumerateDeviceExtensionProperties(dev.physical, nullptr, &en, es.data());
        for (auto& e : es)
            if (!strcmp(e.extensionName, fb_ext)) feedback = true;
        if (feedback) di.enabledExtensionCount = 1, di.ppEnabledExtensionNames = &fb_ext;
    }
    if (vkCreateDevice(dev.physical, &di, nullptr, &dev.device) != VK_SUCCESS) return printf("gpu: no device\n"), false;
#define D(f) f = (PFN_##f)vkGetDeviceProcAddr(dev.device, #f);
    D(vkCreateShaderModule) D(vkDestroyShaderModule) D(vkCreatePipelineLayout) D(vkCreateComputePipelines) D(vkDestroyPipeline)
    D(vkCreatePipelineCache) D(vkGetPipelineCacheData)
#undef D
    VkPipelineLayoutCreateInfo li{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    vkCreatePipelineLayout(dev.device, &li, nullptr, &layout);
    printf("gpu: %s (vendor %04x, Vulkan %u.%u, creation feedback %s)\n", dev.props.deviceName, dev.props.vendorID,
           VK_API_VERSION_MAJOR(dev.props.apiVersion), VK_API_VERSION_MINOR(dev.props.apiVersion), feedback ? "yes" : "no");
    return true;
}

// (an empty compute shader whose local size is x: each x its own shader, so its own pipeline in the cache)
static std::vector<uint32_t> shader(uint32_t x) {
    return {0x07230203, 0x00010000, 0, 5, 0,
            0x00020011, 1,                         // OpCapability Shader
            0x0003000E, 0, 1,                      // OpMemoryModel Logical GLSL450
            0x0005000F, 5, 1, 0x6E69616D, 0,       // OpEntryPoint GLCompute %1 "main"
            0x00060010, 1, 17, x, 1, 1,            // OpExecutionMode %1 LocalSize x 1 1
            0x00020013, 2,                         // %2 = OpTypeVoid
            0x00030021, 3, 2,                      // %3 = OpTypeFunction %2
            0x00050036, 2, 1, 0, 3,                // %1 = OpFunction %2 None %3
            0x000200F8, 4,                         // %4 = OpLabel
            0x000100FD, 0x00010038};               // OpReturn, OpFunctionEnd
}

static void build(int a, int b) {
    int hits = 0, made = 0, reported = 0;
    const auto t0 = std::chrono::steady_clock::now();
    for (int i = a; i < b; i++) {
        const std::vector<uint32_t> code = shader(1 + (uint32_t)i);
        VkShaderModuleCreateInfo si{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        si.codeSize = code.size() * 4, si.pCode = code.data();
        VkShaderModule m = VK_NULL_HANDLE;
        if (vkCreateShaderModule(dev.device, &si, nullptr, &m) != VK_SUCCESS) continue;
        VkPipelineCreationFeedback fb{};
        VkPipelineCreationFeedbackCreateInfo fci{VK_STRUCTURE_TYPE_PIPELINE_CREATION_FEEDBACK_CREATE_INFO};
        fci.pPipelineCreationFeedback = &fb;
        VkComputePipelineCreateInfo ci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        if (feedback) ci.pNext = &fci;
        ci.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_COMPUTE_BIT, m, "main", nullptr};
        ci.layout = layout;
        VkPipeline pl = VK_NULL_HANDLE;
        if (vkCreateComputePipelines(dev.device, pcache, 1, &ci, nullptr, &pl) == VK_SUCCESS) {
            made++;
            pcache_built_since_save++;   // (as vk_draw.cpp counts each pipeline built into the cache)
            if (fb.flags & VK_PIPELINE_CREATION_FEEDBACK_VALID_BIT) {
                reported++;
                hits += (fb.flags & VK_PIPELINE_CREATION_FEEDBACK_APPLICATION_PIPELINE_CACHE_HIT_BIT) != 0;
            }
            vkDestroyPipeline(dev.device, pl, nullptr);
        }
        vkDestroyShaderModule(dev.device, m, nullptr);
    }
    printf("build: %d of %d made, %d of %d reported a cache hit (%.0f ms)\n", made, b - a, hits, reported,
           std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
}

// ---- stress: the writer killed at random moments ----
static std::vector<uint8_t> stress_payload(int mb, int which) {
    return vk_payload(fake_device(), (size_t)mb << 20, (uint8_t)(which ? 0x5a : 0xa5));
}

int main(int argc, char** argv) {
    setvbuf(stdout, nullptr, _IONBF, 0);
    char exe[MAX_PATH];
    const DWORD n = GetModuleFileNameA(nullptr, exe, MAX_PATH);
    std::string dir(exe, n);
    dir = dir.substr(0, dir.find_last_of("\\/") + 1);
    for (int i = 1; i < argc; i++) {
        const std::string s = argv[i];
        const auto arg = [&] { return i + 1 < argc ? atoi(argv[++i]) : 0; };
        if (s == "unit") unit();
        else if (s == "gpu") {
            if (!gpu()) return 2;
        } else if (s == "init") pcache_init();
        else if (s == "build") {
            const int a = arg(), b = arg();
            build(a, b);
        } else if (s == "wait-save") {
            const int sec = arg(), before = saves_logged.load();
            const auto t0 = std::chrono::steady_clock::now();
            while (saves_logged.load() == before && std::chrono::steady_clock::now() - t0 < std::chrono::seconds(sec)) Sleep(20);
            printf("wait-save: %s after %.0f ms\n", saves_logged.load() > before ? "saved" : "none",
                   std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
        } else if (s == "nudge" || s == "force" || s == "exit") {
            const auto t0 = std::chrono::steady_clock::now();
            if (s == "nudge") pipeline_cache_save(false);
            else if (s == "force") pipeline_cache_save(true);
            else pipeline_cache_exit_save();
            printf("%s: returned after %.3f ms\n", s.c_str(),
                   std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
        } else if (s == "sleep") Sleep((DWORD)arg());
        else if (s == "die") {
            printf("die: killed here\n");
            TerminateProcess(GetCurrentProcess(), 9);
        } else if (s == "stress") {
            const int mb = arg();
            pcache_path = dir + "afterglow_vk_pipelines.bin";
            const std::vector<uint8_t> p[2] = {stress_payload(mb, 0), stress_payload(mb, 1)};
            printf("stress: writing\n");
            for (int k = 0;; k++) {
                printf("stress: begin %d\n", k);
                const DWORD err = pcache_write_file(pcache_path, tmp_path(), p[k & 1].data(), p[k & 1].size());
                printf("stress: wrote %d (%s)\n", k, err ? "error" : "ok");
            }
        } else if (s == "verify-stress") {
            const int mb = arg();
            pcache_path = dir + "afterglow_vk_pipelines.bin";
            std::vector<uint8_t> f;
            const PcacheVerdict r = read_file(f);
            if (r == PcacheVerdict::Empty) printf("verify-stress: no file\n");
            else {
                const uint8_t* got;
                size_t gn;
                const PcacheVerdict v = pcache_check(f.data(), f.size(), fake_device(), 1ull << 40, &got, &gn);
                int which = -1;
                for (int w = 0; w < 2 && v == PcacheVerdict::Envelope; w++) {
                    const std::vector<uint8_t> want = stress_payload(mb, w);
                    if (gn == want.size() && !memcmp(got, want.data(), gn)) which = w;
                }
                printf("verify-stress: %s, content %s\n", pcache_verdict_name(v), which < 0 ? "UNKNOWN" : which ? "B" : "A");
                if (which < 0) failures++;
            }
        } else if (s == "clean") {
            pcache_path = dir + "afterglow_vk_pipelines.bin";
            remove_stale_tmp();
        } else {
            printf("unknown step %s\n", s.c_str());
            return 2;
        }
    }
    if (failures) printf("failures: %d\n", failures);
    return failures ? 1 : 0;
}
