/* The game folder's path, for the files the game keeps there (image.bin, romfs, saves, settings, caches, logs).
   On Windows the game is bin\afterglow.exe since the launcher came: afterglow.exe in the folder is the launcher (the builder's
   setup in launch mode), the game and its DLLs are in bin\, the game's files stay in the folder. hos_game_path_a/_w answer as
   GetModuleFileName(<the module holding the game code>, ...) does, but with the folder's path when the exe is in a "bin" folder beside image.bin, so code that
   strips the exe's name and adds a file's finds the folder's file. Modules (DLLs) are still loaded from beside the exe itself. */
#pragma once
#include <string.h>
#include <wchar.h>
#include <stdio.h>
#include <stdlib.h>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <unistd.h>
#include <windows.h>   /* (linux: host/posix's, for DWORD and GetModuleFileNameA) */
#endif

#ifdef _WIN32
extern const struct AfterglowGameApi *afterglow_game_api_ptr;
#else
/* weak: the monolithic build's renderer .so has no copy (address 0) */
extern const struct AfterglowGameApi *afterglow_game_api_ptr __attribute__((weak));
#endif
/* The module holding the game code: the game library under the loader (its API table lives there), else the exe (NULL). */
static inline HMODULE hos_game_module(void) {
    HMODULE m = NULL;
#ifndef _WIN32
    if (!&afterglow_game_api_ptr) return m;
#endif
    if (afterglow_game_api_ptr)
        GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           (LPCSTR)afterglow_game_api_ptr, &m);
    return m;
}

#ifdef _WIN32
static inline DWORD hos_game_path_a(char *buf, DWORD size) {
    DWORD n = GetModuleFileNameA(hos_game_module(), buf, size);
    if (!n || n >= size) return n;
    char *name = n ? buf + n : buf;
    while (name > buf && name[-1] != '\\' && name[-1] != '/') name--;
    if (name - buf < 5) return n;
    char *dir = name - 1;   /* (the separator before the exe's name) */
    char *bin = dir;
    while (bin > buf && bin[-1] != '\\' && bin[-1] != '/') bin--;
    if (dir - bin != 3 || _strnicmp(bin, "bin", 3) != 0) return n;
    char probe[MAX_PATH + 16];
    const size_t root = (size_t)(bin - buf);   /* (the folder, with its separator) */
    if (root + 10 >= sizeof probe) return n;
    memcpy(probe, buf, root);
    strcpy(probe + root, "image.bin");
    if (GetFileAttributesA(probe) == INVALID_FILE_ATTRIBUTES) return n;
    memmove(buf + root, name, strlen(name) + 1);   /* (folder\afterglow.exe) */
    return (DWORD)strlen(buf);
}

static inline DWORD hos_game_path_w(wchar_t *buf, DWORD size) {
    DWORD n = GetModuleFileNameW(hos_game_module(), buf, size);
    if (!n || n >= size) return n;
    wchar_t *name = buf + n;
    while (name > buf && name[-1] != L'\\' && name[-1] != L'/') name--;
    if (name - buf < 5) return n;
    wchar_t *dir = name - 1;
    wchar_t *bin = dir;
    while (bin > buf && bin[-1] != L'\\' && bin[-1] != L'/') bin--;
    if (dir - bin != 3 || _wcsnicmp(bin, L"bin", 3) != 0) return n;
    wchar_t probe[MAX_PATH + 16];
    const size_t root = (size_t)(bin - buf);
    if (root + 10 >= sizeof probe / sizeof probe[0]) return n;
    wmemcpy(probe, buf, root);
    wcscpy(probe + root, L"image.bin");
    if (GetFileAttributesW(probe) == INVALID_FILE_ATTRIBUTES) return n;
    wmemmove(buf + root, name, wcslen(name) + 1);
    return (DWORD)wcslen(buf);
}
#else
/* (Linux) the same bin/ layout when the folder was built by the packaged builder: afterglow in the folder is the
   launcher script, and the game is bin/afterglow. A development build has no bin/ and this is GetModuleFileName. */
static inline DWORD hos_game_path_a(char *buf, DWORD size) {
    DWORD n = GetModuleFileNameA(hos_game_module(), buf, size);
    if (!n || n >= size) return n;
    char *name = buf + n;
    while (name > buf && name[-1] != '/') name--;
    if (name - buf < 5) return n;
    char *dir = name - 1;
    char *bin = dir;
    while (bin > buf && bin[-1] != '/') bin--;
    if (dir - bin != 3 || memcmp(bin, "bin", 3) != 0) return n;
    char probe[MAX_PATH + 16];
    const size_t root = (size_t)(bin - buf);
    if (root + 10 >= sizeof probe) return n;
    memcpy(probe, buf, root);
    memcpy(probe + root, "image.bin", 10);
    if (access(probe, F_OK) != 0) return n;
    memmove(buf + root, name, strlen(name) + 1);
    return (DWORD)strlen(buf);
}
#endif

/* "<game>/<sub>/" in out (created if make_dir); returns prefix length or 0 on overflow. */
static inline size_t hos_game_sub_prefix_a(char *out, size_t size, const char *sub, int make_dir) {
    DWORD n = hos_game_path_a(out, (DWORD)size);
    while (n && out[n - 1] != 92 && out[n - 1] != 47) n--;
    if (!n) return 0;
    const char sep = out[n - 1];
    const size_t slen = strlen(sub);
    if ((size_t)n + slen + 2 > size) return 0;
    memcpy(out + n, sub, slen);
    out[n + slen] = 0;
    if (make_dir) CreateDirectoryA(out, NULL);
    out[n + slen] = sep;
    out[n + slen + 1] = 0;
    return (size_t)n + slen + 1;
}

/* config/afterglow_options.ini if present, else legacy afterglow_options.ini beside the game. */
static inline int hos_ini_read_path_a(char *path, size_t size) {
    const size_t n = hos_game_sub_prefix_a(path, size, "config", 0);
    if (n && n + 22 <= size) {
        memcpy(path + n, "afterglow_options.ini", 22);
        if (GetFileAttributesA(path) != INVALID_FILE_ATTRIBUTES) return 1;
    }
    DWORD m = hos_game_path_a(path, (DWORD)size);
    while (m && path[m - 1] != 92 && path[m - 1] != 47) m--;
    if (!m || (size_t)m + 22 > size) return 0;
    memcpy(path + m, "afterglow_options.ini", 22);
    return 1;
}

/* (the same file, a text value: the line's value as it stands, minus the newline) */
static inline int hos_ini_text(const char *key, char *out, size_t size) {
    char path[MAX_PATH + 32];
    if (!size || !hos_ini_read_path_a(path, sizeof path)) return 0;
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    char line[640];   /* (online_* keys hold file paths) */
    const size_t len = strlen(key);
    int found = 0;
    while (fgets(line, sizeof line, f))
        if (!strncmp(line, key, len) && line[len] == '=') {
            size_t v = strlen(line + len + 1);
            while (v && (line[len + 1 + v - 1] == '\n' || line[len + 1 + v - 1] == '\r')) v--;
            if (v >= size) v = size - 1;
            memcpy(out, line + len + 1, v), out[v] = 0, found = 1;
        }
    fclose(f);
    return found;
}

/* The Insert menu's options (config/afterglow_options.ini, else beside the game) */
static inline int hos_ini_option(const char *key, int otherwise) {
    char path[MAX_PATH + 32];
    if (!hos_ini_read_path_a(path, sizeof path)) return otherwise;
    FILE *f = fopen(path, "r");
    if (!f) return otherwise;
    char line[80];
    const size_t len = strlen(key);
    while (fgets(line, sizeof line, f))
        if (!strncmp(line, key, len) && line[len] == '=') otherwise = atoi(line + len + 1);
    fclose(f);
    return otherwise;
}
