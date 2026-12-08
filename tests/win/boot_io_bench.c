/* (afterglow) Boot I/O bench, standalone (no game): what the host's nn::fs layer costs per call for the pattern the
   Wwise bank loader uses at boot, against plain Win32 reads of the same bytes. notes/afterglow/BOOT_IO.md.

   The pattern (the fs trace of a boot run, AK::IOThread): per bank file OpenFile of rom:/sound/eus/<name> (not found),
   OpenFile of rom:/sound/<name>, GetEntryType, GetFileSize, ReadFile of 16 KB at offset 0, 16384, ... to the end, and
   CloseFile. "host" below is a close copy of host/nn_fs.c for those calls:
     OpenFile    CreateFileA(GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, OPEN_EXISTING)
     GetEntryType GetFileAttributesA
     GetFileSize GetFileSizeEx
     ReadFile    read_at(): hos_commit (VirtualAlloc MEM_COMMIT of the 64 KB granules of the buffer, every call), a
                 positional ReadFile (OVERLAPPED offset on a synchronous handle), HOS_WRITTEN (one atomic store per 4 KB
                 page, the soft write watch of the default build)
     CloseFile   CloseHandle
   "host+trace" adds the HOS_FS_TRACE line of each call, written as hos_log does without a console (fputs + fflush to a
   file). "plain" is CreateFileA + sequential ReadFile (the file pointer) of the same sizes into a malloc buffer.
   The vcore hand-off of read_at (hos_vcore_away / back) is not copied: it is off by default (HOS_VCORES), and it is the
   thread side (THREADS.md).

   Read only. Prints timings and sizes, never file content; both paths' bytes are compared in memory.
     boot_io_bench.exe <romfs folder> [--rounds N] [--log <file>] [rel path under romfs ...]
   default paths: sound/main.bnk sound/auto_bank/auto_foot.bnk sound/auto_bank/auto_sfx.bnk */
#define _CRT_SECURE_NO_WARNINGS
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHUNK 16384
#define SLOT (64u << 20)   /* (one bank's whole content in the "guest" buffer, as the loader keeps it) */

static double qpf;
static double now_us(void) {
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return (double)t.QuadPart * 1e6 / qpf;
}

typedef struct { double *v; size_t n, cap; } Samples;
static void add(Samples *s, double x) {
    if (s->n == s->cap) {
        s->cap = s->cap ? s->cap * 2 : 1024;
        s->v = (double *)realloc(s->v, s->cap * sizeof *s->v);
    }
    s->v[s->n++] = x;
}
static int cmpd(const void *a, const void *b) {
    const double x = *(const double *)a, y = *(const double *)b;
    return x < y ? -1 : x > y;
}
static double pct(Samples *s, double p) {
    if (!s->n) return 0;
    qsort(s->v, s->n, sizeof *s->v, cmpd);
    size_t i = (size_t)(p * (double)(s->n - 1) + 0.5);
    return s->v[i];
}
static double sum(const Samples *s) {
    double t = 0;
    for (size_t i = 0; i < s->n; i++) t += s->v[i];
    return t;
}

enum { K_MISS, K_OPEN, K_ENTRY, K_SIZE, K_READ, K_CLOSE, K_BANK, NK };
static const char *kname[NK] = {"OpenFile (eus, not found)", "OpenFile", "GetEntryType", "GetFileSize", "ReadFile 16 KB",
                                "CloseFile", "whole bank"};

static uint8_t *guest;          /* (reserved like guest memory; committed by the copy of hos_commit) */
static volatile LONG dirty[SLOT >> 12];
static uint8_t *plainbuf;

static void host_commit(uint8_t *p, size_t size) {   /* host/hos_standins.c hos_commit */
    const uintptr_t a = (uintptr_t)p, lo = a & ~(uintptr_t)0xFFFF, hi = (a + size + 0xFFFF) & ~(uintptr_t)0xFFFF;
    if (!VirtualAlloc((void *)lo, hi - lo, MEM_COMMIT, PAGE_READWRITE)) {
        fprintf(stderr, "commit failed (%lu)\n", GetLastError());
        exit(2);
    }
}
static void host_written(uint8_t *p, size_t n) {   /* host/hos_mem.c hos_mark_written */
    const size_t a = (size_t)(p - guest);
    for (size_t q = a >> 12; q <= (a + n - 1) >> 12 && q < (SLOT >> 12); q++) InterlockedExchange(&dirty[q], 1);
}

/* one bank the host way; times into s[], bytes into guest */
static int bank_host(const char *romfs, const char *rel, Samples *s, FILE *trace, uint64_t *size_out) {
    char miss[MAX_PATH], path[MAX_PATH];
    const char *tail = strncmp(rel, "sound/", 6) ? rel : rel + 6;
    snprintf(miss, sizeof miss, "%s\\sound\\eus\\%s", romfs, tail);
    snprintf(path, sizeof path, "%s\\%s", romfs, rel);
    for (char *p = miss; *p; p++) if (*p == '/') *p = '\\';
    for (char *p = path; *p; p++) if (*p == '/') *p = '\\';
    const double b0 = now_us();
    double t = now_us();
    HANDLE h = CreateFileA(miss, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h != INVALID_HANDLE_VALUE) CloseHandle(h);   /* (a language file there: the bench still times the miss path) */
    if (trace) fputs("[hos AK::IOThread] fs: OpenFile(rom:/sound/eus/x.bnk, mode=1): not found res=0x202\n", trace), fflush(trace);
    add(&s[K_MISS], now_us() - t);
    t = now_us();
    h = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return 0;
    if (trace) fprintf(trace, "[hos AK::IOThread] fs: OpenFile(rom:/%s, mode=1) -> handle=1, res=0\n", rel), fflush(trace);
    add(&s[K_OPEN], now_us() - t);
    t = now_us();
    const DWORD at = GetFileAttributesA(path);
    if (trace) fprintf(trace, "[hos AK::IOThread] fs: GetEntryType(rom:/%s): %s\n", rel, at == INVALID_FILE_ATTRIBUTES ? "not found" : "file"), fflush(trace);
    add(&s[K_ENTRY], now_us() - t);
    t = now_us();
    LARGE_INTEGER sz;
    GetFileSizeEx(h, &sz);
    if (trace) fprintf(trace, "[hos AK::IOThread] fs: GetFileSize(handle=1, path=rom:/%s) -> size=%lld, res=0\n", rel, (long long)sz.QuadPart), fflush(trace);
    add(&s[K_SIZE], now_us() - t);
    const uint64_t size = (uint64_t)sz.QuadPart;
    if (size > SLOT) { CloseHandle(h); return 0; }
    for (uint64_t off = 0; off < size; off += CHUNK) {
        const DWORD want = (DWORD)(size - off < CHUNK ? size - off : CHUNK);
        t = now_us();
        uint8_t *dst = guest + off;
        host_commit(dst, want);
        OVERLAPPED ov = {0};
        ov.Offset = (DWORD)off;
        ov.OffsetHigh = (DWORD)(off >> 32);
        DWORD got = 0;
        if (!ReadFile(h, dst, want, &got, &ov) || got != want) { CloseHandle(h); return 0; }
        host_written(dst, got);
        if (trace) fprintf(trace, "[hos AK::IOThread] fs: ReadFile(handle=1, path=rom:/%s, off=%llu, size=%u) -> read=%u\n", rel,
                           (unsigned long long)off, (unsigned)want, (unsigned)got), fflush(trace);
        add(&s[K_READ], now_us() - t);
    }
    t = now_us();
    CloseHandle(h);
    if (trace) fprintf(trace, "[hos AK::IOThread] fs: CloseFile(handle=1, path=rom:/%s)\n", rel), fflush(trace);
    add(&s[K_CLOSE], now_us() - t);
    add(&s[K_BANK], now_us() - b0);
    *size_out = size;
    return 1;
}

static int bank_plain(const char *romfs, const char *rel, Samples *s) {
    char path[MAX_PATH];
    snprintf(path, sizeof path, "%s\\%s", romfs, rel);
    for (char *p = path; *p; p++) if (*p == '/') *p = '\\';
    const double b0 = now_us();
    double t = now_us();
    HANDLE h = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return 0;
    add(&s[K_OPEN], now_us() - t);
    LARGE_INTEGER sz;
    GetFileSizeEx(h, &sz);
    const uint64_t size = (uint64_t)sz.QuadPart;
    if (size > SLOT) { CloseHandle(h); return 0; }
    for (uint64_t off = 0; off < size; off += CHUNK) {
        const DWORD want = (DWORD)(size - off < CHUNK ? size - off : CHUNK);
        DWORD got = 0;
        t = now_us();
        if (!ReadFile(h, plainbuf + off, want, &got, NULL) || got != want) { CloseHandle(h); return 0; }
        add(&s[K_READ], now_us() - t);
    }
    t = now_us();
    CloseHandle(h);
    add(&s[K_CLOSE], now_us() - t);
    add(&s[K_BANK], now_us() - b0);
    return 1;
}

int main(int argc, char **argv) {
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    qpf = (double)f.QuadPart;
    if (argc < 2) {
        fprintf(stderr, "usage: boot_io_bench.exe <romfs folder> [--rounds N] [--log <file>] [rel path ...]\n");
        return 2;
    }
    const char *romfs = argv[1], *logpath = NULL;
    int rounds = 20;
    const char *rels[32];
    int nrel = 0;
    for (int i = 2; i < argc; i++) {
        if (!strcmp(argv[i], "--rounds") && i + 1 < argc) rounds = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--log") && i + 1 < argc) logpath = argv[++i];
        else if (nrel < 32) rels[nrel++] = argv[i];
    }
    if (!nrel) rels[nrel++] = "sound/main.bnk", rels[nrel++] = "sound/auto_bank/auto_foot.bnk",
               rels[nrel++] = "sound/auto_bank/auto_sfx.bnk";
    if (rounds < 2) rounds = 2;
    guest = (uint8_t *)VirtualAlloc(NULL, SLOT, MEM_RESERVE, PAGE_NOACCESS);
    plainbuf = (uint8_t *)malloc(SLOT);
    if (!guest || !plainbuf) return 2;
    FILE *trace = logpath ? fopen(logpath, "w") : NULL;
    if (logpath && !trace) { fprintf(stderr, "cannot write %s\n", logpath); return 2; }
    printf("boot_io_bench: %d rounds per file (round 1 shown apart: the OS file cache may be cold there)\n", rounds);
    int bad = 0;
    for (int r = 0; r < nrel; r++) {
        Samples first[3][NK] = {0}, rest[3][NK] = {0};   /* [host, host+trace, plain] */
        uint64_t size = 0;
        int same = 1;
        for (int k = 0; k < rounds; k++) {
            Samples (*dst)[NK] = k ? rest : first;
            /* (order rotates so that no variant always reads right after another's cache warm-up) */
            for (int v0 = 0; v0 < 3; v0++) {
                const int v = (v0 + k) % 3;
                int ok = v == 2 ? bank_plain(romfs, rels[r], dst[2]) : bank_host(romfs, rels[r], dst[v], v ? trace : NULL, &size);
                if (!ok) { printf("%s: cannot be read (not there, or larger than %u MB)\n", rels[r], SLOT >> 20); bad = 1; goto next; }
            }
            if (memcmp(guest, plainbuf, (size_t)size)) same = 0;
        }
        printf("\n%s: %llu bytes, %llu reads of up to 16 KB; same bytes through both paths: %s\n", rels[r],
               (unsigned long long)size, (unsigned long long)((size + CHUNK - 1) / CHUNK), same ? "yes" : "NO");
        printf("  %-26s %24s %24s %24s\n", "us per call (median / p99)", "host", "host+trace", "plain");
        for (int k = 0; k < NK; k++) {
            if (k == K_MISS || k == K_ENTRY || k == K_SIZE) {
                printf("  %-26s %11.1f / %-10.1f %11.1f / %-10.1f %24s\n", kname[k], pct(&rest[0][k], .5), pct(&rest[0][k], .99),
                       pct(&rest[1][k], .5), pct(&rest[1][k], .99), "-");
                continue;
            }
            if (k == K_BANK) continue;
            printf("  %-26s %11.1f / %-10.1f %11.1f / %-10.1f %11.1f / %-10.1f\n", kname[k], pct(&rest[0][k], .5),
                   pct(&rest[0][k], .99), pct(&rest[1][k], .5), pct(&rest[1][k], .99), pct(&rest[2][k], .5), pct(&rest[2][k], .99));
        }
        printf("  %-26s %21.2f ms %21.2f ms %21.2f ms\n", "whole bank (median)", pct(&rest[0][K_BANK], .5) / 1e3,
               pct(&rest[1][K_BANK], .5) / 1e3, pct(&rest[2][K_BANK], .5) / 1e3);
        printf("  %-26s %21.2f ms %21.2f ms %21.2f ms\n", "whole bank (round 1)", sum(&first[0][K_BANK]) / 1e3,
               sum(&first[1][K_BANK]) / 1e3, sum(&first[2][K_BANK]) / 1e3);
        if (!same) bad = 1;
    next:
        for (int v = 0; v < 3; v++)
            for (int k = 0; k < NK; k++) free(first[v][k].v), free(rest[v][k].v);
    }
    if (trace) fclose(trace);
    return bad;
}
