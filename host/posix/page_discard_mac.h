/* (macOS) pages given back so they read as zero: MADV_DONTNEED keeps their contents here, and host pages are 16 KB, so
   the whole pages inside the range are mapped again and its partial ends cleared. */
#pragma once
#include <stdint.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

static inline int mac_discard_pages(void *p, size_t n) {
    const uintptr_t page = (uintptr_t)sysconf(_SC_PAGESIZE), a = (uintptr_t)p, e = a + n;
    const uintptr_t lo = (a + page - 1) & ~(page - 1), hi = e & ~(page - 1);
    if (hi <= lo) { memset(p, 0, n); return 0; }
    memset(p, 0, lo - a);
    memset((void *)hi, 0, e - hi);
    return mmap((void *)lo, hi - lo, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == (void *)lo
               ? 0 : -1;
}
