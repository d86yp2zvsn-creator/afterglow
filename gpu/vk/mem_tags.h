#pragma once
// (HOS_MEM_REPORT) The exe's hos_mem_tag / hos_mem_untag (host/win/mem_report.c) as afterglow_vk.dll finds them: both, or
// neither when the switch is unset or the exe lacks them. vk_vma.cpp names its mapped buffers with them; tested without
// Vulkan in tests/win/vk_mem_tags_test.cpp.
#include <cstdint>
#include <cstdlib>
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#elif defined(__linux__)
#include <dlfcn.h>
#endif

namespace agvk_memtag {

typedef void (*TagFn)(const void* p, uint64_t size, const char* name);
typedef void (*UntagFn)(const void* p);
struct Fns {
    TagFn tag = nullptr;
    UntagFn untag = nullptr;
};

/// A symbol the executable exports (nullptr: none)
inline void* exe_symbol(const char* name) {
#ifdef _WIN32
    return (void*)GetProcAddress(GetModuleHandleW(nullptr), name);
#elif defined(__linux__)
    return dlsym(RTLD_DEFAULT, name);
#else
    (void)name;
    return nullptr;
#endif
}

/// report: HOS_MEM_REPORT's value (as mem_report.c: on when its number is above 0)
inline Fns find(const char* report, void* (*symbol)(const char*) = exe_symbol) {
    Fns f;
    if (!report || atoi(report) <= 0) return f;
    const TagFn t = (TagFn)symbol("hos_mem_tag");
    const UntagFn u = (UntagFn)symbol("hos_mem_untag");
    if (t && u) f.tag = t, f.untag = u;
    return f;
}

}  // namespace agvk_memtag
