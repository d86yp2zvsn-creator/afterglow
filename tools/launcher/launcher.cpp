// (afterglow) "Duskbloods PC.exe": the port's launcher with Bot Match (Windows only). It starts the converted game the
// way the converter's "Play Duskbloods PC.cmd" does (exe, sa\image\image.bin, --romfs <the player's dump>, --user), and
// with Bot Match on (the default, the tester launcher's switch file) it writes the missions' menu text into
// game\mods\Bot Match (botmatch_text.cpp) and sets HOS_DUSK_FULLMAP=2 (host/nn_bcat.c makes the regulation).
// The launcher's own environment goes to the game as it is (online / stand-in settings), plus user\launcher_env.txt.
//
// Bundle layout (TESTER_CONVERTER.md section 10):  <root>\Duskbloods PC.exe   <root>\game\duskbloods_game.exe
//   <root>\game\sa\image\image.bin   <root>\game\mods\   <root>\converter\game.txt   <root>\user\ (saves)
//
// Duskbloods PC.exe                    the window: Bot Match box and Play
//   --play                             start at once, no window
//   --simulate                         print what a start would do; nothing is written (not even the log) or started
//   --botmatch on|off                  set the switch and quit
//   --build-mod <folder>               write the Bot Match text into <folder> (a check; reads the game's romfs only)
//   --root <bundle> --game <folder with duskbloods_game.exe> --romfs <folder> --user <folder>   instead of those found
//   --online-package <tester package>  online with the package's sign-in (online_package.cpp; off by default): its front
//                                      door, relay, pass and CA go to ag_bridge and the game's environment, never to a
//                                      file; servers off this PC also need --online-real (owner gate G-real)
//   --online-plugin <dll> --online-bridge <exe>   instead of <game>\online\dusk_plugin.dll and ag_bridge.exe
//   --online-client v<n>               the package's test client v<n> (PLAY-BETA.cmd's version pick): the game gets its
//                                      nx2_switches.txt (AG_PLUGIN_SWITCHES), not the normal client's
//   --online-switches off              no nx2_switches.txt for the game (default on: the client's, as its emulator reads it)
//   --standin <folder>                 sign in to the stand-in servers scripts\online_standin.py runs on this PC (standin.cpp;
//                                      the offline way to the hub and Bot Match; AG_STANDIN_DIR, also in launcher_env.txt, the same)
// The window offers the ways it finds: "Offline (this PC's stand-in)" for a running stand-in, "Our servers" for --online-package
// (shown disabled when its servers are off this PC without --online-real); the choice is kept as AG_ONLINE in launcher_env.txt.
//   --test-online standin|package      (tests) the window clicks that choice, then Play; with --simulate nothing is started
// The Bot Match switch is the tester launcher's file user\beta\botmatch.txt: the tester package's when this folder sits in one
// (its box drives the emulator and the port), else <user>\beta\botmatch.txt; <user>\botmatch.txt (launchers up to 0.3.4) is
// still read and goes when the switch is next set.
// The game's lines go to <game>\afterglow_log.txt as well as its window (game_log.cpp; AG_GAME_LOG=0: the window only); that
// file and user\launcher_log.txt hide this PC's folders, names, addresses and passes. "Collect my logs" (the window's button,
// --collect-logs, the bundle's "Collect my logs.cmd"; collect_logs.cpp) zips the logs beside the game, hidden the same way.
// Without a converted game the window offers "Convert my game" (convert.cpp: H7's converter on the player's own dump).
//   --convert [--dump <folder>] [--march v2] [--play]   the same without a window; --simulate: the converter's --dry-run
//   --converter <agconvert.exe>        instead of converter\agconvert\agconvert.exe
//   --test-click                       (tests) the window, never shown, presses its button once and logs what it says
// "Test my controller" (the window's button, --test-controller; pad_check.cpp): the controllers and keys as the game reads
// them, without the game, in a window of its own (a process of its own: SDL's controllers are not held open by the launcher).
//   --seconds <n>                      the check ends by itself after n seconds
#ifndef UNICODE
#define UNICODE
#endif
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <shellapi.h>
#include <shobjidl.h>
#include <stdio.h>
#include <algorithm>
#include <cwctype>
#include <string>
#include <vector>
#include "botmatch_text.h"
#include "collect_logs.h"
#include "convert.h"
#include "game_log.h"
#include "online_package.h"
#include "pad_check.h"
#include "standin.h"

#define LAUNCHER_VERSION "0.3.6"

static std::string utf8(const std::wstring &w) {
    if (w.empty()) return std::string();
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), NULL, 0, NULL, NULL);
    std::string s(n, 0);
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), &s[0], n, NULL, NULL);
    return s;
}
static std::wstring wide(const std::string &s) {
    if (s.empty()) return std::wstring();
    UINT cp = CP_UTF8;
    int n = MultiByteToWideChar(cp, MB_ERR_INVALID_CHARS, s.c_str(), (int)s.size(), NULL, 0);
    if (n <= 0) cp = CP_ACP, n = MultiByteToWideChar(cp, 0, s.c_str(), (int)s.size(), NULL, 0);   // (a file not in UTF-8)
    std::wstring w(n, 0);
    MultiByteToWideChar(cp, 0, s.c_str(), (int)s.size(), &w[0], n);
    return w;
}
static bool is_file(const std::wstring &p) {
    const DWORD a = GetFileAttributesW(p.c_str());
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}
static ULONGLONG written(const std::wstring &p) {   // (last write time, 0 = no file)
    WIN32_FILE_ATTRIBUTE_DATA d;
    if (!GetFileAttributesExW(p.c_str(), GetFileExInfoStandard, &d) || (d.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) return 0;
    return ((ULONGLONG)d.ftLastWriteTime.dwHighDateTime << 32) | d.ftLastWriteTime.dwLowDateTime;
}
static bool is_dir(const std::wstring &p) {
    const DWORD a = GetFileAttributesW(p.c_str());
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
}
static std::wstring parent(const std::wstring &p) {
    const size_t cut = p.find_last_of(L"\\/");
    return cut == std::wstring::npos ? std::wstring() : p.substr(0, cut);
}
static std::wstring full(const std::wstring &p) {   // (absolute, no trailing separator: it is quoted on a command line)
    wchar_t buf[4096];
    const DWORD n = GetFullPathNameW(p.c_str(), 4096, buf, NULL);
    std::wstring r = n && n < 4096 ? std::wstring(buf, n) : p;
    while (r.size() > 3 && (r.back() == L'\\' || r.back() == L'/')) r.pop_back();
    return r;
}
static bool read_text(const std::wstring &path, std::string &out) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE) return false;
    char buf[65536];
    DWORD got = 0;
    const BOOL ok = ReadFile(h, buf, sizeof buf, &got, NULL);
    CloseHandle(h);
    if (!ok) return false;
    out.assign(buf, got);
    if (out.compare(0, 3, "\xEF\xBB\xBF") == 0) out.erase(0, 3);
    else if (out.compare(0, 2, "\xFF\xFE") == 0)   // (UTF-16, as PowerShell 5 and Notepad's "Unicode" write it)
        out = utf8(std::wstring((const wchar_t *)(out.data() + 2), (out.size() - 2) / 2));
    return true;
}
static void make_dirs(const std::wstring &dir) {   // (the folder and the ones above it)
    if (dir.empty() || is_dir(dir)) return;
    make_dirs(parent(dir));
    CreateDirectoryW(dir.c_str(), NULL);
}
static bool write_text(const std::wstring &path, const std::string &text) {
    make_dirs(parent(path));
    HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD put = 0;
    const BOOL ok = WriteFile(h, text.data(), (DWORD)text.size(), &put, NULL);
    return CloseHandle(h) && ok && put == text.size();
}
static std::string trim(std::string s) {
    const char *ws = " \t\r\n\"";
    s.erase(0, s.find_first_not_of(ws));
    const size_t e = s.find_last_not_of(ws);
    s.erase(e == std::string::npos ? 0 : e + 1);
    return s;
}
static std::wstring env(const wchar_t *name) {
    wchar_t buf[4096];
    const DWORD n = GetEnvironmentVariableW(name, buf, 4096);
    return n && n < 4096 ? std::wstring(buf, n) : std::wstring();
}
// AG_LAUNCHER_NO_CONSOLE=1 (tests only; read from the launcher's own environment at its start, never from launcher_env.txt):
// the package's sign-in and the game start with CREATE_NO_WINDOW instead of a console of their own (the sign-in's lines go
// to <user>\launcher_signin.txt; the game's to afterglow_log.txt as always). The game still makes its own window. For an
// unattended run on a private desktop, where a new console could be handed to a terminal on the user's screen. Default off.
static bool g_no_console;
static DWORD console_flags() { return g_no_console ? CREATE_NO_WINDOW : CREATE_NEW_CONSOLE; }
static bool env_only(const std::string &n) { return n == "AG_LAUNCHER_NO_CONSOLE"; }

// ---- what is where ----
struct Layout {
    std::wstring root, game, exe, image, romfs, user, mod, switch_file, env_file, log_file;
    std::vector<std::wstring> switch_old;   // (Bot Match switches read when switch_file is missing; removed when it is set)
    std::wstring standin;     // (--standin: the stand-in's folder; empty = AG_STANDIN_DIR, else none)
    online::Options online;   // (--online-package: empty package = off)
    std::string problem;   // empty: ready to start
    std::string warning;   // (paths the game cannot open: path_warning)
    std::wstring crash;    // (the last game's afterglow_crash.txt, HOS_CRASH_REPORT: host/win/crash.c; empty: none)
    std::wstring tool;     // (the converter, agconvert.exe: convert.cpp)
    bool convert = false;  // no converted game, and the converter is there: the window offers "Convert my game"
};
struct Args {
    std::wstring root, game, romfs, user, build_mod, botmatch, dump, converter, march;
    bool play = false, simulate = false, help = false, convert = false, test_click = false, collect = false, test_collect = false;
    bool test_controller = false, test_pads = false;   // (--test-controller: the check; --test-pads: the window's button in a test)
    std::wstring seconds;
    std::wstring online_package, online_plugin, online_bridge, online_client, online_switches, standin;
    std::wstring test_online;   // (--test-online standin|package: the window's choice clicked before Play, in a test)
    bool online_real = false;
    std::string bad;
};

static std::wstring romfs_of(const std::wstring &g) {   // (the folder game.txt names: the NT folder, its base, or a romfs)
    for (const std::wstring &c : {g + L"\\base\\romfs", g + L"\\romfs", g})
        if (is_file(c + L"\\regulation_nt.bin") || is_dir(c + L"\\msg")) return full(c);
    return std::wstring();
}

// ---- the game opens its files through MAX_PATH buffers, in UTF-8: a longer path is refused there (host/nn_fs.c) ----
static size_t longest_path(const std::wstring &dir, int depth = 0) {   // (UTF-8 bytes of the longest file path under dir)
    const std::wstring find = dir.compare(0, 2, L"\\\\") == 0 ? L"\\\\?\\UNC\\" + dir.substr(2) : L"\\\\?\\" + dir;
    WIN32_FIND_DATAW fd;
    HANDLE f = FindFirstFileW((find + L"\\*").c_str(), &fd);   // (\\?\: deeper than MAX_PATH is listed too)
    if (f == INVALID_HANDLE_VALUE) return 0;
    size_t m = 0;
    do {
        if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) continue;
        const std::wstring p = dir + L"\\" + fd.cFileName;
        const size_t n = !(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) ? utf8(p).size() : depth < 32 ? longest_path(p, depth + 1) : 0;
        if (n > m) m = n;
    } while (FindNextFileW(f, &fd));
    FindClose(f);
    return m;
}
static std::string path_warning(const Layout &l) {
    const size_t limit = MAX_PATH - 1, game = longest_path(l.romfs), mods = longest_path(l.game + L"\\mods");
    const size_t saves = utf8(l.user).size() + 80;   // (<user>\save\<32 hex digits>\<name>, as host/hos_main.c counts)
    std::string w;
    if (game > limit)
        w = "Some of your game's file paths are too long for the game (the longest counts " + std::to_string(game) +
            ", it opens up to " + std::to_string(limit) + "; letters beyond A-Z count 2 or 3): move your game folder to a "
            "shorter path (" + utf8(l.romfs) + ").";
    else if (mods > limit)
        w = "Some file paths in " + utf8(l.game) + "\\mods are too long for the game (the longest counts " + std::to_string(mods) +
            ", it opens up to " + std::to_string(limit) + "; letters beyond A-Z count 2 or 3): move the Duskbloods PC folder "
            "to a shorter path.";
    else if (saves > limit)
        w = "The save folder's path (" + utf8(l.user) + ") leaves no room for the save files (the game opens paths up to " +
            std::to_string(limit) + "; letters beyond A-Z count 2 or 3): move the Duskbloods PC folder to a shorter path.";
    return w;
}
// (the game moves the report to afterglow_crash.1.txt at its next start: one still there is the last run's)
static std::string crash_notice(const Layout &l) {
    return "The last game crashed; the report is at " + utf8(l.crash) + ". \"Collect my logs\" puts it and the logs into one zip to "
           "send in.";
}

static Layout find_layout(const Args &a) {
    Layout l;
    wchar_t self[4096];
    const DWORD n = GetModuleFileNameW(NULL, self, 4096);
    const std::wstring here = parent(std::wstring(self, n));
    if (!a.game.empty()) l.game = full(a.game), l.root = a.root.empty() ? parent(l.game) : full(a.root);
    else if (!a.root.empty()) l.root = full(a.root), l.game = l.root + L"\\game";
    else if (is_file(here + L"\\duskbloods_game.exe") || is_file(here + L"\\duskbloods_game_gui.exe")) l.game = here, l.root = parent(here);
    else l.root = here, l.game = here + L"\\game";
    const std::wstring gui = l.game + L"\\duskbloods_game_gui.exe", con = l.game + L"\\duskbloods_game.exe";
    l.exe = written(gui) >= written(con) && is_file(gui) ? gui : con;   // (both there, as in a work folder: the newer)
    l.image = l.game + L"\\sa\\image\\image.bin";
    l.user = a.user.empty() ? l.root + L"\\user" : full(a.user);
    l.mod = l.game + L"\\mods\\Bot Match";
    const std::wstring package_beta = parent(l.root) + L"\\user\\beta";   // (inside a tester package: its Bot Match box)
    const std::wstring own = l.user + L"\\beta\\botmatch.txt", older = l.user + L"\\botmatch.txt";
    l.switch_file = is_dir(package_beta) ? package_beta + L"\\botmatch.txt" : own;
    if (_wcsicmp(l.switch_file.c_str(), own.c_str())) l.switch_old.push_back(own);
    l.switch_old.push_back(older);
    if (!a.standin.empty()) l.standin = full(a.standin);
    l.env_file = l.user + L"\\launcher_env.txt";
    l.log_file = l.user + L"\\launcher_log.txt";
    if (!a.online_package.empty()) {
        l.online.package = full(a.online_package), l.online.user = l.user, l.online.real = a.online_real;
        l.online.plugin = a.online_plugin.empty() ? l.game + L"\\online\\dusk_plugin.dll" : full(a.online_plugin);
        l.online.bridge = a.online_bridge.empty() ? l.game + L"\\online\\ag_bridge.exe" : full(a.online_bridge);
        l.online.client = a.online_client, l.online.switches = a.online_switches != L"off";
    }
    if (!a.romfs.empty()) l.romfs = full(a.romfs);
    for (const std::wstring &txt : {l.root + L"\\converter\\game.txt", package_beta + L"\\game.txt"}) {
        std::string g;
        if (l.romfs.empty() && read_text(txt, g)) {
            g = trim(g.substr(0, g.find_first_of("\r\n")));
            if (!g.empty()) l.romfs = romfs_of(wide(g));
        }
    }
    l.tool = a.converter.empty() ? l.root + L"\\converter\\agconvert\\agconvert.exe" : full(a.converter);
    const bool can_convert = is_file(l.tool);
    if (!is_file(l.exe))
        l.problem = can_convert ? "Your game is not converted yet."
                                : "No converted game in " + utf8(l.game) + ": run \"Convert Duskbloods (your own game).cmd\" first.";
    else if (!is_file(l.image)) l.problem = "The converted game is incomplete (" + utf8(l.image) + " is missing): run the converter again.";
    else if (l.romfs.empty()) l.problem = "Your game folder was not found (converter\\game.txt): run the converter again.";
    else l.warning = path_warning(l);
    l.convert = can_convert && (!is_file(l.exe) || !is_file(l.image));   // (an unfinished conversion carries on)
    if (is_file(l.game + L"\\afterglow_crash.txt")) l.crash = l.game + L"\\afterglow_crash.txt";
    return l;
}

// ---- what the log files must not hold (game_log.h): this PC's folders, names, addresses and passes ----
static const char HIDDEN_LABELS[] = "<Duskbloods PC> (its folder), <your game> (your game's folder), %USERPROFILE%, <user>, <pc>, "
                                    "<ip> (addresses but 127.x), <hidden> (passes and online settings)";
static std::wstring g_dump;   // (the game to convert: found as Convert.cmd finds it, or chosen)
static std::wstring g_standin_dir;   // (the stand-in prepare() uses: --standin or AG_STANDIN_DIR)
static bool under(const std::wstring &p, const std::wstring &root) {   // (p is root or inside it)
    return !root.empty() && p.size() >= root.size() && !_wcsnicmp(p.c_str(), root.c_str(), root.size()) &&
           (p.size() == root.size() || p[root.size()] == L'\\' || p[root.size()] == L'/');
}
static std::wstring dump_of(const std::wstring &romfs) {   // (the player's game: the folder that holds exefs and romfs)
    for (const wchar_t *tail : {L"\\base\\romfs", L"\\romfs"}) {
        const size_t n = wcslen(tail);
        if (romfs.size() > n && !_wcsicmp(romfs.c_str() + romfs.size() - n, tail)) return romfs.substr(0, romfs.size() - n);
    }
    return romfs;
}
static std::wstring standin_dir(const Layout &l, bool *by_env = NULL);   // (the ways online, below)
static gamelog::Redact redact_for(const Layout &l) {
    gamelog::Redact r;
    r.this_pc(online::HIDDEN);
    r.path(utf8(l.root), "<Duskbloods PC>");
    if (!under(l.game, l.root)) r.path(utf8(l.game), "<game folder>");
    if (!under(l.user, l.root)) r.path(utf8(l.user), "<user folder>");
    if (!l.romfs.empty()) r.path(utf8(dump_of(l.romfs)), "<your game>");
    if (!g_dump.empty()) r.path(utf8(g_dump), "<your game>");
    if (!l.online.package.empty()) r.path(utf8(l.online.package), "<tester package>");
    if (!g_standin_dir.empty()) r.path(utf8(g_standin_dir), "<stand-in>");
    const std::wstring sd = standin_dir(l);   // (also one the start does not use: the window names it)
    if (!sd.empty()) r.path(utf8(sd), "<stand-in>");
    return r;
}

// ---- log and output ----
static HANDLE g_out;
static bool g_no_log;   // (--simulate: the log file is left alone too)
static void say(const Layout &l, const std::string &line) {
    if (g_out && g_out != INVALID_HANDLE_VALUE) {
        const std::string s = line + "\r\n";
        DWORD put = 0;
        WriteFile(g_out, s.data(), (DWORD)s.size(), &put, NULL);
    }
    if (l.user.empty() || g_no_log) return;
    CreateDirectoryW(l.user.c_str(), NULL);
    HANDLE h = CreateFileW(l.log_file.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_ALWAYS, 0, NULL);
    if (h == INVALID_HANDLE_VALUE) return;
    SYSTEMTIME t;
    GetLocalTime(&t);
    char stamp[32];
    snprintf(stamp, sizeof stamp, "%04d-%02d-%02d %02d:%02d:%02d ", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
    const std::string s = stamp + redact_for(l).apply(line) + "\r\n";   // (the window and the console show it as it is)
    DWORD put = 0;
    WriteFile(h, s.data(), (DWORD)s.size(), &put, NULL);
    CloseHandle(h);
}

// ---- the switch, the settings, the start ----
// (the tester launcher's rule: "off" turns it off, missing = on; the switch file, else an older one; from = the file read)
static bool botmatch_on(const Layout &l, std::wstring *from = NULL) {
    std::vector<std::wstring> files = {l.switch_file};
    files.insert(files.end(), l.switch_old.begin(), l.switch_old.end());
    for (const std::wstring &f : files) {
        std::string s;
        if (!read_text(f, s)) continue;
        if (from) *from = f;
        s = trim(s);
        for (char &c : s) c = (char)tolower((unsigned char)c);
        return s.compare(0, 3, "off") != 0;
    }
    if (from) from->clear();
    return true;
}
static bool set_botmatch(const Layout &l, bool on) {   // (one file: the older ones go once it is written)
    if (!write_text(l.switch_file, on ? "on\r\n" : "off\r\n")) return false;
    for (const std::wstring &f : l.switch_old) DeleteFileW(f.c_str());
    return true;
}
static std::string switch_note(const Layout &l, const std::wstring &from) {   // (the file the log names)
    if (from.empty()) return utf8(l.switch_file) + ", not there: on";
    if (_wcsicmp(from.c_str(), l.switch_file.c_str())) return utf8(from) + "; the switch is now " + utf8(l.switch_file);
    return utf8(from);
}

static bool passed_name(const std::string &n) {   // (what launcher_env.txt may set: the game's and the online tools' names)
    for (const char *p : {"HOS_", "EDEN_NX2_", "AG_", "DUSK_"})
        if (n.compare(0, strlen(p), p) == 0) return true;
    return false;
}
struct EnvLine { std::string text, name, value; bool ok; };   // (a line of launcher_env.txt; ok: NAME=VALUE it may set)
static std::vector<EnvLine> env_file_lines(const Layout &l) {
    std::vector<EnvLine> v;
    std::string text;
    if (!read_text(l.env_file, text)) return v;
    size_t at = 0;
    while (at < text.size()) {
        size_t end = text.find('\n', at);
        if (end == std::string::npos) end = text.size();
        std::string line = text.substr(at, end - at);
        at = end + 1;
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
        EnvLine e{line, "", "", false};
        line.erase(0, line.find_first_not_of(" \t"));
        if (!line.empty() && line[0] != '#') {
            if (line.compare(0, 4, "set ") == 0) line.erase(0, 4);
            const size_t eq = line.find('=');
            e.name = eq == std::string::npos ? line : trim(line.substr(0, eq));
            e.ok = eq != std::string::npos && passed_name(e.name) && !env_only(e.name);
            if (e.ok) e.value = line.substr(eq + 1);
        }
        v.push_back(e);
    }
    return v;
}
static void apply_env_file(const Layout &l) {
    for (const EnvLine &e : env_file_lines(l)) {
        if (e.name.empty()) continue;   // (empty lines and # comments)
        if (!e.ok) {
            say(l, "launcher_env.txt: '" + e.name + "' left out (" +
                       (env_only(e.name) ? std::string("a test switch: only the launcher's own environment sets it)")
                                         : std::string("only NAME=VALUE with HOS_, EDEN_NX2_, AG_ or DUSK_ names)")));
            continue;
        }
        const std::wstring value = wide(e.value);
        SetEnvironmentVariableW(wide(e.name).c_str(), value.empty() ? NULL : value.c_str());
        say(l, "launcher_env.txt: " + e.name + (value.empty() ? " removed" : " set"));   // (names only: values may be passes)
    }
}
// a setting as a start will have it: launcher_env.txt's (the last line naming it), else the launcher's environment
static std::wstring setting(const Layout &l, const char *name) {
    const std::vector<EnvLine> lines = env_file_lines(l);
    const EnvLine *last = NULL;
    for (const EnvLine &e : lines)
        if (e.ok && e.name == name) last = &e;
    return last ? wide(last->value) : env(wide(name).c_str());
}
// launcher_env.txt with NAME=value instead of its lines naming NAME (the window's remembered choice)
static bool remember(const Layout &l, const char *name, const std::string &value) {
    std::string text;
    for (const EnvLine &e : env_file_lines(l))
        if (e.name != name) text += e.text + "\r\n";
    return write_text(l.env_file, text + name + "=" + value + "\r\n");
}

// ---- a start's way online: the stand-in on this PC (--standin, AG_STANDIN_DIR) or a tester package (--online-package) ----
enum Way { WAY_NONE, WAY_STANDIN, WAY_PACKAGE };
static std::wstring g_way;   // (the window's choice: L"standin" / L"package"; empty: AG_ONLINE decides)
static std::wstring lower(std::wstring s) {
    for (wchar_t &c : s) c = (wchar_t)towlower(c);
    return s;
}
static std::wstring standin_dir(const Layout &l, bool *by_env) {   // (--standin, else AG_STANDIN_DIR)
    const std::wstring e = setting(l, "AG_STANDIN_DIR");
    if (by_env) *by_env = l.standin.empty() && !e.empty();
    return !l.standin.empty() ? l.standin : e.empty() ? e : full(e);
}
// both given: the window's choice, else AG_ONLINE, else --online-package before AG_STANDIN_DIR; two flags and no choice: none
static Way pick_way(const Layout &l, std::string &note, std::string &problem) {
    bool by_env = false;
    const bool st = !standin_dir(l, &by_env).empty(), pkg = !l.online.package.empty();
    std::wstring choice = !g_way.empty() ? g_way : lower(setting(l, "AG_ONLINE"));
    const char *from = !g_way.empty() ? "the window's choice" : "AG_ONLINE";
    if (!choice.empty() && choice != L"standin" && choice != L"package")
        note = "AG_ONLINE=" + utf8(choice) + " left out (standin or package)", choice.clear();
    if (st && pkg) {
        if (!choice.empty()) { note = std::string("online way: ") + from; return choice == L"standin" ? WAY_STANDIN : WAY_PACKAGE; }
        if (by_env) { note = "online way: --online-package (AG_STANDIN_DIR left out)"; return WAY_PACKAGE; }
        problem = "Two ways online were given (--standin and --online-package): choose one, in the window or with AG_ONLINE=standin "
                  "or AG_ONLINE=package in user\\launcher_env.txt.";
        return WAY_NONE;
    }
    if (!choice.empty() && ((choice == L"standin" && !st && pkg) || (choice == L"package" && !pkg && st)))
        note = std::string("online way: ") + from + " is " + utf8(choice) + ", which is not set up for this start: the other one";
    return st ? WAY_STANDIN : pkg ? WAY_PACKAGE : WAY_NONE;
}

static std::wstring quote(const std::wstring &s) { return L"\"" + s + L"\""; }
static std::wstring command_line(const Layout &l) {
    return quote(l.exe) + L" " + quote(l.image) + L" --romfs " + quote(l.romfs) + L" --user " + quote(l.user);
}

static online::Plan g_online;   // (--online-package: what prepare() read; start() uses it)
static standin::Plan g_standin;   // (--standin / AG_STANDIN_DIR: the stand-in's settings, in the environment already)

// the stand-in servers on this PC (standin.cpp): their settings into the launcher's environment, which the game gets
static bool use_standin(const Layout &l, std::string &status) {
    g_standin = standin::Plan(), g_standin_dir.clear();
    bool by_env = false;
    const std::wstring dir = standin_dir(l, &by_env);
    if (dir.empty()) return true;
    g_standin_dir = dir;
    say(l, "stand-in: " + utf8(dir) + (by_env ? " (AG_STANDIN_DIR)" : " (--standin)"));
    std::vector<std::string> lines;
    const bool ok = standin::plan(dir, l.game, g_standin, lines, status);
    for (const std::string &s : lines) say(l, s);
    if (!ok) { say(l, status); return false; }
    for (const auto &kv : g_standin.vars) SetEnvironmentVariableW(kv.first.c_str(), kv.second.empty() ? NULL : kv.second.c_str());
    const std::wstring hide = env(L"HOS_CRASH_HIDE");   // (a crash report names none of their values)
    SetEnvironmentVariableW(L"HOS_CRASH_HIDE", ((hide.empty() ? L"" : hide + L",") + wide(online::HIDDEN)).c_str());
    return true;
}

// everything before the start; simulate = write nothing (the text mod and the switch stay as they are)
static bool prepare(const Layout &l, bool simulate, std::string &status) {
    say(l, std::string("Duskbloods PC launcher " LAUNCHER_VERSION) + (simulate ? " (simulate: nothing is written or started)" : ""));
    if (g_no_console) say(l, "AG_LAUNCHER_NO_CONSOLE=1 (test switch): the sign-in and the game start without a console window");
    if (!l.problem.empty()) { status = l.problem; say(l, status); return false; }
    if (!l.warning.empty()) say(l, "warning: " + l.warning);   // (the game starts: most of its files may still open)
    if (!l.crash.empty()) say(l, crash_notice(l));
    apply_env_file(l);
    if (env(L"HOS_CRASH_REPORT").empty()) SetEnvironmentVariableW(L"HOS_CRASH_REPORT", L"1");   // (afterglow_crash.txt on a crash)
    say(l, "HOS_CRASH_REPORT=" + utf8(env(L"HOS_CRASH_REPORT")));
    std::string way_note;
    const Way way = pick_way(l, way_note, status);
    if (!way_note.empty()) say(l, way_note);
    if (way == WAY_NONE && !status.empty()) { say(l, status); return false; }
    const bool package = way == WAY_PACKAGE;
    if (package && !standin_dir(l).empty()) say(l, "stand-in: left out (the start goes to our servers: --online-package)");
    if (way == WAY_STANDIN && !l.online.package.empty()) say(l, "online package: left out (the start goes to the stand-in on this PC)");
    g_standin = standin::Plan(), g_standin_dir.clear();
    if (way == WAY_STANDIN && !use_standin(l, status)) return false;
    std::wstring from;
    bool on = botmatch_on(l, &from);
    say(l, std::string("Bot Match: ") + (on ? "on" : "off") + " (" + switch_note(l, from) + ")");
    std::string why;
    if (on && simulate) say(l, "would write the Bot Match text into " + utf8(l.mod));
    else if (on) {
        botmatch::Result r;
        if (botmatch::install(l.romfs, l.mod, r)) say(l, r.message);
        else {   // (as the tester launcher: a problem never blocks a start, the game is started as it is)
            on = false;
            say(l, "Bot Match could not be added this time (" + r.message + "): the game starts without it");
            if (!botmatch::remove(l.mod, why)) say(l, why);
        }
    } else if (simulate) say(l, is_dir(l.mod) ? "would remove " + utf8(l.mod) : "no Bot Match text to remove");
    else if (!botmatch::remove(l.mod, why)) say(l, why);
    const std::wstring mode = env(L"HOS_DUSK_FULLMAP");
    if (on && mode != L"1" && mode != L"2") SetEnvironmentVariableW(L"HOS_DUSK_FULLMAP", L"2");
    if (!on) SetEnvironmentVariableW(L"HOS_DUSK_FULLMAP", NULL);
    say(l, "HOS_DUSK_FULLMAP=" + (on ? utf8(env(L"HOS_DUSK_FULLMAP")) : std::string("(unset)")));
    const std::wstring online = env(L"HOS_FORCE_ONLINE");
    if (package) say(l, "HOS_FORCE_ONLINE=1 (with the online package's settings at the start)");
    else say(l, "HOS_FORCE_ONLINE=" + (online.empty() ? std::string("(unset)") : utf8(online)));
    if (online != L"1" && !package)
        say(l, std::string("note: the game signs in before the hub") + (on ? ", and Bot Match comes with the regulation it reads online" : "") +
                   ": start with --standin <folder> (the stand-in servers on this PC) or --online-package <tester package> (our servers)");
    {   // (names of what the game gets from the launcher's environment; values are not shown)
        std::string names;
        wchar_t *block = GetEnvironmentStringsW();
        for (const wchar_t *e = block; e && *e; e += wcslen(e) + 1) {
            const std::string kv = utf8(e), name = kv.substr(0, kv.find('='));
            if (passed_name(name)) names += (names.empty() ? "" : " ") + name;
        }
        if (block) FreeEnvironmentStringsW(block);
        say(l, "game settings passed on: " + (names.empty() ? std::string("(none)") : names));
    }
    g_online = online::Plan();
    if (package) {   // (--online-package: sign in, read, used by start(); online_package.cpp)
        std::vector<std::string> lines;
        std::string why;
        if (simulate)
            say(l, std::string("online package: would run its sign-in first (beta\\beta_signin.ps1 ") +
                       (g_no_console ? "without a window, its lines into launcher_signin.txt)" : "in a window of its own)"));
        else if (!online::checkin(l.online, console_flags(), lines, why)) {
            for (const std::string &s : lines) say(l, s);
            status = why;
            say(l, status);
            return false;
        }
        const bool ok = online::plan(l.online, g_online, lines, why);
        for (const std::string &s : lines) say(l, s);
        if (!ok) { status = why; say(l, status); return false; }
    }
    say(l, "start: " + utf8(command_line(l)) + " (in " + utf8(l.game) + ")");
    status = on ? "Bot Match on: Battle Remembrance > Tutorials lists Bot Match (Solo) and (Duo)." : "Bot Match off.";
    return true;
}

static gamelog::Relay g_relay;   // (the game's log, game_log.h: the launcher stays until the game ends, wait_game)
static bool start(const Layout &l, std::string &status) {
    std::wstring cmd = command_line(l);
    STARTUPINFOW si = {};
    si.cb = sizeof si;
    PROCESS_INFORMATION pi = {};
    bool relay = false;
    if (gamelog::enabled()) {
        gamelog::Redact r = redact_for(l);
        const online::Plan &p = g_online;   // (empty unless --online-package)
        for (const std::string &v : {p.pass, p.name, p.room, p.console, p.server_id, p.npln_code, p.npln_secret, p.nsa_id,
                                     p.fd_host, p.relay_host, utf8(p.ca), utf8(p.plugin), utf8(p.appdata)})
            r.value(v, "<hidden>");
        for (const std::string &v : g_standin.secrets) r.value(v, "<hidden>");
        std::string problem;
        relay = g_relay.open(l.game, r, std::string("afterglow game log through Duskbloods PC launcher " LAUNCHER_VERSION ". Hidden: ") +
                                            HIDDEN_LABELS + ".", problem);
        if (!relay) say(l, problem);
    }
    const HANDLE in = relay ? g_relay.child_in() : NULL, out = relay ? g_relay.child_out() : NULL;
    if (g_online.on) {   // (ag_bridge first, then the game with its online environment: online_package.cpp)
        std::vector<std::string> lines;
        const bool ok = online::start_game(g_online, l.exe, cmd, l.game, console_flags(), pi, lines, status, in, out);
        for (const std::string &s : lines) say(l, s);
        if (!ok) {
            if (relay) g_relay.abandon();
            say(l, status);
            return false;
        }
    } else if (!(relay ? gamelog::create_process(l.exe.c_str(), &cmd[0], console_flags(), NULL, l.game.c_str(), in, out, pi)
                       : CreateProcessW(l.exe.c_str(), &cmd[0], NULL, NULL, FALSE, console_flags(), NULL, l.game.c_str(), &si, &pi))) {
        status = "The game could not be started (Windows error " + std::to_string(GetLastError()) + ").";
        if (relay) g_relay.abandon();
        say(l, status);
        return false;
    }
    say(l, "started, process " + std::to_string(pi.dwProcessId));
    if (relay) {
        g_relay.started(pi, !g_no_console);   // (no console of its own: nothing to show the lines in)
        say(l, "the game's log: " + utf8(g_relay.path()) + (g_no_console ? "" : " (and its window)"));
    }
    CloseHandle(pi.hThread), CloseHandle(pi.hProcess);
    return true;
}
// the launcher stays while the game runs (its lines go to the file through the launcher); the end in the launcher's log
static void wait_game(const Layout &l) {
    if (!g_relay.active()) return;
    if (!g_no_console && g_out && GetFileType(g_out) == FILE_TYPE_CHAR) g_out = NULL;   // (a console: the launcher leaves it for the game's)
    g_relay.show();
    const DWORD code = g_relay.finish();
    char c[16];
    snprintf(c, sizeof c, "0x%08lx", (unsigned long)code);
    say(l, std::string("the game ended, exit code ") + c);
}

// ---- "Collect my logs" (collect_logs.h): the logs in one zip beside the game, hidden as the game's log is; no upload ----
static const wchar_t ZIP_NAME[] = L"Duskbloods PC logs.zip";
static std::wstring package_of(const Layout &l) {   // (--online-package, else the tester package this folder sits in)
    if (!l.online.package.empty()) return l.online.package;
    const std::wstring p = parent(l.root);
    return is_dir(p + L"\\user\\beta") ? p : std::wstring();
}
static unsigned long long file_size(const std::wstring &p) {
    WIN32_FILE_ATTRIBUTE_DATA a;
    return GetFileAttributesExW(p.c_str(), GetFileExInfoStandard, &a) ? (unsigned long long)a.nFileSizeHigh << 32 | a.nFileSizeLow : 0;
}
// <dir>\<prefix>*<suffix> (the game's runs before: afterglow_log.1.txt ...), the current one first
static void add_logs(std::vector<collect::Entry> &e, const std::wstring &dir, const std::wstring &prefix, const std::wstring &suffix,
                     const std::string &as) {
    WIN32_FIND_DATAW fd;
    HANDLE f = FindFirstFileW((dir + L"\\" + prefix + L"*" + suffix).c_str(), &fd);
    if (f == INVALID_HANDLE_VALUE) return;
    std::vector<std::wstring> names;
    do {
        const std::wstring n = fd.cFileName;   // (the long name: a short 8.3 name can match the pattern too)
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && n.size() >= prefix.size() + suffix.size() &&
            !_wcsnicmp(n.c_str(), prefix.c_str(), prefix.size()) && !_wcsicmp(n.c_str() + n.size() - suffix.size(), suffix.c_str()))
            names.push_back(n);
    } while (FindNextFileW(f, &fd));
    FindClose(f);
    std::sort(names.begin(), names.end(), [](const std::wstring &a, const std::wstring &b) {
        return a.size() != b.size() ? a.size() < b.size() : _wcsicmp(a.c_str(), b.c_str()) < 0;
    });
    for (const std::wstring &n : names) e.push_back({as + utf8(n), dir + L"\\" + n, std::string()});
}
static bool collect_logs(const Layout &l, std::string &status) {
    const std::wstring zip = l.root + L"\\" + ZIP_NAME;
    gamelog::Redact r = redact_for(l);
    const std::wstring pkg = package_of(l);
    if (!pkg.empty()) {
        r.path(utf8(pkg), "<tester package>");
        for (const std::string &v : online::secrets(pkg)) r.value(v, "<hidden>");
    }
    std::vector<collect::Entry> files;
    add_logs(files, l.game, L"afterglow_log", L".txt", "game/");
    add_logs(files, l.game, L"afterglow_crash", L".txt", "game/");
    for (const wchar_t *n : {L"converter_log.txt", L"converter_state.json", L"converter_link.log"})
        if (is_file(l.game + L"\\" + n)) files.push_back({"game/" + utf8(n), l.game + L"\\" + n, std::string()});
    say(l, "collecting the logs into " + utf8(zip));   // (before launcher_log.txt is read: this line goes with it)
    for (const wchar_t *n : {L"launcher_log.txt", L"launcher_bridge_log.txt"})
        if (is_file(l.user + L"\\" + n)) files.push_back({"user/" + utf8(n), l.user + L"\\" + n, std::string()});
    std::string about = "Logs of Duskbloods PC, collected by its launcher " LAUNCHER_VERSION ". Nothing was uploaded: whoever has this "
                        "zip got it from you.\r\nIn every file this PC's details are replaced: " + std::string(HIDDEN_LABELS) +
                        ", <tester package> (its folder). No file made from the game is in it.\r\n\r\nFiles (their size on this PC):\r\n";
    for (const collect::Entry &e : files) about += "  " + e.name + "  " + std::to_string(file_size(e.path)) + " bytes\r\n";
    std::vector<collect::Entry> all = {{"about these logs.txt", std::wstring(), about}};
    all.insert(all.end(), files.begin(), files.end());
    wchar_t mb[16];   // (AG_COLLECT_FILE_MB: a file bigger than this keeps its end; tests use a small one)
    const DWORD n = GetEnvironmentVariableW(L"AG_COLLECT_FILE_MB", mb, 16);
    const unsigned long long max_mb = n && n < 16 && _wtoi(mb) > 0 ? (unsigned long long)_wtoi(mb) : 1024;
    collect::Result res;
    if (!collect::write_zip(zip, all, r, max_mb << 20, res)) {
        status = "Your logs could not be collected: " + res.problem + ".";
        say(l, status);
        return false;
    }
    std::string names;
    for (size_t k = 1; k < res.put.size(); k++) names += (k > 1 ? ", " : "") + res.put[k];
    say(l, "logs collected: " + (names.empty() ? std::string("none found") : names));
    status = "Your logs are in " + utf8(zip) + " (" + std::to_string(res.put.size() - 1) + " files). Nothing was uploaded: send this "
             "file to the person who gave you this tool. This PC's folders, names, addresses and passes are hidden in it." +
             (res.problem.empty() ? "" : " Note: " + res.problem + ".");
    return true;
}

// ---- "Convert my game" (convert.cpp: H7's converter on the player's own dump) ----
static void print_only(const std::string &line) {   // (the console only: the log would get a line per compiled file)
    if (!g_out || g_out == INVALID_HANDLE_VALUE) return;
    const std::string s = line + "\r\n";
    DWORD put = 0;
    WriteFile(g_out, s.data(), (DWORD)s.size(), &put, NULL);
}
static convert::Job convert_job(const Layout &l, const std::wstring &dump, bool older, bool simulate) {
    convert::Job j;
    j.tool = l.tool, j.dump = dump, j.game_txt = l.root + L"\\converter\\game.txt", j.out = l.game, j.user = l.user;
    j.older_cpu = older, j.simulate = simulate;
    return j;
}
struct ConsoleSink : convert::Sink {
    const Layout &l;
    std::string last;
    explicit ConsoleSink(const Layout &lay) : l(lay) {}
    void log(const std::string &line) override { say(l, line); }
    void progress(const std::string &text) override {
        if (text != last) print_only(text), last = text;
    }
};
// --convert: the converter's exit code is the launcher's (0 done, 2 the dump refused, 3 disk, 4 check, 5 processor, 64 a wrong
// command line, 1 else)
static int convert_cli(const Args &a, Layout &l) {
    say(l, std::string("Duskbloods PC launcher " LAUNCHER_VERSION " (convert") +
               (a.simulate ? "; simulate: the converter's --dry-run, nothing is written or converted" : "") + ")");
    std::string from = "--dump";
    const std::wstring dump = a.dump.empty() ? convert::find_dump(l.root, from) : full(a.dump);
    if (dump.empty()) {
        say(l, "convert: your game was not found: give --dump <your unpacked game: the folder that holds exefs and romfs>");
        return 1;
    }
    g_dump = dump;   // (hidden in the log file)
    say(l, "convert: your game: " + utf8(dump) + " (" + from + ")");
    ConsoleSink sink(l);
    convert::Result r;
    const bool ok = convert::run(convert_job(l, dump, a.march == L"v2", a.simulate), sink, r);
    print_only(r.heading);
    if (!r.detail.empty()) print_only(r.detail);
    if (!ok) return r.code > 0 && r.code < 256 ? r.code : 1;
    if (!a.play || a.simulate) return 0;
    l = find_layout(a);
    std::string status;
    const bool started = prepare(l, false, status) && start(l, status);
    if (started) say(l, status);
    wait_game(l);
    return started ? 0 : 1;
}

// ---- the window ----
enum { ID_BOTMATCH = 101, ID_PLAY = 102, ID_COLLECT = 103, ID_PADS = 104, ID_WAY_STANDIN = 105, ID_WAY_PACKAGE = 106, WM_PREPARED = WM_APP + 1, WM_PROGRESS = WM_APP + 2,
       WM_CONVERTED = WM_APP + 3, WM_TEST_CLICK = WM_APP + 4, WM_COLLECTED = WM_APP + 5, WM_PADS_ENDED = WM_APP + 6 };
static Layout g_layout;
static Args g_args;
static HWND g_status, g_box, g_play, g_collect, g_pads, g_way_st, g_way_pkg;
static HFONT g_font;
static std::string g_result, g_collected;
static std::string g_dump_from;
static convert::Result::Next g_next = convert::Result::NONE;
static bool g_older;          // (--march v2: after the processor check asked for it and the player pressed the button)

static const wchar_t *button_label() {
    if (!g_layout.convert) return L"Play";
    return g_next == convert::Result::PICK ? L"Choose my game folder..." : g_next == convert::Result::OLDER ? L"Convert for an older processor"
                                                                                                         : L"Convert my game";
}
static std::string convert_intro() {
    std::string s = "Your game is not converted yet. \"Convert my game\" makes the PC version from your own game, here on this PC "
                    "(nothing of the game is sent anywhere). Closing this window stops it; the next Convert carries on where it stopped.";
    return s + (g_dump.empty() ? "\r\n\r\nYou will be asked for your game: the folder that holds exefs and romfs."
                               : "\r\n\r\nYour game: " + utf8(g_dump) + " (" + g_dump_from + ")");
}
static std::wstring pick_folder(HWND owner) {   // (the window only, never in a test: --test-click does not open it)
    std::wstring got;
    IFileOpenDialog *d = NULL;
    if (FAILED(CoCreateInstance(__uuidof(FileOpenDialog), NULL, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&d)))) return got;
    DWORD o = 0;
    d->GetOptions(&o);
    d->SetOptions(o | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST);
    d->SetTitle(L"Your unpacked game: the folder that holds exefs and romfs");
    IShellItem *it = NULL;
    PWSTR p = NULL;
    if (SUCCEEDED(d->Show(owner)) && SUCCEEDED(d->GetResult(&it)) && SUCCEEDED(it->GetDisplayName(SIGDN_FILESYSPATH, &p)))
        got = p, CoTaskMemFree(p);
    if (it) it->Release();
    d->Release();
    return got;
}

// the ways online the window offers, read-only (standin.cpp's and online_package.cpp's checks; no sign-in is run)
struct Ways {
    bool st = false, pkg = false, pkg_ok = false;   // (st: a running stand-in; pkg: --online-package given; pkg_ok: it may be chosen)
    std::string st_note, pkg_note;                  // (why the stand-in is not offered; what the package's check said)
};
static Ways g_ways;
static void find_ways() {
    g_ways = Ways();
    const std::wstring dir = standin_dir(g_layout);
    if (!dir.empty()) {
        standin::Plan p;
        std::vector<std::string> lines;
        g_ways.st = standin::plan(dir, g_layout.game, p, lines, g_ways.st_note);
        if (g_ways.st) g_ways.st_note.clear();
    }
    if (!g_layout.online.package.empty()) {
        online::Plan p;
        std::vector<std::string> lines;
        std::string why;
        g_ways.pkg = true;   // (refused only for G-real: a sign-in at the start may still fix the rest)
        g_ways.pkg_ok = online::plan(g_layout.online, p, lines, why) || why.find("G-real") == std::string::npos;
        p = online::Plan();
        g_ways.pkg_note = why.compare(0, 8, "Online: ") ? why : why.substr(8);
    }
}
// the window's choice: the kept AG_ONLINE, else the only one, else as a start without the window, else offline (G-real stays off)
static void choose_way() {
    const std::wstring want = lower(setting(g_layout, "AG_ONLINE"));
    const bool st = g_ways.st, pkg = g_ways.pkg && g_ways.pkg_ok;
    bool by_env = false;
    standin_dir(g_layout, &by_env);
    if ((want == L"standin" && st) || (want == L"package" && pkg)) g_way = want;
    else if (st != pkg) g_way = st ? L"standin" : L"package";
    else if (st) g_way = by_env ? L"package" : L"standin";
    else g_way.clear();
}
static const wchar_t WAY_ST_LABEL[] = L"Offline (this PC's stand-in)", WAY_PKG_LABEL[] = L"Our servers";
static bool ways_shown() { return g_ways.st || g_ways.pkg; }
static std::string online_line() {   // (the window's "Online:" lines)
    std::string s = g_way == L"standin"   ? "Online: offline, with the stand-in servers on this PC."
                    : g_way == L"package" ? "Online: our servers, with your tester package."
                    : !ways_shown() && g_ways.st_note.empty()
                        ? "Online: none set up (the game signs in before the hub): start with --standin <folder> (the stand-in "
                          "servers on this PC) or --online-package <tester package> (our servers)."
                        : "";
    if (!g_ways.st_note.empty()) s += (s.empty() ? "" : "\r\n") + g_ways.st_note;
    if (g_ways.pkg && !g_ways.pkg_note.empty()) s += (s.empty() ? "" : "\r\n") + std::string("Our servers: ") + g_ways.pkg_note;
    return s;
}
static void show_ways() {
    ShowWindow(g_way_st, g_ways.st ? SW_SHOW : SW_HIDE);
    ShowWindow(g_way_pkg, g_ways.pkg ? SW_SHOW : SW_HIDE);
    EnableWindow(g_way_st, g_ways.st), EnableWindow(g_way_pkg, g_ways.pkg_ok);
    SendMessageW(g_way_st, BM_SETCHECK, g_way == L"standin" ? BST_CHECKED : BST_UNCHECKED, 0);
    SendMessageW(g_way_pkg, BM_SETCHECK, g_way == L"package" ? BST_CHECKED : BST_UNCHECKED, 0);
    if (!g_args.test_click) return;
    auto one = [](const wchar_t *label, bool shown, bool ok, bool chosen) {
        return utf8(label) + (!shown ? " (not shown)" : !ok ? " (disabled)" : chosen ? " (chosen)" : "");
    };
    say(g_layout, "window online: " + one(WAY_ST_LABEL, g_ways.st, g_ways.st, g_way == L"standin") + "; " +
                      one(WAY_PKG_LABEL, g_ways.pkg, g_ways.pkg_ok, g_way == L"package"));
}

static int scale(HWND w, int v) {
    typedef UINT(WINAPI * DpiFor)(HWND);
    static DpiFor dpi_for = (DpiFor)(void *)GetProcAddress(GetModuleHandleW(L"user32.dll"), "GetDpiForWindow");
    return MulDiv(v, dpi_for && w ? (int)dpi_for(w) : 96, 96);
}
static void set_font(HWND w) {
    NONCLIENTMETRICSW m = {};
    m.cbSize = sizeof m;
    SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof m, &m, 0);
    m.lfMessageFont.lfHeight = -scale(w, 15);
    if (g_font) DeleteObject(g_font);
    g_font = CreateFontIndirectW(&m.lfMessageFont);
    for (HWND c : {g_status, g_box, g_play, g_collect, g_pads, g_way_st, g_way_pkg}) SendMessageW(c, WM_SETFONT, (WPARAM)g_font, TRUE);
}
static void place(HWND w) {
    RECT r;
    GetClientRect(w, &r);
    const int pad = scale(w, 14), bh = scale(w, 32), bw = scale(w, g_layout.convert ? 250 : 120), cw = scale(w, 140),
              tw = scale(w, 160), row2 = r.bottom - pad - bh, row1 = row2 - pad / 2 - bh;   // (row 1: the check and the logs)
    const int row0 = ways_shown() ? row1 - pad / 2 - bh : row1, sw = scale(w, 240);   // (row 0: the ways online, when any)
    MoveWindow(g_status, pad, pad, r.right - 2 * pad, row0 - 2 * pad, TRUE);
    MoveWindow(g_way_st, pad, row0, sw, bh, TRUE);
    MoveWindow(g_way_pkg, g_ways.st ? 2 * pad + sw : pad, row0, scale(w, 160), bh, TRUE);
    MoveWindow(g_pads, r.right - 2 * pad - cw - tw, row1, tw, bh, TRUE);
    MoveWindow(g_collect, r.right - pad - cw, row1, cw, bh, TRUE);
    MoveWindow(g_box, pad, row2, r.right - 3 * pad - bw, bh, TRUE);
    MoveWindow(g_play, r.right - pad - bw, row2, bw, bh, TRUE);
}
static std::string one_line(std::string s) {   // (the test log: the window's text on one line)
    for (size_t at; (at = s.find("\r\n")) != std::string::npos;) s.replace(at, 2, " | ");
    return s;
}
static void show_status(const std::string &extra) {
    std::string s;
    if (g_layout.convert) s = extra.empty() ? convert_intro() : extra;   // (no game yet: the conversion's own text)
    else {
        s = g_layout.problem.empty() ? "Game: " + utf8(g_layout.romfs) + "\r\nSaves: " + utf8(g_layout.user) : g_layout.problem;
        if (g_layout.problem.empty() && !g_layout.warning.empty()) s += "\r\n\r\n" + g_layout.warning;
        if (g_layout.problem.empty() && !g_layout.crash.empty()) s += "\r\n\r\n" + crash_notice(g_layout);
        if (g_layout.problem.empty()) s += "\r\n" + online_line();
        if (!extra.empty()) s += "\r\n\r\n" + extra;
    }
    SetWindowTextW(g_status, wide(s).c_str());
    if (g_args.test_click) say(g_layout, "window: " + one_line(s));
}
static void set_button(bool enabled) {
    SetWindowTextW(g_play, button_label());
    EnableWindow(g_play, enabled);
    if (g_args.test_click) say(g_layout, "window button: " + utf8(button_label()) + (enabled ? "" : " (disabled)"));
}
// "Test my controller": the check in a process of its own (pad_check.cpp), so SDL's controllers are not held by the launcher
static HANDLE g_pad_check;
static DWORD WINAPI pad_check_wait(LPVOID w) {   // (tests: the window closes once the check has ended)
    WaitForSingleObject(g_pad_check, INFINITE);
    PostMessageW((HWND)w, WM_PADS_ENDED, 0, 0);
    return 0;
}
static void start_pad_check(HWND w) {
    if (g_pad_check && WaitForSingleObject(g_pad_check, 0) == WAIT_TIMEOUT) {
        show_status("The controller check is already open in its own window.");
        return;
    }
    wchar_t self[4096];
    const DWORD n = GetModuleFileNameW(NULL, self, 4096);
    const std::wstring exe(self, n);
    std::wstring cmd = quote(exe) + L" --test-controller --root " + quote(g_layout.root) + L" --game " + quote(g_layout.game) +
                       L" --user " + quote(g_layout.user) + (g_args.test_pads ? L" --test-click --seconds 1" : L"");
    STARTUPINFOW si = {};
    si.cb = sizeof si;
    PROCESS_INFORMATION pi = {};
    if (!CreateProcessW(exe.c_str(), &cmd[0], NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi)) {
        const std::string why = "The controller check could not be started (Windows error " + std::to_string(GetLastError()) + ").";
        say(g_layout, why);
        show_status(why);
        if (g_args.test_pads) DestroyWindow(w);
        return;
    }
    CloseHandle(pi.hThread);
    if (g_pad_check) CloseHandle(g_pad_check);
    g_pad_check = pi.hProcess;
    AllowSetForegroundWindow(pi.dwProcessId);   // (its window comes to the front)
    say(g_layout, "controller check started, process " + std::to_string(pi.dwProcessId));
    show_status("The controller check is open in its own window: press buttons and move the sticks there. Close it before you play.");
    if (g_args.test_pads) {
        HANDLE t = CreateThread(NULL, 0, pad_check_wait, w, 0, NULL);
        if (t) CloseHandle(t);
        else DestroyWindow(w);
    }
}
static DWORD WINAPI collect_thread(LPVOID w) {
    const bool ok = collect_logs(g_layout, g_collected);
    PostMessageW((HWND)w, WM_COLLECTED, ok, 0);
    return 0;
}
static DWORD WINAPI play_thread(LPVOID w) {
    std::string status;
    const bool ok = prepare(g_layout, g_args.simulate, status) && (g_args.simulate || start(g_layout, status));
    g_result = status;
    PostMessageW((HWND)w, WM_PREPARED, ok, 0);
    return 0;
}

// the conversion on its own thread: progress lines reach the window as WM_PROGRESS (a new'd string), the end as WM_CONVERTED
struct WindowSink : convert::Sink {
    HWND w;
    std::string last;
    explicit WindowSink(HWND win) : w(win) {}
    void log(const std::string &line) override { say(g_layout, line); }
    void progress(const std::string &text) override {
        if (text == last) return;
        last = text;
        if (!PostMessageW(w, WM_PROGRESS, 0, (LPARAM) new std::string(text))) last.clear();
    }
};
static convert::Result g_converted;
static DWORD WINAPI convert_thread(LPVOID w) {
    WindowSink sink((HWND)w);
    say(g_layout, "convert: your game: " + (g_dump.empty() ? std::string("(not found)") : utf8(g_dump) + " (" + g_dump_from + ")"));
    const bool ok = convert::run(convert_job(g_layout, g_dump, g_older, g_args.simulate), sink, g_converted);
    PostMessageW((HWND)w, WM_CONVERTED, ok, 0);
    return 0;
}
static void start_convert(HWND w) {
    if ((g_dump.empty() || g_next == convert::Result::PICK) && !g_args.test_click) {
        const std::wstring chosen = pick_folder(w);
        if (chosen.empty()) return;   // (the player closed the picker: nothing changes)
        g_dump = chosen, g_dump_from = "chosen";
    }
    if (g_next == convert::Result::OLDER) g_older = true;
    g_next = convert::Result::NONE;
    set_button(false);
    show_status("Starting the conversion...");
    HANDLE t = CreateThread(NULL, 0, convert_thread, w, 0, NULL);
    if (t) CloseHandle(t);
    else g_converted = convert::Result(), g_converted.heading = "The conversion could not be started.", PostMessageW(w, WM_CONVERTED, 0, 0);
}
static LRESULT CALLBACK window_proc(HWND w, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_CREATE: {
        const HINSTANCE inst = ((CREATESTRUCTW *)lp)->hInstance;
        g_status = CreateWindowExW(0, L"STATIC", L"", WS_CHILD | WS_VISIBLE | SS_LEFT | SS_NOPREFIX | SS_EDITCONTROL, 0, 0, 0, 0, w,
                                   NULL, inst, NULL);
        g_box = CreateWindowExW(0, L"BUTTON", L"Bot Match (Solo / Duo)", WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_AUTOCHECKBOX, 0, 0, 0, 0, w,
                                (HMENU)(INT_PTR)ID_BOTMATCH, inst, NULL);
        g_way_st = CreateWindowExW(0, L"BUTTON", WAY_ST_LABEL, WS_CHILD | WS_TABSTOP | BS_RADIOBUTTON, 0, 0, 0, 0, w,
                                   (HMENU)(INT_PTR)ID_WAY_STANDIN, inst, NULL);
        g_way_pkg = CreateWindowExW(0, L"BUTTON", WAY_PKG_LABEL, WS_CHILD | WS_TABSTOP | BS_RADIOBUTTON, 0, 0, 0, 0, w,
                                    (HMENU)(INT_PTR)ID_WAY_PACKAGE, inst, NULL);
        g_collect = CreateWindowExW(0, L"BUTTON", L"Collect my logs", WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON, 0, 0, 0, 0,
                                    w, (HMENU)(INT_PTR)ID_COLLECT, inst, NULL);
        g_pads = CreateWindowExW(0, L"BUTTON", L"Test my controller", WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON, 0, 0, 0, 0,
                                 w, (HMENU)(INT_PTR)ID_PADS, inst, NULL);
        g_play = CreateWindowExW(0, L"BUTTON", L"Play", WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_DEFPUSHBUTTON, 0, 0, 0, 0, w,
                                 (HMENU)(INT_PTR)ID_PLAY, inst, NULL);
        SendMessageW(g_box, BM_SETCHECK, botmatch_on(g_layout) ? BST_CHECKED : BST_UNCHECKED, 0);
        show_ways();
        set_font(w);
        place(w);
        show_status("");
        set_button(g_layout.problem.empty() || g_layout.convert);
        if (g_args.test_click) PostMessageW(w, WM_TEST_CLICK, 0, 0);
        return 0;
    }
    case WM_TEST_CLICK:   // (--test-click: the button once, as a player would; a disabled one: nothing to press, the test ends)
        if (!g_args.test_online.empty()) {   // (--test-online: that choice first, if a player could click it)
            const bool st = g_args.test_online == L"standin";
            const HWND c = st ? g_way_st : g_way_pkg;   // (its own style: the test's window itself is never shown)
            if ((GetWindowLongW(c, GWL_STYLE) & WS_VISIBLE) && IsWindowEnabled(c))
                SendMessageW(w, WM_COMMAND, st ? ID_WAY_STANDIN : ID_WAY_PACKAGE, 0);
            else say(g_layout, "window online: " + utf8(st ? WAY_ST_LABEL : WAY_PKG_LABEL) + " cannot be chosen");
        }
        if (g_args.test_pads) SendMessageW(w, WM_COMMAND, ID_PADS, 0);
        else if (g_args.test_collect) SendMessageW(w, WM_COMMAND, ID_COLLECT, 0);
        else if (IsWindowEnabled(g_play)) SendMessageW(w, WM_COMMAND, ID_PLAY, 0);
        else DestroyWindow(w);
        return 0;
    case WM_COLLECTED:
        show_status(g_collected);
        EnableWindow(g_collect, TRUE);
        if (g_args.test_collect) DestroyWindow(w);
        return 0;
    case WM_PADS_ENDED:
        DestroyWindow(w);   // (only tests wait for the check)
        return 0;
    case WM_SIZE: place(w); return 0;
    case WM_DPICHANGED: {
        const RECT *r = (const RECT *)lp;
        SetWindowPos(w, NULL, r->left, r->top, r->right - r->left, r->bottom - r->top, SWP_NOZORDER | SWP_NOACTIVATE);
        set_font(w);
        place(w);
        return 0;
    }
    case WM_CTLCOLORSTATIC: SetBkMode((HDC)wp, TRANSPARENT); return (LRESULT)GetSysColorBrush(COLOR_WINDOW);
    case WM_COMMAND:
        if (LOWORD(wp) == ID_BOTMATCH) {
            const bool on = SendMessageW(g_box, BM_GETCHECK, 0, 0) == BST_CHECKED;
            show_status(set_botmatch(g_layout, on) ? std::string("Bot Match ") + (on ? "on" : "off") + " from the next start."
                                                   : "The Bot Match setting could not be saved (" + utf8(g_layout.switch_file) + ").");
            say(g_layout, std::string("Bot Match switched ") + (on ? "on" : "off"));
        } else if (LOWORD(wp) == ID_WAY_STANDIN || LOWORD(wp) == ID_WAY_PACKAGE) {   // (kept for the next starts: AG_ONLINE)
            g_way = LOWORD(wp) == ID_WAY_STANDIN ? L"standin" : L"package";
            show_ways();
            const bool kept = remember(g_layout, "AG_ONLINE", utf8(g_way));
            show_status(kept ? "" : "The choice could not be kept (" + utf8(g_layout.env_file) + "): it holds for this start only.");
            say(g_layout, "online way chosen: " + utf8(g_way) + (kept ? " (AG_ONLINE in launcher_env.txt)" : " (not kept)"));
        } else if (LOWORD(wp) == ID_PADS) start_pad_check(w);
        else if (LOWORD(wp) == ID_COLLECT) {
            EnableWindow(g_collect, FALSE);
            show_status("Collecting your logs...");
            HANDLE t = CreateThread(NULL, 0, collect_thread, w, 0, NULL);
            if (t) CloseHandle(t);
            else g_collected = "Your logs could not be collected (no thread).", PostMessageW(w, WM_COLLECTED, 0, 0);
        } else if (LOWORD(wp) == ID_PLAY && g_layout.convert) start_convert(w);
        else if (LOWORD(wp) == ID_PLAY) {
            EnableWindow(g_play, FALSE), EnableWindow(g_box, FALSE), EnableWindow(g_way_st, FALSE), EnableWindow(g_way_pkg, FALSE);
            show_status("Preparing...");
            HANDLE t = CreateThread(NULL, 0, play_thread, w, 0, NULL);
            if (t) CloseHandle(t);
            else PostMessageW(w, WM_PREPARED, 0, 0);
        }
        return 0;
    case WM_PROGRESS: {
        std::string *text = (std::string *)lp;
        show_status("Converting your game. Closing this window stops it; the next Convert carries on where it stopped.\r\n\r\n" + *text);
        delete text;
        return 0;
    }
    case WM_CONVERTED: {
        const convert::Result &r = g_converted;
        std::string text = r.heading + (r.detail.empty() ? "" : "\r\n\r\n" + r.detail);
        if (wp && !g_args.simulate) {   // (converted: start it as Play does)
            g_layout = find_layout(g_args);
            find_ways(), choose_way(), show_ways();
            place(w);
            if (g_layout.problem.empty()) {
                g_next = convert::Result::NONE;
                set_button(false), EnableWindow(g_box, FALSE), EnableWindow(g_way_st, FALSE), EnableWindow(g_way_pkg, FALSE);
                show_status(r.heading + " Starting the game...");
                HANDLE t = CreateThread(NULL, 0, play_thread, w, 0, NULL);
                if (t) CloseHandle(t);
                else PostMessageW(w, WM_PREPARED, 0, 0);
                return 0;
            }
            if (g_layout.convert) text += "\r\n\r\nBut " + utf8(g_layout.exe) + " or " + utf8(g_layout.image) + " is not there.";
        }
        g_next = r.next;
        show_status(text);
        set_button(g_layout.convert || g_layout.problem.empty());
        if (g_args.test_click) DestroyWindow(w);
        return 0;
    }
    case WM_PREPARED:
        if (wp) { DestroyWindow(w); return 0; }   // (started: the launcher's job is done)
        show_status(g_result);
        EnableWindow(g_play, g_layout.problem.empty()), EnableWindow(g_box, TRUE);
        EnableWindow(g_way_st, g_ways.st), EnableWindow(g_way_pkg, g_ways.pkg_ok);
        if (g_args.test_click) DestroyWindow(w);
        return 0;
    case WM_DESTROY: PostQuitMessage(0); return 0;
    }
    return DefWindowProcW(w, msg, wp, lp);
}
static int run_window(HINSTANCE inst) {
    CoInitializeEx(NULL, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);   // (the folder picker)
    WNDCLASSEXW c = {};
    c.cbSize = sizeof c, c.lpfnWndProc = window_proc, c.hInstance = inst, c.hCursor = LoadCursorW(NULL, IDC_ARROW);
    c.hbrBackground = GetSysColorBrush(COLOR_WINDOW), c.lpszClassName = L"AfterglowDuskbloodsLauncher";
    c.hIcon = LoadIconW(inst, MAKEINTRESOURCEW(1));   // (the game's icon in the launcher's resources)
    if (!c.hIcon) c.hIcon = LoadIconW(NULL, IDI_APPLICATION);
    RegisterClassExW(&c);
    HWND w = CreateWindowExW(0, c.lpszClassName, L"Duskbloods PC", WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX,
                             CW_USEDEFAULT, CW_USEDEFAULT, 560, 280, NULL, NULL, inst, NULL);
    if (!w) return 1;
    const int rows = ways_shown() ? 39 : 0;   // (the ways online: one more row)
    RECT r = {0, 0, scale(w, g_layout.convert ? 680 : 560), scale(w, (g_layout.convert ? 346 : 276) + rows)};   // (client size at its DPI)
    AdjustWindowRectEx(&r, WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX, FALSE, 0);
    SetWindowPos(w, NULL, 0, 0, r.right - r.left, r.bottom - r.top, SWP_NOMOVE | SWP_NOZORDER);
    if (!g_args.test_click) ShowWindow(w, SW_SHOWNORMAL);   // (a test's window is never shown)
    MSG m;
    while (GetMessageW(&m, NULL, 0, 0) > 0)
        if (!IsDialogMessageW(w, &m)) TranslateMessage(&m), DispatchMessageW(&m);
    return 0;
}

// ---- command line ----
static Args parse(int argc, wchar_t **argv) {
    Args a;
    for (int i = 1; i < argc; i++) {
        const std::wstring s = argv[i];
        auto next = [&](std::wstring &to) { if (i + 1 < argc) to = argv[++i]; else a.bad = "missing value after " + utf8(s); };
        if (s == L"--play") a.play = true;
        else if (s == L"--simulate") a.simulate = true;
        else if (s == L"--convert") a.convert = true;
        else if (s == L"--test-click") a.test_click = true;
        else if (s == L"--collect-logs") a.collect = true;
        else if (s == L"--test-collect") a.test_click = a.test_collect = true;
        else if (s == L"--test-controller") a.test_controller = true;
        else if (s == L"--test-pads") a.test_click = a.test_pads = true;
        else if (s == L"--seconds") next(a.seconds);
        else if (s == L"--help" || s == L"-h" || s == L"/?") a.help = true;
        else if (s == L"--root") next(a.root);
        else if (s == L"--game") next(a.game);
        else if (s == L"--romfs") next(a.romfs);
        else if (s == L"--user") next(a.user);
        else if (s == L"--build-mod") next(a.build_mod);
        else if (s == L"--botmatch") next(a.botmatch);
        else if (s == L"--dump") next(a.dump);
        else if (s == L"--converter") next(a.converter);
        else if (s == L"--march") next(a.march);
        else if (s == L"--online-package") next(a.online_package);
        else if (s == L"--online-plugin") next(a.online_plugin);
        else if (s == L"--online-bridge") next(a.online_bridge);
        else if (s == L"--online-real") a.online_real = true;
        else if (s == L"--online-client") next(a.online_client);
        else if (s == L"--online-switches") next(a.online_switches);
        else if (s == L"--standin") next(a.standin);
        else if (s == L"--test-online") a.test_click = true, next(a.test_online);
        else a.bad = "unknown option " + utf8(s);
    }
    if (!a.botmatch.empty() && a.botmatch != L"on" && a.botmatch != L"off") a.bad = "--botmatch takes on or off";
    if (!a.march.empty() && a.march != L"v2" && a.march != L"v3") a.bad = "--march takes v2 or v3";
    if (!a.online_switches.empty() && a.online_switches != L"on" && a.online_switches != L"off")
        a.bad = "--online-switches takes on or off";
    if (!a.seconds.empty() && !(_wtof(a.seconds.c_str()) > 0)) a.bad = "--seconds takes a number of seconds";
    if (!a.test_online.empty() && a.test_online != L"standin" && a.test_online != L"package")
        a.bad = "--test-online takes standin or package";
    return a;
}
static const char USAGE[] =
    "Duskbloods PC launcher " LAUNCHER_VERSION "\r\n"
    "  (no option)            the window: Bot Match box and Play (\"Convert my game\" while there is no converted game)\r\n"
    "  --play                 start at once, no window\r\n"
    "  --simulate             print what a start would do; nothing is written or started\r\n"
    "  --botmatch on|off      set the Bot Match switch and quit\r\n"
    "  --build-mod <folder>   write the Bot Match text into <folder> (a check)\r\n"
    "  --convert              convert your game without a window (exit code: the converter's); with --play then start it\r\n"
    "  --convert --simulate   check your game and print the conversion's steps (the converter's --dry-run); nothing is written\r\n"
    "  --dump <folder>        your unpacked game (exefs and romfs) for the conversion, instead of the one found\r\n"
    "  --march v2             convert for older processors\r\n"
    "  --converter <exe>      the converter, instead of converter\\agconvert\\agconvert.exe\r\n"
    "  --collect-logs         put the logs into \"Duskbloods PC logs.zip\" beside the game, this PC's details hidden in them;\r\n"
    "                         nothing is uploaded (the window's \"Collect my logs\")\r\n"
    "  --test-click           (tests) the window is never shown: it presses its button once, logs what it says and closes;\r\n"
    "                         it never opens the folder picker\r\n"
    "  --test-collect         (tests) the same with the \"Collect my logs\" button\r\n"
    "  --test-controller      \"Test my controller\": the controllers and keys as the game reads them, in a window of its own;\r\n"
    "                         the log gets what was found and the first presses (the window's \"Test my controller\")\r\n"
    "  --seconds <n>          with --test-controller: it ends by itself after n seconds\r\n"
    "  --test-pads            (tests) the window presses \"Test my controller\" once; with --test-click the check is never shown\r\n"
    "  --root <bundle>  --game <folder>  --romfs <folder>  --user <folder>   instead of the folders found\r\n"
    "  --online-package <tester package>   online with that package's sign-in (values are never shown or written)\r\n"
    "  --online-real          also when the package's servers are off this PC (owner gate G-real)\r\n"
    "  --online-plugin <dll>  --online-bridge <exe>   instead of <game>\\online\\dusk_plugin.dll and ag_bridge.exe\r\n"
    "  --online-client v<n>   the package's test client v<n>: the game gets its nx2_switches.txt (default: the normal client)\r\n"
    "  --online-switches off  no nx2_switches.txt for the game (default on)\r\n"
    "  --standin <folder>     sign in to the stand-in servers on this PC (scripts\\online_standin.py; its folder): the offline\r\n"
    "                         way to the hub and Bot Match (AG_STANDIN_DIR, also in user\\launcher_env.txt, does the same)\r\n"
    "  Both ways given: the window's choice (\"Offline (this PC's stand-in)\" / \"Our servers\", kept as AG_ONLINE=standin or\r\n"
    "  package in user\\launcher_env.txt) decides; without one --online-package wins over AG_STANDIN_DIR\r\n"
    "  --test-online standin|package   (tests) the window clicks that choice, then Play (with --simulate: nothing started)\r\n"
    "  AG_LAUNCHER_NO_CONSOLE=1   (tests; the launcher's own environment, not launcher_env.txt) the sign-in and the game start\r\n"
    "                         without a console window; the sign-in's lines go to <user>\\launcher_signin.txt\r\n"
    "  The Bot Match switch is user\\beta\\botmatch.txt, the tester launcher's (the package's when this folder sits in one)";

static int run(HINSTANCE inst, bool console) {
    g_no_console = env(L"AG_LAUNCHER_NO_CONSOLE") == L"1";   // (before launcher_env.txt; its children never get it)
    SetEnvironmentVariableW(L"AG_LAUNCHER_NO_CONSOLE", NULL);
    int argc = 0;
    wchar_t **argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    const Args a = parse(argc, argv);
    const bool cli = !a.bad.empty() || a.help ||
                     (!a.test_click && (a.play || a.simulate || a.convert || a.collect || !a.build_mod.empty() || !a.botmatch.empty())) ||
                     a.test_controller;
    if (cli) {
        g_out = GetStdHandle(STD_OUTPUT_HANDLE);
        if (!console && (!g_out || g_out == INVALID_HANDLE_VALUE) && AttachConsole(ATTACH_PARENT_PROCESS))
            g_out = CreateFileW(L"CONOUT$", GENERIC_WRITE, FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
    }
    g_no_log = a.simulate && !a.test_click;   // (--test-click: the log is the test's answer)
    Layout l = find_layout(a);
    if (!a.bad.empty() || a.help) {
        say(Layout(), a.bad.empty() ? USAGE : a.bad + "\r\n" + USAGE);
        return a.bad.empty() ? 0 : 2;
    }
    if (a.test_controller) {   // ("Test my controller": pad_check.cpp, with the game's own settings from launcher_env.txt)
        say(l, std::string("Duskbloods PC launcher " LAUNCHER_VERSION " (controller check") +
                   (a.test_click ? "; test: the window is never shown)" : ")"));
        apply_env_file(l);
        padcheck::Run r;
        r.game = l.game, r.seconds = a.seconds.empty() ? 0 : _wtof(a.seconds.c_str()), r.hidden = a.test_click;
        r.say = [&l](const std::string &line) { say(l, line); };
        return padcheck::run_window(inst, r);
    }
    if (a.collect && !a.test_click) {
        std::string status;
        const bool ok = collect_logs(l, status);
        if (ok) say(l, status);   // (a failure was said where it was found)
        return ok ? 0 : 1;
    }
    if (!a.botmatch.empty() && !a.test_click) {
        const bool ok = set_botmatch(l, a.botmatch == L"on");
        say(l, ok ? "Bot Match " + utf8(a.botmatch) + " (" + utf8(l.switch_file) + ")" : "could not write " + utf8(l.switch_file));
        if (!ok || !(a.play || a.simulate || a.convert)) return ok ? 0 : 1;   // (with --play / --simulate / --convert: then that)
    }
    if (!a.build_mod.empty() && !a.test_click) {
        if (l.romfs.empty()) { say(l, "the game's romfs was not found: give --romfs"); return 1; }
        botmatch::Result r;
        const bool ok = botmatch::install(l.romfs, full(a.build_mod), r);
        say(l, (ok ? "" : "failed: ") + r.message);
        return ok ? 0 : 1;
    }
    if (a.convert && !a.test_click) return convert_cli(a, l);
    if ((a.play || a.simulate) && !a.test_click) {
        std::string status;
        bool ok = prepare(l, a.simulate, status);
        if (ok && a.play) ok = start(l, status);
        if (ok) say(l, status);   // (a problem was said where it was found)
        wait_game(l);
        return ok ? 0 : 1;
    }
    g_layout = l, g_args = a;
    g_dump = a.dump.empty() ? convert::find_dump(l.root, g_dump_from) : full(a.dump);
    if (!a.dump.empty()) g_dump_from = "--dump";
    g_older = a.march == L"v2";
    find_ways(), choose_way();
    if (a.test_click)
        say(l, std::string("Duskbloods PC launcher " LAUNCHER_VERSION " (window test: --test-click") + (a.simulate ? ", simulate" : "") + ")");
    const int r = run_window(inst);
    wait_game(g_layout);   // (the window is gone; the game's log goes on through the launcher)
    return r;
}

#ifdef AG_LAUNCHER_CONSOLE
int wmain(void) { return run(GetModuleHandleW(NULL), true); }
#else
int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, PWSTR, int) { return run(inst, false); }
#endif
