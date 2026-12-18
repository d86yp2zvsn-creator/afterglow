/* (windows) What this process's memory is made of, in the log. Both switches are off unless set.

   HOS_MEM_REPORT=<seconds>: a report every <seconds>, and one each time the working set passes its last reported peak by
   HOS_MEM_REPORT_STEP_MB (default 512; 0 = no peak reports) and stays within 4 MB of the previous tick. A report has, per
   part, what is committed, what is resident
   (in the working set) and how much of that resident memory is shareable (another process can have the same pages: an
   exe or DLL two games run from one file, hardlinks included):
     guest: the guest window split by the NVN memory pools in it (nvn_native.c hos_nvn_pool_list): pools the CPU cannot
            touch (CPU_NO_ACCESS: render targets, compressible), the shader code pool, the physical pools behind sparse
            textures, the other pools, the guest image, the system region, and the rest (the game's own CPU memory);
     host:  our exe (the lifted code and its tables), afterglow_vk.dll, the other images (drivers, system DLLs), the heaps
            (malloc / new of the host, the renderer and the drivers), thread stacks, mapped files, and the other private
            allocations (raw VirtualAlloc: driver memory, the renderer's own blocks) with the largest ones listed;
     the heaps: how many, our own heaps' totals (HeapSummary), the others' first blocks; the host's video image pools
     (nn_video.c).
   HOS_MEM_REPORT_HEAPS=1 also walks our own heaps (the process heap and the C runtime's; HeapWalk: each heap is locked
   while it is walked, so threads that allocate from it wait): their segments and blocks of 1 MB or more are then counted
   as heap memory rather than "private". HOS_MEM_REPORT_HEAPS=2 also reads and walks the other modules' heaps (the
   drivers'), guarded against a heap destroyed meanwhile, for a diagnosis run only (see "heaps" below). Neither walks
   before HOS_MEM_REPORT_HEAPS_AFTER seconds (default 30): the load makes and destroys the most heaps.
   Tags (with HOS_MEM_REPORT set): our own code names its big blocks at the call site, hos_mem_tag(pointer, size, name)
   after the allocation and hos_mem_untag(pointer) before the free (the exe's export: afterglow_vk.dll finds it with
   GetProcAddress(GetModuleHandleW(NULL), "hos_mem_tag"), as hos_nvn_pool_list). The private list then gives each block
   holding a tagged pointer its name ("=name", "(+N)" = N more tags in the block), a "tagged" line sums the blocks per
   name, and an "untagged private" line the private blocks of 8 MB or more that no tag names (driver memory, blocks of
   code that does not tag). With the switch unset, hos_mem_tag does nothing (one load). At most MAX_TAGS live tags.
   Resident pages are the working set's (one QueryWorkingSet call). Pages a driver has locked for the GPU (the renderer's
   host-pointer imports of guest pools) use memory even when they are not in the working set: such parts show committed
   memory well above their resident memory.

   HOS_MEM_TRIM=<seconds> (NOT YET RUN WITH THE GAME; keep it out of timing and stall measurements: the pages the game
   still uses come back as page faults right after the trim): once the working set has grown by 512 MB or more since the
   last trim (a load) and then stayed within 64 MB for <seconds>, the working set is emptied (EmptyWorkingSet). The game
   sees nothing but page faults: pages it uses come back (from the standby or modified list, the compression store or the
   page file). Logged: the working set and the machine's available memory before, right after, and 5 s and 30 s later.
   Pages a driver has locked stay in memory. At most one trim a minute; the next one waits for a new load (512 MB over
   what came back in the 30 s).

   HOS_SHADER_PAGEOUT=<seconds> (memory diet cut 2, notes/afterglow/MEMORY_DIET.md; NOT YET RUN WITH THE GAME; keep it
   out of timing and stall runs: a shader the translation reads again comes back as page faults): after the same settle
   test as the trim, only the shader code pools' committed pages leave the working set (VirtualUnlock; nothing else is
   touched), once per load, and only while the PC has less available memory than HOS_SHADER_PAGEOUT_BELOW_MB (default
   6144). The game sees the same bytes; the pages go to the modified list, then to the compression store or the page
   file, and count as available memory from then on. Check line: `mem: shader pool paged out N at T s: resident A -> B
   MB of C MB committed ...`, and `+30 s` what came back. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <malloc.h>
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <psapi.h>

void hos_log(const char *fmt, ...);
int hos_nvn_pool_list(uint64_t *addr, uint64_t *size, uint32_t *flags, int max);   /* nvn_native.c */
uint64_t hos_video_pool_bytes(void);                                              /* nn_video.c */
void hos_mem_report_start(uint64_t window, uint64_t window_size, uint64_t system_lo, uint64_t system_hi,
                          uint64_t image_lo, uint64_t image_hi);
void hos_mem_report_now(const char *why);
__declspec(dllexport) void hos_mem_tag(const void *p, uint64_t size, const char *name);
__declspec(dllexport) void hos_mem_untag(const void *p);

enum {
    C_NOCPU, C_SHADER, C_PHYS, C_POOL, C_GIMAGE, C_SYSTEM, C_GOTHER,   /* the guest window */
    C_EXE, C_VK, C_IMAGES, C_HEAPS, C_STACKS, C_MAPPED, C_PRIVATE,     /* the rest of the process */
    NCAT, C_SELF = NCAT                                                 /* (the report's own buffers: left out) */
};
static const char *const cat_name[NCAT] = {"nocpu-pools", "shader-pool", "physical-pools", "other-pools", "image",
                                           "system", "other", "exe", "vk-dll", "other-images", "heaps", "stacks",
                                           "mapped", "private"};
/* NVN memory pool flags (gpu/render/nvn_api.h) */
#define POOL_CPU_NO_ACCESS 0x1u
#define POOL_SHADER_CODE 0x40u
#define POOL_PHYSICAL 0x100u

static uint64_t window, window_size, system_lo, system_hi, image_lo, image_hi;   /* (guest addresses but the first) */
static int heap_walk;   /* HOS_MEM_REPORT_HEAPS: 0 no walk, 1 our heaps, 2 all heaps */
static SRWLOCK report_lock = SRWLOCK_INIT;
static int reports;
static uint64_t t0_ms;

typedef struct { uint64_t lo, hi; int cat; } Range;   /* guest addresses */
typedef struct {
    uint64_t base, end, committed, resident, shared;
    uint32_t prot;      /* (the first committed region's) */
    int16_t module;     /* (images: index into mods) */
    uint8_t cat, tag;   /* tag: 1 a heap's segment, 2 a heap block of 1 MB or more; | 4 a hos_mem_tag pointer in it */
} Alloc;
typedef struct { uint64_t base, c, r, s; char name[48]; } Module;

#define MAX_ALLOCS (1 << 18)
#define MAX_MODS 512
static Alloc *allocs;   /* (VirtualAlloc'd once: no heap of the process holds the report's own tables) */
static Module *mods;
static int nallocs, nmods;
static uint64_t cat_c[NCAT], cat_r[NCAT], cat_s[NCAT];

static uint64_t mb(uint64_t b) { return (b + (1u << 19)) >> 20; }
static uint64_t now_ms(void) { return GetTickCount64(); }

/* ---- the guest window's parts ---- */
static int range_cmp(const void *a, const void *b) {
    const Range *x = (const Range *)a, *y = (const Range *)b;
    return x->lo < y->lo ? -1 : x->lo > y->lo;
}
static int guest_ranges(Range *r, int cap) {
    enum { MAXP = 256 };
    uint64_t addr[MAXP], size[MAXP];
    uint32_t flags[MAXP];
    int n = 0;
    const int np = hos_nvn_pool_list(addr, size, flags, MAXP);
    for (int i = 0; i < np && i < MAXP && n < cap - 2; i++) {
        if (!size[i]) continue;
        const int cat = flags[i] & POOL_CPU_NO_ACCESS ? C_NOCPU
                        : flags[i] & POOL_SHADER_CODE ? C_SHADER
                        : flags[i] & POOL_PHYSICAL    ? C_PHYS
                                                      : C_POOL;
        r[n++] = (Range){addr[i], addr[i] + size[i], cat};
    }
    if (system_hi > system_lo) r[n++] = (Range){system_lo, system_hi, C_SYSTEM};
    if (image_hi > image_lo) r[n++] = (Range){image_lo, image_hi, C_GIMAGE};
    qsort(r, (size_t)n, sizeof *r, range_cmp);
    int m = 0;   /* (no overlaps: a range starting inside the one before it is cut to start where that one ends) */
    for (int i = 0; i < n; i++) {
        if (m && r[i].lo < r[m - 1].hi) r[i].lo = r[m - 1].hi;
        if (r[i].lo < r[i].hi) r[m++] = r[i];
    }
    return m;
}
/* the part holding guest address g, and where that part (or the gap it is in) ends */
static int guest_cat(const Range *r, int n, uint64_t g, uint64_t *end) {
    int lo = 0, hi = n;   /* (the first range with lo > g) */
    while (lo < hi) {
        const int mid = (lo + hi) / 2;
        if (r[mid].lo <= g) lo = mid + 1;
        else hi = mid;
    }
    if (lo > 0 && g < r[lo - 1].hi) {
        *end = r[lo - 1].hi;
        return r[lo - 1].cat;
    }
    *end = lo < n ? r[lo].lo : UINT64_MAX;
    return C_GOTHER;
}

/* ---- the process's allocations ---- */
static int alloc_at(uint64_t a) {   /* the allocation holding host address a, or -1 */
    int lo = 0, hi = nallocs;
    while (lo < hi) {
        const int mid = (lo + hi) / 2;
        if (allocs[mid].base <= a) lo = mid + 1;
        else hi = mid;
    }
    return lo > 0 && a < allocs[lo - 1].end ? lo - 1 : -1;
}
static int module_index(uint64_t base) {
    for (int i = 0; i < nmods; i++)
        if (mods[i].base == base) return i;
    if (nmods >= MAX_MODS) return -1;
    Module *m = &mods[nmods];
    memset(m, 0, sizeof *m);
    m->base = base;
    wchar_t path[MAX_PATH];
    const DWORD len = GetModuleFileNameW((HMODULE)(uintptr_t)base, path, MAX_PATH);
    if (len && len < MAX_PATH) {
        const wchar_t *b = wcsrchr(path, L'\\');
        WideCharToMultiByte(CP_UTF8, 0, b ? b + 1 : path, -1, m->name, (int)sizeof m->name, NULL, NULL);
    }
    if (!m->name[0]) snprintf(m->name, sizeof m->name, "image@%llx", (unsigned long long)base);
    for (char *q = m->name; *q; q++)
        if (*q == ' ' || *q == '/' || *q == ',') *q = '_';
    return nmods++;
}
/* one VirtualQuery walk: the allocations outside the guest window (address order), and the guest window's committed
   bytes by part */
static void walk(const Range *gr, int ngr, uint64_t self0, uint64_t self1) {
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    const uint64_t top = (uint64_t)(uintptr_t)si.lpMaximumApplicationAddress;
    const uint64_t exe = (uint64_t)(uintptr_t)GetModuleHandleW(NULL);
    const uint64_t vk = (uint64_t)(uintptr_t)GetModuleHandleW(L"afterglow_vk.dll");
    MEMORY_BASIC_INFORMATION mi;
    nallocs = nmods = 0;
    for (uint64_t a = (uint64_t)(uintptr_t)si.lpMinimumApplicationAddress; a < top;) {
        if (!VirtualQuery((void *)(uintptr_t)a, &mi, sizeof mi) || !mi.RegionSize) break;
        const uint64_t rs = (uint64_t)(uintptr_t)mi.BaseAddress, re = rs + mi.RegionSize;
        a = re;
        if (mi.State == MEM_FREE) continue;
        const uint64_t ab = (uint64_t)(uintptr_t)mi.AllocationBase;
        const int committed = mi.State == MEM_COMMIT;
        if (rs >= window && rs < window + window_size) {   /* (the guest window: by part) */
            if (!committed) continue;
            for (uint64_t g = rs - window, ge = (re < window + window_size ? re : window + window_size) - window; g < ge;) {
                uint64_t end;
                const int cat = guest_cat(gr, ngr, g, &end);
                const uint64_t step = (end < ge ? end : ge) - g;
                cat_c[cat] += step;
                g += step;
            }
            continue;
        }
        Alloc *cur = nallocs ? &allocs[nallocs - 1] : NULL;
        if (!cur || cur->base != ab) {
            if (nallocs >= MAX_ALLOCS) continue;   /* (more than 256 K allocations: the rest are not counted) */
            cur = &allocs[nallocs++];
            memset(cur, 0, sizeof *cur);
            cur->base = ab;
            cur->module = -1;
            cur->cat = mi.Type == MEM_IMAGE    ? (ab == exe ? C_EXE : ab == vk ? C_VK : C_IMAGES)
                       : mi.Type == MEM_MAPPED ? C_MAPPED
                                               : C_PRIVATE;
            if (ab >= self0 && ab < self1) cur->cat = C_SELF;
            if (cur->cat == C_IMAGES || cur->cat == C_EXE || cur->cat == C_VK) cur->module = (int16_t)module_index(ab);
        }
        cur->end = re;
        if (committed) {
            if (!cur->committed) cur->prot = mi.Protect;
            cur->committed += mi.RegionSize;
            if ((mi.Protect & PAGE_GUARD) && cur->cat == C_PRIVATE) cur->cat = C_STACKS;
        }
    }
}

/* ---- heaps ----
   GetProcessHeaps lists every heap of the process, the drivers' too, and another module can destroy one of its heaps at
   any time (the Vulkan driver does while it sets the device up): the heap's memory is then released, and a HeapSummary /
   HeapLock / HeapWalk on the listed handle reads freed memory (an access violation in HeapLock, 1 s into two runs with
   HOS_MEM_REPORT_HEAPS=1). So a report reads only OUR heaps (the process heap and the C runtime's: neither is ever
   destroyed). The other heaps are counted, and the first block of each is put under "heaps" by its address in the
   report's own region walk (nothing of the heap is read). HOS_MEM_REPORT_HEAPS=2 reads and walks the other heaps too,
   each call on one inside __try / __except: a heap that faults is counted as gone and not touched again in that report,
   and a heap this code locked is unlocked again whatever happens. The guard cannot help when a released heap's
   addresses were taken again by something else between the list and the read (what is there is then read as a heap):
   2 is for a diagnosis run, not for a test run. No heap is walked, and no other heap read, before
   HOS_MEM_REPORT_HEAPS_AFTER seconds (default 30) from the start: the load makes and destroys the most heaps, and a walk
   locks the heap it walks. */
#ifdef MEM_REPORT_HEAP_LIST   /* (tests/win/mem_report_test.c builds with its own list, with heaps that are gone) */
DWORD MEM_REPORT_HEAP_LIST(DWORD n, PHANDLE h);
#else
#define MEM_REPORT_HEAP_LIST GetProcessHeaps
#endif
#define MAX_HEAPS 256
static int heap_after_s = 30;
typedef struct { uint64_t allocated, committed, busy, busy_bytes, big_n, big_bytes; } HeapSum;

static void mark_segment(uint64_t at) {
    const int r = alloc_at(at);
    if (r >= 0 && allocs[r].cat == C_PRIVATE) allocs[r].cat = C_HEAPS, allocs[r].tag = 1;
}
static void unlock_guarded(HANDLE h) {
    __try {
        HeapUnlock(h);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}
/* one heap: 0 read (its numbers added to *s), 1 a call failed, 2 a call faulted (the heap is gone); nothing is added
   unless it was read to the end */
static int heap_read(HANDLE h, int walk_it, HeapSum *s) {
    HeapSum t;
    memset(&t, 0, sizeof t);
    volatile int locked = 0, failed = 0;
    __try {
        HEAP_SUMMARY hs;
        memset(&hs, 0, sizeof hs);
        hs.cb = sizeof hs;
        if (!HeapSummary(h, 0, &hs)) {
            failed = 1;
        } else {
            t.allocated = hs.cbAllocated, t.committed = hs.cbCommitted;
            if (walk_it && !HeapLock(h)) {
                failed = 1;
            } else if (walk_it) {
                locked = 1;
                PROCESS_HEAP_ENTRY e;
                memset(&e, 0, sizeof e);
                while (HeapWalk(h, &e)) {
                    const uint64_t at = (uint64_t)(uintptr_t)e.lpData;
                    if (e.wFlags & PROCESS_HEAP_REGION) {
                        mark_segment(at);
                    } else if (e.wFlags & PROCESS_HEAP_ENTRY_BUSY) {
                        t.busy++, t.busy_bytes += e.cbData;
                        if (e.cbData >= (1u << 20)) {
                            t.big_n++, t.big_bytes += e.cbData;
                            const int r = alloc_at(at);
                            if (r >= 0 && (allocs[r].cat == C_PRIVATE || allocs[r].cat == C_HEAPS))
                                allocs[r].cat = C_HEAPS, allocs[r].tag = allocs[r].tag ? allocs[r].tag : 2;
                        }
                    }
                }
                HeapUnlock(h);
                locked = 0;   /* only after the unlock returns: a fault in it must still reach unlock_guarded */
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        if (locked) unlock_guarded(h);
        failed = 2;
    }
    if (failed) return failed;
    s->allocated += t.allocated, s->committed += t.committed, s->busy += t.busy, s->busy_bytes += t.busy_bytes;
    s->big_n += t.big_n, s->big_bytes += t.big_bytes;
    return 0;
}
static void heaps(char *line, size_t cap) {
    const int late = now_ms() - t0_ms >= (uint64_t)heap_after_s * 1000;
    const int walk_ours = heap_walk >= 1 && late, read_others = heap_walk >= 2 && late;
    HANDLE own[2] = {GetProcessHeap(), (HANDLE)_get_heap_handle()};
    const int n_own = own[1] && own[1] != own[0] ? 2 : 1;
    HeapSum ours, others;
    memset(&ours, 0, sizeof ours), memset(&others, 0, sizeof others);
    for (int i = 0; i < n_own; i++) {
        mark_segment((uint64_t)(uintptr_t)own[i]);
        heap_read(own[i], walk_ours, &ours);
    }
    static HANDLE h[MAX_HEAPS];   /* (static: the report runs under report_lock) */
    const DWORD n = MEM_REPORT_HEAP_LIST(MAX_HEAPS, h);   /* (more than MAX_HEAPS: nothing stored, only the count) */
    uint64_t first = 0;   /* committed in the other heaps' first blocks (the region walk's numbers) */
    int n_other = 0, read = 0, gone = 0, faulted = 0;
    for (DWORD i = 0; n <= MAX_HEAPS && i < n; i++) {
        if (h[i] == own[0] || h[i] == own[1]) continue;
        n_other++;
        const int k = alloc_at((uint64_t)(uintptr_t)h[i]);
        if (k >= 0) {
            if (allocs[k].cat == C_PRIVATE) allocs[k].cat = C_HEAPS, allocs[k].tag = 1;
            first += allocs[k].committed;
        }
        if (!read_others) continue;
        const int r = heap_read(h[i], 1, &others);
        if (r) gone++, faulted += r == 2;
        else read++;
    }
    int len = snprintf(line, cap,
                       "mem:   heaps: %lu, ours %d: %llu MB allocated in them, %llu MB committed; the other %d: %llu MB "
                       "committed in their first blocks",
                       (unsigned long)n, n_own, (unsigned long long)mb(ours.allocated),
                       (unsigned long long)mb(ours.committed), n <= MAX_HEAPS ? n_other : (int)n - n_own,
                       (unsigned long long)mb(first));
#define MORE(...)                                                                                                      \
    do {                                                                                                               \
        if (len > 0 && (size_t)len < cap) len += snprintf(line + len, cap - (size_t)len, __VA_ARGS__);                 \
    } while (0)
    if (n > MAX_HEAPS) MORE(" (more than %d heaps: the others are not listed)", MAX_HEAPS);
    if (read_others)
        MORE(", %d read (%llu MB allocated, %llu MB committed), %d gone (%d faulted)", read,
             (unsigned long long)mb(others.allocated), (unsigned long long)mb(others.committed), gone, faulted);
    if (walk_ours) {
        const HeapSum *w = &ours;
        HeapSum all = ours;
        if (read_others) {
            all.busy += others.busy, all.busy_bytes += others.busy_bytes;
            all.big_n += others.big_n, all.big_bytes += others.big_bytes;
            w = &all;
        }
        MORE("; walked (%s): %llu busy blocks (%llu MB), %llu of 1 MB or more (%llu MB)",
             read_others ? "all that could be read" : "ours", (unsigned long long)w->busy,
             (unsigned long long)mb(w->busy_bytes), (unsigned long long)w->big_n, (unsigned long long)mb(w->big_bytes));
    } else if (heap_walk) {
        MORE("; no walk before %d s (HOS_MEM_REPORT_HEAPS_AFTER)", heap_after_s);
    }
#undef MORE
}

/* ---- tags: our own blocks, named where they are made ---- */
#define MAX_TAGS 4096
typedef struct { uint64_t p, size; char name[24]; } Tag;
static Tag tags[MAX_TAGS];
static int ntags;
static uint64_t tags_dropped;            /* (tags not kept: the table was full) */
static SRWLOCK tag_lock = SRWLOCK_INIT;
static volatile LONG tags_state;         /* 0 not read yet, 1 off, 2 on (HOS_MEM_REPORT > 0) */
static int tags_on(void) {
    LONG s = tags_state;
    if (!s) {
        const char *v = getenv("HOS_MEM_REPORT");
        s = v && atoi(v) > 0 ? 2 : 1;
        InterlockedExchange(&tags_state, s);
    }
    return s == 2;
}
void hos_mem_tag(const void *p, uint64_t size, const char *name) {
    if (!p || !tags_on()) return;
    const uint64_t a = (uint64_t)(uintptr_t)p;
    AcquireSRWLockExclusive(&tag_lock);
    int i = 0;
    while (i < ntags && tags[i].p != a) i++;
    if (i == ntags && ntags < MAX_TAGS) ntags++;
    if (i < ntags) {
        tags[i].p = a, tags[i].size = size;
        snprintf(tags[i].name, sizeof tags[i].name, "%s", name && *name ? name : "unnamed");
        for (char *q = tags[i].name; *q; q++)   /* (one word of letters, digits, '.', '-' and '_': the lists' items) */
            if (!((*q >= 'a' && *q <= 'z') || (*q >= 'A' && *q <= 'Z') || (*q >= '0' && *q <= '9') || *q == '.' ||
                  *q == '-'))
                *q = '_';
    } else {
        tags_dropped++;
    }
    ReleaseSRWLockExclusive(&tag_lock);
}
void hos_mem_untag(const void *p) {
    if (!p || !tags_on()) return;
    const uint64_t a = (uint64_t)(uintptr_t)p;
    AcquireSRWLockExclusive(&tag_lock);
    for (int i = 0; i < ntags; i++)
        if (tags[i].p == a) {
            tags[i] = tags[--ntags];
            break;
        }
    ReleaseSRWLockExclusive(&tag_lock);
}

typedef struct { uint64_t p, size; char name[24]; int at; } Snap;   /* (a tag in a report: at = its allocation or -1) */
static int snap_cmp(const void *a, const void *b) {
    const Snap *x = (const Snap *)a, *y = (const Snap *)b;
    const int n = strcmp(x->name, y->name);
    if (n) return n;
    if (x->at != y->at) return x->at < y->at ? -1 : 1;
    return x->p < y->p ? -1 : x->p > y->p;
}

/* a list "mem:   <what>: item, item ... <tail>" in lines of at most ~900 characters (hos_log keeps 1024); the next lines
   "mem:   <what>+: ..." */
typedef struct { char buf[1024]; int len, items; const char *what, *tail; } List;
static void list_begin(List *l, const char *what, const char *tail) {
    l->what = what, l->tail = tail, l->items = 0;
    l->len = snprintf(l->buf, sizeof l->buf, "mem:   %s:", what);
}
static void list_add(List *l, const char *item) {
    if (l->items && l->len + 2 + (int)strlen(item) > 900) {
        hos_log("%s %s", l->buf, l->tail);
        l->items = 0;
        l->len = snprintf(l->buf, sizeof l->buf, "mem:   %s+:", l->what);
    }
    l->len += snprintf(l->buf + l->len, sizeof l->buf - (size_t)l->len, "%s %s", l->items ? "," : "", item);
    if (l->len > (int)sizeof l->buf - 1) l->len = (int)sizeof l->buf - 1;
    l->items++;
}
static void list_end(List *l, const char *empty) {
    if (!l->items && empty) list_add(l, empty);
    hos_log("%s %s", l->buf, l->tail);
}

static const char *prot_name(uint32_t p, char *buf, size_t cap) {
    const char *base = (p & 0xff) == PAGE_READWRITE           ? "rw"
                       : (p & 0xff) == PAGE_READONLY          ? "r"
                       : (p & 0xff) == PAGE_EXECUTE_READ      ? "rx"
                       : (p & 0xff) == PAGE_EXECUTE_READWRITE ? "rwx"
                       : (p & 0xff) == PAGE_WRITECOPY         ? "wc-copy"
                       : (p & 0xff) == PAGE_NOACCESS          ? "none"
                                                              : "other";
    snprintf(buf, cap, "%s%s%s", base, p & PAGE_WRITECOMBINE ? "+writecombine" : "", p & PAGE_NOCACHE ? "+nocache" : "");
    return buf;
}

static int big_cmp(const void *a, const void *b) {
    const Alloc *x = *(const Alloc *const *)a, *y = *(const Alloc *const *)b;
    return x->committed > y->committed ? -1 : x->committed < y->committed;
}
static int mod_cmp(const void *a, const void *b) {
    const Module *x = (const Module *)a, *y = (const Module *)b;
    return x->r > y->r ? -1 : x->r < y->r;
}

/* a line "mem:   <what>: name c/r/s, ..." (MB) from parts first..last */
static void parts_line(const char *what, int first, int last) {
    char line[1024];
    int len = snprintf(line, sizeof line, "mem:   %s:", what);
    for (int c = first; c <= last && len < (int)sizeof line - 80; c++)
        len += snprintf(line + len, sizeof line - (size_t)len, "%s %s %llu/%llu/%llu", c == first ? "" : ",", cat_name[c],
                        (unsigned long long)mb(cat_c[c]), (unsigned long long)mb(cat_r[c]),
                        (unsigned long long)mb(cat_s[c]));
    hos_log("%s (committed/resident/shareable MB)", line);
}

static void report(const char *why) {
    LARGE_INTEGER f, q0, q1;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&q0);
    if (!allocs) {
        allocs = (Alloc *)VirtualAlloc(NULL, sizeof(Alloc) * MAX_ALLOCS + sizeof(Module) * MAX_MODS,
                                       MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        if (!allocs) return;
        mods = (Module *)(allocs + MAX_ALLOCS);
    }
    memset(cat_c, 0, sizeof cat_c), memset(cat_r, 0, sizeof cat_r), memset(cat_s, 0, sizeof cat_s);
    static Range gr[300];
    const int ngr = guest_ranges(gr, 300);

    /* the working set: its pages, one call (the buffer is sized from a first call that fails with ERROR_BAD_LENGTH) */
    PSAPI_WORKING_SET_INFORMATION probe;
    uint64_t entries = 0;
    PSAPI_WORKING_SET_INFORMATION *ws = NULL;
    SIZE_T ws_bytes = 0;
    for (int tries = 0; tries < 4; tries++) {
        memset(&probe, 0, sizeof probe);
        if (!ws) {
            K32QueryWorkingSet(GetCurrentProcess(), &probe, sizeof probe);
            entries = probe.NumberOfEntries;
            ws_bytes = sizeof(ULONG_PTR) + (SIZE_T)(entries + entries / 4 + 65536) * sizeof(PSAPI_WORKING_SET_BLOCK);
            ws = (PSAPI_WORKING_SET_INFORMATION *)VirtualAlloc(NULL, ws_bytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
            if (!ws) break;
        }
        if (K32QueryWorkingSet(GetCurrentProcess(), ws, (DWORD)(ws_bytes > 0xFFFFFFF0u ? 0xFFFFFFF0u : ws_bytes))) break;
        VirtualFree(ws, 0, MEM_RELEASE);
        ws = NULL;
    }
    const uint64_t self0 = ws ? (uint64_t)(uintptr_t)ws : 0, self1 = self0 + ws_bytes;
    walk(gr, ngr, self0, self1);
    const uint64_t a0 = (uint64_t)(uintptr_t)allocs;
    {
        const int k = alloc_at(a0);
        if (k >= 0) allocs[k].cat = C_SELF;
    }
    char heap_line[512];
    heaps(heap_line, sizeof heap_line);

    uint64_t counted = 0, uncounted = 0;
    if (ws) {
        const uint64_t n = ws->NumberOfEntries;
        for (uint64_t i = 0; i < n; i++) {
            const PSAPI_WORKING_SET_BLOCK *b = &ws->WorkingSetInfo[i];
            const uint64_t addr = (uint64_t)b->VirtualPage << 12;
            const uint64_t sh = b->Shared ? 4096 : 0;
            if (addr >= window && addr < window + window_size) {
                uint64_t end;
                const int cat = guest_cat(gr, ngr, addr - window, &end);
                cat_r[cat] += 4096, cat_s[cat] += sh, counted += 4096;
                continue;
            }
            const int k = alloc_at(addr);
            if (k < 0) {
                uncounted += 4096;   /* (an allocation made after the walk, or past MAX_ALLOCS) */
                continue;
            }
            allocs[k].resident += 4096, allocs[k].shared += sh;
        }
    }
    for (int k = 0; k < nallocs; k++) {
        const Alloc *a = &allocs[k];
        if (a->cat == C_SELF) continue;
        cat_c[a->cat] += a->committed, cat_r[a->cat] += a->resident, cat_s[a->cat] += a->shared;
        counted += a->resident;
        if (a->module >= 0 && a->module < nmods) {
            Module *m = &mods[a->module];
            m->c += a->committed, m->r += a->resident, m->s += a->shared;
        }
    }

    PROCESS_MEMORY_COUNTERS_EX pm;
    memset(&pm, 0, sizeof pm);
    K32GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS *)&pm, sizeof pm);
    MEMORYSTATUSEX ms;
    ms.dwLength = sizeof ms;
    GlobalMemoryStatusEx(&ms);
    uint64_t shared = 0;
    for (int c = 0; c < NCAT; c++) shared += cat_s[c];
    QueryPerformanceCounter(&q1);
    const uint64_t took = (uint64_t)((q1.QuadPart - q0.QuadPart) * 1000 / (f.QuadPart ? f.QuadPart : 1));
    reports++;
    hos_log("mem: report %d at %llu s (%s): working set %llu MB (peak %llu, shareable %llu), commit %llu MB, available RAM "
            "%llu of %llu MB, %llu MB of the working set placed (%llu not), took %llu ms",
            reports, (unsigned long long)((now_ms() - t0_ms) / 1000), why, (unsigned long long)mb(pm.WorkingSetSize),
            (unsigned long long)mb(pm.PeakWorkingSetSize), (unsigned long long)mb(shared),
            (unsigned long long)mb(pm.PrivateUsage), (unsigned long long)mb(ms.ullAvailPhys),
            (unsigned long long)mb(ms.ullTotalPhys), (unsigned long long)mb(counted), (unsigned long long)mb(uncounted),
            (unsigned long long)took);
    parts_line("guest", C_NOCPU, C_GOTHER);
    parts_line("host", C_EXE, C_PRIVATE);

    /* the images with the most resident memory (the exe and afterglow_vk.dll are in the host line) */
    {
        const uint64_t exe = (uint64_t)(uintptr_t)GetModuleHandleW(NULL);
        const uint64_t vk = (uint64_t)(uintptr_t)GetModuleHandleW(L"afterglow_vk.dll");
        qsort(mods, (size_t)nmods, sizeof *mods, mod_cmp);
        char line[1024];
        int len = snprintf(line, sizeof line, "mem:   images:");
        int shown = 0;
        for (int i = 0; i < nmods && shown < 8 && len < (int)sizeof line - 96; i++) {
            if (mods[i].base == exe || mods[i].base == vk) continue;
            len += snprintf(line + len, sizeof line - (size_t)len, "%s %s %llu/%llu/%llu", shown ? "," : "", mods[i].name,
                            (unsigned long long)mb(mods[i].c), (unsigned long long)mb(mods[i].r),
                            (unsigned long long)mb(mods[i].s));
            shown++;
        }
        hos_log("%s (largest resident; committed/resident/shareable MB)", line);
    }
    hos_log("%s", heap_line);
    /* the tags: a copy (the table is not locked while the report runs), each with the allocation it is in (-1: none
       outside the guest window), by name and allocation; tagged allocations get tag bit 4 */
    static Snap snap[MAX_TAGS];
    int nsnap = 0;
    uint64_t dropped = 0;
    const int tagging = tags_on();
    if (tagging) {
        AcquireSRWLockShared(&tag_lock);
        for (; nsnap < ntags; nsnap++) {
            snap[nsnap].p = tags[nsnap].p, snap[nsnap].size = tags[nsnap].size;
            memcpy(snap[nsnap].name, tags[nsnap].name, sizeof snap[nsnap].name);
        }
        dropped = tags_dropped;
        ReleaseSRWLockShared(&tag_lock);
        for (int i = 0; i < nsnap; i++) {
            const int k = alloc_at(snap[i].p);
            snap[i].at = k >= 0 && allocs[k].cat != C_SELF ? k : -1;
            if (snap[i].at >= 0) allocs[k].tag |= 4;
        }
        qsort(snap, (size_t)nsnap, sizeof *snap, snap_cmp);
    }
    /* the largest private and heap allocations */
    {
        static Alloc *top[4096];
        int nt = 0;
        for (int k = 0; k < nallocs && nt < 4096; k++)
            if ((allocs[k].cat == C_PRIVATE || allocs[k].cat == C_HEAPS) && allocs[k].committed >= (8u << 20))
                top[nt++] = &allocs[k];
        qsort(top, (size_t)nt, sizeof *top, big_cmp);
        List l;
        list_begin(&l, "private", "(largest committed; committed/resident/shareable MB)");
        for (int i = 0; i < nt && i < (tagging ? 24 : 12); i++) {
            char p[48], named[48] = "", item[192];
            if (top[i]->tag & 4) {   /* (the block's name: its largest tag's) */
                const int k = (int)(top[i] - allocs);
                int best = -1, n = 0;
                for (int j = 0; j < nsnap; j++) {
                    if (snap[j].at != k) continue;
                    n++;
                    if (best < 0 || snap[j].size > snap[best].size) best = j;
                }
                if (n > 1) snprintf(named, sizeof named, " =%s(+%d)", snap[best].name, n - 1);
                else if (n == 1) snprintf(named, sizeof named, " =%s", snap[best].name);
            }
            snprintf(item, sizeof item, "%#llx %llu/%llu/%llu %s%s%s", (unsigned long long)top[i]->base,
                     (unsigned long long)mb(top[i]->committed), (unsigned long long)mb(top[i]->resident),
                     (unsigned long long)mb(top[i]->shared), prot_name(top[i]->prot, p, sizeof p),
                     (top[i]->tag & 3) == 1 ? " heap" : (top[i]->tag & 3) == 2 ? " heap-block" : "", named);
            list_add(&l, item);
        }
        list_end(&l, NULL);
    }
    /* per tag name: its tags, their bytes, the allocations they are in (each once), and what kind those are */
    if (tagging) {
        List l;
        list_begin(&l, "tagged", "(tags (their MB) in blocks committed/resident/shareable MB, the blocks' kind)");
        for (int i = 0, j; i < nsnap; i = j) {
            uint64_t bytes = 0, c = 0, r = 0, s = 0;
            int blocks = 0, kind = -2;   /* (-2 none yet, -1 mixed, NCAT none: in the guest window or freed) */
            for (j = i; j < nsnap && !strcmp(snap[j].name, snap[i].name); j++) {
                bytes += snap[j].size;
                const int k = snap[j].at, cat = k < 0 ? NCAT : allocs[k].cat;
                kind = kind == -2 || kind == cat ? cat : -1;
                if (k < 0 || (j > i && snap[j - 1].at == k)) continue;
                blocks++, c += allocs[k].committed, r += allocs[k].resident, s += allocs[k].shared;
            }
            char item[192];
            snprintf(item, sizeof item, "%s %d (%llu MB) in %d block%s %llu/%llu/%llu %s", snap[i].name, j - i,
                     (unsigned long long)mb(bytes), blocks, blocks == 1 ? "" : "s", (unsigned long long)mb(c),
                     (unsigned long long)mb(r), (unsigned long long)mb(s),
                     kind == -1 ? "mixed" : kind == NCAT ? "elsewhere" : cat_name[kind]);
            list_add(&l, item);
        }
        list_end(&l, "none");
        /* the private allocations of 8 MB or more no tag names */
        uint64_t c = 0, r = 0, s = 0;
        int n = 0;
        const Alloc *big = NULL;
        for (int k = 0; k < nallocs; k++) {
            const Alloc *a = &allocs[k];
            if (a->cat != C_PRIVATE || (a->tag & 4) || a->committed < (8u << 20)) continue;
            n++, c += a->committed, r += a->resident, s += a->shared;
            if (!big || a->committed > big->committed) big = a;
        }
        char p[48], largest[128] = "", lost[96] = "";
        if (big)
            snprintf(largest, sizeof largest, ", the largest %#llx %llu/%llu/%llu %s", (unsigned long long)big->base,
                     (unsigned long long)mb(big->committed), (unsigned long long)mb(big->resident),
                     (unsigned long long)mb(big->shared), prot_name(big->prot, p, sizeof p));
        if (dropped)
            snprintf(lost, sizeof lost, "; %llu tags were not kept (the table of %d was full)",
                     (unsigned long long)dropped, MAX_TAGS);
        hos_log("mem:   untagged private: %d blocks of 8 MB or more %llu/%llu/%llu%s (committed/resident/shareable MB)%s",
                n, (unsigned long long)mb(c), (unsigned long long)mb(r), (unsigned long long)mb(s), largest, lost);
    }
    hos_log("mem:   host buffers: video image pools %llu MB", (unsigned long long)mb(hos_video_pool_bytes()));
    if (ws) VirtualFree(ws, 0, MEM_RELEASE);
}

void hos_mem_report_now(const char *why) {
    AcquireSRWLockExclusive(&report_lock);
    report(why);
    ReleaseSRWLockExclusive(&report_lock);
}

/* ---- the thread: periodic and peak reports, the trim, and the shader pool's page-out ---- */
static int period_s, trim_s, pageout_s;
static uint64_t pageout_below = 6144ull << 20;   /* (HOS_SHADER_PAGEOUT_BELOW_MB) */
static uint64_t step_bytes = 512ull << 20;
static void counters(uint64_t *ws, uint64_t *avail) {
    PROCESS_MEMORY_COUNTERS pm;
    memset(&pm, 0, sizeof pm);
    K32GetProcessMemoryInfo(GetCurrentProcess(), &pm, sizeof pm);
    MEMORYSTATUSEX ms;
    ms.dwLength = sizeof ms;
    GlobalMemoryStatusEx(&ms);
    *ws = pm.WorkingSetSize, *avail = ms.ullAvailPhys;
}
/* HOS_SHADER_PAGEOUT (memory diet cut 2): the shader code pools' committed and resident bytes (QueryWorkingSetEx, page
   by page); with out set, first take their committed pages out of the working set: VirtualUnlock on pages that are not
   locked removes them from it and answers ERROR_NOT_LOCKED. Nothing here locks guest memory, so it unlocks nothing;
   pages a driver locked for the GPU are not affected and stay resident. The bytes stay: a page read again comes back. */
typedef struct { uint64_t committed, resident; int pools; DWORD err; } PoolPages;
static PoolPages shader_pool_pages(int out) {
    enum { MAXP = 256, CHUNK = 4096 };
    static PSAPI_WORKING_SET_EX_INFORMATION q[CHUNK];   /* (the monitor thread's alone) */
    uint64_t addr[MAXP], size[MAXP];
    uint32_t flags[MAXP];
    PoolPages pp = {0, 0, 0, 0};
    const int np = hos_nvn_pool_list(addr, size, flags, MAXP);
    for (int i = 0; i < np && i < MAXP; i++) {
        if (!(flags[i] & POOL_SHADER_CODE) || (flags[i] & POOL_CPU_NO_ACCESS) || !size[i]) continue;
        if (addr[i] >= window_size || size[i] > window_size - addr[i]) continue;   /* (not inside the guest window) */
        pp.pools++;
        const uint64_t lo = window + addr[i], hi = lo + size[i];
        for (uint64_t at = lo; at < hi;) {
            MEMORY_BASIC_INFORMATION mi;
            if (!VirtualQuery((void *)(uintptr_t)at, &mi, sizeof mi)) break;
            const uint64_t a = at, re = (uint64_t)(uintptr_t)mi.BaseAddress + mi.RegionSize, b = re < hi ? re : hi;
            at = b;
            if (mi.State != MEM_COMMIT || (mi.Protect & (PAGE_NOACCESS | PAGE_GUARD))) continue;
            pp.committed += b - a;
            if (out && !VirtualUnlock((void *)(uintptr_t)a, (SIZE_T)(b - a)) && GetLastError() != ERROR_NOT_LOCKED &&
                !pp.err)
                pp.err = GetLastError();
            for (uint64_t p = a; p < b;) {
                DWORD n = 0;
                for (; n < CHUNK && p + (uint64_t)n * 4096 < b; n++)
                    q[n].VirtualAddress = (void *)(uintptr_t)(p + (uint64_t)n * 4096);
                if (K32QueryWorkingSetEx(GetCurrentProcess(), q, n * (DWORD)sizeof q[0]))
                    for (DWORD k = 0; k < n; k++) pp.resident += q[k].VirtualAttributes.Valid ? 4096 : 0;
                p += (uint64_t)n * 4096;
            }
        }
    }
    return pp;
}
/* the trim's settle test (the working set grew 512 MB or more since the last decision: a load; then stayed within 64 MB
   for <seconds>), at most once a minute; only when the PC has less available memory than HOS_SHADER_PAGEOUT_BELOW_MB.
   The check line says what left the working set; a +30 s line what came back. */
static uint64_t po_base, po_top, po_since;   /* (set when the thread starts, as the trim's) */
static void pageout_step(uint64_t t, uint64_t ws, uint64_t avail) {
    static uint64_t last, follow_at, avail0, res0, res1;
    static int n;
    uint64_t *const base = &po_base, *const top = &po_top, *const since = &po_since;
    if (follow_at) {
        if (t < follow_at) return;
        const PoolPages now = shader_pool_pages(0);
        hos_log("mem: shader pool page-out %d +30 s: %llu MB of the pool resident (%llu MB right after the page-out, %llu "
                "before), available RAM %llu MB (%+lld MB since before the page-out)",
                n, (unsigned long long)mb(now.resident), (unsigned long long)mb(res1), (unsigned long long)mb(res0),
                (unsigned long long)mb(avail), (long long)(((int64_t)avail - (int64_t)avail0) / (1 << 20)));
        follow_at = 0, *base = *top = ws, *since = t;
        return;
    }
    if (ws > *top + (64ull << 20) || ws + (64ull << 20) < *top) *top = ws, *since = t;
    if (ws < *base + (512ull << 20) || t - *since < (uint64_t)pageout_s * 1000 || (last && t - last < 60000)) return;
    last = t;
    if (avail >= pageout_below) {
        hos_log("mem: shader pool not paged out: %llu MB available, at least HOS_SHADER_PAGEOUT_BELOW_MB=%llu (nothing "
                "to gain); the next load decides again", (unsigned long long)mb(avail),
                (unsigned long long)mb(pageout_below));
        *base = *top = ws, *since = t;
        return;
    }
    uint64_t ws0, ws1, avail1;
    counters(&ws0, &avail0);
    const PoolPages before = shader_pool_pages(0), done = shader_pool_pages(1);
    counters(&ws1, &avail1);
    n++;
    res0 = before.resident, res1 = done.resident;
    char err[64] = "";
    if (done.err) snprintf(err, sizeof err, " (VirtualUnlock error %lu on a part)", done.err);
    if (!done.pools) snprintf(err, sizeof err, " (no shader code pool in the pool list)");
    hos_log("mem: shader pool paged out %d at %llu s: resident %llu -> %llu MB of %llu MB committed in %d pool(s); "
            "working set %llu -> %llu MB, available RAM %llu -> %llu MB (pages count as available once in the compression "
            "store or the page file)%s",
            n, (unsigned long long)((t - t0_ms) / 1000), (unsigned long long)mb(before.resident),
            (unsigned long long)mb(done.resident), (unsigned long long)mb(done.committed), done.pools,
            (unsigned long long)mb(ws0), (unsigned long long)mb(ws1), (unsigned long long)mb(avail0),
            (unsigned long long)mb(avail1), err);
    follow_at = t + 30000;
}
static DWORD WINAPI monitor(void *unused) {
    (void)unused;
    uint64_t ws, avail;
    counters(&ws, &avail);
    uint64_t last_report = now_ms(), reported_peak = ws, last_ws = ws;
    /* trim state: the working set the next load is measured from, the highest since it last stayed flat, since when */
    uint64_t trim_base = ws, flat_top = ws, flat_since = now_ms(), last_trim = 0, trim_ws0 = 0, trim_avail0 = 0;
    int trims = 0, follow = 0;   /* follow: 1 = the 5 s line is due, 2 = the 30 s line */
    po_base = po_top = ws, po_since = now_ms();
    for (;;) {
        Sleep(1000);
        counters(&ws, &avail);
        const uint64_t t = now_ms();
        if (period_s) {
            if (t - last_report >= (uint64_t)period_s * 1000) {
                hos_mem_report_now("periodic");
                last_report = t;
                if (ws > reported_peak) reported_peak = ws;
            } else if (step_bytes && ws >= reported_peak + step_bytes &&   /* (settled: within 4 MB of the last tick) */
                       ws + (4ull << 20) >= last_ws && last_ws + (4ull << 20) >= ws) {
                hos_mem_report_now("a new peak");
                last_report = t;
                reported_peak = ws;
            }
        }
        last_ws = ws;
        if (pageout_s) pageout_step(t, ws, avail);
        if (!trim_s) continue;
        if (follow) {
            const uint64_t after = t - last_trim;
            if ((follow == 1 && after >= 5000) || (follow == 2 && after >= 30000)) {
                hos_log("mem: trim %d +%d s: working set %llu MB (%llu MB came back), available RAM %llu MB (%+lld MB "
                        "since before the trim)",
                        trims, follow == 1 ? 5 : 30, (unsigned long long)mb(ws),
                        (unsigned long long)(ws > trim_base ? mb(ws - trim_base) : 0), (unsigned long long)mb(avail),
                        (long long)((int64_t)(avail - trim_avail0) / (1 << 20)));
                if (follow == 2) {
                    follow = 0;
                    trim_base = flat_top = ws;
                    flat_since = t;
                    if (period_s) hos_mem_report_now("30 s after a trim");
                } else {
                    follow = 2;
                }
            }
            continue;
        }
        if (ws > flat_top + (64ull << 20) || ws + (64ull << 20) < flat_top) flat_top = ws, flat_since = t;
        if (ws >= trim_base + (512ull << 20) && t - flat_since >= (uint64_t)trim_s * 1000 &&
            (!last_trim || t - last_trim >= 60000)) {
            if (period_s) hos_mem_report_now("before a trim");
            counters(&trim_ws0, &trim_avail0);
            const BOOL ok = K32EmptyWorkingSet(GetCurrentProcess());
            uint64_t ws1, avail1;
            counters(&ws1, &avail1);
            trims++;
            last_trim = now_ms();
            hos_log("mem: trim %d at %llu s: working set %llu -> %llu MB, available RAM %llu -> %llu MB (it grew %llu MB "
                    "since the last trim and stayed within 64 MB for %d s)%s",
                    trims, (unsigned long long)((last_trim - t0_ms) / 1000), (unsigned long long)mb(trim_ws0),
                    (unsigned long long)mb(ws1), (unsigned long long)mb(trim_avail0), (unsigned long long)mb(avail1),
                    (unsigned long long)mb(trim_ws0 - trim_base), trim_s, ok ? "" : " (EmptyWorkingSet failed)");
            trim_base = ws1;
            follow = 1;
        }
    }
    return 0;
}

static int env_int(const char *name, int dflt) {
    const char *v = getenv(name);
    return v && *v ? atoi(v) : dflt;
}
void hos_mem_report_start(uint64_t win, uint64_t win_size, uint64_t sys_lo, uint64_t sys_hi, uint64_t img_lo,
                          uint64_t img_hi) {
    window = win, window_size = win_size, system_lo = sys_lo, system_hi = sys_hi, image_lo = img_lo, image_hi = img_hi;
    t0_ms = now_ms();
    period_s = env_int("HOS_MEM_REPORT", 0);
    trim_s = env_int("HOS_MEM_TRIM", 0);
    if (period_s < 0) period_s = 0;
    if (trim_s < 0) trim_s = 0;
    pageout_s = env_int("HOS_SHADER_PAGEOUT", 0);
    if (pageout_s < 0) pageout_s = 0;
    if (env_int("HOS_SHADER_PAGEOUT_BELOW_MB", 0) > 0)
        pageout_below = (uint64_t)env_int("HOS_SHADER_PAGEOUT_BELOW_MB", 0) << 20;
    heap_walk = env_int("HOS_MEM_REPORT_HEAPS", 0);   /* (also for hos_mem_report_now with the thread off) */
    heap_walk = heap_walk < 0 ? 0 : heap_walk > 2 ? 2 : heap_walk;
    heap_after_s = env_int("HOS_MEM_REPORT_HEAPS_AFTER", 30);
    if (heap_after_s < 0) heap_after_s = 0;
    if (!period_s && !trim_s && !pageout_s) return;
    const int step = env_int("HOS_MEM_REPORT_STEP_MB", 512);
    step_bytes = step > 0 ? (uint64_t)step << 20 : 0;
    if (period_s) {
        char walk[160] = "";
        if (heap_walk)
            snprintf(walk, sizeof walk, "; %s, from %d s on",
                     heap_walk == 1 ? "our heaps are walked (HOS_MEM_REPORT_HEAPS=1)"
                                    : "all heaps are read and walked, guarded (HOS_MEM_REPORT_HEAPS=2: a diagnosis run)",
                     heap_after_s);
        hos_log("mem: HOS_MEM_REPORT: a report every %d s and at each %d MB over the last reported peak%s", period_s,
                step > 0 ? step : 0, walk);
    }
    if (trim_s)
        hos_log("mem: HOS_MEM_TRIM: the working set is emptied once a load of 512 MB or more has settled for %d s",
                trim_s);
    if (pageout_s)
        hos_log("mem: HOS_SHADER_PAGEOUT: the shader code pool leaves the working set once a load of 512 MB or more has "
                "settled for %d s, when the PC has under %llu MB available (keep it out of timing and stall runs)",
                pageout_s, (unsigned long long)mb(pageout_below));
    HANDLE t = CreateThread(NULL, 256 << 10, monitor, NULL, STACK_SIZE_PARAM_IS_A_RESERVATION, NULL);
    if (t) {
        SetThreadDescription(t, L"mem report");
        CloseHandle(t);
    } else {
        hos_log("mem: the memory report thread could not start (error %lu)", GetLastError());
    }
}
