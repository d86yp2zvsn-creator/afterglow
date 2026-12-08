/* A stand-in for H7's agconvert.exe (tests/win/launcher_convert.py): no game, no lift. It appends its command line to
   %FAKE_AGCONVERT_DIR%\calls.txt and plays <step>.txt from there (step = check for --check-only, dry for --dry-run, else
   convert): each line is printed as the converter would print it, except
     @exit N     end with code N              @sleep MS   wait
     @gametxt    write <--game>\romfs into the --game-txt file, as the dump check does
     @game       put stub_game.exe (from that folder) as <--out>\duskbloods_game.exe and a dummy sa\image\image.bin */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

static void make_dirs(const wchar_t *path) {   /* (every folder of path, as mkdir -p) */
    wchar_t buf[4096];
    wcsncpy(buf, path, 4095);
    buf[4095] = 0;
    for (wchar_t *p = buf + 3; *p; p++)
        if (*p == L'\\' || *p == L'/') {
            const wchar_t keep = *p;
            *p = 0;
            CreateDirectoryW(buf, NULL);
            *p = keep;
        }
    CreateDirectoryW(buf, NULL);
}
static int write_file(const wchar_t *path, const char *text) {
    FILE *f = _wfopen(path, L"wb");
    if (!f) return 0;
    fputs(text, f);
    return fclose(f) == 0;
}

int wmain(int argc, wchar_t **argv) {
    const wchar_t *dir = _wgetenv(L"FAKE_AGCONVERT_DIR");
    const wchar_t *step = L"convert", *game = L"", *out = L"", *game_txt = NULL;
    if (!dir) {
        fputs("FAKE_AGCONVERT_DIR is not set\n", stderr);
        return 99;
    }
    for (int i = 1; i < argc; i++) {
        if (!wcscmp(argv[i], L"--check-only")) step = L"check";
        else if (!wcscmp(argv[i], L"--dry-run")) step = L"dry";
        else if (!wcscmp(argv[i], L"--game") && i + 1 < argc) game = argv[++i];
        else if (!wcscmp(argv[i], L"--out") && i + 1 < argc) out = argv[++i];
        else if (!wcscmp(argv[i], L"--game-txt") && i + 1 < argc) game_txt = argv[++i];
    }
    wchar_t path[4096];
    char line[8192];
    swprintf(path, 4096, L"%ls\\calls.txt", dir);
    FILE *calls = _wfopen(path, L"ab");
    if (calls) {
        WideCharToMultiByte(CP_UTF8, 0, GetCommandLineW(), -1, line, sizeof line, NULL, NULL);
        fprintf(calls, "%s\n", line);
        fclose(calls);
    }
    swprintf(path, 4096, L"%ls\\%ls.txt", dir, step);
    FILE *script = _wfopen(path, L"rb");
    if (!script) return 0;
    while (fgets(line, sizeof line, script)) {
        line[strcspn(line, "\r\n")] = 0;
        if (!strncmp(line, "@exit ", 6)) return atoi(line + 6);
        if (!strncmp(line, "@sleep ", 7)) Sleep((DWORD)atoi(line + 7));
        else if (!strcmp(line, "@gametxt") && game_txt) {
            char g[4096];
            WideCharToMultiByte(CP_UTF8, 0, game, -1, g, sizeof g, NULL, NULL);
            strcat(g, "\\romfs\r\n");
            if (!write_file(game_txt, g)) return 98;
        } else if (!strcmp(line, "@game")) {
            wchar_t from[4096], to[4096];
            swprintf(to, 4096, L"%ls\\sa\\image", out);
            make_dirs(to);
            swprintf(from, 4096, L"%ls\\stub_game.exe", dir);
            swprintf(to, 4096, L"%ls\\duskbloods_game.exe", out);
            if (!CopyFileW(from, to, FALSE)) return 97;
            swprintf(to, 4096, L"%ls\\sa\\image\\image.bin", out);
            if (!write_file(to, "not an image\n")) return 96;
        } else {
            fputs(line, stdout);
            fputc('\n', stdout);
            fflush(stdout);
        }
    }
    fclose(script);
    return 0;
}
