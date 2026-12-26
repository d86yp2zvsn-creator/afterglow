// The driver's compiled shader libraries (VK_EXT_graphics_pipeline_library), kept on disk: afterglow_libraries.bin, each binary the driver
// gave out (VK_KHR_pipeline_binary) once, whichever libraries it is in (NVIDIA has one of 2 MB in most), and each library the list of its
// own; found by key and read when a draw links it. The driver's own cache cannot be counted on for them (NVIDIA's stops at 1 GB). That
// one of 2 MB is the dictionary the others are packed with, which NVIDIA does not take back from us: vk_draw.cpp, driver_cache_here.
// No Vulkan here: tests/test_prepare_shaders.py builds it alone.
//   the file: "HKLIBS01", the driver's id (32 bytes), then the data of each entry
//   beside it, .idx: "HKLIBS01", the id, then an Entry for each. What a crash cut short is cut off
#pragma once
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace agvk {

class LibraryStore {
public:
    struct Id { uint8_t b[32]{}; };
    ~LibraryStore() { close(); }
    /// The libraries kept for this driver, to read; write: to add to as well, begun again when it was another driver's
    bool open(const std::string& path, const Id& id, bool write) {
        std::lock_guard lk(mu);
        shut();
        if (load(path, id, write)) return true;
        shut();
        if (!write) return false;
        data = std::fopen(path.c_str(), "w+b"), list = std::fopen((path + ".idx").c_str(), "w+b");
        end = kHead, writing = true;
        const bool ok = data && list && head(data, id) && head(list, id);
        return ok || (shut(), false);
    }
    void close() {
        std::lock_guard lk(mu);
        shut();
    }
    bool has(uint64_t key) {
        std::lock_guard lk(mu);
        return at.count(key) != 0;
    }
    size_t count() {
        std::lock_guard lk(mu);
        return at.size();
    }
    /// Whether it takes more: false once a write failed (a full disk)
    bool writable() {
        std::lock_guard lk(mu);
        return writing;
    }
    uint64_t bytes() {
        std::lock_guard lk(mu);
        return data ? end : 0;
    }
    bool get(uint64_t key, std::vector<uint8_t>& out) {
        std::lock_guard lk(mu);
        const auto it = at.find(key);
        if (it == at.end()) return false;
        if (read(it->second, out)) return true;
        at.erase(it);   // (not what was written: as if it was never kept)
        return false;
    }
    bool put(uint64_t key, const std::vector<uint8_t>& d) {
        if (d.empty() || d.size() > kMost) return false;
        const uint64_t h = hash(d);
        std::lock_guard lk(mu);
        if (!writing || at.count(key)) return false;
        const Entry e{key, end, h, (uint32_t)d.size(), 0};
        // (the data first: the index names only what is there)
        if (seek(data, end) || std::fwrite(d.data(), 1, d.size(), data) != d.size() || std::fflush(data) ||
            std::fwrite(&e, sizeof e, 1, list) != 1 || std::fflush(list))
            return writing = false, false;   // (the disk is full)
        end += d.size();
        at.emplace(key, e);
        return true;
    }

private:
    struct Entry { uint64_t key, at, hash; uint32_t size, pad; };
    static constexpr uint64_t kHead = 40;
    static constexpr size_t kMost = 64u << 20;
    bool read(const Entry& e, std::vector<uint8_t>& out) {
        out.resize(e.size);
        return !seek(data, e.at) && std::fread(out.data(), 1, out.size(), data) == out.size() && hash(out) == e.hash;
    }
    static uint64_t hash(const std::vector<uint8_t>& d) {
        uint64_t h = 0xcbf29ce484222325ull ^ d.size(), w;
        size_t i = 0;
        for (; i + 8 <= d.size(); i += 8) std::memcpy(&w, d.data() + i, 8), h = (h ^ w) * 0x9e3779b97f4a7c15ull, h ^= h >> 32;
        for (; i < d.size(); i++) h = (h ^ d[i]) * 0x100000001b3ull;
        return h;
    }
    static int seek(FILE* f, uint64_t to) {
#ifdef _WIN32
        return _fseeki64(f, (int64_t)to, SEEK_SET);
#else
        return fseeko(f, (off_t)to, SEEK_SET);
#endif
    }
    static uint64_t size_of(FILE* f) {
#ifdef _WIN32
        if (_fseeki64(f, 0, SEEK_END)) return 0;
        const int64_t p = _ftelli64(f);
        return p > 0 ? (uint64_t)p : 0;
#else
        if (fseeko(f, 0, SEEK_END)) return 0;
        const off_t p = ftello(f);
        return p > 0 ? (uint64_t)p : 0;
#endif
    }
    static bool head(FILE* f, const Id& id) {
        return std::fwrite("HKLIBS01", 1, 8, f) == 8 && std::fwrite(id.b, 1, 32, f) == 32 && !std::fflush(f);
    }
    static bool mine(FILE* f, const Id& id) {
        uint8_t h[kHead];
        return f && !seek(f, 0) && std::fread(h, 1, kHead, f) == kHead && !std::memcmp(h, "HKLIBS01", 8) && !std::memcmp(h + 8, id.b, 32);
    }
    bool load(const std::string& path, const Id& id, bool write) {
        data = std::fopen(path.c_str(), write ? "r+b" : "rb"), list = std::fopen((path + ".idx").c_str(), write ? "r+b" : "rb");
        if (!mine(data, id) || !mine(list, id)) return false;
        const uint64_t have = size_of(data), list_sz = size_of(list);
        if (have < kHead || list_sz < kHead) return false;
        const uint64_t n = (list_sz - kHead) / sizeof(Entry);
        std::vector<Entry> all((size_t)n);
        if (seek(list, kHead) || std::fread(all.data(), sizeof(Entry), all.size(), list) != all.size()) return false;
        end = kHead;
        size_t good = 0;
        for (const Entry& e : all) {
            if (e.at != end || e.size > kMost || e.size > have - end) break;
            at.insert_or_assign(e.key, e), end += e.size, good++;
        }
        return writing = write, !seek(list, kHead + good * sizeof(Entry));   // (what comes next is written over the rest)
    }
    void shut() {
        if (data) std::fclose(data);
        if (list) std::fclose(list);
        data = list = nullptr, writing = false, end = 0, at.clear();
    }
    std::mutex mu;
    FILE *data = nullptr, *list = nullptr;
    bool writing = false;
    uint64_t end = 0;
    std::unordered_map<uint64_t, Entry> at;
};

} // namespace agvk
