/* (linux) psapi: the process's memory counters, from /proc/self/status (the working set is the resident set, private
   memory the anonymous part of it), for the back end's memory log lines */
#ifndef AFTERGLOW_POSIX_PSAPI_H
#define AFTERGLOW_POSIX_PSAPI_H
#include <windows.h>
#ifdef __APPLE__
#include <mach/mach.h>
#endif
typedef struct {
    DWORD cb, PageFaultCount;
    SIZE_T PeakWorkingSetSize, WorkingSetSize, QuotaPeakPagedPoolUsage, QuotaPagedPoolUsage, QuotaPeakNonPagedPoolUsage,
        QuotaNonPagedPoolUsage, PagefileUsage, PeakPagefileUsage;
} PROCESS_MEMORY_COUNTERS;
typedef struct {
    DWORD cb, PageFaultCount;
    SIZE_T PeakWorkingSetSize, WorkingSetSize, QuotaPeakPagedPoolUsage, QuotaPagedPoolUsage, QuotaPeakNonPagedPoolUsage,
        QuotaNonPagedPoolUsage, PagefileUsage, PeakPagefileUsage, PrivateUsage;
} PROCESS_MEMORY_COUNTERS_EX;
static inline BOOL K32GetProcessMemoryInfo(HANDLE p, PROCESS_MEMORY_COUNTERS *out, DWORD cb) {
    (void)p;
#ifdef __APPLE__   /* (no /proc: the task's resident size, its peak, and its physical footprint as the private bytes) */
    {
        struct mach_task_basic_info bi;
        mach_msg_type_number_t n = MACH_TASK_BASIC_INFO_COUNT;
        task_vm_info_data_t vi;
        mach_msg_type_number_t vn = TASK_VM_INFO_COUNT;
        if (task_info(mach_task_self(), MACH_TASK_BASIC_INFO, (task_info_t)&bi, &n) != KERN_SUCCESS) return FALSE;
        const SIZE_T foot = task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&vi, &vn) == KERN_SUCCESS
                                ? (SIZE_T)vi.phys_footprint : (SIZE_T)bi.resident_size;
        memset(out, 0, cb);
        out->cb = cb, out->WorkingSetSize = (SIZE_T)bi.resident_size, out->PeakWorkingSetSize = (SIZE_T)bi.resident_size_max;
        out->PagefileUsage = foot;
        if (cb >= sizeof(PROCESS_MEMORY_COUNTERS_EX)) ((PROCESS_MEMORY_COUNTERS_EX *)out)->PrivateUsage = foot;
        return TRUE;
    }
#endif
    FILE *f = fopen("/proc/self/status", "r");
    if (!f) return FALSE;
    SIZE_T rss = 0, hwm = 0, anon = 0;
    char line[256];
    while (fgets(line, sizeof line, f)) {
        unsigned long long kb;
        if (sscanf(line, "VmRSS: %llu", &kb) == 1) rss = (SIZE_T)kb << 10;
        else if (sscanf(line, "VmHWM: %llu", &kb) == 1) hwm = (SIZE_T)kb << 10;
        else if (sscanf(line, "RssAnon: %llu", &kb) == 1) anon = (SIZE_T)kb << 10;
    }
    fclose(f);
    memset(out, 0, cb);
    out->cb = cb, out->WorkingSetSize = rss, out->PeakWorkingSetSize = hwm, out->PagefileUsage = anon;
    if (cb >= sizeof(PROCESS_MEMORY_COUNTERS_EX)) ((PROCESS_MEMORY_COUNTERS_EX *)out)->PrivateUsage = anon;
    return TRUE;
}
#define GetProcessMemoryInfo K32GetProcessMemoryInfo
#endif
