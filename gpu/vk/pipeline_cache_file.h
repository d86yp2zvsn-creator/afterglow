// The pipeline cache file (afterglow_vk_pipelines.bin), independent of Vulkan: its envelope, the checks a file passes
// before the driver sees it, the save policy and its knobs. vk_pcache.cpp uses it; tests/win/pipeline_cache_test.cpp
// tests it without the game. notes/afterglow/PIPELINE_CACHE.md.
//
// The file is a 32-byte envelope and then the driver's own data, as vkGetPipelineCacheData gave it:
//   char magic[8] "AGVKPC01" | u32 format 1 | u32 envelope bytes 32 | u64 payload bytes | u64 payload hash
// A file without the magic is the format before the envelope (the bare driver data, as the precompile wrote it): it
// is taken when its Vulkan header names this device, without a hash to check.
#pragma once

#include <cstdint>
#include <cstdlib>
#include <cstring>

namespace agvk {

constexpr char kPcacheMagic[8] = {'A', 'G', 'V', 'K', 'P', 'C', '0', '1'};
constexpr uint32_t kPcacheFormat = 1;
constexpr size_t kPcacheEnvelope = 32;
constexpr size_t kVkCacheHeader = 32;   // (VkPipelineCacheHeaderVersionOne: length, version, vendor, device, UUID)

inline uint32_t pcache_u32(const uint8_t* p) {
    uint32_t v;
    std::memcpy(&v, p, 4);
    return v;
}
inline uint64_t pcache_u64(const uint8_t* p) {
    uint64_t v;
    std::memcpy(&v, p, 8);
    return v;
}

/// The payload's hash: FNV-1a's step over 64-bit little-endian words (8 bytes a step, the tail bytewise), then the length
inline uint64_t pcache_hash(const uint8_t* p, size_t n) {
    uint64_t h = 0xcbf29ce484222325ull;
    size_t i = 0;
    for (; i + 8 <= n; i += 8) h = (h ^ pcache_u64(p + i)) * 0x100000001b3ull;
    for (; i < n; i++) h = (h ^ p[i]) * 0x100000001b3ull;
    return (h ^ (uint64_t)n) * 0x100000001b3ull;
}

/// The envelope for a payload of n bytes
inline void pcache_envelope(uint8_t out[kPcacheEnvelope], const uint8_t* payload, size_t n) {
    std::memcpy(out, kPcacheMagic, 8);
    const uint32_t format = kPcacheFormat, bytes = (uint32_t)kPcacheEnvelope;
    const uint64_t size = n, hash = pcache_hash(payload, n);
    std::memcpy(out + 8, &format, 4);
    std::memcpy(out + 12, &bytes, 4);
    std::memcpy(out + 16, &size, 8);
    std::memcpy(out + 24, &hash, 8);
}

enum class PcacheVerdict {
    Envelope,      // (taken: an envelope, its hash right, the driver data for this device)
    Legacy,        // (taken: bare driver data for this device, the format before the envelope)
    Empty,         // (no file, or no bytes)
    TooBig,        // (over the size limit: not read)
    Truncated,     // (shorter than its envelope says, or than a Vulkan header)
    BadFormat,     // (an envelope of another format, or neither an envelope nor a Vulkan header)
    BadHash,       // (the payload is not what was written: a torn or damaged file)
    OtherDevice,   // (another GPU, driver or driver version: its UUID, vendor or device differ)
};
inline const char* pcache_verdict_name(PcacheVerdict v) {
    switch (v) {
    case PcacheVerdict::Envelope: return "taken";
    case PcacheVerdict::Legacy: return "taken (the format before the envelope)";
    case PcacheVerdict::Empty: return "none";
    case PcacheVerdict::TooBig: return "discarded: over the size limit (RX_VK_PIPECACHE_MAX_MB)";
    case PcacheVerdict::Truncated: return "discarded: cut short";
    case PcacheVerdict::BadFormat: return "discarded: not a pipeline cache of this build";
    case PcacheVerdict::BadHash: return "discarded: damaged (its hash is wrong)";
    case PcacheVerdict::OtherDevice: return "discarded: made by another GPU or driver";
    }
    return "?";
}
inline bool pcache_taken(PcacheVerdict v) { return v == PcacheVerdict::Envelope || v == PcacheVerdict::Legacy; }

/// The device a cache must belong to: VkPhysicalDeviceProperties' vendorID, deviceID, pipelineCacheUUID
struct PcacheDevice {
    uint32_t vendor = 0, device = 0;
    uint8_t uuid[16]{};
};

/// The driver data's own header (VK_PIPELINE_CACHE_HEADER_VERSION_ONE), checked against the device
inline PcacheVerdict pcache_check_vk(const uint8_t* p, size_t n, const PcacheDevice& d) {
    if (n < kVkCacheHeader) return PcacheVerdict::Truncated;
    const uint32_t length = pcache_u32(p), version = pcache_u32(p + 4);
    if (version != 1 || length < kVkCacheHeader) return PcacheVerdict::BadFormat;
    if (length > n) return PcacheVerdict::Truncated;
    if (pcache_u32(p + 8) != d.vendor || pcache_u32(p + 12) != d.device || std::memcmp(p + 16, d.uuid, 16))
        return PcacheVerdict::OtherDevice;
    return PcacheVerdict::Legacy;
}

/// A whole file's bytes: what the driver may be given (payload, payload_n) and why
inline PcacheVerdict pcache_check(const uint8_t* p, size_t n, const PcacheDevice& d, uint64_t max_bytes,
                                  const uint8_t** payload, size_t* payload_n) {
    *payload = nullptr, *payload_n = 0;
    if (!p || !n) return PcacheVerdict::Empty;
    if (n > max_bytes + kPcacheEnvelope) return PcacheVerdict::TooBig;
    if (n >= 8 && !std::memcmp(p, kPcacheMagic, 8)) {
        if (n < kPcacheEnvelope) return PcacheVerdict::Truncated;
        if (pcache_u32(p + 8) != kPcacheFormat || pcache_u32(p + 12) != kPcacheEnvelope) return PcacheVerdict::BadFormat;
        const uint64_t size = pcache_u64(p + 16);
        if (size != n - kPcacheEnvelope) return size > n - kPcacheEnvelope ? PcacheVerdict::Truncated : PcacheVerdict::BadFormat;
        if (size > max_bytes) return PcacheVerdict::TooBig;
        if (pcache_hash(p + kPcacheEnvelope, (size_t)size) != pcache_u64(p + 24)) return PcacheVerdict::BadHash;
        const PcacheVerdict v = pcache_check_vk(p + kPcacheEnvelope, (size_t)size, d);
        if (v != PcacheVerdict::Legacy) return v;
        *payload = p + kPcacheEnvelope, *payload_n = (size_t)size;
        return PcacheVerdict::Envelope;
    }
    if (n > max_bytes) return PcacheVerdict::TooBig;
    const PcacheVerdict v = pcache_check_vk(p, n, d);
    if (v == PcacheVerdict::Legacy) *payload = p, *payload_n = n;
    return v;
}

/// The knobs (read once at start; vk_pcache.cpp passes getenv)
struct PcacheKnobs {
    bool on = true;                 // RX_VK_PIPECACHE_SAVE=0: saved as before (raw, every 300 presents once 32 are new)
    int64_t quiet_ms = 2000;        // RX_VK_PIPECACHE_QUIET_MS: new pipelines and then none for this long: save
    int64_t batch = 256;            // RX_VK_PIPECACHE_BATCH: this many new ones: save without waiting for quiet
    int64_t max_wait_ms = 60000;    // RX_VK_PIPECACHE_MAX_WAIT_MS: a new one waits no longer than this
    int64_t min_gap_ms = 10000;     // RX_VK_PIPECACHE_MIN_GAP_MS: no two saves closer than this (big caches)
    int64_t exit_ms = 3000;         // RX_VK_PIPECACHE_EXIT_MS: the window's close waits this long for the last save
    uint64_t max_bytes = 1024ull << 20;  // RX_VK_PIPECACHE_MAX_MB: bigger is neither loaded nor saved
};
inline PcacheKnobs pcache_knobs(const char* (*get)(const char*)) {
    PcacheKnobs k;
    const auto num = [&](const char* name, int64_t& v, int64_t lo) {
        if (const char* s = get(name); s && *s) {
            char* end = nullptr;
            const long long x = std::strtoll(s, &end, 10);
            if (end != s && x >= lo) v = x;
        }
    };
    if (const char* s = get("RX_VK_PIPECACHE_SAVE"); s && !std::strcmp(s, "0")) k.on = false;
    num("RX_VK_PIPECACHE_QUIET_MS", k.quiet_ms, 0);
    num("RX_VK_PIPECACHE_BATCH", k.batch, 1);
    num("RX_VK_PIPECACHE_MAX_WAIT_MS", k.max_wait_ms, 0);
    num("RX_VK_PIPECACHE_MIN_GAP_MS", k.min_gap_ms, 0);
    num("RX_VK_PIPECACHE_EXIT_MS", k.exit_ms, 0);
    int64_t mb = (int64_t)(k.max_bytes >> 20);
    num("RX_VK_PIPECACHE_MAX_MB", mb, 1);
    k.max_bytes = (uint64_t)mb << 20;
    return k;
}

/// When to save: fed the count of pipelines built into the cache (only ever grows) and the time, in ms
struct PcachePolicy {
    int64_t saved_count = 0;          // (the count the last save covers; at start, the count then)
    int64_t seen_count = 0;           // (the count at the last look)
    int64_t last_change_ms = 0;       // (when the count last grew)
    int64_t first_unsaved_ms = -1;    // (when a pipeline the last save does not cover was first seen)
    int64_t last_save_ms = INT64_MIN / 4;

    void observe(int64_t count, int64_t now_ms) {
        if (count != seen_count) seen_count = count, last_change_ms = now_ms;
        if (seen_count > saved_count && first_unsaved_ms < 0) first_unsaved_ms = now_ms;
    }
    /// Why a save is due now (nullptr: not now)
    const char* due(int64_t now_ms, const PcacheKnobs& k) const {
        const int64_t unsaved = seen_count - saved_count;
        if (unsaved <= 0 || now_ms - last_save_ms < k.min_gap_ms) return nullptr;
        if (now_ms - last_change_ms >= k.quiet_ms) return "quiet";
        if (unsaved >= k.batch) return "batch";
        if (first_unsaved_ms >= 0 && now_ms - first_unsaved_ms >= k.max_wait_ms) return "max wait";
        return nullptr;
    }
    /// A save covering `count` (read before the driver's data was fetched) ended, or was found not needed
    void saved(int64_t count, int64_t now_ms) {
        saved_count = count, last_save_ms = now_ms, first_unsaved_ms = -1;
        if (seen_count > saved_count) first_unsaved_ms = now_ms;
    }
    bool unsaved() const { return seen_count > saved_count; }
};

}  // namespace agvk
