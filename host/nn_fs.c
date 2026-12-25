/* nn::fs: mounts map to host folders.
     rom:      the game's RomFS (extracted by tools/nx.py romfs), read-only
     save:     <user>/save/<uid>     (MountSaveData / MountSaveDataReadOnly)
     cache:    <user>/cache/<index>  (MountCacheStorage)
     temp:     <user>/temp           (MountTemporaryStorage)
   hos_romfs_dir and hos_user_dir are set by hos_main.c. Reads are positional (ReadFile with an offset), so any number
   of guest threads can read one file at once. Results: switchbrew "Error codes" (module 2 = fs). */
#include "hos.h"
#include "gparam_fx.h"
#include "alt_files.h"
#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

const char *hos_romfs_dir, *hos_user_dir;

#define R_PATH_NOT_FOUND 0x202          /* fs::ResultPathNotFound */
#define R_PATH_EXISTS 0x402             /* fs::ResultPathAlreadyExists */
#define R_NOT_MOUNTED 0xCA02            /* fs::ResultInvalidMountName-ish: no such mount */
#define R_TARGET_NOT_FOUND 0x7D402      /* fs::ResultTargetNotFound (save data) */

/* writable: 0 read-only, MOUNT_RW, or MOUNT_SCRATCH (temp storage: written, never kept for the game) */
enum { MOUNT_RW = 1, MOUNT_SCRATCH = 2 };
typedef struct { char name[32]; char root[MAX_PATH]; int writable; } Mount;
static Mount mounts[16];
static int nmounts;
static SRWLOCK mount_lock = SRWLOCK_INIT;

static void mount(const char *name, const char *root, int writable) {
    AcquireSRWLockExclusive(&mount_lock);
    int i;
    for (i = 0; i < nmounts && strcmp(mounts[i].name, name); i++) {}
    if (i == nmounts && nmounts < 16) nmounts++;
    snprintf(mounts[i].name, sizeof mounts[i].name, "%s", name);
    snprintf(mounts[i].root, sizeof mounts[i].root, "%s", root);
    mounts[i].writable = writable;
    ReleaseSRWLockExclusive(&mount_lock);
    if (writable) CreateDirectoryA(root, NULL);
    hos_log("fs: mounted %s: -> %s", name, root);
}

int hos_mods_romfs(const char *rel, char *out, size_t cap);   /* mods.c */
int hos_mods_dir_extras(const char *rel, const char *base_dir, void (*fn)(void *, const char *, int, uint64_t), void *arg);

/* a path longer than the buffers is refused, never cut short: a cut save name is another file */
static int path_fits(int n, size_t cap, const char *guest) {
    if (n >= 0 && (size_t)n < cap) return 1;
    static volatile LONG logged;
    if (InterlockedIncrement(&logged) <= 5)
        hos_log("fs: %s: its path on this PC is longer than %u characters, so it is not found: move the game, or its user "
                "folder, to a shorter folder", guest, (unsigned)cap - 1);
    return 0;
}

/* "mount:/a/b" -> host path (a mod's file instead of the RomFS one, when a mod has it: mods.c). Returns 0 if the mount
   is unknown or the path does not fit. */
static int host_path(const char *guest, char *out, size_t cap, int *writable) {
    const char *colon = strchr(guest, ':');
    if (!colon) return 0;
    size_t n = (size_t)(colon - guest);
    int ok = 0, len = 0;
    AcquireSRWLockShared(&mount_lock);
    for (int i = 0; i < nmounts; i++) {
        if (strlen(mounts[i].name) == n && !strncmp(mounts[i].name, guest, n)) {
            const char *rest = colon + 1;
            while (*rest == '/') rest++;
            if (mounts[i].writable || !hos_mods_romfs(rest, out, cap)) len = snprintf(out, cap, "%s/%s", mounts[i].root, rest);
            if (writable) *writable = mounts[i].writable;
            ok = 1;
            break;
        }
    }
    ReleaseSRWLockShared(&mount_lock);
    if (ok && !path_fits(len, cap, guest)) ok = 0;
    for (char *p = out; ok && *p; p++) if (*p == '/') *p = '\\';
    return ok;
}

/* For other OS layer parts that open game files themselves (videos): "mount:/a/b" -> host path, 0 if unknown. */
int hos_fs_host_path(const char *guest, char *out, size_t cap) { return host_path(guest, out, cap, NULL); }

static const char *gstr(uint64_t a) { return a ? (const char *)GP(a) : ""; }

static void make_dirs(const char *path) {   /* every parent of path */
    char tmp[MAX_PATH];
    snprintf(tmp, sizeof tmp, "%s", path);
    for (char *p = tmp + 3; *p; p++)
        if (*p == '\\') { *p = 0; CreateDirectoryA(tmp, NULL); *p = '\\'; }
}

/* ---- handles: a FileHandle / DirectoryHandle is one pointer-sized value; ours are table indices + 1 ----------- */
typedef struct { char name[MAX_PATH]; int is_dir; uint64_t size; } ExtraEntry;   /* (a listed folder's mod-only entries) */
typedef struct {
    HANDLE h; int writable; HANDLE find; WIN32_FIND_DATAA fd; int find_done, is_dir; char path[MAX_PATH];
    ExtraEntry *extras; int nextras, extra_pos;
    char host[MAX_PATH], temp[MAX_PATH];   /* (HOS_SAVE_ATOMIC: the file, and the copy this handle reads and writes) */
} Handle;
static Handle *handles[4096];
static SRWLOCK handle_lock = SRWLOCK_INIT;

static uint64_t new_handle(Handle *h) {
    AcquireSRWLockExclusive(&handle_lock);
    for (int i = 0; i < 4096; i++)
        if (!handles[i]) { handles[i] = h; ReleaseSRWLockExclusive(&handle_lock); return (uint64_t)i + 1; }
    ReleaseSRWLockExclusive(&handle_lock);
    hos_fatal(NULL, "fs: out of handles");
    return 0;
}
static Handle *get_handle(Ctx *c, uint64_t id) {
    Handle *h = id && id <= 4096 ? handles[id - 1] : NULL;
    if (!h) hos_fatal(c, "fs: bad handle %#llx", (unsigned long long)id);
    return h;
}
static void free_handle(uint64_t id) {
    AcquireSRWLockExclusive(&handle_lock);
    if (id && id <= 4096) handles[id - 1] = NULL;
    ReleaseSRWLockExclusive(&handle_lock);
}

/* ---- HOS_SAVE_ATOMIC=1 (windows): a file opened for writing in a save or cache mount is written in a copy under
   <user>\atomic, and the copy as it stands replaces the file in one rename at CloseFile and at Commit: a crash or a
   full disk leaves the last whole file, never half of one. Off (default): the file itself, as before. ---- */
static int fs_trace(void);
#ifdef _WIN32
static SRWLOCK atomic_lock = SRWLOCK_INIT;   /* (copies are made, published and removed one at a time) */
static int atomic_on;
static BOOL CALLBACK atomic_init(PINIT_ONCE once, PVOID arg, PVOID *ctx) {
    (void)once, (void)arg, (void)ctx;
    const char *e = getenv("HOS_SAVE_ATOMIC");
    if (!e || !atoi(e)) return TRUE;
    char dir[MAX_PATH], pat[MAX_PATH];
    snprintf(pat, sizeof pat, "%s\\afterglow.lock", hos_user_dir);   /* (held until the process ends) */
    if (CreateFileA(pat, GENERIC_WRITE | DELETE, 0, NULL, OPEN_ALWAYS, FILE_ATTRIBUTE_HIDDEN | FILE_FLAG_DELETE_ON_CLOSE, NULL) == INVALID_HANDLE_VALUE)
        hos_log("fs: %s is in use by another Afterglow (error %lu): the two may overwrite each other's saves", hos_user_dir, GetLastError());
    snprintf(dir, sizeof dir, "%s\\atomic", hos_user_dir);
    CreateDirectoryA(dir, NULL);
    snprintf(pat, sizeof pat, "%s\\*", dir);
    WIN32_FIND_DATAA fd;
    HANDLE f = FindFirstFileA(pat, &fd);
    int stale = 0;
    if (f != INVALID_HANDLE_VALUE) {   /* (copies of a run that ended without publishing them: its saves stay as they were) */
        do {
            const unsigned long pid = strtoul(fd.cFileName, NULL, 10);
            if (!pid || (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) continue;
            HANDLE p = OpenProcess(SYNCHRONIZE, FALSE, pid);
            const int live = p && WaitForSingleObject(p, 0) == WAIT_TIMEOUT;
            if (p) CloseHandle(p);
            char old[MAX_PATH];
            snprintf(old, sizeof old, "%s\\%s", dir, fd.cFileName);
            if (!live && DeleteFileA(old)) stale++;
        } while (FindNextFileA(f, &fd));
        FindClose(f);
    }
    hos_log("fs: files written through copies in %s, each replaced whole at close and commit (HOS_SAVE_ATOMIC; %d old copies removed)",
            dir, stale);
    atomic_on = 1;
    return TRUE;
}
static int save_atomic(void) {
    static INIT_ONCE once = INIT_ONCE_STATIC_INIT;
    InitOnceExecuteOnce(&once, atomic_init, NULL, NULL);
    return atomic_on;
}
static int atomic_name(char *out, size_t cap, const char *ext) {   /* 0: the name does not fit (a long user folder) */
    static volatile LONG n;
    const int len = snprintf(out, cap, "%s\\atomic\\%lu-%ld.%s", hos_user_dir, (unsigned long)GetCurrentProcessId(),
                             (long)InterlockedIncrement(&n), ext);
    return len >= 0 && (size_t)len < cap;
}
/* the copy another open handle of the same file reads and writes, or 0 */
static int atomic_temp_of(const char *host, char *temp, size_t cap) {
    int found = 0;
    AcquireSRWLockShared(&handle_lock);
    for (int i = 0; i < 4096 && !found; i++)
        if (handles[i] && handles[i]->temp[0] && !_stricmp(handles[i]->host, host))
            snprintf(temp, cap, "%s", handles[i]->temp), found = 1;
    ReleaseSRWLockShared(&handle_lock);
    return found;
}
/* (under atomic_lock) the file's live copy, made from the file for a writer: INVALID_HANDLE_VALUE = open the file */
static HANDLE atomic_open_file(const char *host, int want_write, char *temp, size_t cap) {
    if (!atomic_temp_of(host, temp, cap)) {
        temp[0] = 0;
        if (!want_write) return INVALID_HANDLE_VALUE;
        if (!atomic_name(temp, cap, "tmp")) {
            hos_log("fs: %s: no room for its copy's name (the user folder's path is too long): written in place", host);
            temp[0] = 0;
            return INVALID_HANDLE_VALUE;
        }
        if (!CopyFileA(host, temp, TRUE)) { temp[0] = 0; return INVALID_HANDLE_VALUE; }   /* (no such file: as before) */
    }
    HANDLE h = CreateFileA(temp, GENERIC_READ | (want_write ? GENERIC_WRITE : 0), FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        hos_log("fs: %s: its copy %s could not be opened (error %lu): written in place", host, temp, GetLastError());
        temp[0] = 0;
    }
    return h;
}
/* the handle's copy as it stands now replaces the file: copied out, flushed, renamed over it in one step */
static void atomic_publish(Handle *fh) {
    char pub[MAX_PATH];
    HANDLE out = atomic_name(pub, sizeof pub, "pub")
                     ? CreateFileA(pub, GENERIC_WRITE | DELETE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL)
                     : (SetLastError(ERROR_FILENAME_EXCED_RANGE), INVALID_HANDLE_VALUE);
    if (out == INVALID_HANDLE_VALUE) {
        hos_log("fs: %s not saved: no copy could be made (error %lu)", fh->host, GetLastError());
        return;
    }
    enum { CHUNK = 1 << 16 };
    char *buf = (char *)malloc(CHUNK);
    int ok = buf != NULL;
    uint64_t off = 0;
    while (ok) {
        OVERLAPPED ov = {0};
        ov.Offset = (DWORD)off, ov.OffsetHigh = (DWORD)(off >> 32);
        DWORD got = 0, put = 0;
        if (!ReadFile(fh->h, buf, CHUNK, &got, &ov)) { ok = GetLastError() == ERROR_HANDLE_EOF; break; }
        if (!got) break;
        ok = WriteFile(out, buf, got, &put, NULL) && put == got;
        off += got;
    }
    free(buf);
    ok = ok && FlushFileBuffers(out);
    int done = 0;
    if (ok) {   /* (POSIX rename: replaces the file even while another handle has it open) */
        char abs[MAX_PATH];
        const DWORD n = GetFullPathNameA(fh->host, MAX_PATH, abs, NULL);
        struct { DWORD flags; HANDLE root; DWORD len; WCHAR name[MAX_PATH]; } ri = {0x1 | 0x2, NULL, 0, {0}};
        const int wn = n && n < MAX_PATH ? MultiByteToWideChar(CP_ACP, 0, abs, -1, ri.name, MAX_PATH) : 0;
        if (wn > 1) {
            ri.len = (DWORD)(wn - 1) * sizeof(WCHAR);
            done = SetFileInformationByHandle(out, (FILE_INFO_BY_HANDLE_CLASS)22 /* FileRenameInfoEx */, &ri, sizeof ri);
        }
    }
    CloseHandle(out);
    for (int i = 0; ok && !done && i < 50; i++) {   /* (older Windows, or a file system without it) */
        done = MoveFileExA(pub, fh->host, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
        if (!done) Sleep(10);
    }
    if (ok && !done && (done = CopyFileA(pub, fh->host, FALSE)) != 0)
        hos_log("fs: %s could not be replaced in one step: written over in place", fh->host);
    if (!done) hos_log("fs: %s not saved (error %lu): the file stays as it was", fh->host, GetLastError());
    else if (hos_trace || fs_trace()) hos_log("fs: %s saved whole (%llu bytes)", fh->host, (unsigned long long)off);
    DeleteFileA(pub);
}
/* CloseFile of a handle with a copy: a writer publishes it; the last handle of the copy removes it */
static void atomic_close(Handle *fh, uint64_t id) {
    const int away = hos_vcore_away();
    AcquireSRWLockExclusive(&atomic_lock);
    if (fh->writable) atomic_publish(fh);
    CloseHandle(fh->h);
    free_handle(id);
    char other[MAX_PATH];
    if (!atomic_temp_of(fh->host, other, sizeof other)) DeleteFileA(fh->temp);
    ReleaseSRWLockExclusive(&atomic_lock);
    if (away) hos_vcore_back();
}
/* Commit(mount): every copy still open for writing under the mount's folder replaces its file */
static void atomic_commit(const char *mount_name) {
    char root[MAX_PATH] = "";
    AcquireSRWLockShared(&mount_lock);
    for (int i = 0; i < nmounts; i++)
        if (!strcmp(mounts[i].name, mount_name) && mounts[i].writable) snprintf(root, sizeof root, "%s\\", mounts[i].root);
    ReleaseSRWLockShared(&mount_lock);
    for (char *p = root; *p; p++) if (*p == '/') *p = '\\';
    const size_t n = strlen(root);
    if (!n) return;
    const int away = hos_vcore_away();
    AcquireSRWLockExclusive(&atomic_lock);
    Handle *pub[64];
    int npub = 0;
    AcquireSRWLockShared(&handle_lock);
    for (int i = 0; i < 4096 && npub < 64; i++) {
        Handle *fh = handles[i];
        if (!fh || !fh->temp[0] || !fh->writable || _strnicmp(fh->host, root, n)) continue;
        int first = 1;   /* (one rename per copy, however many handles write it) */
        for (int k = 0; k < npub && first; k++) first = strcmp(pub[k]->temp, fh->temp) != 0;
        if (first) pub[npub++] = fh;
    }
    ReleaseSRWLockShared(&handle_lock);
    for (int k = 0; k < npub; k++) atomic_publish(pub[k]);   /* (a handle with a copy is closed only under atomic_lock) */
    ReleaseSRWLockExclusive(&atomic_lock);
    if (away) hos_vcore_back();
}
static int same_file(const char *a, const char *b) {   /* (case and repeated backslashes ignored: "save:/" ends in one) */
    for (;; a++, b++) {
        while (a[0] == '\\' && a[1] == '\\') a++;
        while (b[0] == '\\' && b[1] == '\\') b++;
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) return 0;
        if (!*a) return 1;
    }
}
/* a file open through a handle is not deleted or renamed: its copy would bring it back at close. Without the knob the
   file's handles share no delete, so Windows refuses it the same way. */
static int atomic_refused(const char *host, const char *what) {
    if (!save_atomic()) return 0;
    int open = 0;
    AcquireSRWLockShared(&handle_lock);
    for (int i = 0; i < 4096 && !open; i++) open = handles[i] && handles[i]->host[0] && same_file(handles[i]->host, host);
    ReleaseSRWLockShared(&handle_lock);
    if (open) hos_log("fs: %s %s refused: it is open (as without HOS_SAVE_ATOMIC)", what, host);
    return open;
}
#else
static int save_atomic(void) { return 0; }
static int atomic_refused(const char *host, const char *what) { (void)host, (void)what; return 0; }
#endif

/* ---- mounts --------------------------------------------------------------------------------------------------- */
HLE(_ZN2nn2fs22QueryMountRomCacheSizeEPm) { G64(ARG(0)) = 0x10000; RET(0); }
HLE(_ZN2nn2fs8MountRomEPKcPvm) {
    if (!hos_romfs_dir) hos_fatal(c, "fs: MountRom but no RomFS folder given (--romfs)");
    mount(gstr(ARG(0)), hos_romfs_dir, 0);
    RET(0);
}
/* (afterglow) MountRom(char const* name): the cacheless overload OoT uses (SDK 22). Left to the SDK it opens the
   file-system proxy over IPC and aborts on the empty reply. */
HLE(_ZN2nn2fs8MountRomEPKc) {
    if (!hos_romfs_dir) hos_fatal(c, "fs: MountRom but no RomFS folder given (--romfs)");
    mount(gstr(ARG(0)), hos_romfs_dir, 0);
    RET(0);
}

static void user_mount(const char *name, const char *sub, int kind) {
    char root[MAX_PATH];
    snprintf(root, sizeof root, "%s\\%s", hos_user_dir, sub);
    make_dirs(root);
    CreateDirectoryA(root, NULL);
    mount(name, root, kind);
}

/* nn::fs::IsSaveDataExisting(ApplicationId, account::Uid const&) -> bool */
HLE(_ZN2nn2fs18IsSaveDataExistingENS_13ApplicationIdERKNS_7account3UidE) {
    char root[MAX_PATH];
    snprintf(root, sizeof root, "%s\\save\\%016llx%016llx", hos_user_dir, (unsigned long long)G64(ARG(1) + 8),
             (unsigned long long)G64(ARG(1)));
    RET(GetFileAttributesA(root) != INVALID_FILE_ATTRIBUTES);
}
/* nn::fs::IsSaveDataExisting(account::Uid const&) -> bool: the calling application's save */
HLE(_ZN2nn2fs18IsSaveDataExistingERKNS_7account3UidE) {
    char root[MAX_PATH];
    snprintf(root, sizeof root, "%s\\save\\%016llx%016llx", hos_user_dir, (unsigned long long)G64(ARG(0) + 8),
             (unsigned long long)G64(ARG(0)));
    RET(GetFileAttributesA(root) != INVALID_FILE_ATTRIBUTES);
}
/* (afterglow) EnsureSaveData(account::Uid const&): the SDK's reads nn::am's application functions, never made here,
   and faulted on null after the title screen */
HLE(_ZN2nn2fs14EnsureSaveDataERKNS_7account3UidE) {
    char root[MAX_PATH];
    snprintf(root, sizeof root, "%s\\save\\%016llx%016llx\\", hos_user_dir, (unsigned long long)G64(ARG(0) + 8),
             (unsigned long long)G64(ARG(0)));
    make_dirs(root);
    RET(0);
}
/* MountSaveData(char const*, account::Uid const&) */
HLE(_ZN2nn2fs13MountSaveDataEPKcRKNS_7account3UidE) {
    char sub[64];
    snprintf(sub, sizeof sub, "save\\%016llx%016llx", (unsigned long long)G64(ARG(1) + 8), (unsigned long long)G64(ARG(1)));
    user_mount(gstr(ARG(0)), sub, MOUNT_RW);
    RET(0);
}
/* MountSaveDataReadOnly(char const*, ApplicationId, account::Uid const&) */
HLE(_ZN2nn2fs21MountSaveDataReadOnlyEPKcNS_13ApplicationIdERKNS_7account3UidE) {
    char sub[64];
    snprintf(sub, sizeof sub, "save\\%016llx%016llx", (unsigned long long)G64(ARG(2) + 8), (unsigned long long)G64(ARG(2)));
    user_mount(gstr(ARG(0)), sub, MOUNT_RW);
    RET(0);
}
HLE(_ZN2nn2fs21MountTemporaryStorageEPKc) { user_mount(gstr(ARG(0)), "temp", MOUNT_SCRATCH); RET(0); }
/* MountCacheStorage(char const*, int index) */
HLE(_ZN2nn2fs17MountCacheStorageEPKci) {
    char sub[32];
    snprintf(sub, sizeof sub, "cache\\%d", (int)ARG(1));
    user_mount(gstr(ARG(0)), sub, MOUNT_RW);
    RET(0);
}
/* CreateCacheStorage(int index, long size, long journal) */
HLE(_ZN2nn2fs18CreateCacheStorageEill) {
    char root[MAX_PATH];
    snprintf(root, sizeof root, "%s\\cache\\%d\\", hos_user_dir, (int)ARG(0));
    make_dirs(root);
    RET(0);
}
HLE(_ZN2nn2fs18DeleteCacheStorageEi) { RET(0); }
/* The cache-storage list: report the indices that exist on disk. Handle: one value; info: {s32 index, pad[0x1C]} */
static int cache_list_pos;
HLE(_ZN2nn2fs20OpenCacheStorageListEPNS0_22CacheStorageListHandleE) { G64(ARG(0)) = 1; cache_list_pos = 0; RET(0); }
HLE(_ZN2nn2fs20ReadCacheStorageListEPiPNS0_16CacheStorageInfoENS0_22CacheStorageListHandleEi) {
    int n = 0, max = (int)ARG(3);
    for (; cache_list_pos < 16 && n < max; cache_list_pos++) {
        char root[MAX_PATH];
        snprintf(root, sizeof root, "%s\\cache\\%d", hos_user_dir, cache_list_pos);
        if (GetFileAttributesA(root) != INVALID_FILE_ATTRIBUTES) {
            memset(GP(ARG(1) + 0x20 * n), 0, 0x20);
            G32(ARG(1) + 0x20 * n) = (uint32_t)cache_list_pos;
            n++;
        }
    }
    G32(ARG(0)) = (uint32_t)n;
    RET(0);
}
HLE(_ZN2nn2fs21CloseCacheStorageListENS0_22CacheStorageListHandleE) {}
HLE(_ZN2nn2fs7UnmountEPKc) {
    AcquireSRWLockExclusive(&mount_lock);
    for (int i = 0; i < nmounts; i++)
        if (!strcmp(mounts[i].name, gstr(ARG(0)))) { mounts[i] = mounts[--nmounts]; break; }
    ReleaseSRWLockExclusive(&mount_lock);
}
HLE(_ZN2nn2fs6CommitEPKc) {
    if (hos_trace || fs_trace()) hos_log("fs: Commit(%s)", gstr(ARG(0)));   /* (HOS_FS_TRACE: does the game commit after a save) */
#ifdef _WIN32
    if (save_atomic()) {
        char name[32];
        snprintf(name, sizeof name, "%s", gstr(ARG(0)));
        atomic_commit(name);
    }
#endif
    RET(0);
}
HLE(_ZN2nn2fs26SetPriorityOnCurrentThreadENS0_8PriorityE) {}

/* ---- files ---------------------------------------------------------------------------------------------------- */
int hos_blank_cached_icon(const char *guest, const char *host);   /* (totk_icon_cache.c: TOTK's fused weapon icons) */
/* HOS_FS_TRACE=1: every file opened (or not found) is logged */
static int fs_trace(void) {
    static int on = -1;
    if (on < 0) on = getenv("HOS_FS_TRACE") != NULL;
    return on;
}
/* OpenFile(FileHandle*, char const* path, int mode): mode bit 0 read, bit 1 write, bit 2 append */
HLE(_ZN2nn2fs8OpenFileEPNS0_10FileHandleEPKci) {
    char path[MAX_PATH];
    int writable = 0;
    const char *g = gstr(ARG(1));
    if (!host_path(g, path, sizeof path, &writable)) { hos_log("fs: OpenFile(%s): unknown mount, or too long", g); RET(R_PATH_NOT_FOUND); return; }
    int want_write = (ARG(2) & 6) != 0;
    if (want_write && !writable) { RET(R_PATH_NOT_FOUND); return; }
    /* (mkw-recomp) HOS_NO_MOVIES=1: MKW's WebM movies (cup openings, billboards, emblems) are not found, and the
       game goes on without them (decoded by nn_video.c otherwise) */
    if (!want_write && getenv("HOS_NO_MOVIES")) {
        const size_t n = strlen(g);
        if (n > 5 && !_stricmp(g + n - 5, ".webm")) {
            static int logged;
            if (!logged++) hos_log("fs: OpenFile(%s): movies are left out (HOS_NO_MOVIES)", g);
            RET(R_PATH_NOT_FOUND);
            return;
        }
    }
    { int hos_ultrawide_redirect(const char *guest, char *out, size_t cap);   /* (totk_ultrawide_ui.c: the HUD) */
      char alt[MAX_PATH];
      if (!want_write && hos_ultrawide_redirect(g, alt, sizeof alt)) snprintf(path, sizeof path, "%s", alt); }
    if (!want_write && hos_blank_cached_icon(g, path)) { RET(R_PATH_NOT_FOUND); return; }
    {   /* HOS_FS_OVERLAY=<folder> (a test): a file of the game's data found there is read in place of the game's own */
        const char *ov = getenv("HOS_FS_OVERLAY");
        const char *rel = !want_write && ov ? strstr(g, ":/") : NULL;
        if (rel) {
            char alt[MAX_PATH];
            snprintf(alt, sizeof alt, "%s/%s", ov, rel + 2);
            if (GetFileAttributesA(alt) != INVALID_FILE_ATTRIBUTES) {
                hos_log("fs: OpenFile(%s): from the overlay", g);
                snprintf(path, sizeof path, "%s", alt);
            }
        }
    }
    if (!want_write) {   /* HOS_GPARAM_FX: the effect toggles' re-wrapped drawparam gparams (gparam_fx_cache.c) */
        char alt[MAX_PATH];
        if (gparam_fx_override(g, alt, sizeof alt)) {
            hos_log("fs: OpenFile(%s): from the gparam_fx cache", g);
            snprintf(path, sizeof path, "%s", alt);
        }
    }
    if (!want_write) {   /* the files this port re-wraps for the game (alt_files.c: HOS_PAD_ART, HOS_UW_MODE1) */
        char alt[MAX_PATH];
        if (hos_alt_file(g, alt, sizeof alt)) {
            hos_log("fs: OpenFile(%s): from the port's re-wrapped copy", g);
            snprintf(path, sizeof path, "%s", alt);
        }
    }
    /* (afterglow: the host's file calls block, so the virtual core goes to another thread meanwhile, as
       Horizon would run another while this one waits for the file system. OoT's ARes loaders held it up to 250 ms) */
    const int away = hos_vcore_away();
    const int atomic = writable == MOUNT_RW && save_atomic();
    if (writable == MOUNT_SCRATCH && want_write && save_atomic()) {   /* (temp storage is scratch: no copy, no disk flush) */
        static volatile LONG told;
        if (!InterlockedExchange(&told, 1)) hos_log("fs: temp storage is written in place, not through copies (scratch; %s)", g);
    }
    char temp[MAX_PATH] = "";
    HANDLE h = INVALID_HANDLE_VALUE;
#ifdef _WIN32
    if (atomic) AcquireSRWLockExclusive(&atomic_lock), h = atomic_open_file(path, want_write, temp, sizeof temp);
#endif
    if (h == INVALID_HANDLE_VALUE)
        h = CreateFileA(path, GENERIC_READ | (want_write ? GENERIC_WRITE : 0), FILE_SHARE_READ | FILE_SHARE_WRITE | (atomic ? FILE_SHARE_DELETE : 0),
                        NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    Handle *fh = NULL;
    uint64_t id = 0;
    if (h != INVALID_HANDLE_VALUE) {   /* (listed before atomic_lock is let go: a second opener finds its copy) */
        fh = (Handle *)calloc(1, sizeof *fh);
        fh->h = h;
        fh->writable = want_write;
        snprintf(fh->path, sizeof fh->path, "%s", g);
        if (atomic) snprintf(fh->host, sizeof fh->host, "%s", path);   /* (every handle: atomic_refused) */
        if (temp[0]) snprintf(fh->temp, sizeof fh->temp, "%s", temp);
        id = new_handle(fh);
    }
#ifdef _WIN32
    if (atomic) ReleaseSRWLockExclusive(&atomic_lock);
#endif
    if (away) hos_vcore_back();
    if (!fh) {
        if (hos_trace || fs_trace()) hos_log("fs: OpenFile(%s, mode=%d): not found res=%#x", g, (int)ARG(2), R_PATH_NOT_FOUND);
        RET(R_PATH_NOT_FOUND);
        return;
    }
    G64(ARG(0)) = id;
    if (hos_trace || fs_trace()) hos_log("fs: OpenFile(%s, mode=%d) -> handle=%llu, res=0", g, (int)ARG(2), (unsigned long long)G64(ARG(0)));
    RET(0);
}

/* (U7) a movie is playing. The game's own decoder (the .bk2 movies; Bink linked statically, symbols stripped) leaves no
   HLE trace, but it reads the movie file steadily: the renderer pillarboxes such a picture on an ultrawide screen
   (host/rx_backend.c hands this to it as AgVkHost.movie_active). */
static int64_t movie_read_ns;
static int movie_path(const char *p) { return strstr(p, "/movie/") || strstr(p, "\\movie\\"); }
int hos_movie_file_active(void) {
    return movie_read_ns && hos_now_ns() - movie_read_ns < 750000000LL;   /* (750 ms: a Bink read can come in bursts) */
}
static uint64_t read_at(Ctx *c, uint64_t id, int64_t off, uint64_t buf, uint64_t size) {
    Handle *fh = get_handle(c, id);
    uint64_t done = 0;
    static int64_t delay_ns = -1, delay_after_ns;   /* HOS_FS_DELAY_MS=<ms>[,<after s>] (experiment): slower reads */
    if (delay_ns < 0) {
        const char *e = getenv("HOS_FS_DELAY_MS");
        delay_ns = e ? (int64_t)(atof(e) * 1e6) : 0;
        const char *a = e ? strchr(e, ',') : NULL;
        delay_after_ns = hos_now_ns() + (a ? (int64_t)(atof(a + 1) * 1e9) : 0);
    }
    if (delay_ns && hos_now_ns() >= delay_after_ns) {
        if (fs_trace()) hos_log("fs: read %s at %lld, %llu bytes", fh->path, (long long)off, (unsigned long long)size);
        hos_sleep_ns(delay_ns);
    }
    const int away = hos_vcore_away();   /* (as OpenFile: no core held through the read) */
    hos_commit(buf, size);   /* (the kernel writes it: a page only reserved fails the read, it does not fault) */
    BOOL ok = TRUE;
    DWORD err = 0;
    int en = 0;
    while (done < size) {
        OVERLAPPED ov = {0};
        int64_t o = off + (int64_t)done;
        ov.Offset = (DWORD)o;
        ov.OffsetHigh = (DWORD)(o >> 32);
        DWORD chunk = (DWORD)(size - done > 0x40000000 ? 0x40000000 : size - done), got = 0;
#ifndef _WIN32
        errno = 0;   /* (the posix ReadFile's EOF path sets no errno) */
#endif
        ok = ReadFile(fh->h, GP(buf + done), chunk, &got, &ov);
        if (!ok) {
            err = GetLastError();   /* (posix maps EFAULT and EIO both to 87: errno tells them apart) */
#ifndef _WIN32
            en = errno;
#endif
        }
        if (!ok || !got) break;
        done += got;
    }
    if (away) hos_vcore_back();
    LARGE_INTEGER fsz = {0};
    static int fail_lines;
    if (done < size && (!GetFileSizeEx(fh->h, &fsz) || off + (int64_t)done < fsz.QuadPart)
            && __atomic_fetch_add(&fail_lines, 1, __ATOMIC_RELAXED) < 50) {
        char why[64] = "ReadFile returned 0 bytes";
        if (!ok) snprintf(why, sizeof why, "ReadFile failed, error %lu, errno %d", (unsigned long)err, en);
        const uint64_t ga = buf & 0x00FFFFFFFFFFFFFFULL;   /* (the tag byte GP's A64_PTR drops) */
        hos_log("fs: read failed: %s at %lld, %llu bytes: %llu read of %lld, %s, buf %#llx (%s the guest window)",
                fh->path, (long long)off, (unsigned long long)size, (unsigned long long)done, (long long)fsz.QuadPart,
                why, (unsigned long long)buf, size <= HOS_GUEST_SPACE && ga <= HOS_GUEST_SPACE - size ? "inside" : "outside");
    }
    HOS_WRITTEN(GP(buf), (size_t)done);   /* (into guest memory: the GPU may read it) */
    if (hos_trace || fs_trace()) hos_log("fs: ReadFile(handle=%llu, path=%s, off=%lld, size=%llu) -> read=%llu",
            (unsigned long long)id, fh->path, (long long)off, (unsigned long long)size, (unsigned long long)done);
    {   /* HOS_FS_WATCH=<lo hex>:<hi hex> (debugging): reads into that guest range, with the file */
        static int on = -1;
        static unsigned long long wlo, whi;
        if (on < 0) on = getenv("HOS_FS_WATCH") && sscanf(getenv("HOS_FS_WATCH"), "%llx:%llx", &wlo, &whi) == 2;
        if (on && buf < whi && buf + done > wlo)
            hos_log("fs: read into watched memory: %s at %lld, %llu bytes to %#llx", fh->path, (long long)off,
                    (unsigned long long)done, (unsigned long long)buf);
    }
    if (done && movie_path(fh->path)) movie_read_ns = hos_now_ns();   /* (U7) a movie is playing */
    return done;
}

/* ReadFile(FileHandle, long offset, void* buf, unsigned long size) -> Result (must read it all) */
HLE(_ZN2nn2fs8ReadFileENS0_10FileHandleElPvm) {
    uint64_t n = read_at(c, ARG(0), (int64_t)ARG(1), ARG(2), ARG(3));
    RET(n == ARG(3) ? 0 : 0x2EE202);   /* fs::ResultOutOfRange */
}
/* ReadFile(unsigned long* read, FileHandle, long offset, void* buf, unsigned long size[, ReadOption const&]) */
HLE(_ZN2nn2fs8ReadFileEPmNS0_10FileHandleElPvm) {
    G64(ARG(0)) = read_at(c, ARG(1), (int64_t)ARG(2), ARG(3), ARG(4));
    RET(0);
}
HLE(_ZN2nn2fs8ReadFileEPmNS0_10FileHandleElPvmRKNS0_10ReadOptionE) {
    G64(ARG(0)) = read_at(c, ARG(1), (int64_t)ARG(2), ARG(3), ARG(4));
    RET(0);
}
/* GetFileSize(long*, FileHandle) */
HLE(_ZN2nn2fs11GetFileSizeEPlNS0_10FileHandleE) {
    Handle *fh = get_handle(c, ARG(1));
    LARGE_INTEGER sz;
    GetFileSizeEx(fh->h, &sz);
    G64(ARG(0)) = (uint64_t)sz.QuadPart;
    if (hos_trace || fs_trace()) hos_log("fs: GetFileSize(handle=%llu, path=%s) -> size=%lld, res=0", (unsigned long long)ARG(1), fh->path, (long long)sz.QuadPart);
    RET(0);
}
/* WriteFile(FileHandle, long offset, void const* buf, unsigned long size, WriteOption const&) */
HLE(_ZN2nn2fs9WriteFileENS0_10FileHandleElPKvmRKNS0_11WriteOptionE) {
    Handle *fh = get_handle(c, ARG(0));
    OVERLAPPED ov = {0};
    ov.Offset = (DWORD)ARG(1);
    ov.OffsetHigh = (DWORD)(ARG(1) >> 32);
    DWORD put = 0;
    hos_commit(ARG(2), ARG(3));   /* (the kernel reads it: see read_at) */
    WriteFile(fh->h, GP(ARG(2)), (DWORD)ARG(3), &put, &ov);
    RET(put == ARG(3) ? 0 : 0x2EE202);
}
HLE(_ZN2nn2fs11SetFileSizeENS0_10FileHandleEl) {
    Handle *fh = get_handle(c, ARG(0));
    LARGE_INTEGER sz;
    sz.QuadPart = (LONGLONG)ARG(1);
    SetFilePointerEx(fh->h, sz, NULL, FILE_BEGIN);
    SetEndOfFile(fh->h);
    RET(0);
}
/* HOS_FS_FLUSH=0: FlushFile leaves the written data to the OS cache instead of a disk flush on the game thread; the
   write order is the same, and HOS_SAVE_ATOMIC still flushes each copy before it replaces the file. Default: flush. */
static int fs_flush(void) {
    static volatile LONG on = -1;
    if (on < 0) {
        const char *e = getenv("HOS_FS_FLUSH");
        const LONG want = !e || atoi(e) != 0;
        if (InterlockedCompareExchange(&on, want, -1) == -1 && !want)
            hos_log("fs: FlushFile leaves the data to the OS cache, no disk flush (HOS_FS_FLUSH=0)");
    }
    return on;
}
HLE(_ZN2nn2fs9FlushFileENS0_10FileHandleE) {
    Handle *fh = get_handle(c, ARG(0));
    if (fs_flush()) FlushFileBuffers(fh->h);
    RET(0);
}
HLE(_ZN2nn2fs9CloseFileENS0_10FileHandleE) {
    Handle *fh = get_handle(c, ARG(0));
    if (movie_path(fh->path)) movie_read_ns = 0;   /* (U7) the movie file is closed: no movie, whatever the window says */
    if (hos_trace || fs_trace()) hos_log("fs: CloseFile(handle=%llu, path=%s)", (unsigned long long)ARG(0), fh->path);
#ifdef _WIN32
    if (fh->temp[0]) { atomic_close(fh, ARG(0)); free(fh); return; }
#endif
    CloseHandle(fh->h);
    free_handle(ARG(0));
    free(fh);
}

/* CreateFile(char const*, long size) */
HLE(_ZN2nn2fs10CreateFileEPKcl) {
    char path[MAX_PATH];
    int writable = 0;
    if (!host_path(gstr(ARG(0)), path, sizeof path, &writable) || !writable) { RET(R_PATH_NOT_FOUND); return; }
    make_dirs(path);
    HANDLE h = CreateFileA(path, GENERIC_WRITE, 0, NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) { RET(GetLastError() == ERROR_FILE_EXISTS ? R_PATH_EXISTS : R_PATH_NOT_FOUND); return; }
    LARGE_INTEGER sz;
    sz.QuadPart = (LONGLONG)ARG(1);
    SetFilePointerEx(h, sz, NULL, FILE_BEGIN);
    SetEndOfFile(h);
    CloseHandle(h);
    RET(0);
}
HLE(_ZN2nn2fs10DeleteFileEPKc) {
    char path[MAX_PATH];
    int writable = 0;
    if (!host_path(gstr(ARG(0)), path, sizeof path, &writable) || !writable || atomic_refused(path, "DeleteFile") ||
        !DeleteFileA(path)) { RET(R_PATH_NOT_FOUND); return; }
    RET(0);
}
HLE(_ZN2nn2fs15CreateDirectoryEPKc) {
    char path[MAX_PATH];
    int writable = 0;
    if (!host_path(gstr(ARG(0)), path, sizeof path, &writable) || !writable) { RET(R_PATH_NOT_FOUND); return; }
    make_dirs(path);
    RET(CreateDirectoryA(path, NULL) ? 0 : GetLastError() == ERROR_ALREADY_EXISTS ? R_PATH_EXISTS : R_PATH_NOT_FOUND);
}
static void delete_tree(const char *dir) {
    char pat[MAX_PATH];
    WIN32_FIND_DATAA fd;
    snprintf(pat, sizeof pat, "%s\\*", dir);
    HANDLE f = FindFirstFileA(pat, &fd);
    if (f != INVALID_HANDLE_VALUE) {
        do {
            if (!strcmp(fd.cFileName, ".") || !strcmp(fd.cFileName, "..")) continue;
            char sub[MAX_PATH];
            snprintf(sub, sizeof sub, "%s\\%s", dir, fd.cFileName);
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) delete_tree(sub);
            else if (!atomic_refused(sub, "DeleteDirectoryRecursively: file")) DeleteFileA(sub);
        } while (FindNextFileA(f, &fd));
        FindClose(f);
    }
    RemoveDirectoryA(dir);
}
HLE(_ZN2nn2fs26DeleteDirectoryRecursivelyEPKc) {
    char path[MAX_PATH];
    int writable = 0;
    if (!host_path(gstr(ARG(0)), path, sizeof path, &writable) || !writable) { RET(R_PATH_NOT_FOUND); return; }
    delete_tree(path);
    RET(0);
}
HLE(_ZN2nn2fs10RenameFileEPKcS2_) {
    char a[MAX_PATH], b[MAX_PATH];
    int w1 = 0, w2 = 0;
    if (!host_path(gstr(ARG(0)), a, sizeof a, &w1) || !host_path(gstr(ARG(1)), b, sizeof b, &w2) || !w1 || !w2) { RET(R_PATH_NOT_FOUND); return; }
    if (atomic_refused(a, "RenameFile") || atomic_refused(b, "RenameFile onto")) { RET(R_PATH_NOT_FOUND); return; }
    RET(MoveFileExA(a, b, MOVEFILE_REPLACE_EXISTING) ? 0 : R_PATH_NOT_FOUND);
}
/* a RomFS folder that only mods have: rom:/x -> some mod entry lies under x */
static void count_extra(void *arg, const char *name, int is_dir, uint64_t size) { (void)name, (void)is_dir, (void)size; ++*(int *)arg; }
static const char *rom_rel(const char *guest) {   /* the path inside the RomFS mount, or NULL */
    const char *colon = strchr(guest, ':');
    if (!colon || !hos_romfs_dir) return NULL;
    char root[MAX_PATH];
    if (!host_path(guest, root, sizeof root, NULL)) return NULL;
    AcquireSRWLockShared(&mount_lock);
    int rom = 0;
    for (int i = 0; i < nmounts; i++)
        if (strlen(mounts[i].name) == (size_t)(colon - guest) && !strncmp(mounts[i].name, guest, (size_t)(colon - guest)))
            rom = !mounts[i].writable && !strcmp(mounts[i].root, hos_romfs_dir);
    ReleaseSRWLockShared(&mount_lock);
    if (!rom) return NULL;
    const char *rest = colon + 1;
    while (*rest == '/') rest++;
    return rest;
}
static int is_mod_dir(const char *guest) {
    const char *rel = rom_rel(guest);
    int n = 0;
    if (rel) hos_mods_dir_extras(rel, "<", count_extra, &n);   /* ("<": no such folder: every entry counts) */
    return n > 0;
}

/* GetEntryType(DirectoryEntryType*, char const*): 0 directory, 1 file */
HLE(_ZN2nn2fs12GetEntryTypeEPNS0_18DirectoryEntryTypeEPKc) {
    char path[MAX_PATH];
    if (!host_path(gstr(ARG(1)), path, sizeof path, NULL)) { RET(R_PATH_NOT_FOUND); return; }
    hos_blank_cached_icon(gstr(ARG(1)), path);
    DWORD at = GetFileAttributesA(path);
    if (at == INVALID_FILE_ATTRIBUTES && is_mod_dir(gstr(ARG(1)))) at = FILE_ATTRIBUTE_DIRECTORY;   /* (only in mods) */
    if (fs_trace())
        hos_log("fs: GetEntryType(%s): %s", gstr(ARG(1)), at == INVALID_FILE_ATTRIBUTES ? "not found"
                : (at & FILE_ATTRIBUTE_DIRECTORY) ? "directory" : "file");
    if (at == INVALID_FILE_ATTRIBUTES) { RET(R_PATH_NOT_FOUND); return; }
    G32(ARG(0)) = (at & FILE_ATTRIBUTE_DIRECTORY) ? 0 : 1;
    RET(0);
}

/* ---- directories: DirectoryEntry = { char name[0x301]; pad[3]; s8 type at 0x304 (0 directory, 1 file); pad[3]; s64 size at 0x308 } ---- */
static void add_extra(void *arg, const char *name, int is_dir, uint64_t size) {
    Handle *dh = (Handle *)arg;
    if (!(dh->nextras & 15)) dh->extras = (ExtraEntry *)realloc(dh->extras, sizeof *dh->extras * (size_t)(dh->nextras + 16));
    ExtraEntry *e = &dh->extras[dh->nextras++];
    snprintf(e->name, sizeof e->name, "%s", name);
    e->is_dir = is_dir, e->size = size;
}
HLE(_ZN2nn2fs13OpenDirectoryEPNS0_15DirectoryHandleEPKci) {
    char path[MAX_PATH], pat[MAX_PATH];
    if (!host_path(gstr(ARG(1)), path, sizeof path, NULL)) { RET(R_PATH_NOT_FOUND); return; }
    snprintf(pat, sizeof pat, "%s\\*", path);
    Handle *dh = (Handle *)calloc(1, sizeof *dh);
    dh->is_dir = (int)ARG(2);   /* mode: 1 directories, 2 files, 3 both */
    snprintf(dh->path, sizeof dh->path, "%s", pat);   /* (for GetDirectoryEntryCount) */
    dh->find = FindFirstFileA(pat, &dh->fd);
    if (dh->find == INVALID_HANDLE_VALUE) dh->find_done = 1;
    if (rom_rel(gstr(ARG(1)))) hos_mods_dir_extras(rom_rel(gstr(ARG(1))), path, add_extra, dh);
    if (fs_trace())
        hos_log("fs: OpenDirectory(%s, mode %d)%s, %d entries from mods", gstr(ARG(1)), (int)ARG(2),
                dh->find == INVALID_HANDLE_VALUE ? ": not found" : "", dh->nextras);
    if (dh->find == INVALID_HANDLE_VALUE && !dh->nextras) { free(dh); RET(R_PATH_NOT_FOUND); return; }
    G64(ARG(0)) = new_handle(dh);
    RET(0);
}
/* ReadDirectory(long* count, DirectoryEntry* entries, DirectoryHandle, long max) */
HLE(_ZN2nn2fs13ReadDirectoryEPlPNS0_14DirectoryEntryENS0_15DirectoryHandleEl) {
    Handle *dh = get_handle(c, ARG(2));
    int64_t n = 0, max = (int64_t)ARG(3);
    while (n < max && !dh->find_done) {
        WIN32_FIND_DATAA *fd = &dh->fd;
        int isdir = (fd->dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
        int want = (isdir && (dh->is_dir & 1)) || (!isdir && (dh->is_dir & 2));
        if (strcmp(fd->cFileName, ".") && strcmp(fd->cFileName, "..") && want) {
            uint64_t e = ARG(1) + 0x310 * n;
            memset(GP(e), 0, 0x310);
            snprintf((char *)GP(e), 0x301, "%s", fd->cFileName);
            *(uint8_t *)GP(e + 0x304) = isdir ? 0 : 1;
            G64(e + 0x308) = ((uint64_t)fd->nFileSizeHigh << 32) | fd->nFileSizeLow;
            n++;
        }
        if (!FindNextFileA(dh->find, &dh->fd)) dh->find_done = 1;
    }
    while (n < max && dh->find_done && dh->extra_pos < dh->nextras) {   /* then the mods' own entries */
        const ExtraEntry *x = &dh->extras[dh->extra_pos++];
        if (!((x->is_dir && (dh->is_dir & 1)) || (!x->is_dir && (dh->is_dir & 2)))) continue;
        uint64_t e = ARG(1) + 0x310 * n;
        memset(GP(e), 0, 0x310);
        snprintf((char *)GP(e), 0x301, "%s", x->name);
        *(uint8_t *)GP(e + 0x304) = x->is_dir ? 0 : 1;
        G64(e + 0x308) = x->size;
        n++;
    }
    G64(ARG(0)) = (uint64_t)n;
    RET(0);
}
/* (afterglow) GetDirectoryEntryCount(long* count, DirectoryHandle): every entry the open mode lists, read or not */
HLE(_ZN2nn2fs22GetDirectoryEntryCountEPlNS0_15DirectoryHandleE) {
    Handle *dh = get_handle(c, ARG(1));
    int64_t n = 0;
    WIN32_FIND_DATAA fd;
    HANDLE f = dh->path[0] ? FindFirstFileA(dh->path, &fd) : INVALID_HANDLE_VALUE;
    if (f != INVALID_HANDLE_VALUE) {
        do {
            int isdir = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
            if (strcmp(fd.cFileName, ".") && strcmp(fd.cFileName, "..") &&
                ((isdir && (dh->is_dir & 1)) || (!isdir && (dh->is_dir & 2))))
                n++;
        } while (FindNextFileA(f, &fd));
        FindClose(f);
    }
    for (int i = 0; i < dh->nextras; i++)
        n += (dh->extras[i].is_dir && (dh->is_dir & 1)) || (!dh->extras[i].is_dir && (dh->is_dir & 2));
    G64(ARG(0)) = (uint64_t)n;
    RET(0);
}
HLE(_ZN2nn2fs14CloseDirectoryENS0_15DirectoryHandleE) {
    Handle *dh = get_handle(c, ARG(0));
    if (dh->find != INVALID_HANDLE_VALUE) FindClose(dh->find);
    free_handle(ARG(0));
    free(dh->extras);
    free(dh);
}
