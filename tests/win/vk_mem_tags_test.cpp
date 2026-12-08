// gpu/vk/mem_tags.h without Vulkan (tests/win/vk_mem_tags.py runs it). Built twice:
//   with host/win/mem_report.c (the exe exports hos_mem_tag / hos_mem_untag, as the game's does):
//     vk_mem_tags_test find:  prints what agvk_memtag::find gives for this process's HOS_MEM_REPORT, and checks it against
//                             the linked functions; also the cases of an exe with one export or none
//     vk_mem_tags_test names: blocks named through the found functions as vk_vma.cpp's callers name them (a staging arena,
//                             three buffers in one VMA block, a capture kept as a spare, the page table, a readback taken
//                             back), a report; then the spare taken again and one buffer of the block destroyed, a report
//   with -DNO_EXPORTS (an exe without them): find gives nothing
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "mem_tags.h"

#define MB (1ull << 20)
static int fails;
static void check(bool ok, const char* what) {
    printf("%s %s\n", ok ? "ok" : "FAIL", what);
    fails += !ok;
}

#ifndef NO_EXPORTS
extern "C" {
void hos_mem_report_start(uint64_t window, uint64_t window_size, uint64_t system_lo, uint64_t system_hi, uint64_t image_lo,
                          uint64_t image_hi);
void hos_mem_report_now(const char* why);
void hos_mem_tag(const void* p, uint64_t size, const char* name);
void hos_mem_untag(const void* p);
void hos_log(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    printf("\n");
    fflush(stdout);
}
int hos_nvn_pool_list(uint64_t*, uint64_t*, uint32_t*, int) { return 0; }
uint64_t hos_video_pool_bytes(void) { return 0; }
}
#endif

static void* only_tag(const char* name) { return strcmp(name, "hos_mem_tag") ? nullptr : agvk_memtag::exe_symbol(name); }
static void* none(const char*) { return nullptr; }

[[maybe_unused]] static uint8_t* block(uint64_t commit, uint64_t touch) {   // (unused with -DNO_EXPORTS)
    uint8_t* p = (uint8_t*)VirtualAlloc(nullptr, (SIZE_T)commit, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!p) {
        printf("FAIL block of %llu MB\n", (unsigned long long)(commit / MB));
        exit(2);
    }
    for (uint64_t o = 0; o < touch; o += 4096) p[o] = 1;
    return p;
}

int main(int argc, char** argv) {
    const char* mode = argc > 1 ? argv[1] : "find";
    const char* env = getenv("HOS_MEM_REPORT");
    const agvk_memtag::Fns f = agvk_memtag::find(env);
    if (!strcmp(mode, "find")) {
        printf("fns: tag=%d untag=%d\n", f.tag != nullptr, f.untag != nullptr);
#ifndef NO_EXPORTS
        if (f.tag) check(f.tag == &hos_mem_tag && f.untag == &hos_mem_untag, "the found functions are the exe's own");
#endif
        const agvk_memtag::Fns half = agvk_memtag::find("1", only_tag), no = agvk_memtag::find("1", none);
        check(!half.tag && !half.untag, "an exe with hos_mem_tag alone: neither is used");
        check(!no.tag && !no.untag, "an exe with neither: nothing");
        return fails ? 1 : 0;
    }
#ifndef NO_EXPORTS
    if (!strcmp(mode, "names")) {
        if (!f.tag) {
            printf("FAIL names needs HOS_MEM_REPORT set\n");
            return 2;
        }
        uint8_t* win = (uint8_t*)VirtualAlloc(nullptr, 1ull << 30, MEM_RESERVE, PAGE_NOACCESS);
        if (!win) return 2;
        hos_mem_report_start((uint64_t)(uintptr_t)win, 1ull << 30, 0x01000000, 0x02000000, 0x02000000, 0x03000000);
        uint8_t* staging = block(64 * MB, 64 * MB);
        uint8_t* vma = block(64 * MB, 32 * MB);
        uint8_t* cap = block(40 * MB, 40 * MB);
        uint8_t* pt = block(32 * MB, 32 * MB);
        uint8_t* gone = block(24 * MB, 0);
        f.tag(staging, 64 * MB, "vk-staging");                  // (vk_texture.cpp staging())
        for (int i = 0; i < 3; i++) f.tag(vma + i * 8 * MB, 8 * MB, "vk-mapped");   // (create_buffer without a name)
        f.tag(cap, 40 * MB, "vk-capture");                      // (cap_buf_get's new buffer)
        f.tag(cap, 40 * MB, "vk-capture-spare");                // (cap_buf_free keeps it)
        f.tag(pt, 32 * MB, "vk-page-table");
        f.tag(gone, 24 * MB, "vk-readback");
        f.untag(gone);                                          // (destroy_buffer)
        printf("truth: first %#llx vk-staging 0, %#llx vk-mapped 2, %#llx vk-capture-spare 0, %#llx vk-page-table 0, %#llx - 0\n",
               (unsigned long long)(uintptr_t)staging, (unsigned long long)(uintptr_t)vma, (unsigned long long)(uintptr_t)cap,
               (unsigned long long)(uintptr_t)pt, (unsigned long long)(uintptr_t)gone);
        hos_mem_report_now("first");
        f.tag(cap, 40 * MB, "vk-capture");                      // (cap_buf_get takes the spare again)
        f.untag(vma + 8 * MB);                                  // (one buffer of the block destroyed)
        printf("truth: second %#llx vk-staging 0, %#llx vk-mapped 1, %#llx vk-capture 0, %#llx vk-page-table 0, %#llx - 0\n",
               (unsigned long long)(uintptr_t)staging, (unsigned long long)(uintptr_t)vma, (unsigned long long)(uintptr_t)cap,
               (unsigned long long)(uintptr_t)pt, (unsigned long long)(uintptr_t)gone);
        hos_mem_report_now("second");
        return fails ? 1 : 0;
    }
#endif
    printf("FAIL unknown mode %s\n", mode);
    return 2;
}
