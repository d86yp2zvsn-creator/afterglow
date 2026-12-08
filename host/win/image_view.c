/* (windows) HOS_IMAGE_FILEVIEW=1: the guest image as a copy-on-write view of image.bin (memory diet, cut 3;
   notes/afterglow/MEMORY_DIET.md). Off unless the switch is set.

   Without it the whole of image.bin (~177 MB) is read into the guest window at the start: every page of it is the
   process's own memory, resident, and two games hold two copies. With it, the window is reserved in three parts: the
   guest memory below the image, a view of the file's whole 64 KB granules mapped copy-on-write (PAGE_WRITECOPY) where the
   image goes, and the rest of the window. A page of the view that is never written stays a page of the file: in memory
   only once it is read (the ~82 MB of ARM code the lifted code never executes is never read), and one copy for every
   process that maps the same file (two_port.py hardlinks image.bin for both games). The first write to a page (the
   game's own data, the plugin's writes, a host read into a buffer there) gives this process a private copy of that page
   only; the file never changes. The file's last part (under 64 KB) is read into committed memory as before.

   The game sees the same bytes at the same addresses: the image needs no fix-ups at load (nx_image.py relocated it), so
   the view's pages are exactly what the read put there; svcQueryMemory answers from a fixed table, not from Windows.

   Needs the soft write watch build (A64_WRITE_TRACK, the default): a window in three allocations cannot be write-watched
   as one. While a game with the switch runs, image.bin cannot be replaced (a mapped file is in use): a lift that writes a
   new image.bin in the same folder waits for the game's end.

   hos_commit (hos_standins.c) commits around the view: the view is committed already and cannot be committed again. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

void hos_log(const char *fmt, ...);

#ifndef MEM_RESERVE_PLACEHOLDER
#define MEM_RESERVE_PLACEHOLDER 0x00040000
#endif
#ifndef MEM_REPLACE_PLACEHOLDER
#define MEM_REPLACE_PLACEHOLDER 0x00004000
#endif
#ifndef MEM_PRESERVE_PLACEHOLDER
#define MEM_PRESERVE_PLACEHOLDER 0x00000002
#endif

/* the view, as guest addresses (offsets in the window); equal when there is none */
uint64_t hos_image_view_lo, hos_image_view_hi;

typedef PVOID(WINAPI *VirtualAlloc2Fn)(HANDLE, PVOID, SIZE_T, ULONG, ULONG, void *, ULONG);
typedef PVOID(WINAPI *MapViewOfFile3Fn)(HANDLE, HANDLE, PVOID, ULONG64, SIZE_T, ULONG, ULONG, void *, ULONG);

/* HOS_IMAGE_FILEVIEW set to a number other than 0 */
static int switch_on(void) {
    const char *e = getenv("HOS_IMAGE_FILEVIEW");
    return e && atoi(e) != 0;
}

/* Reserves the window [window, window + window_size) with the view of path's whole 64 KB granules at window + image_off.
   1: done (hos_image_view_lo / _hi set; hos_image_view_finish reads the rest); 0: the switch is off, or the view could not
   be made (logged) and nothing is reserved: the caller reserves the window as before. */
int hos_image_view_reserve(const char *path, uint8_t *window, uint64_t window_size, uint64_t image_off) {
    hos_image_view_lo = hos_image_view_hi = 0;
    if (!switch_on()) return 0;
    const char *why = NULL;
    HANDLE file = INVALID_HANDLE_VALUE, section = NULL;
    uint8_t *below = NULL, *view = NULL, *rest = NULL;   /* (the placeholders / allocations made so far) */
    int view_mapped = 0;
    LARGE_INTEGER size = {0};
    uint64_t view_bytes = 0;
    VirtualAlloc2Fn valloc2 = NULL;
    MapViewOfFile3Fn map3 = NULL;
    HMODULE kb = GetModuleHandleA("kernelbase.dll");
    if (kb) {
        valloc2 = (VirtualAlloc2Fn)(void *)GetProcAddress(kb, "VirtualAlloc2");
        map3 = (MapViewOfFile3Fn)(void *)GetProcAddress(kb, "MapViewOfFile3");
    }
    if (!valloc2 || !map3) {
        why = "this Windows has no VirtualAlloc2 / MapViewOfFile3 (Windows 10 1803 or later)";
        goto fail;
    }
    if (image_off & 0xFFFF) {
        why = "the image's address is not on a 64 KB boundary";
        goto fail;
    }
    file = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, NULL, OPEN_EXISTING,
                       FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE || !GetFileSizeEx(file, &size) || size.QuadPart <= 0) {
        why = "image.bin cannot be opened or is empty";
        goto fail;
    }
    if ((uint64_t)size.QuadPart > window_size - image_off) {
        why = "image.bin is larger than the window above the image's address";
        goto fail;
    }
    view_bytes = (uint64_t)size.QuadPart & ~0xFFFFULL;
    if (!view_bytes) {
        why = "image.bin is under 64 KB";
        goto fail;
    }
    section = CreateFileMappingA(file, NULL, PAGE_READONLY, 0, 0, NULL);
    if (!section) {
        why = "CreateFileMapping failed";
        goto fail;
    }
    /* one placeholder for the whole window, split into [below the image) [the view) [the rest) */
    if (valloc2(GetCurrentProcess(), window, (SIZE_T)window_size, MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS,
                NULL, 0) != window) {
        why = "the window could not be reserved as a placeholder";
        goto fail;
    }
    rest = window;   /* (until split: the whole placeholder) */
    if (image_off) {
        if (!VirtualFree(window, (SIZE_T)image_off, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER)) {
            why = "the placeholder could not be split below the image";
            goto fail;
        }
        below = window, rest = window + image_off;
    }
    if (image_off + view_bytes < window_size) {
        if (!VirtualFree(window + image_off, (SIZE_T)view_bytes, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER)) {
            why = "the placeholder could not be split at the image's end";
            goto fail;
        }
        view = window + image_off, rest = window + image_off + view_bytes;
    } else {
        view = rest, rest = NULL;
    }
    if (map3(section, GetCurrentProcess(), view, 0, (SIZE_T)view_bytes, MEM_REPLACE_PLACEHOLDER, PAGE_WRITECOPY, NULL,
             0) != view) {
        why = "the view could not be mapped in its placeholder";
        goto fail;
    }
    view_mapped = 1;
    if (below) {
        if (valloc2(GetCurrentProcess(), below, (SIZE_T)image_off, MEM_RESERVE | MEM_REPLACE_PLACEHOLDER, PAGE_NOACCESS,
                    NULL, 0) != below) {
            why = "the window below the image could not be reserved";
            goto fail;
        }
    }
    if (rest) {
        if (valloc2(GetCurrentProcess(), rest, (SIZE_T)(window_size - image_off - view_bytes),
                    MEM_RESERVE | MEM_REPLACE_PLACEHOLDER, PAGE_NOACCESS, NULL, 0) != rest) {
            why = "the window above the image could not be reserved";
            goto fail;
        }
    }
    CloseHandle(section);   /* (the view keeps the section and the file) */
    CloseHandle(file);
    hos_image_view_lo = image_off;
    hos_image_view_hi = image_off + view_bytes;
    hos_log("mem: HOS_IMAGE_FILEVIEW: image.bin's first %llu MB mapped copy-on-write at guest %#llx (pages never written "
            "stay the file's, one copy for every process that maps it); its last %llu bytes are read",
            (unsigned long long)(view_bytes >> 20), (unsigned long long)image_off,
            (unsigned long long)((uint64_t)size.QuadPart - view_bytes));
    return 1;
fail:
    {
        const DWORD err = GetLastError();
        if (view_mapped) UnmapViewOfFile(view);
        else if (view) VirtualFree(view, 0, MEM_RELEASE);
        if (below) VirtualFree(below, 0, MEM_RELEASE);
        if (rest) VirtualFree(rest, 0, MEM_RELEASE);
        if (section) CloseHandle(section);
        if (file != INVALID_HANDLE_VALUE) CloseHandle(file);
        hos_image_view_lo = hos_image_view_hi = 0;
        hos_log("mem: HOS_IMAGE_FILEVIEW: %s (error %lu): the image is read as before", why, err);
    }
    return 0;
}

/* After hos_image_view_reserve's 1: reads the file's last part (after the view) into committed memory. *n = the
   image's bytes now in the window (the file's size when all is well: the caller checks it against the lift's end, as
   for a read). 0 on a failure to open or read (n says how far it got). */
int hos_image_view_finish(const char *path, uint8_t *window, uint64_t image_off, size_t *n) {
    *n = 0;
    if (hos_image_view_hi <= hos_image_view_lo || hos_image_view_lo != image_off) return 0;
    const uint64_t view_bytes = hos_image_view_hi - hos_image_view_lo;
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    _fseeki64(f, 0, SEEK_END);
    const long long file_size = _ftelli64(f);
    if (file_size < 0 || (uint64_t)file_size < view_bytes) {
        fclose(f);
        return 0;
    }
    *n = (size_t)view_bytes;
    const uint64_t tail = (uint64_t)file_size - view_bytes;
    int ok = 1;
    if (tail) {
        uint8_t *at = window + image_off + view_bytes;   /* (64 KB aligned: the rest of the window starts there) */
        if (!VirtualAlloc(at, (SIZE_T)((tail + 0xFFFF) & ~0xFFFFULL), MEM_COMMIT, PAGE_READWRITE)) ok = 0;
        else {
            _fseeki64(f, (long long)view_bytes, SEEK_SET);
            *n += fread(at, 1, (size_t)tail, f);
        }
    }
    fclose(f);
    return ok && *n == (size_t)file_size;
}
