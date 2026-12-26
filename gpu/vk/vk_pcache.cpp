// The pipeline cache on disk (afterglow_vk_pipelines.bin beside the game; notes/afterglow/PIPELINE_CACHE.md).
// Loaded once, at the first pipeline: a file of another GPU or driver, a damaged or cut-short one, or one over the size
// limit is dropped before the driver sees it (pipeline_cache_file.h). Saved by a thread of its own, below normal
// priority, so a kill loses at most the last few seconds:
// - when new pipelines came and then none for RX_VK_PIPECACHE_QUIET_MS (2 s);
// - or once RX_VK_PIPECACHE_BATCH (256) are new;
// - or when a new one has waited RX_VK_PIPECACHE_MAX_WAIT_MS (60 s);
// - never two saves within RX_VK_PIPECACHE_MIN_GAP_MS (10 s);
// - once more when the window closes (renderer_idle, bounded by RX_VK_PIPECACHE_EXIT_MS, 3 s).
// Each save goes to <file>.tmp<pid>, is flushed to the disk, then renamed over the old file with write-through. A kill or
// a power cut at any moment leaves the old file or the new one, never a torn one. A cache whose size did not change is not
// written again. One log line per save.
// RX_VK_PIPECACHE_SAVE=0: saved as before this file (bare driver data, every 300 presents once 32 pipelines are new, on
// a detached thread, never at the close).
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "vk_paths.h"
#include "vk_draw.h"
#include "pipeline_cache_file.h"

namespace agvk {

VkPipelineCache pcache = VK_NULL_HANDLE;
std::string pcache_path;
std::atomic<bool> pcache_write_failed{false};
std::atomic<int64_t> pcache_built_since_save{0};   // (pipelines built into pcache; only the old save, RX_VK_PIPECACHE_SAVE=0, resets it)

namespace {

const PcacheKnobs& knobs() {
    static const PcacheKnobs k = pcache_knobs([](const char* n) -> const char* { return getenv(n); });
    return k;
}
int64_t now_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

std::mutex save_mu;        // (one save at a time: the thread's or a forced one)
PcachePolicy policy;       // (under save_mu)
size_t last_size = 0;      // (the driver data's size when last saved or loaded: the same size is not written again)
HANDLE wake = nullptr, exit_done = nullptr;
std::atomic<bool> exit_asked{false};
std::atomic<bool> saver_up{false};

std::string tmp_path() { return pcache_path + ".tmp" + std::to_string(GetCurrentProcessId()); }

bool write_all(HANDLE h, const uint8_t* p, size_t n) {
    while (n) {
        const DWORD part = (DWORD)std::min<size_t>(n, 64u << 20);
        DWORD done = 0;
        if (!WriteFile(h, p, part, &done, nullptr) || done != part) return false;
        p += part, n -= part;
    }
    return true;
}

/// The envelope and the payload to <path>.tmp<pid>, flushed, then renamed over path (write-through); 0 or the error
DWORD pcache_write_file(const std::string& path, const std::string& tmp, const uint8_t* p, size_t n) {
    const HANDLE h = CreateFileA(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return GetLastError();
    uint8_t env[kPcacheEnvelope];
    pcache_envelope(env, p, n);
    DWORD err = 0;
    if (!write_all(h, env, sizeof env) || !write_all(h, p, n) || !FlushFileBuffers(h)) err = GetLastError();
    CloseHandle(h);
    if (!err && !MoveFileExA(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) err = GetLastError();
    if (err) DeleteFileA(tmp.c_str());
    return err ? err : 0;
}

PcacheDevice this_device() {
    PcacheDevice d;
    d.vendor = dev.props.vendorID, d.device = dev.props.deviceID;
    std::memcpy(d.uuid, dev.props.pipelineCacheUUID, 16);
    return d;
}

/// The driver's data now (VK_INCOMPLETE: the cache grew between the two calls, asked again)
bool fetch(std::vector<uint8_t>& data) {
    for (int tries = 0; tries < 4; tries++) {
        size_t n = 0;
        if (vkGetPipelineCacheData(dev.device, pcache, &n, nullptr) != VK_SUCCESS) return false;
        data.resize(n + n / 16 + 4096);
        size_t got = data.size();
        const VkResult r = vkGetPipelineCacheData(dev.device, pcache, &got, data.data());
        if (r == VK_SUCCESS) {
            data.resize(got);
            return true;
        }
        if (r != VK_INCOMPLETE) return false;
    }
    return false;
}

/// One save (save_mu held): the policy is told what it covered, written or not
void save_locked(const char* why) {
    const int64_t count = pcache_built_since_save.load(std::memory_order_relaxed);
    const int64_t fresh = count - policy.saved_count;
    const int64_t t0 = now_ms();
    size_t n = 0;
    if (vkGetPipelineCacheData(dev.device, pcache, &n, nullptr) != VK_SUCCESS || n == last_size) {
        policy.saved(count, now_ms());   // (nothing the driver keeps changed size: the file on disk is this cache)
        return;
    }
    static std::atomic<int> told{0};
    if (n > knobs().max_bytes) {
        if (told++ < 3)
            logf("vk: pipeline cache not saved: %zu MB is over RX_VK_PIPECACHE_MAX_MB (%llu); the file on disk stays", n >> 20,
                 (unsigned long long)(knobs().max_bytes >> 20));
        policy.saved(count, now_ms());
        return;
    }
    std::vector<uint8_t> data;
    if (!fetch(data) || pcache_check_vk(data.data(), data.size(), this_device()) != PcacheVerdict::Legacy) {
        if (told++ < 3) logf("vk: pipeline cache not saved: the driver's data could not be read or has no header of this device");
        policy.saved(count, now_ms());
        return;
    }
    const DWORD err = pcache_write_file(pcache_path, tmp_path(), data.data(), data.size());
    pcache_write_failed = err != 0;
    if (err) {
        if (told++ < 3) logf("vk: pipeline cache not saved (%s): error %lu writing it; the file on disk stays", why, err);
    } else {
        last_size = data.size();
        logf("vk: pipeline cache saved (%s: %lld new pipeline(s), %zu KB, %lld ms)", why, (long long)fresh, data.size() >> 10,
             (long long)(now_ms() - t0));
    }
    policy.saved(count, now_ms());   // (failed too: tried again after the gap, when more come)
}

DWORD WINAPI saver_main(void*) {
    SetThreadDescription(GetCurrentThread(), L"agvk pipeline cache save");   // ("agvk": HOS_PROFILE counts it as render)
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    for (;;) {
        WaitForSingleObject(wake, 250);
        const bool exiting = exit_asked.load();
        {
            std::lock_guard<std::mutex> lk(save_mu);
            const int64_t t = now_ms();
            policy.observe(pcache_built_since_save.load(std::memory_order_relaxed), t);
            const char* why = exiting ? (policy.unsaved() ? "exit" : nullptr) : policy.due(t, knobs());
            if (why) save_locked(why);
        }
        if (exiting) {
            SetEvent(exit_done);
            return 0;
        }
    }
}

void saver_start() {
    wake = CreateEventA(nullptr, FALSE, FALSE, nullptr);
    exit_done = CreateEventA(nullptr, TRUE, FALSE, nullptr);
    if (!wake || !exit_done) return;
    if (const HANDLE t = CreateThread(nullptr, 0, saver_main, nullptr, 0, nullptr)) {
        CloseHandle(t);
        saver_up = true;
    }
}

/// The temporary files of saves a kill cut short (another start's still open one cannot be deleted, and stays)
void remove_stale_tmp() {
    WIN32_FIND_DATAA fd;
    const HANDLE f = FindFirstFileA((pcache_path + ".tmp*").c_str(), &fd);
    if (f == INVALID_HANDLE_VALUE) return;
    const std::string dir = pcache_path.substr(0, pcache_path.find_last_of("\\/") + 1);
    do DeleteFileA((dir + fd.cFileName).c_str());
    while (FindNextFileA(f, &fd));
    FindClose(f);
}

/// The file's bytes, unless it is over the limit (then TooBig, unread)
PcacheVerdict read_file(std::vector<uint8_t>& data) {
    const HANDLE h = CreateFileA(pcache_path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                                 FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return PcacheVerdict::Empty;
    LARGE_INTEGER size{};
    PcacheVerdict v = PcacheVerdict::Empty;
    if (GetFileSizeEx(h, &size) && size.QuadPart > 0) {
        if ((uint64_t)size.QuadPart > knobs().max_bytes + kPcacheEnvelope) v = PcacheVerdict::TooBig;
        else {
            data.resize((size_t)size.QuadPart);
            size_t at = 0;
            while (at < data.size()) {
                const DWORD part = (DWORD)std::min<size_t>(data.size() - at, 64u << 20);
                DWORD got = 0;
                if (!ReadFile(h, data.data() + at, part, &got, nullptr) || !got) break;
                at += got;
            }
            data.resize(at);
            v = PcacheVerdict::Legacy;   // (read: pcache_check says what it is)
        }
    }
    CloseHandle(h);
    return v;
}

// ---- RX_VK_PIPECACHE_SAVE=0: the save as it was ----
void legacy_save(bool force) {
    if (!pcache || (!force && pcache_built_since_save < 32)) return;
    pcache_built_since_save = 0;
    // (on a thread of its own unless forced, at exit: ~100 MB fetched and written took the replay thread 100+ ms at
    // each scene change; the cache is internally synchronized, pipelines go on being built meanwhile)
    static std::atomic<bool> busy{false};
    if (busy.exchange(true)) {
        if (!force) return;
        while (busy.load()) Sleep(1);   // (the one under way, then this one)
        busy = true;
    }
    auto save = [] {
        size_t n = 0;
        if (vkGetPipelineCacheData(dev.device, pcache, &n, nullptr) == VK_SUCCESS && n) {
            std::vector<uint8_t> data(n);
            if (vkGetPipelineCacheData(dev.device, pcache, &n, data.data()) == VK_SUCCESS) {
                const std::string tmp = pcache_path + ".tmp";
                if (FILE* f = fopen(tmp.c_str(), "wb")) {
                    const bool ok = fwrite(data.data(), 1, n, f) == n;
                    fclose(f);
                    if (ok) MoveFileExA(tmp.c_str(), pcache_path.c_str(), MOVEFILE_REPLACE_EXISTING);
                }
            }
        }
        busy = false;
    };
    if (force) save();
    else std::thread([save] { SetThreadDescription(GetCurrentThread(), L"agvk pipeline cache save"); save(); }).detach();
}

}  // namespace

void pcache_init() {
    if (pcache) return;
    char exe[MAX_PATH];
    const DWORD n = game_module_path(exe, MAX_PATH);
    std::string dir(exe, n);
    dir = dir.substr(0, dir.find_last_of("\\/") + 1);
    pcache_path = dir + "afterglow_vk_pipelines.bin";
    if (knobs().on) remove_stale_tmp();
    std::vector<uint8_t> data;
    PcacheVerdict v = read_file(data);
    const uint8_t* payload = nullptr;
    size_t payload_n = 0;
    if (v == PcacheVerdict::Legacy)   // (read whole: what it is)
        v = pcache_check(data.data(), data.size(), this_device(), knobs().max_bytes, &payload, &payload_n);
    VkPipelineCacheCreateInfo ci{VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
    ci.initialDataSize = payload_n;
    ci.pInitialData = payload_n ? payload : nullptr;
    const char* refused = "";
    if (vkCreatePipelineCache(dev.device, &ci, nullptr, &pcache) != VK_SUCCESS) {
        ci.initialDataSize = 0, ci.pInitialData = nullptr;
        vkCreatePipelineCache(dev.device, &ci, nullptr, &pcache);
        if (payload_n) refused = "; the driver refused it, started empty", payload_n = 0;
    }
    data.clear();
    data.shrink_to_fit();
    logf("vk: pipeline cache %s (%zu KB, %s%s%s)", pcache_path.c_str(), payload_n >> 10, pcache_verdict_name(v), refused,
         knobs().on ? "" : "; saved as before: RX_VK_PIPECACHE_SAVE=0");
    if (!pcache || !knobs().on) return;
    {
        std::lock_guard<std::mutex> lk(save_mu);
        size_t now_n = 0;
        if (vkGetPipelineCacheData(dev.device, pcache, &now_n, nullptr) == VK_SUCCESS && payload_n) last_size = now_n;
        const int64_t count = pcache_built_since_save.load();
        policy.seen_count = policy.saved_count = count;
        policy.last_change_ms = now_ms();
    }
    saver_start();
}

void pipeline_cache_save(bool force) {
    if (!knobs().on) return legacy_save(force);
    if (!pcache) return;
    if (!force) {   // (the replay's every 300 presents: the thread looks now; never waits here)
        if (wake) SetEvent(wake);
        return;
    }
    std::lock_guard<std::mutex> lk(save_mu);
    policy.observe(pcache_built_since_save.load(), now_ms());
    save_locked("forced");
}

void pipeline_cache_exit_save() {
    if (!knobs().on || !pcache || !saver_up) return;
    const int64_t t0 = now_ms();
    exit_asked = true;
    SetEvent(wake);
    if (WaitForSingleObject(exit_done, (DWORD)knobs().exit_ms) != WAIT_OBJECT_0)
        logf("vk: pipeline cache: the save at the close did not end within %lld ms (RX_VK_PIPECACHE_EXIT_MS); the file on disk "
             "stays as last saved", (long long)(now_ms() - t0));
}

}  // namespace agvk
