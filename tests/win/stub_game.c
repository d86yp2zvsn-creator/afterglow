/* The game's stand-in for tests/win/launcher_convert.py: a GUI-subsystem program (no console, no window) that writes its
   command line and folder into stub_game_ran.txt where it was started, then ends. Given a stderr (the launcher's game log,
   tools/launcher/src/gamelog.rs) it writes log lines there with what the log file must hide; STUB_GAME_EXIT=<hex>: its exit code. */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE prev, PWSTR cmd, int show) {
    (void)inst, (void)prev, (void)cmd, (void)show;
    char line[8192], here[4096];
    wchar_t cwd[2048];
    GetCurrentDirectoryW(2048, cwd);
    WideCharToMultiByte(CP_UTF8, 0, GetCommandLineW(), -1, line, sizeof line, NULL, NULL);
    WideCharToMultiByte(CP_UTF8, 0, cwd, -1, here, sizeof here, NULL, NULL);
    FILE *f = _wfopen(L"stub_game_ran.txt", L"wb");
    if (!f) return 1;
    fprintf(f, "command: %s\nfolder: %s\n", line, here);
    for (const char *const *n = (const char *const[]){"HOS_DUSK_FULLMAP", "HOS_FORCE_ONLINE", "HOS_NPLN_CA", "HOS_FRONTDOOR_PORT",
                                                      "EDEN_NX2_DUSK_SHARE", "EDEN_NX2_PLUGIN", "EDEN_NX2_DUSK_TOKEN", NULL}; *n; n++)
        fprintf(f, "%s=%s\n", *n, getenv(*n) ? getenv(*n) : "");   /* (the settings the launcher gives a start) */
    if (fclose(f)) return 1;
    HANDLE err = GetStdHandle(STD_ERROR_HANDLE);
    if (err && err != INVALID_HANDLE_VALUE) {
        static char text[24576];
        const char *profile = getenv("USERPROFILE"), *secret = getenv("HOS_NPLN_SECRET"), *token = getenv("EDEN_NX2_DUSK_TOKEN");
        const int n = snprintf(text, sizeof text,
                               "afterglow stub\n[hos MainThread] command: %s\n[hos MainThread] folder: %s\n"
                               "[hos MainThread] fs: mounted rom: -> %s\\Documents\\stub\n"
                               "[hos net] connect to 203.0.113.7:443, then 127.0.0.1:443; Windows 10.0.26300.1\r\n"
                               "[hos] secret %s\n[hos] token %s\nthe last line without its end",
                               line, here, profile ? profile : "", secret ? secret : "", token ? token : "");
        DWORD put = 0;
        if (n > 0) WriteFile(err, text, (DWORD)(n < (int)sizeof text ? n : (int)sizeof text - 1), &put, NULL);
    }
    const char *code = getenv("STUB_GAME_EXIT");
    return code ? (int)strtoul(code, NULL, 16) : 0;
}
