// HOS_OPTIONS_ATOMIC without the game: gpu/vk/vk_menu.cpp as it is (its ini read and save), with failures put into the
// writes of afterglow_options.ini (beside this exe, as beside the game). tests/win/atomic_roundtrip.py builds and runs it.
// usage: options_atomic_test <step>...   (one process = one start)
//   load (menu_init reads the ini) | set KEY V | get KEY | save | crash-after N (the Nth line written to the ini kills the
//   process) | crash-at-rename | fail-rename | disk-full (the write's flush fails, as on a full disk)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#undef min
#undef max
#include <io.h>
#include <cerrno>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <atomic>
#include <chrono>
#include <mutex>
#include <string>
#include <vector>
#include "vk_paths.h"
#include "vk_menu.h"
#include "vk_menu_hit.h"
#include "vk_work.h"

// ---- failures put into the ini's write (vk_menu.cpp's calls go through these) ----
static int crash_after = -1, lines;   // (the ini's lines written so far)
static bool crash_at_rename, fail_rename, disk_full, synced;
static FILE* ini_out;
static void die(const char* why) {
    printf("test: the process dies %s\n", why);
    fflush(stdout);
    TerminateProcess(GetCurrentProcess(), 9);
}
static FILE* t_fopen(const char* p, const char* m) {
    FILE* f = fopen(p, m);
    const size_t n = strlen(p);
    if (f && m[0] == 'w' && (strstr(p, "afterglow_options.ini") && (n > 4 && (!strcmp(p + n - 4, ".ini") || !strcmp(p + n - 4, ".tmp")))))
        ini_out = f, lines = 0, synced = false;
    return f;
}
static int t__commit(int fd) {
    if (ini_out && fd == _fileno(ini_out)) synced = true;
    return _commit(fd);
}
static void line_written(FILE* f) {
    if (f == ini_out && ++lines == crash_after) {
        fflush(f);   // (what the CRT had buffered reaches the file, as when a process dies after a full buffer)
        die("in the middle of writing the options");
    }
}
static int t_fprintf(FILE* f, const char* fmt, ...) {
    va_list a;
    va_start(a, fmt);
    const int r = vfprintf(f, fmt, a);
    va_end(a);
    line_written(f);
    return r;
}
static int t_fputs(const char* s, FILE* f) {   // (the kept pad_ / key_ lines: one call, one line each counted)
    for (const char* p = s; *p;) {
        const char* e = strchr(p, '\n');
        const size_t n = e ? (size_t)(e - p + 1) : strlen(p);
        fwrite(p, 1, n, f);
        line_written(f);
        p += n;
    }
    return 0;
}
static int t_fflush(FILE* f) {
    if (disk_full && f == ini_out) { errno = ENOSPC; return EOF; }
    return fflush(f);
}
static BOOL t_MoveFileExA(LPCSTR a, LPCSTR b, DWORD flags) {
    printf("test: rename, the options on the disk first: %s\n", synced ? "yes" : "no");
    if (crash_at_rename) die("after the options are written, before they replace the old file");
    if (fail_rename) { SetLastError(ERROR_SHARING_VIOLATION); return FALSE; }
    return MoveFileExA(a, b, flags);
}
#define fopen t_fopen
#define fprintf t_fprintf
#define fputs t_fputs
#define fflush t_fflush
#define MoveFileExA t_MoveFileExA
#define _commit t__commit
#include "vk_menu.cpp"
#undef fopen
#undef fprintf
#undef fputs
#undef fflush
#undef MoveFileExA
#undef _commit

// ---- the host the DLL is given: only its log ----
static void test_log(const char* line) { printf("%s\n", line); }
static AgVkHost test_host;
namespace agvk { const AgVkHost* host = &test_host; }
namespace agvk {
void logf(const char* fmt, ...) {
    char b[1024];
    std::va_list a;
    va_start(a, fmt);
    std::vsnprintf(b, sizeof b, fmt, a);
    va_end(a);
    test_log(b);
}
}

int main(int argc, char** argv) {
    setvbuf(stdout, nullptr, _IONBF, 0);
    test_host.log = test_log;
    for (int i = 1; i < argc; i++) {
        const char* s = argv[i];
        auto next = [&]() -> const char* {
            if (i + 1 >= argc) { puts("missing argument"); exit(2); }
            return argv[++i];
        };
        if (!strcmp(s, "load")) {
            agvk::menu_init();
        } else if (!strcmp(s, "set") || !strcmp(s, "get")) {
            const char* key = next();
            bool found = false;
            for (agvk::Row& r : agvk::rows)
                if (r.value && r.tab < agvk::TAB_COUNT && !strcmp(agvk::ini_key(r), key)) {
                    if (s[0] == 's') *r.value = atoi(next());
                    else printf("%s=%d\n", key, *r.value);
                    found = true;
                    break;
                }
            if (!found) { printf("no row %s\n", key); return 2; }
        } else if (!strcmp(s, "save")) {
            agvk::save();
        } else if (!strcmp(s, "crash-after")) {
            crash_after = atoi(next());
        } else if (!strcmp(s, "crash-at-rename")) {
            crash_at_rename = true;
        } else if (!strcmp(s, "fail-rename")) {
            fail_rename = true;
        } else if (!strcmp(s, "disk-full")) {
            disk_full = true;
        } else {
            printf("unknown step %s\n", s);
            return 2;
        }
    }
    return 0;
}
