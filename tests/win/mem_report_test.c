/* host/win/mem_report.c without the game (tests/win/mem_report.py runs it):
     mem_report_test report: a fake guest window with pools of each kind, a private block, a heap block, a write-combined
                             block and a waiting thread, then one report; "truth:" lines say what was built
     mem_report_test thread: the switches as set by the caller; runs 4 s and grows the working set by 160 MB at 1 s
     mem_report_test trim:   grows the working set by 640 MB, then waits 9 s (the trim and its +5 s line)
     mem_report_test pageout: the shader pool (32 MB) committed and written page by page, then the 640 MB growth and a
                             6 s wait (HOS_SHADER_PAGEOUT: the page-out); "truth:" lines give the pool's resident MB as
                             the test counts them after the wait and after reading every byte back (unchanged or FAIL)
   In "report" the blocks are also tagged (hos_mem_tag: named only with HOS_MEM_REPORT set), one tag is taken back and one
   points into the guest window;
     mem_report_test tagfull: 20 private blocks of 9 MB with a tag each (the lists then take two lines) and 4100 tags in
                              one more block (the table keeps 4096), a report; then 10 of them untagged, one new tag, a
                              second report
     mem_report_test heaprace: the heap list mem_report.c reads (built with -DMEM_REPORT_HEAP_LIST=test_heap_list) gets
                              two more heaps: one that is gone (destroyed, its addresses then held without access, as a
                              driver's heap destroyed after GetProcessHeaps listed it) and a live one with a 3 MB block;
                              a report ("fixed"); then a thread makes and destroys heaps (8 alive, each with blocks, one of
                              2 MB now and then) while reports run back to back for 2.5 s ("race"); "result:" lines say
                              how many, whether the thread kept going and ended, and whether the process heap, the C
                              runtime's heap and the live heap can still be locked from another thread (none left
                              locked) */
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <malloc.h>
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <psapi.h>

void hos_mem_report_start(uint64_t window, uint64_t window_size, uint64_t system_lo, uint64_t system_hi,
                          uint64_t image_lo, uint64_t image_hi);
void hos_mem_report_now(const char *why);
void hos_mem_tag(const void *p, uint64_t size, const char *name);
void hos_mem_untag(const void *p);

static SRWLOCK out_lock = SRWLOCK_INIT;
void hos_log(const char *fmt, ...) {
    AcquireSRWLockExclusive(&out_lock);
    va_list ap;
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    printf("\n");
    fflush(stdout);
    ReleaseSRWLockExclusive(&out_lock);
}

#define MB (1ull << 20)
/* the fake guest window's layout (guest addresses): the system region, the image, then one pool of each kind */
enum { SYS = 0x01000000, IMG = 0x02000000, NOCPU = 0x04000000, SHADER = 0x08000000, PHYS = 0x0a000000,
       POOL = 0x0c000000, OTHER = 0x10000000 };
static const uint64_t pool_addr[] = {NOCPU, SHADER, PHYS, POOL, 0x20000000};
static const uint64_t pool_size[] = {64 * MB, 32 * MB, 32 * MB, 64 * MB, 16 * MB};
static const uint32_t pool_flags[] = {0x189, 0x64, 0x10c, 0x24, 0xa1};
int hos_nvn_pool_list(uint64_t *addr, uint64_t *size, uint32_t *flags, int max) {
    int n = 0;
    for (; n < 5 && n < max; n++) addr[n] = pool_addr[n], size[n] = pool_size[n], flags[n] = pool_flags[n];
    return n;
}
uint64_t hos_video_pool_bytes(void) { return 37 * MB; }

/* the heap list mem_report.c reads: the process's, plus the heaps "heaprace" adds */
DWORD test_heap_list(DWORD n, PHANDLE h);
static HANDLE extra[2];
static int nextra;
DWORD test_heap_list(DWORD n, PHANDLE h) {
    const DWORD got = GetProcessHeaps(n, h);
    if (got + nextra > n) return got + nextra;   /* (as GetProcessHeaps: too many, the count only) */
    for (int i = 0; i < nextra; i++) h[got + i] = extra[i];
    return got + nextra;
}
static volatile LONG churn_stop, churn_made;
static DWORD WINAPI churn(void *unused) {   /* heaps made and destroyed: 8 alive, the oldest destroyed for each new one */
    (void)unused;
    HANDLE live[8] = {0};
    for (unsigned i = 0; !churn_stop; i++) {
        HANDLE *slot = &live[i % 8];
        if (*slot) HeapDestroy(*slot);
        *slot = HeapCreate(0, 0, 0);
        if (!*slot) continue;
        for (int j = 0; j < 16; j++) HeapAlloc(*slot, 0, 64 + (SIZE_T)j * 100);
        HeapAlloc(*slot, 0, (i & 3) == 0 ? (SIZE_T)2 * MB : (SIZE_T)64 << 10);
        InterlockedIncrement(&churn_made);
    }
    for (int i = 0; i < 8; i++)
        if (live[i]) HeapDestroy(live[i]);
    return 0;
}
static DWORD WINAPI lock_probe(void *h) {
    if (!HeapLock((HANDLE)h)) return 1;
    HeapUnlock((HANDLE)h);
    return 0;
}
static void lock_free(HANDLE h, const char *what) {   /* (a heap the report left locked blocks the probe thread) */
    HANDLE t = CreateThread(NULL, 0, lock_probe, h, 0, NULL);
    const DWORD w = t ? WaitForSingleObject(t, 3000) : WAIT_FAILED;
    DWORD code = 1;
    if (w == WAIT_OBJECT_0) GetExitCodeThread(t, &code);
    printf("%s: %s %s\n", w == WAIT_OBJECT_0 && code == 0 ? "result" : "FAIL", what,
           w == WAIT_OBJECT_0 ? (code == 0 ? "can be locked from another thread" : "cannot be locked")
                              : "is still locked after 3 s");
}

static uint8_t *win;
/* commit `commit` bytes at guest address g and touch the first `touch` of them */
static void put(uint64_t g, uint64_t commit, uint64_t touch) {
    if (!VirtualAlloc(win + g, (SIZE_T)commit, MEM_COMMIT, PAGE_READWRITE)) {
        printf("FAIL commit %#llx\n", (unsigned long long)g);
        exit(2);
    }
    for (uint64_t o = 0; o < touch; o += 4096) win[g + o] = 1;
}
static uint8_t *block(uint64_t commit, uint64_t touch, DWORD prot) {
    uint8_t *p = (uint8_t *)VirtualAlloc(NULL, (SIZE_T)commit, MEM_RESERVE | MEM_COMMIT, prot);
    if (!p) {
        printf("FAIL block of %llu MB\n", (unsigned long long)(commit / MB));
        exit(2);
    }
    for (uint64_t o = 0; o < touch; o += 4096) p[o] = 1;
    return p;
}
/* MB of [p, p + n) in the working set, page by page */
static unsigned long long resident_mb(const uint8_t *p, uint64_t n) {
    static PSAPI_WORKING_SET_EX_INFORMATION q[8192];
    uint64_t pages = n / 4096, valid = 0;
    for (uint64_t at = 0; at < pages;) {
        const DWORD k = pages - at < 8192 ? (DWORD)(pages - at) : 8192;
        for (DWORD i = 0; i < k; i++) q[i].VirtualAddress = (void *)(p + (at + i) * 4096);
        if (!K32QueryWorkingSetEx(GetCurrentProcess(), q, k * (DWORD)sizeof q[0])) return ~0ull;
        for (DWORD i = 0; i < k; i++) valid += q[i].VirtualAttributes.Valid;
        at += k;
    }
    return (unsigned long long)(valid * 4096 / MB);
}
static uint8_t page_byte(uint64_t o) { return (uint8_t)(((o >> 12) & 0xff) ^ 0x5a); }
static volatile char *volatile deep_at;   /* (the array's address escapes: otherwise clang may not give it the stack) */
static DWORD WINAPI waiter(void *ev) {
    volatile char deep[2 << 20];   /* (a stack that has grown by 2 MB: the report counts in whole MB) */
    deep[0] = 1, deep[sizeof deep - 1] = 1;
    deep_at = deep;
    WaitForSingleObject((HANDLE)ev, INFINITE);
    return deep[0];
}

int main(int argc, char **argv) {
    const char *mode = argc > 1 ? argv[1] : "report";
    win = (uint8_t *)VirtualAlloc(NULL, 1ull << 30, MEM_RESERVE, PAGE_NOACCESS);
    if (!win) return 2;
    hos_mem_report_start((uint64_t)(uintptr_t)win, 1ull << 30, SYS, SYS + 16 * MB, IMG, IMG + 16 * MB);
    if (!strcmp(mode, "report")) {
        put(SYS, 16 * MB, 4 * MB);
        put(IMG, 16 * MB, 16 * MB);
        put(NOCPU, 64 * MB, 0);          /* (committed, never touched: as the renderer's imports leave them) */
        put(SHADER, 32 * MB, 8 * MB);
        put(PHYS, 32 * MB, 32 * MB);
        put(POOL, 48 * MB, 16 * MB);
        put(OTHER, 40 * MB, 24 * MB);
        printf("truth: guest nocpu-pools 64/0, shader-pool 32/8, physical-pools 32/32, other-pools 48/16, image 16/16, "
               "system 16/4, other 40/24\n");
        uint8_t *priv = block(96 * MB, 40 * MB, PAGE_READWRITE);
        uint8_t *wc = block(16 * MB, 8 * MB, PAGE_READWRITE | PAGE_WRITECOMBINE);
        uint8_t *heap = (uint8_t *)malloc(48 * MB);
        if (!heap) return 2;
        memset(heap, 1, 48 * MB);
        uint8_t *gone = block(24 * MB, 0, PAGE_READWRITE);
        printf("truth: private %#llx 96/40 rw\n", (unsigned long long)(uintptr_t)priv);
        printf("truth: private %#llx 16/8 rw+writecombine\n", (unsigned long long)(uintptr_t)wc);
        printf("truth: heapblock %#llx 48/48\n", (unsigned long long)(uintptr_t)heap);
        printf("truth: private %#llx 24/0 rw\n", (unsigned long long)(uintptr_t)gone);
        /* the tags (they name blocks only with HOS_MEM_REPORT set): one each, a second one in the write-combined block, one
           taken back, one in the guest window */
        hos_mem_tag(priv, 96 * MB, "test-private");
        hos_mem_tag(wc, 16 * MB, "test-wc");
        hos_mem_tag(wc + 4 * MB, 4 * MB, "test-wc-part");
        hos_mem_tag(heap, 48 * MB, "test heap");   /* (the space becomes "_" in the report) */
        hos_mem_tag(gone, 24 * MB, "test-gone");
        hos_mem_untag(gone);
        hos_mem_tag(win + OTHER, 1 * MB, "test-guest");
        printf("truth: named %#llx test-private 0, %#llx test-wc 1, %#llx test_heap 0, %#llx - 0\n",
               (unsigned long long)(uintptr_t)priv, (unsigned long long)(uintptr_t)wc,
               (unsigned long long)(uintptr_t)heap, (unsigned long long)(uintptr_t)gone);
        HANDLE ev = CreateEventW(NULL, TRUE, FALSE, NULL);
        HANDLE t = CreateThread(NULL, 4 << 20, waiter, ev, STACK_SIZE_PARAM_IS_A_RESERVATION, NULL);
        Sleep(200);
        hos_mem_report_now("test");
        SetEvent(ev);
        WaitForSingleObject(t, INFINITE);
        free(heap);
        return 0;
    }
    if (!strcmp(mode, "tagfull")) {
        for (int i = 0; i < 20; i++) {
            char name[24];
            snprintf(name, sizeof name, "test-continued-%02d", i);
            hos_mem_tag(block(9 * MB, 0, PAGE_READWRITE), 9 * MB, name);
        }
        uint8_t *many = block(8 * MB, 0, PAGE_READWRITE);
        for (int i = 0; i < 4100; i++) hos_mem_tag(many + (size_t)i * 64, 64, "test-many");
        printf("truth: many %#llx\n", (unsigned long long)(uintptr_t)many);
        hos_mem_report_now("full");
        for (int i = 0; i < 10; i++) hos_mem_untag(many + (size_t)i * 64);
        hos_mem_tag(many + 8, 32, "test-after");   /* (smaller: the block keeps the name test-many) */
        hos_mem_report_now("after");
        return 0;
    }
    if (!strcmp(mode, "heaprace")) {
        HANDLE g = HeapCreate(0, 0, 0);
        if (!g || !HeapDestroy(g)) return 2;
        void *hold = VirtualAlloc(g, 64 << 10, MEM_RESERVE, PAGE_NOACCESS);   /* (nothing else takes its addresses) */
        HANDLE live = HeapCreate(0, 0, 0);
        if (!live || !HeapAlloc(live, 0, 3 * MB)) return 2;
        for (int j = 0; j < 32; j++) HeapAlloc(live, 0, 256);
        extra[0] = g, extra[1] = live, nextra = 2;
        printf("truth: a gone heap at %#llx (its addresses held: %s), a live heap at %#llx with a 3 MB block\n",
               (unsigned long long)(uintptr_t)g, hold ? "yes" : "no", (unsigned long long)(uintptr_t)live);
        fflush(stdout);
        hos_mem_report_now("fixed");
        HANDLE t = CreateThread(NULL, 0, churn, NULL, 0, NULL);
        if (!t) return 2;
        Sleep(50);
        const LONG made0 = churn_made;
        const ULONGLONG until = GetTickCount64() + 2500;
        int n = 0;
        while (GetTickCount64() < until) hos_mem_report_now("race"), n++;
        const LONG made1 = churn_made;
        Sleep(200);
        const LONG made2 = churn_made;
        churn_stop = 1;
        const DWORD w = WaitForSingleObject(t, 5000);
        printf("result: %d reports while %ld heaps were made and destroyed; %ld more in the 200 ms after; the thread %s\n",
               n, (long)(made1 - made0), (long)(made2 - made1), w == WAIT_OBJECT_0 ? "ended" : "did NOT end");
        if (w != WAIT_OBJECT_0) printf("FAIL: the heap thread is stuck\n");
        lock_free(GetProcessHeap(), "the process heap");
        lock_free((HANDLE)_get_heap_handle(), "the C runtime's heap");
        lock_free(live, "the test's live heap");
        fflush(stdout);
        return 0;
    }
    if (!strcmp(mode, "thread")) {
        Sleep(1000);
        put(OTHER, 160 * MB, 160 * MB);
        printf("truth: grew 160 MB\n");
        fflush(stdout);
        Sleep(3200);
        return 0;
    }
    if (!strcmp(mode, "trim")) {
        Sleep(300);
        uint8_t *p = block(640 * MB, 640 * MB, PAGE_READWRITE);
        printf("truth: grew 640 MB at %p\n", (void *)p);
        fflush(stdout);
        Sleep(9000);
        return 0;
    }
    if (!strcmp(mode, "pageout")) {
        put(SHADER, 32 * MB, 0);
        for (uint64_t o = 0; o < 32 * MB; o += 4096) memset(win + SHADER + o, page_byte(o), 4096);
        printf("truth: shader pool 32 MB committed and written, %llu MB resident\n", resident_mb(win + SHADER, 32 * MB));
        fflush(stdout);
        Sleep(300);
        uint8_t *p = block(640 * MB, 640 * MB, PAGE_READWRITE);
        printf("truth: grew 640 MB at %p\n", (void *)p);
        fflush(stdout);
        Sleep(6000);
        printf("truth: shader pool %llu MB resident after the wait\n", resident_mb(win + SHADER, 32 * MB));
        uint64_t bad = 0;
        for (uint64_t o = 0; o < 32 * MB; o++) bad += win[SHADER + o] != page_byte(o);
        if (bad)
            printf("FAIL: %llu bytes of the shader pool changed\n", (unsigned long long)bad);
        else
            printf("truth: the shader pool's 32 MB read back unchanged\n");
        printf("truth: shader pool %llu MB resident after reading it\n", resident_mb(win + SHADER, 32 * MB));
        fflush(stdout);
        return 0;
    }
    printf("FAIL unknown mode %s\n", mode);
    return 2;
}
