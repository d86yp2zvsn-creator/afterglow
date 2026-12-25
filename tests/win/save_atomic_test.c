/* HOS_SAVE_ATOMIC without the game: host/nn_fs.c as it is, driven through the HLE calls the game makes (MountSaveData,
   CreateFile, OpenFile, WriteFile, ReadFile, CloseFile, Commit). tests/win/atomic_roundtrip.py builds and runs it.
   usage: save_atomic_test <user folder> <step>...   (one process = one start of the game)
     NAME is in the save mount, or temp:/NAME in temp storage (MountTemporaryStorage)
     create NAME SIZE | open H NAME MODE | write H OFF LEN SEED | size H N | flush H | close H | commit
     delete NAME | rename FROM TO | mkdir NAME | rmtree NAME (DeleteDirectoryRecursively)
     check NAME LEN SEED (read back through nn::fs) | disk NAME LEN SEED (the file itself) | hold NAME | release
     copies (how many copies <user>\atomic holds now)
     crash (the process dies here) | inject fail-rename|fail-move|fail-all|crash-pub|crash-flush (the next publish)
     inject fail-read (the next nn::fs read fails once with ERROR_NOACCESS) */
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <windows.h>

/* ---- failures put into the publish step (nn_fs.c's calls go through these) ---- */
static int inject;   /* 1 fail-rename, 2 fail-move, 3 fail-all, 4 crash-pub, 5 crash-flush, 6 fail-read */
static int is_pub(HANDLE h) {
    WCHAR p[MAX_PATH];
    const DWORD n = GetFinalPathNameByHandleW(h, p, MAX_PATH, 0);
    return n > 4 && n < MAX_PATH && !_wcsicmp(p + n - 4, L".pub");
}
static void die(const char *why) {
    printf("test: the process dies %s\n", why);
    fflush(stdout);
    TerminateProcess(GetCurrentProcess(), 9);
}
static BOOL t_WriteFile(HANDLE h, LPCVOID b, DWORD n, LPDWORD put, LPOVERLAPPED ov) {
    if (inject == 4 && is_pub(h)) { WriteFile(h, b, n / 2, put, ov); die("halfway through writing the copy out"); }
    return WriteFile(h, b, n, put, ov);
}
static BOOL t_ReadFile(HANDLE h, LPVOID b, DWORD n, LPDWORD got, LPOVERLAPPED ov) {
    if (inject == 6 && ov) { inject = 0; *got = 0; SetLastError(ERROR_NOACCESS); return FALSE; }
    return ReadFile(h, b, n, got, ov);
}
static BOOL t_FlushFileBuffers(HANDLE h) {
    if (inject == 5 && is_pub(h)) die("after the copy is written out, before it replaces the file");
    return FlushFileBuffers(h);
}
static BOOL t_SetFileInformationByHandle(HANDLE h, FILE_INFO_BY_HANDLE_CLASS k, LPVOID p, DWORD n) {
    if (inject >= 1 && inject <= 3) { SetLastError(ERROR_ACCESS_DENIED); return FALSE; }
    return SetFileInformationByHandle(h, k, p, n);
}
static BOOL t_MoveFileExA(LPCSTR a, LPCSTR b, DWORD f) {
    if (inject >= 2 && inject <= 3) { SetLastError(ERROR_ACCESS_DENIED); return FALSE; }
    return MoveFileExA(a, b, f);
}
static BOOL t_CopyFileA(LPCSTR a, LPCSTR b, BOOL f) {
    const size_t n = strlen(a);
    if (inject == 3 && n > 4 && !_stricmp(a + n - 4, ".pub")) { SetLastError(ERROR_ACCESS_DENIED); return FALSE; }
    return CopyFileA(a, b, f);
}
#define WriteFile t_WriteFile
#define ReadFile t_ReadFile
#define FlushFileBuffers t_FlushFileBuffers
#define SetFileInformationByHandle t_SetFileInformationByHandle
#define MoveFileExA t_MoveFileExA
#define CopyFileA t_CopyFileA
#include "nn_fs.c"
#undef WriteFile
#undef ReadFile
#undef FlushFileBuffers
#undef CopyFileA

/* ---- what nn_fs.c takes from the rest of the host ---- */
int hos_trace;
void hos_log(const char *fmt, ...) {
    va_list a;
    va_start(a, fmt);
    vprintf(fmt, a);
    va_end(a);
    putchar('\n');
    fflush(stdout);
}
void hos_fatal(Ctx *c, const char *fmt, ...) {
    (void)c;
    va_list a;
    va_start(a, fmt);
    printf("FATAL: ");
    vprintf(fmt, a);
    va_end(a);
    putchar('\n');
    exit(99);
}
int hos_mods_romfs(const char *rel, char *out, size_t cap) { (void)rel, (void)out, (void)cap; return 0; }
int hos_mods_dir_extras(const char *rel, const char *base, void (*fn)(void *, const char *, int, uint64_t), void *arg) {
    (void)rel, (void)base, (void)fn, (void)arg;
    return 0;
}
int hos_blank_cached_icon(const char *guest, const char *host) { (void)guest, (void)host; return 0; }
int hos_ultrawide_redirect(const char *guest, char *out, size_t cap) { (void)guest, (void)out, (void)cap; return 0; }
const char *gparam_fx_override(const char *guest, char *out, size_t cap) { (void)guest, (void)out, (void)cap; return NULL; }
int hos_alt_file(const char *guest, char *out, size_t cap) { (void)guest, (void)out, (void)cap; return 0; }
int hos_vcore_away(void) { return 0; }
void hos_vcore_back(void) {}
void hos_commit(uint64_t addr, uint64_t size) { (void)addr, (void)size; }
int64_t hos_now_ns(void) { return (int64_t)GetTickCount64() * 1000000; }
void hos_sleep_ns(int64_t ns) { Sleep((DWORD)(ns / 1000000)); }
HosThread *hos_self(void) { return NULL; }
const char *hos_thread_name(HosThread *t) { (void)t; return "test"; }

/* ---- guest memory and calls ---- */
enum { G_STR = 0x1000, G_UID = 0x2000, G_OUT = 0x3000, G_OPT = 0x3100, G_BUF = 0x100000, BUF_MAX = 8 << 20 };
static Ctx ctx;
static uint64_t gs(const char *s) { strcpy((char *)GP(G_STR), s); return G_STR; }
static uint64_t call(void (*fn)(Ctx *), uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4) {
    memset(&ctx, 0, sizeof ctx);
    ctx.x[0] = a0, ctx.x[1] = a1, ctx.x[2] = a2, ctx.x[3] = a3, ctx.x[4] = a4;
    fn(&ctx);
    return ctx.x[0];
}
static uint8_t pat(unsigned seed, uint64_t o) { return (uint8_t)(seed * 131u + o * 7u + (o >> 9) * 13u); }
static const char *save_path(const char *name) {
    static char g[MAX_PATH];
    if (strchr(name, ':')) return name;   /* (temp:/NAME) */
    snprintf(g, sizeof g, "save:/%s", name);
    return g;
}
static void report(const char *how, const char *name, const uint8_t *d, uint64_t got, uint64_t len, unsigned seed) {
    uint64_t i = 0;
    while (i < got && i < len && d[i] == pat(seed, i)) i++;
    if (got == len && i == len) printf("%s %s: same as seed %u (%llu bytes)\n", how, name, seed, (unsigned long long)len);
    else printf("%s %s: differs from seed %u (%llu bytes, first difference at %llu)\n", how, name, seed, (unsigned long long)got,
                (unsigned long long)i);
}

int main(int argc, char **argv) {
    if (argc < 2) { puts("usage: save_atomic_test <user folder> <step>..."); return 2; }
    setvbuf(stdout, NULL, _IONBF, 0);
    if (!VirtualAlloc(A64_MEM, 16 << 20, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE)) { puts("no guest memory"); return 2; }
    hos_user_dir = argv[1];
    CreateDirectoryA(hos_user_dir, NULL);
    G64(G_UID) = 0x1234, G64(G_UID + 8) = 0x5678;
    call(imp__ZN2nn2fs13MountSaveDataEPKcRKNS_7account3UidE, gs("save"), G_UID, 0, 0, 0);
    call(imp__ZN2nn2fs21MountTemporaryStorageEPKc, gs("temp"), 0, 0, 0, 0);
    uint64_t h[4] = {0};
    HANDLE held = INVALID_HANDLE_VALUE;
    int bad = 0;
    for (int i = 2; i < argc; i++) {
        const char *s = argv[i];
#define NEXT (i + 1 < argc ? argv[++i] : (puts("missing argument"), exit(2), ""))
        if (!strcmp(s, "create")) {
            const char *name = NEXT;
            const uint64_t size = strtoull(NEXT, NULL, 0);
            printf("create %s: %#llx\n", name, (unsigned long long)call(imp__ZN2nn2fs10CreateFileEPKcl, gs(save_path(name)), size, 0, 0, 0));
        } else if (!strcmp(s, "open")) {
            const int k = atoi(NEXT) & 3;
            const char *name = NEXT;
            const int mode = atoi(NEXT);
            const uint64_t r = call(imp__ZN2nn2fs8OpenFileEPNS0_10FileHandleEPKci, G_OUT, gs(save_path(name)), (uint64_t)mode, 0, 0);
            h[k] = r ? 0 : G64(G_OUT);
            printf("open %d %s mode %d: %#llx\n", k, name, mode, (unsigned long long)r);
            bad += r != 0;
        } else if (!strcmp(s, "write")) {
            const int k = atoi(NEXT) & 3;
            const uint64_t off = strtoull(NEXT, NULL, 0), len = strtoull(NEXT, NULL, 0);
            const unsigned seed = (unsigned)atoi(NEXT);
            if (len > BUF_MAX) { puts("too long"); return 2; }
            for (uint64_t o = 0; o < len; o++) G8(G_BUF + o) = pat(seed, off + o);
            const uint64_t r = call(imp__ZN2nn2fs9WriteFileENS0_10FileHandleElPKvmRKNS0_11WriteOptionE, h[k], off, G_BUF, len, G_OPT);
            if (r) printf("write %d: %#llx\n", k, (unsigned long long)r), bad++;
        } else if (!strcmp(s, "size")) {
            const int k = atoi(NEXT) & 3;
            call(imp__ZN2nn2fs11SetFileSizeENS0_10FileHandleEl, h[k], strtoull(NEXT, NULL, 0), 0, 0, 0);
        } else if (!strcmp(s, "flush")) {
            call(imp__ZN2nn2fs9FlushFileENS0_10FileHandleE, h[atoi(NEXT) & 3], 0, 0, 0, 0);
        } else if (!strcmp(s, "close")) {
            const int k = atoi(NEXT) & 3;
            call(imp__ZN2nn2fs9CloseFileENS0_10FileHandleE, h[k], 0, 0, 0, 0);
            h[k] = 0;
        } else if (!strcmp(s, "commit")) {
            call(imp__ZN2nn2fs6CommitEPKc, gs("save"), 0, 0, 0, 0);
        } else if (!strcmp(s, "delete") || !strcmp(s, "mkdir") || !strcmp(s, "rmtree")) {
            const char *name = NEXT;
            void (*fn)(Ctx *) = s[0] == 'd' ? imp__ZN2nn2fs10DeleteFileEPKc : s[0] == 'm' ? imp__ZN2nn2fs15CreateDirectoryEPKc
                                                                                 : imp__ZN2nn2fs26DeleteDirectoryRecursivelyEPKc;
            printf("%s %s: %#llx\n", s, name, (unsigned long long)call(fn, gs(save_path(name)), 0, 0, 0, 0));
        } else if (!strcmp(s, "rename")) {
            char a[MAX_PATH];
            const char *from = NEXT, *to = NEXT;
            snprintf(a, sizeof a, "%s", save_path(from));
            strcpy((char *)GP(G_STR + 0x400), save_path(to));
            printf("rename %s %s: %#llx\n", from, to, (unsigned long long)call(imp__ZN2nn2fs10RenameFileEPKcS2_, gs(a), G_STR + 0x400, 0, 0, 0));
        } else if (!strcmp(s, "check") || !strcmp(s, "disk")) {
            const char *name = NEXT;
            const uint64_t len = strtoull(NEXT, NULL, 0);
            const unsigned seed = (unsigned)atoi(NEXT);
            uint64_t got = 0;
            if (!strcmp(s, "check")) {   /* (as the game reads it: OpenFile, GetFileSize, ReadFile, CloseFile) */
                if (call(imp__ZN2nn2fs8OpenFileEPNS0_10FileHandleEPKci, G_OUT, gs(save_path(name)), 1, 0, 0)) {
                    printf("check %s: not found\n", name);
                    continue;
                }
                const uint64_t r = G64(G_OUT);
                call(imp__ZN2nn2fs11GetFileSizeEPlNS0_10FileHandleE, G_OUT, r, 0, 0, 0);
                got = G64(G_OUT) > BUF_MAX ? BUF_MAX : G64(G_OUT);
                call(imp__ZN2nn2fs8ReadFileENS0_10FileHandleElPvm, r, 0, G_BUF, got, 0);
                call(imp__ZN2nn2fs9CloseFileENS0_10FileHandleE, r, 0, 0, 0, 0);
            } else {   /* (the file on disk, past the fs layer) */
                char path[MAX_PATH];
                hos_fs_host_path(save_path(name), path, sizeof path);
                HANDLE f = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING, 0, NULL);
                if (f == INVALID_HANDLE_VALUE) { printf("disk %s: not found\n", name); continue; }
                DWORD n = 0;
                ReadFile(f, GP(G_BUF), BUF_MAX, &n, NULL);
                CloseHandle(f);
                got = n;
            }
            report(s, name, (const uint8_t *)GP(G_BUF), got, len, seed);
        } else if (!strcmp(s, "hold")) {   /* (another program has the file open and shares nothing: a backup tool, a scanner) */
            char path[MAX_PATH];
            hos_fs_host_path(save_path(NEXT), path, sizeof path);
            held = CreateFileA(path, GENERIC_READ, 0, NULL, OPEN_EXISTING, 0, NULL);
            printf("hold: %s\n", held != INVALID_HANDLE_VALUE ? "the file is held" : "could not open the file");
        } else if (!strcmp(s, "release")) {
            if (held != INVALID_HANDLE_VALUE) CloseHandle(held);
            held = INVALID_HANDLE_VALUE;
        } else if (!strcmp(s, "copies")) {
            char glob[MAX_PATH];
            snprintf(glob, sizeof glob, "%s\\atomic\\*", hos_user_dir);
            WIN32_FIND_DATAA fd;
            HANDLE f = FindFirstFileA(glob, &fd);
            int n = 0;
            if (f != INVALID_HANDLE_VALUE) {
                do n += !(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY);
                while (FindNextFileA(f, &fd));
                FindClose(f);
            }
            printf("copies: %d\n", n);
        } else if (!strcmp(s, "crash")) {
            die("between two writes");
        } else if (!strcmp(s, "inject")) {
            const char *k = NEXT;
            inject = !strcmp(k, "fail-rename") ? 1 : !strcmp(k, "fail-move") ? 2 : !strcmp(k, "fail-all") ? 3 :
                     !strcmp(k, "crash-pub") ? 4 : !strcmp(k, "crash-flush") ? 5 : !strcmp(k, "fail-read") ? 6 : 0;
            if (!inject) { printf("unknown inject %s\n", k); return 2; }
        } else {
            printf("unknown step %s\n", s);
            return 2;
        }
    }
    return bad;
}
