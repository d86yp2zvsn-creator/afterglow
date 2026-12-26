/* Horizon OS layer, native host: process start and boot.

   What rtld and nn::init::Start do on hardware (see ports/zelda-totk/PORT.md, "How the game starts"), done here:
   map the guest window, load the relocated image (nx_image.py already linked it), make this host thread the
   guest main thread, run every module's DT_INIT in rtld's order (the SDK crt's _init: TLS registration with musl,
   then the module's constructors), then nninitStartup and nnMain.

   Usage: <game>.exe [image.bin] [--romfs <dir>] [--user <dir>] [--trace] [--prepare-shaders] [--console]
                  [--check-online <ip:port> <ca> <ticket file> <pass file>]   ("" = not set)
   Environment: HOS_TRACE=1 (log HLE calls), HOS_MEMORY_MB (memory the game is told it has),
                HOS_NVN_CONTINUE=1 (go on past nvnBootstrapLoader). */
#include "hos.h"
#include "hos_paths.h"
#include "gparam_fx.h"
#include "nn_online.h"
#include "uw_defaults.h"
#include "../gpu/vk/vk_api.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include "hos_version.h"   /* (AFTERGLOW_VERSION: branch, commit and gen stamp from scripts/build.py) */
#if defined(_WIN32) || defined(__EMSCRIPTEN__)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <mmsystem.h>
#else
#include <windows.h>   /* (linux: host/posix's) */
#include <sys/mman.h>
#ifdef __linux__
#include <sys/prctl.h>
#include <sys/resource.h>
#endif
#include <signal.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/file.h>
#include <sys/syscall.h>
#ifdef __APPLE__   /* (macOS: an address hint is kept when the range is free, which the callers check) */
#define MAP_FIXED_NOREPLACE 0
#endif
#endif
/* (linux) the separator of the paths the executable's folder is joined with */
#ifdef _WIN32
#define SEP 92
#define SEP_S "\\"
#else
#define SEP '/'
#define SEP_S "/"
#endif

#ifdef _WIN32
static int win_console_attached;
static int win_stdio_redirected;
static char win_log_path[MAX_PATH + 32];
#endif

#ifdef A64_MEM_ZERO
/* web: guest address = wasm address; the guest window is wasm memory below the host's data (-sGLOBAL_BASE) */
extern char __global_base;
uint64_t hos_space_end;
#define GUEST_SPACE (hos_space_end)
#else
#define GUEST_SPACE HOS_GUEST_SPACE
#endif
#define IMAGE_BASE hos_image_base   /* (the lift's: Eden's layout) */

#ifdef _WIN32
static void no_power_throttling(void) {
    const char *e = getenv("HOS_POWER_THROTTLING");
    if (e && atoi(e)) return;
    typedef BOOL(WINAPI * SetInfo)(HANDLE, int, LPVOID, DWORD);
    SetInfo set = (SetInfo)(void *)GetProcAddress(GetModuleHandleA("kernel32.dll"), "SetProcessInformation");
    if (!set) return;
    struct { ULONG version, control, state; } s = {1, 0x1 | 0x4, 0};
    if (!set(GetCurrentProcess(), 4, &s, sizeof s)) {
        s.control = 0x1;
        set(GetCurrentProcess(), 4, &s, sizeof s);
    }
}
#endif

/* gen/hos_image.c (build.py lift) */
#ifndef AFTERGLOW_GAME_LIB
extern const uint64_t hos_main_stack_size;
extern const int hos_main_priority, hos_main_core, hos_module_count;
extern const uint64_t hos_module_init[];
extern const char *const hos_module_name[];
extern const uint64_t hos_entry_nninitStartup, hos_entry_nnMain;
extern const uint64_t hos_entry_init_libc0, hos_entry_init_libc1, hos_entry_init_libc2, hos_entry_nnosInitialize,
    hos_entry_nninitInitializeSdkModule;
#endif
/* nn_fs.c */
extern const char *hos_romfs_dir, *hos_user_dir;

/* HOS_LARGE_PAGES=1 (experiment): the guest window in 2 MB pages, for fewer TLB misses (the game touches hundreds of MB
   of scattered heap; 4 KB pages cover only ~12 MB of it in the CPU's TLB). The whole window is then physical memory at
   once (4 GB, locked), and Windows needs the account to hold "Lock pages in memory" (SeLockMemoryPrivilege, Local
   Security Policy > User Rights Assignment; log off and on after): without it this logs why and uses normal pages. */
int hos_large_pages;   /* (hos_mem.c: freed pages are not discarded then) */
#if defined(_WIN32) && !defined(A64_MEM_ZERO)
#pragma comment(lib, "advapi32.lib")   /* (the token privilege calls) */
static void *reserve_large(SIZE_T size) {
    HANDLE token;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &token)) return NULL;
    TOKEN_PRIVILEGES tp = {0};
    tp.PrivilegeCount = 1;
    tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
    const BOOL looked = LookupPrivilegeValueA(NULL, "SeLockMemoryPrivilege", &tp.Privileges[0].Luid);
    const BOOL adjusted = looked && AdjustTokenPrivileges(token, FALSE, &tp, 0, NULL, NULL);
    const DWORD err = GetLastError();
    CloseHandle(token);
    if (!adjusted || err == ERROR_NOT_ALL_ASSIGNED) {
        hos_log("mem: HOS_LARGE_PAGES: this account does not hold SeLockMemoryPrivilege (\"Lock pages in memory\"): "
                "normal pages");
        return NULL;
    }
    const SIZE_T large = GetLargePageMinimum();
    if (!large || size % large) return NULL;
    void *p = VirtualAlloc((void *)A64_HOST_BASE, size, MEM_RESERVE | MEM_COMMIT | MEM_LARGE_PAGES, PAGE_READWRITE);
    if (!p) hos_log("mem: HOS_LARGE_PAGES: %llu MB of large pages not available (error %lu): normal pages",
                    (unsigned long long)(size >> 20), GetLastError());
    return p;
}
#endif

#if !defined(_WIN32) && !defined(A64_MEM_ZERO)
extern int hos_guest_memfd;   /* (below) */
#endif
#if defined(A64_NO_TBI) && !defined(A64_MEM_ZERO)
/* The guards of hos.h HOS_GUARD_SIZE. In an A64_NO_TBI build a guard that cannot be reserved stops the
   start: there the guards are what turns a wild guest pointer into a fault. */
static int reserve_guards(void) {
    const uint64_t at[2] = {A64_HOST_BASE - HOS_GUARD_SIZE, A64_HOST_BASE + HOS_GUEST_SPACE};
    int ok = 1;
    for (int i = 0; i < 2; i++) {
#if defined(_WIN32)
        const int got = VirtualAlloc((void *)at[i], HOS_GUARD_SIZE, MEM_RESERVE, PAGE_NOACCESS) == (void *)at[i];
#else
        const int got = mmap((void *)at[i], HOS_GUARD_SIZE, PROT_NONE,
                             MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE | MAP_NORESERVE, -1, 0) == (void *)at[i];
#endif
        if (!got) hos_log("mem: the guard %s the guest window (%#llx, 64 GB) could not be reserved",
                          i ? "above" : "below", (unsigned long long)at[i]);
        ok &= got;
    }
    hos_log("mem: A64_NO_TBI build (no address mask): guards %s", ok ? "reserved" : "MISSING, not starting");
    return ok;
}
#endif

#if defined(A64_TBI_COUNT)
/* (AFTERGLOW_TBI=count) every guest access whose address has a top byte comes here (gen/a64.h A64_PTR).
   Kept: the total, a count per tag byte, and the first 32 hits (address, host return address: the map file names the
   lifted function or the HLE). Logged: each of the first 32 hits, then at every power of two; and a line every 10 s
   with the total, so a run that is killed still shows "0 tagged" in its log. */
static uint64_t tbi_total, tbi_by_tag[256];
__attribute__((noinline, cold)) void a64_tbi_hit(uint64_t addr) {
    const uint64_t n = __atomic_add_fetch(&tbi_total, 1, __ATOMIC_RELAXED);
    __atomic_add_fetch(&tbi_by_tag[addr >> 56], 1, __ATOMIC_RELAXED);
    if (n <= 32 || (n & (n - 1)) == 0)
        hos_log("tbi: hit %llu: guest address %#llx (tag %#llx), host caller %p, thread %s", (unsigned long long)n,
                (unsigned long long)addr, (unsigned long long)(addr >> 56), __builtin_return_address(0),
                hos_thread_name(hos_self()));
}
static void tbi_line(void) {
    char tags[256] = "";
    int at = 0;
    for (int t = 0; t < 256 && at < 230; t++) {
        const uint64_t v = __atomic_load_n(&tbi_by_tag[t], __ATOMIC_RELAXED);
        if (v) at += snprintf(tags + at, sizeof tags - at, " %02x:%llu", t, (unsigned long long)v);
    }
    hos_log("tbi: %llu tagged guest accesses so far%s%s", (unsigned long long)__atomic_load_n(&tbi_total, __ATOMIC_RELAXED),
            at ? "; by tag byte:" : " (none: the mask did nothing yet)", tags);
}
#if defined(_WIN32)
static DWORD WINAPI tbi_reporter(void *p) { (void)p; for (;;) { Sleep(10000); tbi_line(); } return 0; }
#endif
#endif

#ifndef _WIN32
static int env_is_1(const char *name) {
    const char *v = getenv(name);
    return v && !strcmp(v, "1");
}
#endif

/* The guest window lives at the constant A64_HOST_BASE (rt/a64.h), so lifted code never loads its base. */
static int reserve_guest(const char *image) {
    (void)image;
#if defined(A64_NO_TBI) && !defined(A64_MEM_ZERO)
    if (!reserve_guards()) return 0;
#endif
#if defined(A64_TBI_COUNT)
    hos_log("mem: A64_TBI_COUNT build: tagged guest addresses are counted (tbi: lines); not for timing");
    atexit(tbi_line);
#if defined(_WIN32)
    CloseHandle(CreateThread(NULL, 0, tbi_reporter, NULL, 0, NULL));
#endif
#endif
#if defined(A64_MEM_ZERO)
    hos_space_end = (uint64_t)(uintptr_t)&__global_base & ~0xFFFFULL;
    return hos_space_end >= (1ULL << 30);
#elif defined(_WIN32)
    /* Committed but untouched pages cost no physical memory. Write-watched: the renderer's buffer cache asks which
       pages changed (GetWriteWatch) so that it uploads only those (soft write watch builds mark pages themselves). */
#if defined(A64_WRITE_TRACK)
    const DWORD watch = 0;
    if (getenv("HOS_LARGE_PAGES") && reserve_large(GUEST_SPACE) == (void *)A64_HOST_BASE) {
        hos_large_pages = 1;
        hos_log("mem: the guest window is in large pages (%llu MB)", (unsigned long long)(GUEST_SPACE >> 20));
        return 1;
    }
#else
    const DWORD watch = MEM_WRITE_WATCH;
#endif
    /* (afterglow): 512 GB reserved (write-watched: the renderer's change tracking, a 16 MB bitmap), committed as the
       guest first touches it (hos_standins.c commit_on_touch; host I/O commits first, hos_commit) */
    void hos_commit_init(void);
    hos_commit_init();
#if defined(A64_WRITE_TRACK)
    /* HOS_IMAGE_FILEVIEW=1 (host/win/image_view.c, memory diet cut 3): the window reserved around a copy-on-write view of
       image.bin where the image goes; else (the switch off, or the view could not be made) as below */
    int hos_image_view_reserve(const char *path, uint8_t *window, uint64_t window_size, uint64_t image_off);
    if (hos_image_view_reserve(image, A64_MEM, GUEST_SPACE, IMAGE_BASE)) return 1;
#else
    if (getenv("HOS_IMAGE_FILEVIEW") && atoi(getenv("HOS_IMAGE_FILEVIEW")))
        hos_log("mem: HOS_IMAGE_FILEVIEW needs the soft write watch build (A64_WRITE_TRACK): the image is read as before");
#endif
    return VirtualAlloc((void *)A64_HOST_BASE, GUEST_SPACE, MEM_RESERVE | watch, PAGE_NOACCESS) == (void *)A64_HOST_BASE;
#else
    /* (linux) the whole window readable and writable at once, its pages made as they are first touched (no commit
       step: MAP_NORESERVE). Decommitting is madvise (host/posix/win32_posix.c VirtualFree): the pages read as zero. */
    void hos_commit_init(void);
    hos_commit_init();   /* (the crash report) */
    /* The window is a memfd's, shared, so the Vulkan back end can hand the GPU the game's own pages as a dma-buf
       (udmabuf, gpu/vk/vk_memory.cpp import_dma_buf) instead of a host pointer: amdgpu checks every page of a host-pointer
       import again at each command submission, 15-45 ms a submission in Kokiri Forest. Pages of a shared mapping are freed
       with MADV_REMOVE, not MADV_DONTNEED (hos_posix_guest_discard). HOS_GUEST_MEMFD=0: anonymous memory, as before */
#ifdef __linux__   /* (macOS: no udmabuf; MoltenVK imports host pointers) */
    {
        /* (only where /dev/udmabuf can be opened: a shared mapping's pages cannot be host-pointer imports (RADV:
           VK_ERROR_INVALID_EXTERNAL_HANDLE), so a pool udmabuf refused would be no import at all. A pool larger than udmabuf's
           size_limit_mb (64 MB unless raised) is imported as several dma-bufs bound into one sparse buffer, so no setting is
           needed. HOS_GUEST_MEMFD=1: the memfd all the same) */
        const char *e = getenv("HOS_GUEST_MEMFD");
        int usable = 0;
        unsigned long long limit_mb = 0;
        {
            const int u = open("/dev/udmabuf", O_RDWR | O_CLOEXEC);
            if (u >= 0) {
                close(u);
                FILE *f = fopen("/sys/module/udmabuf/parameters/size_limit_mb", "r");
                if (f) {
                    if (fscanf(f, "%llu", &limit_mb) != 1) limit_mb = 0;
                    fclose(f);
                }
                usable = limit_mb > 0;
            }
            if (!usable && !e)
                hos_log("mem: guest memory stays host-pointer imports for the GPU (slow submissions on AMD): %s",
                        u < 0 ? "/dev/udmabuf cannot be opened" : "udmabuf's size_limit_mb cannot be read");
        }
        if (e ? atoi(e) != 0 : usable) {
            const int fd = (int)syscall(SYS_memfd_create, "afterglow-guest", 1u /* MFD_CLOEXEC */ | 2u /* MFD_ALLOW_SEALING */);
            if (fd >= 0 && ftruncate(fd, (off_t)GUEST_SPACE) == 0) {
                fcntl(fd, 1033 /* F_ADD_SEALS */, 0x0002 /* F_SEAL_SHRINK */ | 0x0004 /* F_SEAL_GROW */);
                void *p = mmap((void *)A64_HOST_BASE, GUEST_SPACE, PROT_READ | PROT_WRITE,
                               MAP_SHARED | MAP_FIXED_NOREPLACE | MAP_NORESERVE, fd, 0);
                if (p == (void *)A64_HOST_BASE) {
                    hos_guest_memfd = fd;
                    /* Protect address 0 and gap below image base */
                    mprotect((void *)A64_HOST_BASE, 0x01000000ULL, PROT_NONE);
                    mprotect((void *)(A64_HOST_BASE + 0x07000000ULL), 0x80000000ULL - 0x07000000ULL, PROT_NONE);
                    hos_log("mem: the guest window is a memfd's (%d), shared with the GPU as dma-bufs", fd);
                    return 1;
                }
                if (p != MAP_FAILED) munmap(p, GUEST_SPACE);
            }
            if (fd >= 0) close(fd);
            hos_log("mem: no memfd for the guest window (errno %d): anonymous memory", errno);
        }
    }
#endif
    if (mmap((void *)A64_HOST_BASE, GUEST_SPACE, PROT_READ | PROT_WRITE,
             MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE | MAP_NORESERVE, -1, 0) != (void *)A64_HOST_BASE)
        return 0;
    /* Protect address 0 and gap below image base */
    mprotect((void *)A64_HOST_BASE, 0x01000000ULL, PROT_NONE);
    mprotect((void *)(A64_HOST_BASE + 0x07000000ULL), 0x80000000ULL - 0x07000000ULL, PROT_NONE);
    /* (issue 312) no transparent huge pages in the guest window: the renderer imports its pools as userptr memory, and every
       collapse khugepaged makes in them changes their mappings, which the kernel answers by pinning the pages again at the
       next submission: ~250 ms a submit on RADV while the GPU sat idle. HOS_THP=1: as before */
#ifdef MADV_NOHUGEPAGE
    if (!env_is_1("HOS_THP")) madvise((void *)A64_HOST_BASE, GUEST_SPACE, MADV_NOHUGEPAGE);
#endif
#ifdef __linux__
    /* (HOS_NO_THP=1, experiment: none outside the window either. With THP "always" 400-450 MB of the host heap's and the binary's bss are huge
       pages, each resident whole when any of its 2 MB is touched) */
    if (env_is_1("HOS_NO_THP")) prctl(PR_SET_THP_DISABLE, 1, 0, 0, 0);
#endif
    return 1;
#endif
}

#if !defined(_WIN32) && !defined(A64_MEM_ZERO)
/* the guest window's memfd for the Vulkan back end (-1: anonymous memory), and freeing guest pages so that
   they read as zero again on either kind of mapping */
int hos_guest_memfd = -1;
int hos_posix_guest_memfd(void) { return hos_guest_memfd; }
#ifdef __APPLE__
#include "posix/page_discard_mac.h"
int hos_posix_guest_discard(void *p, size_t n) { return mac_discard_pages(p, n); }
#else
int hos_posix_guest_discard(void *p, size_t n) {
    return madvise(p, n, hos_guest_memfd >= 0 ? MADV_REMOVE : MADV_DONTNEED);
}
#endif
#endif

/* The guest window, for the renderer (gpu/render/rx_buffer.cpp). */
uint8_t *hos_guest_base(void) { return A64_MEM; }
uint64_t hos_guest_size(void) { return GUEST_SPACE; }

/* Call guest code at `addr` as a fresh call from the top of the main thread's stack, with whatever arguments the
   caller put in x0-x7 (call_guest clears x0 and x1 first; call_guest_args keeps them). */
static void call_guest_args(Ctx *c, uint64_t addr, uint64_t sp, const char *what) {
    A64Fn f = a64_lookup(addr);
    if (!addr || !f) hos_fatal(c, "%s: no function at %#llx", what, (unsigned long long)addr);
    hos_log("boot: %s (%#llx)", what, (unsigned long long)addr);
    c->x[30] = 0;
    c->x[31] = sp;
    void hos_mem_checkpoint(const char *what);
    hos_mem_checkpoint(what);
    f(c);
}
static void call_guest(Ctx *c, uint64_t addr, uint64_t sp, const char *what) {
    c->x[0] = c->x[1] = 0;
    call_guest_args(c, addr, sp, what);
}

#ifndef _WIN32
/* (linux) Saves live in $XDG_DATA_HOME/afterglow (~/.local/share/afterglow), so a rebuilt game folder still finds them.
   A user/ folder beside the executable from before is moved there the first time, entry by entry, and so are the
   entries of $XDG_DATA_HOME/hookshot, the folder from before the rename (which itself is left in place). Anything
   that cannot be moved stays where it is. --user still wins. */
static int is_dir(const char *p) {
    const DWORD a = GetFileAttributesA(p);
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
}
static int copy_tree(const char *from, const char *to) {
    if (!is_dir(from)) {
        FILE *in = fopen(from, "rb"), *out = in ? fopen(to, "wb") : NULL;
        int ok = in && out;
        char buf[1 << 16];
        for (size_t n; ok && (n = fread(buf, 1, sizeof buf, in)) > 0;) ok = fwrite(buf, 1, n, out) == n;
        ok = ok && in && !ferror(in);
        if (in) fclose(in);
        if (out && fclose(out)) ok = 0;
        return ok;
    }
    if (!CreateDirectoryA(to, NULL) && !is_dir(to)) return 0;
    char pattern[MAX_PATH];
    snprintf(pattern, sizeof pattern, "%s" SEP_S "*", from);
    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA(pattern, &fd);
    int ok = 1;
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if (!strcmp(fd.cFileName, ".") || !strcmp(fd.cFileName, "..")) continue;
            char a[MAX_PATH], b[MAX_PATH];
            snprintf(a, sizeof a, "%s" SEP_S "%s", from, fd.cFileName);
            snprintf(b, sizeof b, "%s" SEP_S "%s", to, fd.cFileName);
            ok = copy_tree(a, b);
        } while (ok && FindNextFileA(h, &fd));
        FindClose(h);
    }
    return ok;
}
static void delete_tree(const char *p) {
    if (!is_dir(p)) {
        DeleteFileA(p);
        return;
    }
    char pattern[MAX_PATH];
    snprintf(pattern, sizeof pattern, "%s" SEP_S "*", p);
    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA(pattern, &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if (!strcmp(fd.cFileName, ".") || !strcmp(fd.cFileName, "..")) continue;
            char a[MAX_PATH];
            snprintf(a, sizeof a, "%s" SEP_S "%s", p, fd.cFileName);
            delete_tree(a);
        } while (FindNextFileA(h, &fd));
        FindClose(h);
    }
    RemoveDirectoryA(p);
}
/* (linux) Moves the entries of `from` into `to`, entry by entry: a name already in `to` is kept as it is.
   Returns how many moved; *kept gets how many stayed. `from` itself is left in place. */
static int move_entries(const char *from, const char *to, int *kept) {
    char pattern[MAX_PATH];
    snprintf(pattern, sizeof pattern, "%s" SEP_S "*", from);
    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA(pattern, &fd);
    int moved = 0;
    *kept = 0;
    if (h == INVALID_HANDLE_VALUE) return 0;
    do {
        if (!strcmp(fd.cFileName, ".") || !strcmp(fd.cFileName, "..")) continue;
        char a[MAX_PATH], b[MAX_PATH];
        snprintf(a, sizeof a, "%s" SEP_S "%s", from, fd.cFileName);
        snprintf(b, sizeof b, "%s" SEP_S "%s", to, fd.cFileName);
        if (GetFileAttributesA(b) != INVALID_FILE_ATTRIBUTES) (*kept)++;
        else if (MoveFileExA(a, b, 0)) moved++;
        else if (copy_tree(a, b)) delete_tree(a), moved++;
        else delete_tree(b), (*kept)++;
    } while (FindNextFileA(h, &fd));
    FindClose(h);
    return moved;
}

static const char *saves_dir(const char *beside) {
    static char dir[MAX_PATH];
    const char *xdg = getenv("XDG_DATA_HOME"), *home = getenv("HOME");
    if (xdg && xdg[0] == '/') snprintf(dir, sizeof dir, "%s", xdg);
    else if (home && home[0] == '/') {
        snprintf(dir, sizeof dir, "%s/.local", home);
        CreateDirectoryA(dir, NULL);
        snprintf(dir, sizeof dir, "%s/.local/share", home);
    } else return beside;
    CreateDirectoryA(dir, NULL);
    char old[MAX_PATH];
    snprintf(old, sizeof old, "%s" SEP_S "hookshot", dir);   /* (before the rename: where the saves were) */
    snprintf(dir + strlen(dir), sizeof dir - strlen(dir), SEP_S "afterglow");
    CreateDirectoryA(dir, NULL);
    if (GetFileAttributesA(dir) == INVALID_FILE_ATTRIBUTES) return beside;
    /* (before the rename) the per-user folder was hookshot: its entries are moved here once, entry by entry, and the
       old folder is left in place, so a build with the old name still finds its saves. */
    if (is_dir(old)) {
        int kept = 0;
        const int moved = move_entries(old, dir, &kept);
        if (moved || kept) hos_log("saves: %d moved from %s to %s, %d left there", moved, old, dir, kept);
    }
    int kept = 0, moved = move_entries(beside, dir, &kept);
    if (kept) {
        hos_log("saves: %d of %s's entries could not go to %s: the saves stay in %s", kept, beside, dir, beside);
        return beside;
    }
    RemoveDirectoryA(beside);
    if (moved) {
        char note[MAX_PATH];
        const char *sep = strrchr(beside, SEP);
        snprintf(note, sizeof note, "%.*s" SEP_S "saves-moved.txt", sep ? (int)(sep - beside) : 0, beside);
        FILE *f = fopen(note, "w");
        if (f) {
            fprintf(f, "Afterglow's saves are now in\n%s\n\nThey moved there from the user folder that was here.\n", dir);
            fclose(f);
        }
        hos_log("saves: moved from %s to %s", beside, dir);
    }
    return dir;
}
#endif

/* afterglow_env.txt beside the game: NAME=VALUE lines set as environment variables before anything reads them, for the
   switches players are asked to test (RX_VK_NOOPT and the rest). Lines starting with # are notes. On Linux this runs
   before the window, so HOS_HEADLESS and HOS_WINDOW_SIZE are already set when the window is made.
   HOS_ENV_FILE=<path> reads that file instead: a scripted or A/B test run brings its own switches and leaves the
   player's afterglow_env.txt as it is. */
static void load_afterglow_env(void) {
    char path[MAX_PATH + 32];
    const char *other = getenv("HOS_ENV_FILE");
    if (other && *other) {
        snprintf(path, sizeof path, "%s", other);
    } else {
        const size_t n = hos_game_sub_prefix_a(path, sizeof path, "config", 0);
        if (n) snprintf(path + n, sizeof path - n, "afterglow_env.txt");
        if (!n || GetFileAttributesA(path) == INVALID_FILE_ATTRIBUTES) {
            DWORD m = hos_game_path_a(path, MAX_PATH);
            while (m && path[m - 1] != 92 && path[m - 1] != 47) m--;
            snprintf(path + m, sizeof path - m, "afterglow_env.txt");
        }
    }
    FILE *f = fopen(path, "r");
    if (!f) return;
    char line[512];
    while (fgets(line, sizeof line, f)) {
        char *s = line;
        if ((unsigned char)s[0] == 0xEF && (unsigned char)s[1] == 0xBB && (unsigned char)s[2] == 0xBF) s += 3;   /* (Notepad's BOM) */
        while (*s == ' ' || *s == 9) s++;
        size_t len = strlen(s);
        while (len && (s[len - 1] == 10 || s[len - 1] == 13 || s[len - 1] == ' ' || s[len - 1] == 9)) s[--len] = 0;
        if (!len || *s == '#' || !strchr(s, '=')) continue;
#ifdef _WIN32
        _putenv(s);
#else
        char *eq = strchr(s, '=');
        *eq = 0;
        setenv(s, eq + 1, 1);
#endif
    }
    fclose(f);
}




float hos_aspect_ratio = 0;   /* (the window's default shape: host/display.c) */
#ifdef _WIN32
/* (afterglow) On laptops with two GPUs, the drivers run a program on the dedicated one when it exports these (NVIDIA Optimus, AMD
   PowerXpress): without them a laptop could put the game on its integrated GPU, 5 fps (issue 176) */
__declspec(dllexport) unsigned long NvOptimusEnablement = 1;
__declspec(dllexport) int AmdPowerXpressRequestHighPerformance = 1;
#endif
/* (before the window, on the main thread: with no console (started from its icon) the SDL and display lines come
   first and must reach the file too) */
static void log_start(void) {
    {   // (started from its icon the game has nowhere to log to: afterglow_log.txt beside it, last run only, for players to send in)
        HANDLE err = GetStdHandle(STD_ERROR_HANDLE);
        if (!err || err == INVALID_HANDLE_VALUE || GetFileType(err) == FILE_TYPE_UNKNOWN) {
            char path[MAX_PATH + 32];
            const size_t n = hos_game_sub_prefix_a(path, MAX_PATH, "logs", 1);
            /* (the four runs before stay as afterglow_log.1.txt (the last) to .4.txt: a player who started the game again after a
               crash sent in the new run's log, and the crash was gone) */
            char from[MAX_PATH + 32], to[MAX_PATH + 32];
            for (int k = 4; k >= 1; k--) {
                if (k == 1) { memcpy(from, path, n); snprintf(from + n, sizeof from - n, "afterglow_log.txt"); }
                else memcpy(from, path, n), snprintf(from + n, 32, "afterglow_log.%d.txt", k - 1);
                memcpy(to, path, n), snprintf(to + n, 32, "afterglow_log.%d.txt", k);
                MoveFileExA(from, to, MOVEFILE_REPLACE_EXISTING);
            }
            snprintf(path + n, sizeof path - n, "afterglow_log.txt");
#ifdef _WIN32
            snprintf(win_log_path, sizeof win_log_path, "%s", path);
#endif
            if (freopen(path, "w", stderr)) setvbuf(stderr, NULL, _IONBF, 0);
        }
    }
    hos_log("afterglow %s", AFTERGLOW_VERSION);   /* (the log's first line: which build a report comes from) */
}
#ifdef _WIN32
static void win_message_box(const char *msg) {
    wchar_t wmsg[3072], wtitle[] = L"Afterglow";
    if (MultiByteToWideChar(CP_UTF8, 0, msg, -1, wmsg, (int)(sizeof wmsg / sizeof wmsg[0])))
        MessageBoxW(NULL, wmsg, wtitle, MB_OK | MB_ICONERROR);
}
#endif
/* Print a fatal start-up line as before; on Windows with no console, also show it in a message box. */
static void fatal_error(const char *fmt, ...) {
    char line[2048];
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
#ifdef _WIN32
    if (!win_console_attached && !win_stdio_redirected) {
        size_t n = strlen(line);
        while (n && (line[n - 1] == '\n' || line[n - 1] == '\r')) line[--n] = 0;
        char path[MAX_PATH + 32];
        if (win_log_path[0]) snprintf(path, sizeof path, "%s", win_log_path);
        else {
            size_t m = hos_game_sub_prefix_a(path, MAX_PATH, "logs", 1);
            snprintf(path + m, sizeof path - m, "afterglow_log.txt");
        }
        char msg[3072];
        snprintf(msg, sizeof msg, "%s\n\nThe log is at %s", line, path);
        win_message_box(msg);
    }
#endif
}

/* display_sdl.c: a forced driver and SDL's own order both failed (Linux, HOS_DISPLAY_FALLBACK=1) */
void hos_no_window(void) {
    hos_log_flush();
    fatal_error("display: no video driver could open a window: the game stops (without HOS_DISPLAY_FALLBACK=1 it runs on without one)\n");
    ExitProcess(1);   /* (not exit(): at SDL_CreateWindow the game's thread is already running) */
}

/* <game>/config/afterglow.lock, held exclusively until the process ends (the OS drops it at exit or crash): the launcher's
   ini::game_running asks it. Never unlinked. Taken in main() before log_start, so a second copy refuses before it rotates the log. */
enum { LOCK_NO_PATH, LOCK_HELD, LOCK_BUSY, LOCK_UNOPENABLE };
static char game_lock_path[MAX_PATH + 32];
static int game_lock(void) {
    char *path = game_lock_path;
    const size_t n = hos_game_sub_prefix_a(path, MAX_PATH + 16, "config", 1);
    if (!n) return LOCK_NO_PATH;
    memcpy(path + n, "afterglow.lock", 15);
#ifdef _WIN32
    HANDLE h = CreateFileA(path, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                           OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    OVERLAPPED o = {0};   /* (the whole range, as Rust's File::try_lock takes it) */
    const int opened = h != INVALID_HANDLE_VALUE;
    int held = opened && LockFileEx(h, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, MAXDWORD, MAXDWORD, &o);
    for (int i = 0; opened && !held && i < 10; i++) {   /* (the launcher's probe holds it for an instant) */
        Sleep(10);
        memset(&o, 0, sizeof o);
        held = LockFileEx(h, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, MAXDWORD, MAXDWORD, &o);
    }
#else
    const int fd = open(path, O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    const int opened = fd >= 0;
    int held = opened && flock(fd, LOCK_EX | LOCK_NB) == 0;
    for (int i = 0; opened && !held && i < 10; i++) {   /* (the launcher's probe holds it for an instant) */
        usleep(10000);
        held = flock(fd, LOCK_EX | LOCK_NB) == 0;
    }
#endif
    return held ? LOCK_HELD : opened ? LOCK_BUSY : LOCK_UNOPENABLE;
}

/* (afterglow) --prepare-shaders: every shader of the RomFS made ready, with no game. No --romfs: the folder beside the executable */
static int prepare_shaders(void) {
    static char beside[MAX_PATH + 8];
    if (!hos_romfs_dir) {
        const DWORD n = hos_game_path_a(beside, MAX_PATH);
        char *slash = n ? strrchr(beside, SEP) : NULL;
        if (slash && (size_t)(slash - beside) + 7 < sizeof beside) {
            strcpy(slash + 1, "romfs");
            if (GetFileAttributesA(beside) != INVALID_FILE_ATTRIBUTES) hos_romfs_dir = beside;
        }
    }
    int rx_prepare_shaders(const char *romfs);
    const int r = rx_prepare_shaders(hos_romfs_dir);
    if (r == 1) return printf("@@done shaders\n"), 0;
    if (r == 2) return 2;   /* (the renderer said why) */
    printf("@@error no usable Vulkan here: the game prepares its shaders at its first start\n");
    return 3;
}

/* Set __GL_SHADER_DISK_CACHE_PATH before SDL/Vulkan loads so NVIDIA's shader cache matches afterglow_libraries.bin. */
static void hos_driver_cache_init(int argc, char **argv) {
    static const char *const name = "__GL_SHADER_DISK_CACHE_PATH";
    const char *e = getenv("RX_VK_DRIVER_CACHE_HERE");
    if ((e && !atoi(e)) || getenv(name)) return;
    int prep = getenv("AFTERGLOW_PREPARE_ONLY") != NULL;
    for (int i = 1; i < argc && !prep; i++)
        if (!strcmp(argv[i], "--prepare-shaders")) prep = 1;
    char dir[MAX_PATH + 32];
    const DWORD n = hos_game_path_a(dir, MAX_PATH);
    char *slash = (n && n < MAX_PATH) ? strrchr(dir, SEP) : NULL;
    if (!slash) return;
    slash[1] = 0;
    if (!prep) {
        char libs[MAX_PATH + 48];
        if ((size_t)snprintf(libs, sizeof libs, "%safterglow_libraries.bin", dir) >= sizeof libs) return;
        if (GetFileAttributesA(libs) == INVALID_FILE_ATTRIBUTES) return;
    }
    if ((size_t)(slash + 1 - dir) + 23 >= sizeof dir) return;
    strcpy(slash + 1, "afterglow_driver_cache");
    CreateDirectoryA(dir, NULL);
#ifdef _WIN32
    SetEnvironmentVariableA(name, dir);
    _putenv_s(name, dir);
#else
    setenv(name, dir, 0);
#endif
}

static int game_main(int argc, char **argv) {   /* (main, below, loads afterglow.env first) */
#ifdef _WIN32
    {   // (the whole process, not only the window's thread: the renderer asks the window's size from its own, and on a 4K screen at 150%
        // Windows answered such a thread 2560 x 1440: the picture was that size, in the corner of the window. Hookshot issues 15, 18, 20)
        typedef BOOL(WINAPI * SetAware)(void *);
        SetAware set = (SetAware)(void *)GetProcAddress(GetModuleHandleA("user32.dll"), "SetProcessDpiAwarenessContext");
        if (set && !getenv("HOS_DPI_UNAWARE")) set((void *)(intptr_t)-4);
    }
#endif
    const char *image = NULL;
    int prepare = 0;   /* (after the loop: --romfs may stand on either side of it) */
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--romfs") && i + 1 < argc) hos_romfs_dir = argv[++i];
        else if (!strcmp(argv[i], "--user") && i + 1 < argc) hos_user_dir = argv[++i];
        else if (!strcmp(argv[i], "--trace")) hos_trace = 1;
        else if (!strcmp(argv[i], "--prepare-shaders")) prepare = 1;
        else if (!image) image = argv[i];
    }
    if (prepare) return prepare_shaders();
    if (!hos_online_real()) hos_local_server_init();
    { const char *fo = getenv("HOS_FORCE_ONLINE"); hos_log("hos: HOS_FORCE_ONLINE=%s (effective=%d)", fo ? fo : "(unset)", hos_force_online()); }
    static char beside_image[MAX_PATH], beside_romfs[MAX_PATH], beside_user[MAX_PATH];
    if (!image) {   /* (afterglow) started with nothing, as a game is: everything beside the executable (the builder's folder) */
        char dir[MAX_PATH];
        const DWORD len = hos_game_path_a(dir, MAX_PATH);
        char *slash = len ? strrchr(dir, SEP) : NULL;
        if (slash) {
            *slash = 0;
            SetCurrentDirectoryA(dir);
            snprintf(beside_image, MAX_PATH, "%s" SEP_S "image.bin", dir);
            snprintf(beside_romfs, MAX_PATH, "%s" SEP_S "romfs", dir);
            snprintf(beside_user, MAX_PATH, "%s" SEP_S "user", dir);
            if (GetFileAttributesA(beside_image) != INVALID_FILE_ATTRIBUTES) {
                image = beside_image;
                if (!hos_romfs_dir) hos_romfs_dir = beside_romfs;
#ifndef _WIN32
                if (!hos_user_dir) hos_user_dir = saves_dir(beside_user);
#else
                if (!hos_user_dir) hos_user_dir = beside_user;
#endif
            }
        }
    }
    if (!image) image = getenv("HOS_IMAGE");
    if (!image) {
        fatal_error("usage: %s [image.bin] [--romfs <dir>] [--user <dir>] [--trace] [--prepare-shaders] [--console]\n"
                        "       %s --check-online <ip:port> <ca> <ticket file> <pass file>\n", argv[0], argv[0]);
        return 2;
    }
    if (getenv("HOS_TRACE")) hos_trace = atoi(getenv("HOS_TRACE"));
    /* (afterglow) the main PLT stubs reach hos_trace_plt only while this is set (a64_lift.py): set before any guest
       code runs, from the same knobs hos_trace_plt reads */
    hos_plt_trace_on = hos_trace >= 1 || getenv("HOS_TRACE_FIRST") != NULL;
    if (!hos_user_dir) hos_user_dir = "user";
#ifdef _WIN32
    {   // (--user C:/a/b/new: one kind of separator, as nn_fs.c builds its paths, and every missing parent made)
        static char user[MAX_PATH];
        if ((size_t)snprintf(user, sizeof user, "%s", hos_user_dir) >= sizeof user) {   /* (cut short it is another folder) */
            fatal_error("the user folder's path is longer than %d characters: give a shorter one\n", MAX_PATH - 1);
            return 1;
        }
        for (char *p = user; *p; p++) if (*p == '/') *p = '\\';
        size_t n = strlen(user);
        while (n > 1 && user[n - 1] == '\\' && user[n - 2] != ':') user[--n] = 0;
        for (char *p = user + 1; *p; p++)
            if (*p == '\\' && p[-1] != ':' && p[-1] != '\\') *p = 0, CreateDirectoryA(user, NULL), *p = '\\';
        hos_user_dir = user;
        char full[MAX_PATH];
        const DWORD fn = GetFullPathNameA(user, MAX_PATH, full, NULL);
        if (fn && fn < MAX_PATH) hos_log("hos: user folder %s", full);
        /* (a save is <user>\save\<32 hex digits>\<name>: about 80 more characters, and paths stop at MAX_PATH - 1) */
        if (fn + 80 >= MAX_PATH)
            hos_log("hos: the user folder's path is %lu characters and paths stop at %d here: save files under it may not fit "
                    "(log `fs: ... longer than`); a shorter folder is safer", (unsigned long)fn, MAX_PATH - 1);
        /* (the exe's manifest, scripts/win_build.py, sets the UTF-8 code page: argv and the -A calls take any name) */
        if (GetACP() == CP_UTF8) hos_log("hos: file names in UTF-8 (code page 65001)");
        else hos_log("hos: code page %u, not UTF-8 (Windows before 10 1903?): a folder named outside it cannot be opened",
                     GetACP());
    }
#endif
    CreateDirectoryA(hos_user_dir, NULL);
    gparam_fx_prepare();   /* HOS_GPARAM_FX: write the effect toggles' gparams into <user>/gparam_fx first */
    if (!reserve_guest(image)) {
        fatal_error("cannot reserve the guest window\n");
        return 1;
    }
#ifdef A64_MEM_ZERO
    web_fs_init(NULL, hos_romfs_dir);
    /* (the whole file, no range: the server sends it brotli-compressed, 85 -> 26 MB) */
    const int got = web_fetch_all(image, A64_MEM + IMAGE_BASE, GUEST_SPACE - IMAGE_BASE);
    if (got < 0) {
        fatal_error("cannot fetch %s\n", image);
        return 1;
    }
    size_t n = (size_t)got;
#else
    size_t n = 0;
#if defined(_WIN32) && defined(A64_WRITE_TRACK)
    /* HOS_IMAGE_FILEVIEW=1: the view holds the file's whole 64 KB granules; only its last part is read here (the size
       check below is the same as for a read) */
    extern uint64_t hos_image_view_lo, hos_image_view_hi;
    int hos_image_view_finish(const char *path, uint8_t *window, uint64_t image_off, size_t *n);
    if (hos_image_view_hi > hos_image_view_lo) {
        if (!hos_image_view_finish(image, A64_MEM, IMAGE_BASE, &n))
            hos_log("mem: HOS_IMAGE_FILEVIEW: the image's last part could not be read");
    } else
#endif
    {
        FILE *f = fopen(image, "rb");
        if (!f) {
            fatal_error("cannot open %s\n", image);
            return 1;
        }
        /* exactly the file's size: a read into "the rest of the guest window" (~4 GB) made Windows commit physical memory
           for ~2 GB of it before the game ran (the whole heap was resident from the start, ~1.3 GB of it never used) */
        fseek(f, 0, SEEK_END);
        const long long file_size = _ftelli64(f);
        fseek(f, 0, SEEK_SET);
        if (file_size > 0) hos_commit(IMAGE_BASE, (uint64_t)file_size);
        n = file_size > 0 && (uint64_t)file_size <= GUEST_SPACE - IMAGE_BASE
                ? fread(A64_MEM + IMAGE_BASE, 1, (size_t)file_size, f) : 0;
        fclose(f);
    }
#endif
    if (IMAGE_BASE + n != hos_image_end) {
        fatal_error("%s: %zu bytes, the lifted code expects %#llx: lift and image do not match\n", image, n,
                (unsigned long long)(hos_image_end - IMAGE_BASE));
        return 1;
    }
    hos_mem_init(hos_image_end);
#ifndef _WIN32
    /* Enforce PROT_READ on .rodata segments so read-only segments are not writable */
    {   /* (only whole host pages inside each segment: with 16 KB pages a rounded range would cover writable data) */
        static const uint64_t ro[][2] = {{2224205824ULL, 13713408ULL},   /* main .rodata */
                                         {2260815872ULL, 176128ULL},     /* subsdk0 .rodata */
                                         {2324262912ULL, 6225920ULL}};   /* sdk .rodata */
        const uint64_t page = (uint64_t)sysconf(_SC_PAGESIZE);
        for (int i = 0; i < 3; i++) {
            const uint64_t lo = (ro[i][0] + page - 1) & ~(page - 1), hi = (ro[i][0] + ro[i][1]) & ~(page - 1);
            if (hi > lo) mprotect(A64_MEM + lo, (size_t)(hi - lo), PROT_READ);
        }
    }
    hos_log("mem: [0, 0x01000000) and [0x07000000, 0x80000000) PROT_NONE (system region [0x01000000, 0x07000000) open for thread stacks/objects), .rodata segments PROT_READ enforced");
#endif
    {   /* (afterglow) Widescreen and ultrawide: HOS_ASPECT=<ratio> (2.3889 for 3440x1440), else the Insert menu's
           Ultrawide (off unless it says 1) takes the main monitor's shape. The game's picture takes that shape at its own height (Hor+:
           the world wider at the sides), its 16:9 cameras the picture's ratio, the movies the middle 16:9 band; the HUD and menus
           widen with it in mode 1 and stay in the band in mode 2 (host/uw_mode1.c; the picture itself: HOS_UW_KEEP_RSW=2). */
        const char *e = getenv("HOS_ASPECT");
        float want = e ? (float)atof(e) : 0.0f;
        if (!e) {
            /* the mode the port will run, Auto included (host/uw_defaults.c); the size below shapes the picture */
            const int uw_mode = hos_uw_effective_mode();
            const int sw = GetSystemMetrics(SM_CXSCREEN), sh = GetSystemMetrics(SM_CYSCREEN);
            if (uw_mode && sh > 0) want = (float)sw / (float)sh;
        }
        const double game = 16.0 / 9.0;
        if (want > game * 1.01) {
            double r = want > 32.0 / 9.0 ? 32.0 / 9.0 : want;
            uint32_t hos_output_size(int height);   /* (host/nn_applet.c: the game's picture height, 1080) */
            const unsigned oh = hos_output_size(1), ow = (unsigned)(oh * r / 8 + 0.5) * 8;   /* (whole multiples of 8 pixels) */
            const float ratio = (float)ow / (float)oh;
            hos_aspect_ratio = ratio;
            hos_log("boot: widescreen: ratio %.4f (%ux%u at the game's height), the game's %ux%u picture stretched to it", (double)ratio, ow, oh,
                    hos_output_size(0), oh);
        } else if (want > 1.0f) {
            hos_log("boot: widescreen: a %.4f screen is not wider than 16:9: the game's own picture", (double)want);
        }
    }
    hos_uw_defaults_apply();   /* the resolved mode fills in its own knobs, where the environment sets none */
    hos_log("boot: image %zu MB at %#llx, %llu MB of memory for the game", n >> 20, IMAGE_BASE,
            (unsigned long long)(hos_total_memory >> 20));
    void hos_mods_init(const char *image_path);
    hos_mods_init(image);   /* mods.c: <exe folder>\mods (RomFS files) */
    void hos_plugin_boot(void);
    hos_plugin_boot();   /* hos_plugin.c: EDEN_NX2_PLUGIN (Lichii plugin ABI), before any guest code */

    Ctx *c = hos_boot_main_thread(hos_main_stack_size);
    uint64_t sp = c->x[31];
    void hos_prof_start(void);
    hos_prof_start();   /* HOS_PROFILE=<seconds> (host/posix/prof.c, host/win/prof.c) */
#ifdef _WIN32
    /* HOS_MEM_REPORT=<seconds> / HOS_MEM_TRIM=<seconds> (host/win/mem_report.c): what the memory is made of */
    void hos_mem_report_start(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
    hos_mem_report_start(A64_HOST_BASE, GUEST_SPACE, HOS_SYSTEM_BASE, HOS_SYSTEM_END, hos_image_base, hos_image_end);
    timeBeginPeriod(1);   /* 1 ms timer resolution: the 60 Hz vsync and the game's frame pacing sleep in short steps */
    no_power_throttling();
#endif
    void hos_display_start(void);
    hos_display_start();  /* the game's window; HOS_HEADLESS=1 for none */
    /* nn::init::Start's order (sdk+0xfa060), with rtld's three callbacks done here: f1 only marks rtld initialized,
       f2 is every module's DT_INIT, f3 the DT_FINIs (not needed: we never return from nnMain to unload). */
    call_guest(c, hos_entry_init_libc0, sp, "_init_libc0");
    c->x[0] = hos_thread_handle(hos_self());   /* the main thread's handle */
    c->x[1] = 0;                               /* program arguments: none (an unmapped address) */
    call_guest_args(c, hos_entry_nnosInitialize, sp, "nnosInitialize");
    void hos_thread_adopt_guest(HosThread *t);
    hos_thread_adopt_guest(hos_self());
    call_guest(c, hos_entry_init_libc1, sp, "_init_libc1");
    /* nninitInitializeSdkModule (sdk+0xfa000) only opens the SDK's service clients (sm:, diag, oe, aoc, err, fs,
       pctl) over IPC; the HLE stands in for every one of them, so it is not run. */
    call_guest(c, hos_entry_nninitStartup, sp, "nninitStartup");
    call_guest(c, hos_entry_init_libc2, sp, "_init_libc2");
    for (int i = 0; i < hos_module_count; i++) {
        char what[64];
        snprintf(what, sizeof what, "%s DT_INIT", hos_module_name[i]);
        call_guest(c, hos_module_init[i], sp, what);
    }
    call_guest(c, hos_entry_nnMain, sp, "nnMain");
    hos_log("nnMain returned");
    return 0;
}

typedef struct StubWhitelistEntry {
    const char *sym;
    uint64_t ret_val;
    const char *reason;
} StubWhitelistEntry;

static const StubWhitelistEntry g_stub_whitelist[] = {
    { "_ZN2nn4diag13GetSymbolNameEPcmm", 0, "Non-critical symbol name query fallback" },
    { "_ZN2nn4nifm10InitializeEv", 0, "Network interface manager initialization stub" },
    { "_ZN2nn4nifm20CancelNetworkRequestEv", 0, "Cancel network request offline stub" },
    { "_ZN2nn2oe26IsLanguageSelectionLimitedEv", 0, "Language selection is unlimited on PC" },
    { "_ZN2nn2ro12ProtectRelroEPKvS2_S2_S2_S2_", 0, "RELRO write protection handled by host recompiler" },
    { "_ZN2nn6socket10InitializeERKNS0_6ConfigE", 0, "Socket library initialization stub returning ResultSuccess" },
    { "_ZN2nn6socket13IsInitializedEv", 1, "Socket library IsInitialized query returning true consistent with Initialize" },
    { NULL, 0, NULL }
};

#include "main_plt_syms.h"

static int hos_is_traced_plt_sym(const char *sym) {
    if (!sym) return 0;
    int has_nn = (strstr(sym, "nn") != NULL || strstr(sym, "NN") != NULL || strstr(sym, "Nn") != NULL ||
                  strstr(sym, "nvn") != NULL || strstr(sym, "NVN") != NULL || strstr(sym, "Nvn") != NULL);
    if (!has_nn) return 0;
    if (strstr(sym, "Lock") || strstr(sym, "Unlock") ||
        strstr(sym, "GetCurrentThread") || strstr(sym, "GetSystemTick") ||
        strstr(sym, "GetTlsValue") || strstr(sym, "SetTlsValue")) {
        return 0;
    }
    return 1;
}

static uint32_t s_main_plt_trace_seq = 0;
int hos_plt_trace_on;   /* (a64.h) set in game_main; a lift older than the flag calls hos_trace_plt on every PLT call */
void hos_trace_plt(Ctx *c, unsigned int idx) {
    /* HOS_TRACE_FIRST=1: the first call of each import on any thread, to diff against an emulator's */
    static int first = -1;
    static uint8_t seen[880];
    if (first < 0) first = getenv("HOS_TRACE_FIRST") != NULL;
    if (first && idx < 880 && !__atomic_exchange_n(&seen[idx], 1, __ATOMIC_RELAXED)) {
        HosThread *t = hos_self();
        hos_log("[PLT FIRST] %s %s", t ? hos_thread_name(t) : "?", g_main_plt_syms[idx] ? g_main_plt_syms[idx] : "?");
    }
    if (hos_trace < 1 || idx >= 880) return;
    HosThread *self = hos_self();
    if (!self) return;
    const char *tname = hos_thread_name(self);
    if (!tname || (strcmp(tname, "MainThread") != 0 && strcmp(tname, "main") != 0)) return;
    const char *sym = g_main_plt_syms[idx];
    if (!sym || !hos_is_traced_plt_sym(sym)) return;
    uint32_t seq = __atomic_add_fetch(&s_main_plt_trace_seq, 1, __ATOMIC_RELAXED);
    hos_log("[HLE TRACE %03u] [TID MainThread] %s", seq, sym);
    if (strstr(sym, "nvnBootstrapLoader")) {
        hos_log("[hos MainThread] Reached first NVN2 call (nvnBootstrapLoader)");
        if (getenv("HOS_STOP_AT_NVN")) {
            exit(0);
        }
    }
}

void a64_unimplemented(Ctx *c, const char *sym, int *seen) {
    static uint32_t total_hits = 0;
    uint32_t hit_idx = __atomic_add_fetch(&total_hits, 1, __ATOMIC_RELAXED);

    for (const StubWhitelistEntry *e = g_stub_whitelist; e->sym; e++) {
        if (strcmp(sym, e->sym) == 0) {
            if (!*seen) {
                *seen = 1;
                hos_log("[STUB #%u] Whitelisted non-aborting stub: %s (reason: %s, return: %#llx, lr: %#llx)",
                        hit_idx, sym, e->reason, (unsigned long long)e->ret_val, (unsigned long long)c->x[30]);
            }
            c->x[0] = e->ret_val;
            return;
        }
    }

    hos_log("[STUB #%u] FATAL: Unimplemented imported symbol called: %s (lr: %#llx, thread: %s)",
            hit_idx, sym, (unsigned long long)c->x[30], hos_thread_name(hos_self()));
    hos_fatal(c, "Unimplemented imported symbol called: %s", sym);
}

/* The window belongs on the process's main thread (SDL), so the game runs on a thread of its own, with the
   stack the guest main thread's lifted code needs (the main thread has the system's 8 MB): host/posix/display_sdl.c */
static int game_argc;
static char **game_argv;
#ifndef _WIN32
static void on_term_signal(int sig) {
    _exit(128 + sig);
}
static void on_usr1_signal(int sig) {
    (void)sig;
    hos_threads_dump();
}
#endif
static DWORD WINAPI game_thread(void *p) {
    (void)p;
    ExitProcess((UINT)game_main(game_argc, game_argv));
}
#ifdef _WIN32
static int win_redirected(HANDLE h) {
    const DWORD t = GetFileType(h);
    if (t == FILE_TYPE_PIPE || t == FILE_TYPE_DISK) return 1;
    DWORD mode;
    return t == FILE_TYPE_CHAR && !GetConsoleMode(h, &mode);
}
/* GUI subsystem: attach to the caller's console, or --console opens one; redirected handles stay untouched. */
static void win_console(int want) {
    HANDLE in = GetStdHandle(STD_INPUT_HANDLE), out = GetStdHandle(STD_OUTPUT_HANDLE);
    HANDLE err = GetStdHandle(STD_ERROR_HANDLE);
    if (win_redirected(in) || win_redirected(out) || win_redirected(err)) { win_stdio_redirected = 1; return; }
    if (want ? !AllocConsole() : !AttachConsole(ATTACH_PARENT_PROCESS)) return;
    freopen("CONOUT$", "w", stdout);
    freopen("CONOUT$", "w", stderr);
    freopen("CONIN$", "r", stdin);
    win_console_attached = 1;
}
#endif
#ifdef AFTERGLOW_GAME_LIB
int hos_main(int argc, char **argv) {
#else
int main(int argc, char **argv) {
#endif
    int want_console = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--console")) {
            want_console = 1;
            for (int j = i--; j < argc; j++) argv[j] = argv[j + 1];
            argc--;
        }
    }
    (void)want_console;
#ifndef _WIN32
    // a closed 0-2 would become the lock fd and log into it; children inherit these, so no CLOEXEC.
    for (int fd = 0; fd < 3; fd++) if (fcntl(fd, F_GETFD) < 0 && errno == EBADF) open("/dev/null", O_RDWR);
    /* no core dumps by default (they land on the root disk); HOS_KEEP_CORE=1 keeps the inherited limit */
    if (!getenv("HOS_KEEP_CORE")) setrlimit(RLIMIT_CORE, &(struct rlimit){0, 0});
    signal(SIGTERM, on_term_signal);
    signal(SIGINT, on_term_signal);
    signal(SIGUSR1, on_usr1_signal);
#ifdef __APPLE__
    signal(SIGPIPE, SIG_IGN);   /* (macOS has no MSG_NOSIGNAL) */
#endif
    setenv("SDL_NO_SIGNAL_HANDLERS", "1", 1);
#else
    win_console(want_console);
    _putenv("SDL_NO_SIGNAL_HANDLERS=1");
#endif
    int hos_display_init(void);
    void hos_display_loop(void);
    load_afterglow_env();
    hos_driver_cache_init(argc, argv);
    if (argc == 6 && !strcmp(argv[1], "--check-online")) {   /* (the launcher's Check server: no window, no game) */
        char msg[256];
        const int ok = hos_online_check(argv[2], argv[3], argv[4], argv[5], msg, sizeof msg);
        printf("%s %s\n", ok ? "@@done" : "@@error", msg);
        return ok ? 0 : 3;
    }
    const int lock = game_lock();
    if (lock == LOCK_BUSY) {   /* (no hos_log yet: log_start would rotate the running game's log away) */
        const char *why = "Afterglow is already running from this game folder";
        fprintf(stderr, "%s (%s is held)\n", why, game_lock_path);
        for (int i = 1; i < argc; i++)
            if (!strcmp(argv[i], "--prepare-shaders")) printf("@@error %s\n", why), fflush(stdout);
#ifdef _WIN32
        if (!win_console_attached && !win_stdio_redirected) win_message_box(why);
#endif
        return 4;
    }
    log_start();   /* (after afterglow.env: HOS_LOG_SYNC there decides how the first line is written) */
    if (lock == LOCK_NO_PATH) hos_log("hos: game lock: no path");
    else hos_log("hos: game lock %s: %s", game_lock_path, lock == LOCK_HELD ? "held" : "could not be opened (starting anyway)");
    hos_crash_init(AFTERGLOW_VERSION);   /* (HOS_CRASH_REPORT=1: host/win/crash.c) */
    game_argc = argc, game_argv = argv;
    const int window = hos_display_init();
#ifdef _WIN32
    HANDLE t = CreateThread(NULL, 64u << 20, game_thread, NULL, STACK_SIZE_PARAM_IS_A_RESERVATION, NULL);
#else
    HANDLE t = CreateThread(NULL, 64u << 20, game_thread, NULL, 0, NULL);
#endif
    if (!t) {
        fatal_error("cannot start the game's thread\n");
        return 1;
    }
    SetThreadDescription(t, L"Game");
    if (window) hos_display_loop();   /* (does not return: the window's events until the process ends) */
    WaitForSingleObject(t, INFINITE);
    return 0;
}
