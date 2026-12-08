// The launcher's --online-package code (tools/launcher/online_package.cpp) without the launcher's window and without the
// game: tests/win/online_package_check.py drives it. Nothing here prints a value read from a package.
//
//   online_package_test ident <pass file A> <pass file B>
//       {"code12": .., "secret32": .., "nsa16": .., "stable": .., "distinct": ..} for the two passes (first lines of the files)
//   online_package_test plan  --package P --plugin X --bridge Y --user U [--real] [--client v<n>] [--switches-off]
//                             [--roaming <folder instead of this user's roaming AppData>]
//   online_package_test start --package P --plugin X --bridge Y --user U [--real] --exe <program> --cwd <dir> --cmd "<line>"
//       (start) the package's sign-in first (online::checkin, CREATE_NO_WINDOW), plan's lines ("line: ..."), then (start)
//       ag_bridge + the program with CREATE_NO_WINDOW (never the game), its process id ("game pid N"), its exit code when
//       it ends ("game exit N"). Exit 0 = plan / start went through. The plan line's switches= is AG_PLUGIN_SWITCHES with
//       <package> and <roaming> for those folders (- = unset).
//       --std-pipe: start_game() with the launcher's game-log handles (stdin NUL, stdout + stderr a pipe; game_log.cpp):
//       "game output through the pipe: <1 if it holds 'fake game: started'>".
#include "../../tools/launcher/online_package.h"
#include <shlobj.h>
#include <stdio.h>
#include <string>
#include <vector>

static void out(const std::string &s) {
    fputs(s.c_str(), stdout);
    fputc('\n', stdout);
    fflush(stdout);
}
static bool first_line(const std::wstring &path, std::string &line) {
    FILE *f = _wfopen(path.c_str(), L"rb");
    if (!f) return false;
    char b[512] = {0};
    const size_t n = fread(b, 1, sizeof b - 1, f);
    fclose(f);
    line.assign(b, n);
    line = line.substr(0, line.find_first_of("\r\n"));
    return !line.empty();
}
static bool all_of(const std::string &s, const char *set) { return !s.empty() && s.find_first_not_of(set) == std::string::npos; }
static std::string narrow(const std::wstring &w) {
    std::string s;
    for (wchar_t c : w) s += c < 0x80 ? (char)c : '?';
    return s;
}
// AG_PLUGIN_SWITCHES with the package and the roaming folder named, not spelled out (- = unset)
static std::string shown_switches(const std::wstring &list, const std::wstring &pkg, std::wstring roam) {
    if (list.empty()) return "-";
    if (roam.empty()) {
        PWSTR p = NULL;
        if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_RoamingAppData, 0, NULL, &p)) && p) roam = p;
        CoTaskMemFree(p);
    }
    std::string out;
    size_t at = 0;
    while (at <= list.size()) {
        size_t end = list.find(L';', at);
        if (end == std::wstring::npos) end = list.size();
        std::wstring f = list.substr(at, end - at);
        if (!pkg.empty() && f.compare(0, pkg.size(), pkg) == 0) f = L"<package>" + f.substr(pkg.size());
        else if (!roam.empty() && f.compare(0, roam.size(), roam) == 0) f = L"<roaming>" + f.substr(roam.size());
        out += (out.empty() ? "" : ";") + narrow(f);
        at = end + 1;
    }
    return out;
}

int wmain(int argc, wchar_t **argv) {
    if (argc < 2) return 2;
    const std::wstring mode = argv[1];
    if (mode == L"ident") {
        std::string pa, pb, c1, s1, n1, c2, s2, n2, c3, s3, n3;
        if (argc < 4 || !first_line(argv[2], pa) || !first_line(argv[3], pb)) return 2;
        const bool ok = online::identity(pa, c1, s1, n1) && online::identity(pa, c2, s2, n2) && online::identity(pb, c3, s3, n3);
        const bool code12 = ok && c1.size() == 12 && all_of(c1, "0123456789") && c1[0] != '0' && c3.size() == 12;
        const bool secret32 = ok && s1.size() == 32 && all_of(s1, "0123456789abcdef");
        const bool nsa16 = ok && n1.size() == 16 && all_of(n1, "0123456789abcdef") && n1.compare(0, 2, "01") == 0;
        const bool stable = ok && c1 == c2 && s1 == s2 && n1 == n2;
        const bool distinct = ok && c1 != c3 && s1 != s3 && n1 != n3;
        printf("{\"code12\": %s, \"secret32\": %s, \"nsa16\": %s, \"stable\": %s, \"distinct\": %s}\n", code12 ? "true" : "false",
               secret32 ? "true" : "false", nsa16 ? "true" : "false", stable ? "true" : "false", distinct ? "true" : "false");
        return ok ? 0 : 1;
    }
    online::Options o;
    std::wstring exe, cwd, cmd;
    bool std_pipe = false;
    for (int i = 2; i < argc; i++) {
        const std::wstring a = argv[i];
        auto next = [&](std::wstring &v) { if (i + 1 < argc) v = argv[++i]; };
        if (a == L"--package") next(o.package);
        else if (a == L"--plugin") next(o.plugin);
        else if (a == L"--bridge") next(o.bridge);
        else if (a == L"--user") next(o.user);
        else if (a == L"--real") o.real = true;
        else if (a == L"--client") next(o.client);
        else if (a == L"--switches-off") o.switches = false;
        else if (a == L"--roaming") next(o.roaming);
        else if (a == L"--exe") next(exe);
        else if (a == L"--cwd") next(cwd);
        else if (a == L"--cmd") next(cmd);
        else if (a == L"--std-pipe") std_pipe = true;
        else return 2;
    }
    online::Plan p;
    std::vector<std::string> lines;
    std::string problem;
    if (mode == L"start" && !online::checkin(o, CREATE_NO_WINDOW, lines, problem)) {
        for (const std::string &s : lines) out("line: " + s);
        out("problem: " + problem);
        return 1;
    }
    const bool planned = online::plan(o, p, lines, problem);
    for (const std::string &s : lines) out("line: " + s);
    if (!planned) {
        out("problem: " + problem);
        out("plan: on=0 values_left=" + std::string(p.pass.empty() && p.name.empty() && p.fd_host.empty() && p.npln_secret.empty()
                                                        ? "0" : "1"));
        return 1;
    }
    out("plan: on=1 off_pc=" + std::to_string(p.off_pc) + " loopback=" + p.loopback + " noself=" + std::to_string(p.noself) +
        " console=" + std::to_string(!p.console.empty()) + " server_id=" + std::to_string(!p.server_id.empty()) +
        " own_identity=" + std::to_string(!p.npln_code.empty()) +
        " switches=" + shown_switches(p.switches, o.package, o.roaming));
    if (mode == L"plan") return 0;
    if (mode != L"start" || exe.empty() || cwd.empty()) return 2;
    PROCESS_INFORMATION pi;
    lines.clear();
    HANDLE nul = NULL, rd = NULL, wr = NULL;
    if (std_pipe) {
        SECURITY_ATTRIBUTES sa = {sizeof sa, NULL, TRUE};
        nul = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, NULL);
        if (nul == INVALID_HANDLE_VALUE || !CreatePipe(&rd, &wr, &sa, 0)) return 2;
        SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
    }
    const bool ok = online::start_game(p, exe, cmd, cwd, CREATE_NO_WINDOW, pi, lines, problem, nul, wr);
    if (std_pipe) CloseHandle(wr), CloseHandle(nul);   // (the game's copies keep the pipe open until it ends)
    for (const std::string &s : lines) out("line: " + s);
    if (!ok) {
        out("problem: " + problem);
        return 1;
    }
    out("game pid " + std::to_string(pi.dwProcessId));
    if (std_pipe) {   // (until every write end is closed: the game and nothing else, ag_bridge does not inherit it)
        std::string said;
        char b[4096];
        DWORD n = 0;
        while (ReadFile(rd, b, sizeof b, &n, NULL) && n) said.append(b, n);
        CloseHandle(rd);
        out("game output through the pipe: " + std::to_string(said.find("fake game: started") != std::string::npos));
    }
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 0;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread), CloseHandle(pi.hProcess);
    out("game exit " + std::to_string(code));
    return 0;
}
