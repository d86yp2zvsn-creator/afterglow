// The game folder's path for the files the game keeps there (caches, the shader list, settings): host/hos_paths.h's rule, for
// this DLL. The game is bin\afterglow.exe beside its launcher since the launcher came; its files stay in the folder above bin.
// game_module_path answers as GetModuleFileNameA(nullptr, ...) does, with the folder's path when the exe is in a "bin" folder
// beside image.bin.
#pragma once
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#undef min
#undef max
#include <cstring>
#include <string>
#include "vk_api.h"

namespace agvk {
extern const AgVkHost* host;
inline DWORD game_module_path(char* buf, DWORD size) {
    if (host && host->game_path) return host->game_path(buf, size);   // (the host's answer: the game library's folder under the loader)
    DWORD n = GetModuleFileNameA(nullptr, buf, size);
    if (!n || n >= size) return n;
    char* name = buf + n;
    while (name > buf && name[-1] != '\\' && name[-1] != '/') name--;
    if (name - buf < 5) return n;
    char* dir = name - 1;
    char* bin = dir;
    while (bin > buf && bin[-1] != '\\' && bin[-1] != '/') bin--;
    if (dir - bin != 3 || _strnicmp(bin, "bin", 3) != 0) return n;
    char probe[MAX_PATH + 16];
    const size_t root = (size_t)(bin - buf);
    if (root + 10 >= sizeof probe) return n;
    std::memcpy(probe, buf, root);
    std::strcpy(probe + root, "image.bin");
    if (GetFileAttributesA(probe) == INVALID_FILE_ATTRIBUTES) return n;
    std::memmove(buf + root, name, std::strlen(name) + 1);
    return (DWORD)std::strlen(buf);
}

inline std::string game_dir() {
    char exe[MAX_PATH];
    const DWORD n = game_module_path(exe, MAX_PATH);
    std::string dir(exe, n);
    const size_t slash = dir.find_last_of("\\/");
    return slash == std::string::npos ? std::string() : dir.substr(0, slash + 1);
}

inline std::string ini_read_path() {
    const std::string dir = game_dir();
    const std::string cfg = dir + "config" + (dir.find('\\') != std::string::npos ? '\\' : '/') + "afterglow_options.ini";
    if (GetFileAttributesA(cfg.c_str()) != INVALID_FILE_ATTRIBUTES) return cfg;
    const std::string legacy = dir + "afterglow_options.ini";
    return GetFileAttributesA(legacy.c_str()) != INVALID_FILE_ATTRIBUTES ? legacy : cfg;
}

inline std::string ini_write_path() {
    const std::string dir = game_dir();
    const std::string sub = dir + "config";
    CreateDirectoryA(sub.c_str(), nullptr);
    return sub + (dir.find('\\') != std::string::npos ? '\\' : '/') + "afterglow_options.ini";
}
}  // namespace agvk
