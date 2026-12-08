/* HOS_IMAGE_FILEVIEW (host/win/image_view.c) without the game (tests/win/image_view.py runs it):
     image_view_test <image file> view       the image both ways into two windows (the image at 2 GB, as the game's):
                                             read whole (hos_main.c's path: commit, fread) and as the copy-on-write view
                                             plus the read tail; the windows compared byte for byte and by page state;
                                             then on the view: pages read stay the file's (shared), a written data page
                                             becomes this process's own and only that page, a read into a page by the
                                             kernel (ReadFile, as host file I/O into a guest buffer) does the same, the
                                             file never changes, the window around the view commits as before
     image_view_test <image file> fallback   the switch set but the view impossible (a file under 64 KB): nothing reserved
     image_view_test <image file> off        the switch unset and 0: nothing reserved
   Lines: "ok <check>", "FAIL <check>: why", "info ...". */
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <psapi.h>

int hos_image_view_reserve(const char *path, uint8_t *window, uint64_t window_size, uint64_t image_off);
int hos_image_view_finish(const char *path, uint8_t *window, uint64_t image_off, size_t *n);
extern uint64_t hos_image_view_lo, hos_image_view_hi;

void hos_log(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    printf("log: ");
    vprintf(fmt, ap);
    va_end(ap);
    printf("\n");
    fflush(stdout);
}

static int fails;
static void check(const char *name, int ok, const char *fmt, ...) {
    if (ok) {
        printf("ok %s\n", name);
    } else {
        va_list ap;
        va_start(ap, fmt);
        printf("FAIL %s: ", name);
        vprintf(fmt, ap);
        va_end(ap);
        printf("\n");
        fails++;
    }
    fflush(stdout);
}

#define IMAGE_OFF 0x80000000ull   /* (the game's image address) */
#define GRAN 0x10000ull
static uint64_t window_size;

/* a free range of window_size bytes (reserved and released: the view needs a fixed address) */
static uint8_t *free_range(void) {
    uint8_t *p = (uint8_t *)VirtualAlloc(NULL, (SIZE_T)window_size, MEM_RESERVE, PAGE_NOACCESS);
    if (p) VirtualFree(p, 0, MEM_RELEASE);
    return p;
}

static long long file_size_of(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    _fseeki64(f, 0, SEEK_END);
    const long long n = _ftelli64(f);
    fclose(f);
    return n;
}

/* hos_main.c's read path: the file's size committed (64 KB granules) and read whole */
static size_t load_read(const char *path, uint8_t *window) {
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    _fseeki64(f, 0, SEEK_END);
    const long long file_size = _ftelli64(f);
    _fseeki64(f, 0, SEEK_SET);
    size_t n = 0;
    if (file_size > 0) {
        const uint64_t lo = IMAGE_OFF & ~0xFFFFULL, hi = (IMAGE_OFF + (uint64_t)file_size + 0xFFFF) & ~0xFFFFULL;
        if (VirtualAlloc(window + lo, (SIZE_T)(hi - lo), MEM_COMMIT, PAGE_READWRITE))
            n = fread(window + IMAGE_OFF, 1, (size_t)file_size, f);
    }
    fclose(f);
    return n;
}

static DWORD state_at(const uint8_t *p, MEMORY_BASIC_INFORMATION *mi) {
    memset(mi, 0, sizeof *mi);
    if (VirtualQuery(p, mi, sizeof *mi) != sizeof *mi) return 0;
    return mi->State;
}

/* the working set's record of one page: valid (resident), shared (another process could have the same page) */
static int page_shared(const void *p, int *valid) {
    PSAPI_WORKING_SET_EX_INFORMATION w;
    memset(&w, 0, sizeof w);
    w.VirtualAddress = (PVOID)p;
    if (!QueryWorkingSetEx(GetCurrentProcess(), &w, sizeof w)) return -1;
    *valid = (int)w.VirtualAttributes.Valid;
    return (int)w.VirtualAttributes.Shared;
}

static int read_file_at(const char *path, uint64_t off, void *out, size_t n) {
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    _fseeki64(f, (long long)off, SEEK_SET);
    const size_t got = fread(out, 1, n, f);
    fclose(f);
    return got == n;
}

static int run_view(const char *path) {
    const long long size = file_size_of(path);
    if (size <= 0) {
        check("the image file", 0, "%s: cannot read its size", path);
        return 1;
    }
    const uint64_t round = ((uint64_t)size + GRAN - 1) & ~(GRAN - 1), view_bytes = (uint64_t)size & ~(GRAN - 1);
    window_size = (IMAGE_OFF + round + (1ull << 30)) & ~((1ull << 30) - 1);
    printf("info image %.1f MB (%llu bytes): %llu MB in the view, %llu bytes read after it; windows of %llu MB\n",
           size / 1048576.0, (unsigned long long)size, (unsigned long long)(view_bytes >> 20),
           (unsigned long long)(size - view_bytes), (unsigned long long)(window_size >> 20));

    /* A: as the game reads it today */
    uint8_t *a = (uint8_t *)VirtualAlloc(NULL, (SIZE_T)window_size, MEM_RESERVE, PAGE_NOACCESS);
    if (!a) {
        check("window A reserved", 0, "error %lu", GetLastError());
        return 1;
    }
    const size_t na = load_read(path, a);
    check("read path: the whole file in place", na == (size_t)size, "%zu of %lld bytes", na, size);

    /* B: the view */
    _putenv("HOS_IMAGE_FILEVIEW=1");
    uint8_t *b = free_range();
    const int reserved = b && hos_image_view_reserve(path, b, window_size, IMAGE_OFF);
    check("view path: the window reserved around the view", reserved, "the view was not made");
    if (!reserved) return 1;
    check("view path: the view's bounds", hos_image_view_lo == IMAGE_OFF && hos_image_view_hi == IMAGE_OFF + view_bytes,
          "%#llx..%#llx", (unsigned long long)hos_image_view_lo, (unsigned long long)hos_image_view_hi);
    size_t nb = 0;
    const int finished = hos_image_view_finish(path, b, IMAGE_OFF, &nb);
    check("view path: the whole file in place (view + the last part read)", finished && nb == (size_t)size,
          "finish %d, %zu of %lld bytes", finished, nb, size);

    /* (1) byte for byte, and the same page states around the image */
    int same = memcmp(a + IMAGE_OFF, b + IMAGE_OFF, (size_t)size) == 0;
    uint64_t first_diff = 0;
    if (!same)
        for (uint64_t i = 0; i < (uint64_t)size; i++)
            if (a[IMAGE_OFF + i] != b[IMAGE_OFF + i]) {
                first_diff = i;
                break;
            }
    check("the image's bytes are the same both ways", same, "first difference at image offset %#llx",
          (unsigned long long)first_diff);
    int zero_tail = 1;
    for (uint64_t i = (uint64_t)size; i < round; i++)
        if (a[IMAGE_OFF + i] || b[IMAGE_OFF + i]) zero_tail = 0;
    check("after the file's end to its 64 KB granule: zero both ways", zero_tail, "a nonzero byte");
    MEMORY_BASIC_INFORMATION ma, mb;
    const uint64_t probes[] = {IMAGE_OFF - GRAN, IMAGE_OFF, IMAGE_OFF + view_bytes / 2, round - GRAN + IMAGE_OFF,
                               IMAGE_OFF + round, IMAGE_OFF + round + 7 * GRAN, 0x1000000};
    for (size_t i = 0; i < sizeof probes / sizeof probes[0]; i++) {
        const DWORD sa = state_at(a + probes[i], &ma), sb = state_at(b + probes[i], &mb);
        char name[96];
        snprintf(name, sizeof name, "page state at guest %#llx the same both ways", (unsigned long long)probes[i]);
        check(name, sa == sb, "read %#lx, view %#lx", sa, sb);
    }

    /* the view: pages read stay the file's */
    uint8_t *mid = b + IMAGE_OFF + (view_bytes / 2 & ~0xFFFull);
    volatile uint8_t sink = mid[0];
    (void)sink;
    state_at(mid, &mb);
    check("a page read in the view: mapped, copy-on-write", mb.Type == MEM_MAPPED && mb.Protect == PAGE_WRITECOPY,
          "type %#lx protect %#lx", mb.Type, mb.Protect);
    int valid = 0;
    int sh = page_shared(mid, &valid);
    check("a page read in the view: resident and shared (the file's page)", valid && sh == 1, "valid %d shared %d", valid,
          sh);
    uint8_t *ra = a + IMAGE_OFF + (view_bytes / 2 & ~0xFFFull);
    sink = ra[0];
    sh = page_shared(ra, &valid);
    check("the same page read whole (today's path): resident and not shared", valid && sh == 0, "valid %d shared %d",
          valid, sh);

    /* (2) write then read on a data page (a page past the middle: a different one from the page above) */
    if (view_bytes >= 4 * 4096) {
        const uint64_t off = (view_bytes / 2 & ~0xFFFull) + 2 * 4096;
        uint8_t *p = b + IMAGE_OFF + off;
        uint8_t before[4096], file_page[4096], pattern[4096];
        memcpy(before, p, sizeof before);
        for (int i = 0; i < 4096; i++) pattern[i] = (uint8_t)(i * 7 + 1) ^ before[i];
        memcpy(p, pattern, sizeof pattern);
        check("write then read on a data page: the written bytes read back", memcmp(p, pattern, sizeof pattern) == 0,
              "they do not");
        state_at(p, &mb);
        check("the written page is this process's own now (read-write)", mb.Protect == PAGE_READWRITE,
              "protect %#lx", mb.Protect);
        sh = page_shared(p, &valid);
        check("the written page is not shared", valid && sh == 0, "valid %d shared %d", valid, sh);
        sink = p[-4096], sink = p[4096];
        state_at(p - 4096, &mb);
        const DWORD below_prot = mb.Protect;
        state_at(p + 4096, &mb);
        check("the pages on both sides are still copy-on-write", below_prot == PAGE_WRITECOPY &&
              mb.Protect == PAGE_WRITECOPY, "protect %#lx / %#lx", below_prot, mb.Protect);
        int v1 = 0, v2 = 0;
        const int s1 = page_shared(p - 4096, &v1), s2 = page_shared(p + 4096, &v2);
        check("the pages on both sides are still shared", s1 == 1 && s2 == 1, "shared %d / %d", s1, s2);
        check("the file is unchanged under the written page",
              read_file_at(path, off, file_page, sizeof file_page) && memcmp(file_page, before, sizeof before) == 0,
              "the file's bytes differ");
        HANDLE fh = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, NULL, OPEN_EXISTING, 0, NULL);
        HANDLE sec = fh != INVALID_HANDLE_VALUE ? CreateFileMappingA(fh, NULL, PAGE_READONLY, 0, 0, NULL) : NULL;
        const uint8_t *other = sec ? (const uint8_t *)MapViewOfFile(sec, FILE_MAP_READ, 0, 0, 0) : NULL;
        check("another view of the file still has the original bytes", other && memcmp(other + off, before, 4096) == 0,
              "it does not");
        if (other) UnmapViewOfFile(other);
        if (sec) CloseHandle(sec);
        if (fh != INVALID_HANDLE_VALUE) CloseHandle(fh);
        memcpy(p, before, sizeof before);
        check("a second write to the same page reads back", memcmp(p, before, sizeof before) == 0, "it does not");
    }

    /* a read by the kernel into a page of the view (host file I/O into a buffer in the image) */
    if (view_bytes >= 8 * 4096) {
        const uint64_t off = (view_bytes / 2 & ~0xFFFull) + 5 * 4096;
        uint8_t *p = b + IMAGE_OFF + off;
        uint8_t before[4096], data[4096], file_page[4096];
        memcpy(before, p, sizeof before);
        for (int i = 0; i < 4096; i++) data[i] = (uint8_t)(255 - i) ^ before[i];
        char tmp[MAX_PATH];
        snprintf(tmp, sizeof tmp, "image_view_io.tmp");   /* (in the current folder: the test's own) */
        FILE *t = fopen(tmp, "wb");
        int wrote = t && fwrite(data, 1, sizeof data, t) == sizeof data;
        if (t) fclose(t);
        HANDLE h = CreateFileA(tmp, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
        DWORD got = 0;
        const BOOL rd = h != INVALID_HANDLE_VALUE && ReadFile(h, p, 4096, &got, NULL);
        const DWORD err = GetLastError();
        if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
        DeleteFileA(tmp);
        check("ReadFile into a page of the view", wrote && rd && got == 4096 && memcmp(p, data, sizeof data) == 0,
              "wrote %d, ReadFile %d (error %lu), %lu bytes", wrote, (int)rd, rd ? 0ul : err, got);
        state_at(p, &mb);
        sh = page_shared(p, &valid);
        check("that page is this process's own now", mb.Protect == PAGE_READWRITE && sh == 0, "protect %#lx shared %d",
              mb.Protect, sh);
        check("the file is unchanged under it",
              read_file_at(path, off, file_page, sizeof file_page) && memcmp(file_page, before, sizeof before) == 0,
              "the file's bytes differ");
    }

    /* the window around the view commits as before (commit_on_touch / hos_commit: 64 KB at a time) */
    check("a granule below the image commits", VirtualAlloc(b + IMAGE_OFF - GRAN, (SIZE_T)GRAN, MEM_COMMIT,
                                                             PAGE_READWRITE) != NULL, "error %lu", GetLastError());
    check("a granule above the image commits", VirtualAlloc(b + IMAGE_OFF + round + 3 * GRAN, (SIZE_T)GRAN, MEM_COMMIT,
                                                             PAGE_READWRITE) != NULL, "error %lu", GetLastError());
    b[IMAGE_OFF - GRAN] = 1, b[IMAGE_OFF + round + 3 * GRAN] = 1;
    const int recommit = VirtualAlloc(b + IMAGE_OFF, (SIZE_T)GRAN, MEM_COMMIT, PAGE_READWRITE) != NULL;
    printf("info committing a granule of the view again: %s (hos_commit commits around the view)\n",
           recommit ? "accepted" : "refused");

    /* the files' handles are closed: the view alone holds the file. A rename over it is refused while it is mapped */
    printf("info the guest window is %s at its start (an allocation of its own below the image)\n",
           state_at(b, &mb) == MEM_RESERVE ? "reserved" : "not reserved");
    VirtualFree(a, 0, MEM_RELEASE);
    printf("fails %d\n", fails);
    return fails ? 1 : 0;
}

int main(int argc, char **argv) {
    if (argc < 3) return 2;
    const char *path = argv[1], *mode = argv[2];
    if (!strcmp(mode, "view")) return run_view(path);
    window_size = 4ull << 30;
    if (!strcmp(mode, "fallback") || !strcmp(mode, "off")) {
        const char *sets[] = {"HOS_IMAGE_FILEVIEW=", "HOS_IMAGE_FILEVIEW=0"};
        const int nsets = !strcmp(mode, "off") ? 2 : 1;
        for (int i = 0; i < nsets; i++) {
            _putenv(!strcmp(mode, "off") ? sets[i] : "HOS_IMAGE_FILEVIEW=1");
            uint8_t *w = free_range();
            const int r = w && hos_image_view_reserve(path, w, window_size, IMAGE_OFF);
            MEMORY_BASIC_INFORMATION mi;
            const DWORD st = w ? state_at(w, &mi) : 0;
            char name[96];
            snprintf(name, sizeof name, "%s: nothing reserved (%s)", mode, !strcmp(mode, "off") ? sets[i] : "switch on");
            check(name, w && !r && st == MEM_FREE && hos_image_view_hi == hos_image_view_lo, "reserve %d, state %#lx", r,
                  st);
        }
        printf("fails %d\n", fails);
        return fails ? 1 : 0;
    }
    return 2;
}
