// The game's shader archives, read from the player's own dump, as the seed vk_shader.cpp seed_open() takes
// (afterglow_shaders.bin). No Vulkan here: tests/test_shader_archive.py builds shader_archive.cpp alone.
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace agvk {

/// Inflates a zlib stream (RFC 1950) into exactly out_n bytes
bool zlib_inflate(const uint8_t* in, size_t n, std::vector<uint8_t>& out, size_t out_n);
/// Decodes an Oodle Kraken stream into exactly out_n bytes (shader_archive_kraken.cpp)
bool kraken_decode(const uint8_t* in, size_t n, std::vector<uint8_t>& out, size_t out_n);
/// A DCX file's payload (DFLT, KRAK); bytes without the DCX magic come back as they are
bool dcx_unpack(const std::vector<uint8_t>& file, std::vector<uint8_t>& out, std::string& why);

struct ArchiveEntry {
    std::string name;   // (UTF-8)
    size_t at = 0, size = 0;
};
/// A BND4 container's entries (32 and 36 byte ones, with or without long offsets, ids and names)
bool bnd4_entries(const uint8_t* p, size_t n, std::vector<ArchiveEntry>& out);

struct SeedBuild {
    bool ok = false, kept = false;   // (kept: the file on disk is of these archives already)
    size_t archives = 0, shaders = 0, stages = 0, programs = 0, computes = 0, refused = 0;
    std::string error;
};
/// What identifies <romfs>/shader's archives: their names, sizes and times, and this reader's version. 0: no archives there
uint64_t shader_archives_stamp(const std::string& romfs);
/// The stamp a seed file was built with (its last 16 bytes), 0: none
uint64_t seed_file_stamp(const std::string& path);
/// A seed file's stages (where their control and code lie in it) and programs (their stages' numbers), checked against its size
struct SeedSpan {
    uint32_t stage = 0, bytes = 0, control_size = 0;
    size_t control = 0, code = 0;
};
bool seed_layout(const std::vector<uint8_t>& blob, std::vector<SeedSpan>& stages, std::vector<std::vector<uint32_t>>& programs);
/// Every shader of <romfs>/shader into out_path, each once, and the programs they make. progress: bytes read, of; false: stop
SeedBuild seed_build(const std::string& romfs, const std::string& out_path, bool again,
                     const std::function<bool(size_t done, size_t total)>& progress = {});

} // namespace agvk
