/* (afterglow) Write-mark counting and audit hooks (compiled in only when A64_MARK_COUNT or A64_MARK_AUDIT is defined).
   Measurement only: never a timing build. Empty in every other build. */
#include "hos.h"
#if (defined(A64_MARK_COUNT) || defined(A64_MARK_AUDIT)) && defined(A64_DIRTY_AT) && defined(_WIN32)
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

int hos_gpu_guest_ranges_exact(uint64_t (*out)[2], int max);   /* nvdrv.c */
extern volatile LONG64 hos_present_count;                      /* display.c */

/* ---- which pages the GPU sees: bit 0 a mapping or pool, bit 1 a capture range of the renderer ------------------- */
#define MAX_RANGES 8192
static uint8_t cls[A64_DIRTY_PAGES];
static uint64_t have[2][MAX_RANGES][2];
static int nhave[2];
static SRWLOCK cls_lock = SRWLOCK_INIT;
static void audit_new_page(uint64_t p);
static void cls_set(int bit, const uint64_t (*r)[2], int n) {
    if (n > MAX_RANGES) n = MAX_RANGES;
    if (n == nhave[bit] && !memcmp(r, have[bit], (size_t)n * sizeof *r)) return;
    AcquireSRWLockExclusive(&cls_lock);
    const uint8_t m = (uint8_t)(1 << bit);
    for (int i = 0; i < nhave[bit]; i++)   /* (out: bit 2 remembers the pages that had it) */
        for (uint64_t p = have[bit][i][0] >> 12; p < (have[bit][i][1] + 4095) >> 12 && p < A64_DIRTY_PAGES; p++)
            if (cls[p] & m) cls[p] = (uint8_t)((cls[p] & ~m) | 4);
    for (int i = 0; i < n; i++)
        for (uint64_t p = r[i][0] >> 12; p < (r[i][1] + 4095) >> 12 && p < A64_DIRTY_PAGES; p++) {
            if (!bit && !(cls[p] & 4)) audit_new_page(p);   /* (GPU-visible from now on) */
            cls[p] |= m;
        }
    for (int i = 0; i < nhave[bit]; i++)
        for (uint64_t p = have[bit][i][0] >> 12; p < (have[bit][i][1] + 4095) >> 12 && p < A64_DIRTY_PAGES; p++)
            cls[p] &= (uint8_t)~4;
    memcpy(have[bit], r, (size_t)n * sizeof *r);
    nhave[bit] = n;
    ReleaseSRWLockExclusive(&cls_lock);
}

static uint32_t now_ms(void) {
    static int64_t t0;
    const int64_t t = hos_now_ns();
    if (!t0) t0 = t;
    return (uint32_t)((t - t0) / 1000000);
}
static uint32_t rva_of(const void *pc) {
    static uintptr_t base;
    if (!base) base = (uintptr_t)GetModuleHandleW(NULL);
    return (uint32_t)((uintptr_t)pc - base);
}
static const char *dump_path(const char *name, char *buf, size_t n) {
    const char *dir = getenv("HOS_MARKS_DIR");
    snprintf(buf, n, "%s%s%s", dir ? dir : "", dir ? "\\" : "", name);
    return buf;
}
/* (a file is written beside its name and renamed over it: a killed game leaves the last whole one) */
static FILE *dump_open(const char *name, char *tmp, size_t n) {
    char path[600];
    snprintf(tmp, n, "%s.tmp", dump_path(name, path, sizeof path));
    return fopen(tmp, "w");
}
static void dump_close(FILE *f, const char *name, const char *tmp) {
    char path[600];
    fclose(f);
    MoveFileExA(tmp, dump_path(name, path, sizeof path), MOVEFILE_REPLACE_EXISTING);
}

/* ---- a table of host return addresses (a store site in a lifted function), with two counts each ----------------- */
#define SITES (1u << 18)
typedef struct { volatile LONG64 pc; volatile LONG64 a, b; uint32_t first_ms; uint32_t page; } Site;
static Site *site_at(Site *tab, volatile LONG *n, const void *pc) {
    uint32_t i = (uint32_t)(((uintptr_t)pc * 0x9E3779B97F4A7C15ull) >> 46) & (SITES - 1);
    for (uint32_t k = 0; k < SITES; k++, i = (i + 1) & (SITES - 1)) {
        LONG64 v = tab[i].pc;
        if (v == (LONG64)(uintptr_t)pc) return &tab[i];
        if (!v) {
            v = InterlockedCompareExchange64(&tab[i].pc, (LONG64)(uintptr_t)pc, 0);
            if (!v) {
                tab[i].first_ms = now_ms();
                InterlockedIncrement(n);
                return &tab[i];
            }
            if (v == (LONG64)(uintptr_t)pc) return &tab[i];
        }
    }
    return NULL;
}
static void sites_dump(const char *name, const char *what, Site *tab, LONG n, int rva) {
    char tmp[640];
    FILE *f = dump_open(name, tmp, sizeof tmp);
    if (!f) return;
    fprintf(f, "# %s: %ld entries after %u ms, %lld presents; columns: %s first_ms %s first_guest_page\n", name, n,
            now_ms(), (long long)hos_present_count, rva ? "rva" : "function", what);
    for (uint32_t i = 0; i < SITES; i++)
        if (tab[i].pc) fprintf(f, "%08x %u %lld %lld %x\n", rva ? rva_of((void *)(uintptr_t)tab[i].pc)
                               : (uint32_t)tab[i].pc, tab[i].first_ms, (long long)tab[i].a, (long long)tab[i].b, tab[i].page);
    dump_close(f, name, tmp);
}
static int secs(void) {
    const char *v = getenv("HOS_MARKS_SECS");
    return v && atoi(v) > 0 ? atoi(v) : 30;
}

#if defined(A64_MARK_COUNT)
/* ---- counting: marked stores a thread, the share in GPU-visible pages, who stores there, table lines shared ----- */
typedef struct { uint64_t stores, gpu, cap, sum_moves, page_moves, last[5]; char name[32]; } Thr;
static Thr thr[256];
static volatile LONG nthr, nwriters, started;
static _Thread_local Thr *me;
static Site writers[SITES];
static uint8_t sum_owner[A64_DIRTY_PAGES >> 12], page_owner[A64_DIRTY_PAGES >> 6];   /* (one entry a 64-byte line) */
static uint32_t sum_frame[A64_DIRTY_PAGES >> 12];
static uint8_t sum_first[A64_DIRTY_PAGES >> 12];
static volatile LONG64 sum_touched, sum_shared;
/* every marked store site that ran, hit or not: a bit per 4 bytes of the exe (marks_ran.txt, for marks_keep.py --ran) */
#define RAN_BITS (1u << 28)
static uint8_t ran[RAN_BITS >> 3];
static volatile LONG ran_n, ran_past;

static void ran_dump(void) {
    char tmp[640];
    FILE *f = dump_open("marks_ran.txt", tmp, sizeof tmp);
    if (!f) return;
    fprintf(f, "# marks_ran.txt: %ld marked store sites ran (%ld past the table) after %u ms; column: rva\n", ran_n,
            ran_past, now_ms());
    for (uint32_t i = 0; i < RAN_BITS >> 3; i++)
        for (uint32_t b = ran[i]; b; b &= b - 1) fprintf(f, "%08x\n", (i << 3 | (uint32_t)__builtin_ctz(b)) << 2);
    dump_close(f, "marks_ran.txt", tmp);
}

static void count_report(void) {
    static LONG64 frame0, touched0, shared0;
    static LONG writers0;
    const LONG64 frame = hos_present_count, fr = frame - frame0 > 0 ? frame - frame0 : 1;
    uint64_t tot[5] = {0};
    const int n = nthr < 256 ? nthr : 256;
    for (int i = 0; i < n; i++) {
        Thr *t = &thr[i];
        const uint64_t v[5] = {t->stores, t->gpu, t->cap, t->sum_moves, t->page_moves};
        uint64_t d[5];
        for (int k = 0; k < 5; k++) d[k] = v[k] - t->last[k], t->last[k] = v[k], tot[k] += d[k];
        if (d[0] / (uint64_t)fr >= 100)
            hos_log("marks:   %-24s stores a frame %llu, in GPU pages %llu, in capture ranges %llu, summary-line "
                    "moves %llu, page-line moves %llu", t->name, (unsigned long long)(d[0] / fr),
                    (unsigned long long)(d[1] / fr), (unsigned long long)(d[2] / fr), (unsigned long long)(d[3] / fr),
                    (unsigned long long)(d[4] / fr));
    }
    hos_log("marks: %lld presents: marked stores a frame %llu, in GPU pages %llu (%.2f%%), in capture ranges %llu "
            "(%.2f%%); summary lines a frame: written %lld, by 2+ threads %lld, owner moves %llu; page-line moves %llu; "
            "writer sites %ld (%ld new), sites that ran %ld", (long long)fr, (unsigned long long)(tot[0] / fr),
            (unsigned long long)(tot[1] / fr), tot[0] ? 100.0 * (double)tot[1] / (double)tot[0] : 0.0,
            (unsigned long long)(tot[2] / fr), tot[0] ? 100.0 * (double)tot[2] / (double)tot[0] : 0.0,
            (long long)((sum_touched - touched0) / fr), (long long)((sum_shared - shared0) / fr),
            (unsigned long long)(tot[3] / fr), (unsigned long long)(tot[4] / fr), nwriters, nwriters - writers0, ran_n);
    frame0 = frame, touched0 = sum_touched, shared0 = sum_shared, writers0 = nwriters;
    sites_dump("marks_writers.txt", "stores_in_gpu_pages of_those_in_capture_ranges", writers, nwriters, 1);
    static int turn;
    if (turn++ % 4 == 3) ran_dump();   /* (a few MB: every fourth report and at exit) */
}
static void count_exit(void) { count_report(); ran_dump(); }
static DWORD WINAPI count_thread(void *p) {
    (void)p;
    for (;;) { Sleep((DWORD)secs() * 1000); count_report(); }
    return 0;
}
static Thr *self_thr(void) {
    if (!InterlockedCompareExchange(&started, 1, 0)) {
        hos_log("marks: A64_MARK_COUNT build: marked stores are counted (marks: lines, marks_writers.txt); not for timing");
        atexit(count_exit);
        CloseHandle(CreateThread(NULL, 0, count_thread, NULL, 0, NULL));
    }
    const LONG i = InterlockedIncrement(&nthr) - 1;
    Thr *t = &thr[i < 250 ? i : 249];   /* (past 250 threads the rest share one line; 255 means "several") */
    HosThread *h = hos_self();
    snprintf(t->name, sizeof t->name, "%s", h ? hos_thread_name(h) : "host thread");
    return me = t;
}
__attribute__((noinline)) void a64_mark_count(uint64_t a, uint32_t n) {
    Thr *t = me ? me : self_thr();
    const uint64_t p = A64_DIRTY_AT(a), q = A64_DIRTY_AT(a + n - 1);
    const uint8_t id = (uint8_t)(t - thr + 1), k = (uint8_t)((cls[p] | cls[q]) & 3);
    t->stores++;
    const uint32_t r = rva_of(__builtin_return_address(0)) >> 2;
    if (r >= RAN_BITS) ran_past = 1;
    else if (!(ran[r >> 3] >> (r & 7) & 1)) {
        __atomic_fetch_or(&ran[r >> 3], (uint8_t)(1 << (r & 7)), __ATOMIC_RELAXED);
        InterlockedIncrement(&ran_n);
    }
    if (k) {
        Site *s = site_at(writers, &nwriters, __builtin_return_address(0));
        t->gpu += k & 1, t->cap += k >> 1;
        if (s) {
            if (!s->page) s->page = (uint32_t)p;
            if (k & 1) InterlockedIncrement64(&s->a);
            if (k & 2) InterlockedIncrement64(&s->b);
        }
    }
    if (page_owner[p >> 6] != id) page_owner[p >> 6] = id, t->page_moves++;
    if (page_owner[q >> 6] != id) page_owner[q >> 6] = id, t->page_moves++;
    const uint64_t line = q >> 12;   /* (a64_dirty_sum[q >> 6]: 64 of its bytes a line) */
    if (sum_owner[line] != id) sum_owner[line] = id, t->sum_moves++;
    const uint32_t f = (uint32_t)hos_present_count;
    if (sum_frame[line] != f) sum_frame[line] = f, sum_first[line] = id, InterlockedIncrement64(&sum_touched);
    else if (sum_first[line] != id && sum_first[line] != 255) sum_first[line] = 255, InterlockedIncrement64(&sum_shared);
}
#else
void a64_mark_count(uint64_t a, uint32_t n) { (void)a, (void)n; }
#endif

#if defined(A64_MARK_AUDIT)
/* ---- audit: the stores of functions off the keep-list mark this table; a scan of the renderer's finds the pages
   among them that the GPU sees. `missed`: the main table had no mark for the page at that scan. ------------------- */
static uint8_t audit[A64_DIRTY_PAGES];
#define WHO (1u << 22)
static volatile LONG64 who[WHO];   /* (page << 32 | the function of the last such store into it, by page hash) */
static Site found[SITES];
static volatile LONG nfound, audit_started, logged;
static volatile LONG64 audit_stores, audit_pages, audit_missed, audit_unknown, audit_before_visible;

static void audit_report(void) {
    hos_log("marks-audit: unmarked stores %lld; GPU-visible pages they wrote %lld, of those with no mark in the main "
            "table %lld, writer not known %lld; %ld functions (marks_audit.txt); pages written before they were "
            "GPU-visible, not reported: %lld", (long long)audit_stores, (long long)audit_pages, (long long)audit_missed,
            (long long)audit_unknown, nfound, (long long)audit_before_visible);
    sites_dump("marks_audit.txt", "gpu_pages_written of_those_missed", found, nfound, 0);
}
static DWORD WINAPI audit_thread(void *p) {
    (void)p;
    for (;;) { Sleep((DWORD)secs() * 1000); audit_report(); }
    return 0;
}
static void audit_new_page(uint64_t p) {
    if (audit[p] && __atomic_exchange_n(&audit[p], 0, __ATOMIC_ACQUIRE)) InterlockedIncrement64(&audit_before_visible);
}
void a64_mark_audit(uint64_t a, uint32_t n, uint32_t fn) {
    if (!audit_started && !InterlockedCompareExchange(&audit_started, 1, 0)) {
        hos_log("marks-audit: A64_MARK_AUDIT build: stores of functions off the keep-list are checked; not for timing");
        atexit(audit_report);
        CloseHandle(CreateThread(NULL, 0, audit_thread, NULL, 0, NULL));
    }
    const uint64_t p = A64_DIRTY_AT(a), q = A64_DIRTY_AT(a + n - 1);
    const LONG64 w = (LONG64)(p << 32 | fn);
    InterlockedIncrement64(&audit_stores);
    who[(p * 0x9E3779B1u) >> 10 & (WHO - 1)] = w;
    __atomic_store_n(&audit[p], 1, __ATOMIC_RELEASE);
    if (q != p) {
        who[(q * 0x9E3779B1u) >> 10 & (WHO - 1)] = (LONG64)(q << 32 | (uint32_t)w);
        __atomic_store_n(&audit[q], 1, __ATOMIC_RELEASE);
    }
}
static void audit_scan(const uint64_t (*r)[2], int n, const char *scan) {
    for (int i = 0; i < n; i++) {
        uint64_t p1 = (r[i][1] + 4095) >> 12;
        if (p1 > A64_DIRTY_PAGES) p1 = A64_DIRTY_PAGES;
        for (uint64_t p = r[i][0] >> 12; p < p1; p++) {
            if (!(p & 31) && p + 32 <= p1) {
                uint64_t w[4];
                memcpy(w, &audit[p], 32);
                if (!(w[0] | w[1] | w[2] | w[3])) { p += 31; continue; }
            }
            if (!audit[p] || !__atomic_exchange_n(&audit[p], 0, __ATOMIC_ACQUIRE)) continue;
            if (!(cls[p] & 1)) continue;   /* (heap between two pools: scanned, not GPU memory) */
            const int missed = !__atomic_load_n(&a64_dirty[p], __ATOMIC_RELAXED);
            const LONG64 w = who[(p * 0x9E3779B1u) >> 10 & (WHO - 1)];
            const int known = (uint64_t)w >> 32 == p;
            InterlockedIncrement64(&audit_pages);
            if (missed) InterlockedIncrement64(&audit_missed);
            if (!known) InterlockedIncrement64(&audit_unknown);
            Site *s = site_at(found, &nfound, (void *)(uintptr_t)(known ? (uint32_t)w : 1));   /* (1: not known) */
            if (s) {
                if (!s->page) s->page = (uint32_t)p;
                InterlockedIncrement64(&s->a);
                if (missed) InterlockedIncrement64(&s->b);
            }
            if (InterlockedIncrement(&logged) <= 64)
                hos_log("marks-audit: %s: guest page %#llx written by a function off the keep-list (f_%08x%s), "
                        "%s", scan, (unsigned long long)p << 12, known ? (uint32_t)w : 0, known ? "" : ": not known",
                        missed ? "NO MARK in the main table: the renderer would not have seen it" : "main table marked too");
        }
    }
}
#else
static void audit_new_page(uint64_t p) { (void)p; }
void a64_mark_audit(uint64_t a, uint32_t n, uint32_t fn) { (void)a, (void)n, (void)fn; }
#endif

/* rx_backend.c, before each scan of the marks: full = the whole collection, else the renderer's capture ranges */
void hos_marks_scan(const uint64_t (*ranges)[2], int n, int full) {
    static uint64_t (*exact)[2];
    if (full) {
        if (!exact) exact = malloc(sizeof *exact * MAX_RANGES);
        cls_set(0, exact, hos_gpu_guest_ranges_exact(exact, MAX_RANGES));
    } else {
        cls_set(1, ranges, n);
    }
#if defined(A64_MARK_AUDIT)
    audit_scan(ranges, n, full ? "collection" : "capture");
#endif
}
#else
#include <stdint.h>
/* (a header from --patch-marks declares these for every build; only the count and audit builds call them) */
void a64_mark_count(uint64_t a, uint32_t n) { (void)a, (void)n; }
void a64_mark_audit(uint64_t a, uint32_t n, uint32_t fn) { (void)a, (void)n, (void)fn; }
#endif
