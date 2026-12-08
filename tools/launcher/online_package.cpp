// (afterglow) --online-package: see online_package.h. What is read, where it goes (notes/afterglow/ONLINE_BRIDGE.md 8d):
//
//   package file                       read as (PLAY-BETA.cmd / beta_signin.ps1)      goes to
//   beta\beta_signin.ps1               the check-in PLAY-BETA.cmd runs before a start  run first (checkin()), as there
//     (-Server: user\beta\server.txt, else PLAY-BETA.cmd's set "SERVER=..."; beta\relays.txt = front doors it tries first)
//   beta\ca.der                        the servers' CA                                 game: HOS_NPLN_CA (the path)
//   user\beta\frontdoor.txt            "<address> <port>" of the last good sign-in    ag_bridge: AG_BRIDGE_FRONTDOOR
//     (else user\beta\server.txt)      "<address>", port 18443
//   beta\host_share.txt                "<port> <room>" (default 27030 lab)            game: EDEN_NX2_DUSK_SHARE's room
//   user\beta\relay.txt                "<address> <port> <server id>" (optional)      ag_bridge: AG_BRIDGE_RELAY
//     (no relay.txt: the front door's address and host_share.txt's port)
//   beta\server_id.txt, relay.txt's 3rd  the relay's GNS identity                      game: EDEN_NX2_DUSK_SERVER_ID
//   user\beta\pass.txt / name.txt      the pass / the player name                      game: EDEN_NX2_DUSK_TOKEN / _SELF_KEY
//   user\beta\console.txt              console ticket, 32 hex (optional)               game: EDEN_NX2_DUSK_CONSOLE
//   beta\peer_noself.txt               "1" (optional)                                  game: EDEN_NX2_DUSK_PEER_NOSELF=1
//   (from the pass, not a file)        this port's NPLN identity (identity() below)    game: HOS_NPLN_CODE / _SECRET, HOS_NSA_ID
//   nx2_switches.txt of the client     the emulator's switches (Lichii LoadNx2Switches) game: AG_PLUGIN_SWITCHES (the paths)
//     (normal: <package>\; --online-client v<n>: <package>\v<n>\ when its channel brings it, else the package's;
//      then %APPDATA%\lichii\nx2_switches.txt, as the emulator reads it after its own; switches() below; with them
//      EDEN_NX2_DUSK_VOICE=0 unless the launcher's settings name it: the port's voice is untested)
//
// The NPLN stub keys a player by the friend code + secret in the id token (npln_stub.py parse_identity, npln_accounts.py
// login: a code belongs to the first secret that used it). Without these the port signs in as host/nn_applet.c's default
// code and secret, the same for every install: every port tester would be one NPLN user. The emulator keeps its own.
//
// The game itself only ever sees loopback addresses: 443 -> 127.0.0.1:HOS_FRONTDOOR_PORT (its forcing, unchanged) = the
// bridge's TCP port; EDEN_NX2_DUSK_SHARE = net://127.0.0.1:<the bridge's UDP port>/<room>. The bridge dials out.
#include "online_package.h"
#include <bcrypt.h>
#include <shlobj.h>
#include <ctype.h>
#include <stdio.h>
#include <string.h>
#include <algorithm>
#include <utility>

namespace online {

const char HIDDEN[] = "EDEN_NX2_DUSK_TOKEN,EDEN_NX2_DUSK_SELF_KEY,EDEN_NX2_DUSK_CONSOLE,EDEN_NX2_DUSK_SERVER_ID,"
                      "EDEN_NX2_DUSK_SHARE,EDEN_NX2_ONLINE_SERVER,HOS_NPLN_CA,EDEN_NX2_PLUGIN,EDEN_APPDATA_ROAMING,"
                      "AG_BRIDGE_FRONTDOOR,AG_BRIDGE_RELAY,HOS_NPLN_CODE,HOS_NPLN_SECRET,HOS_NSA_ID,AG_PLUGIN_SWITCHES";

namespace {

std::string u8(const std::wstring &w) {
    if (w.empty()) return std::string();
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), NULL, 0, NULL, NULL);
    std::string s(n, 0);
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), &s[0], n, NULL, NULL);
    return s;
}
std::wstring w16(const std::string &s) {
    if (s.empty()) return std::wstring();
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), NULL, 0);
    std::wstring w(n, 0);
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), &w[0], n);
    return w;
}
bool is_file(const std::wstring &p) {
    const DWORD a = GetFileAttributesW(p.c_str());
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}
bool is_dir(const std::wstring &p) {
    const DWORD a = GetFileAttributesW(p.c_str());
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
}
std::wstring env(const wchar_t *name) {
    wchar_t buf[4096];
    const DWORD n = GetEnvironmentVariableW(name, buf, 4096);
    return n && n < 4096 ? std::wstring(buf, n) : std::wstring();
}
bool read_file(const std::wstring &path, std::string &out, DWORD max) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE) return false;
    out.assign(max, 0);
    DWORD got = 0;
    const BOOL ok = ReadFile(h, &out[0], max, &got, NULL);
    CloseHandle(h);
    out.resize(ok ? got : 0);
    return ok;
}
// the first line of a small text file, as "set /p NAME=<file" takes it (UTF-8 with or without BOM, or UTF-16), trimmed
bool line_of(const std::wstring &path, std::string &line) {
    std::string t;
    line.clear();
    if (!read_file(path, t, 4096)) return false;
    if (t.compare(0, 3, "\xEF\xBB\xBF") == 0) t.erase(0, 3);
    else if (t.size() >= 2 && (unsigned char)t[0] == 0xFF && (unsigned char)t[1] == 0xFE)
        t = u8(std::wstring((const wchar_t *)(t.data() + 2), (t.size() - 2) / 2));
    t = t.substr(0, t.find_first_of("\r\n"));
    const char *ws = " \t\"";
    t.erase(0, t.find_first_not_of(ws));
    const size_t e = t.find_last_not_of(ws);
    t.erase(e == std::string::npos ? 0 : e + 1);
    line = t;
    return true;
}
std::vector<std::string> words(const std::string &s) {
    std::vector<std::string> w;
    size_t at = 0;
    while ((at = s.find_first_not_of(" \t", at)) != std::string::npos) {
        const size_t end = s.find_first_of(" \t", at);
        w.push_back(s.substr(at, end == std::string::npos ? std::string::npos : end - at));
        at = end;
    }
    return w;
}
bool ipv4(const std::string &s) {   // (dotted, as beta_signin.ps1 checks: '^[0-9]{1,3}(\.[0-9]{1,3}){3}$', each <= 255)
    unsigned a, b, c, d;
    char extra;
    if (s.empty() || s.find_first_not_of("0123456789.") != std::string::npos) return false;
    return sscanf(s.c_str(), "%u.%u.%u.%u%c", &a, &b, &c, &d, &extra) == 4 && a < 256 && b < 256 && c < 256 && d < 256;
}
bool on_pc(const std::string &s) { return ipv4(s) && s.compare(0, 4, "127.") == 0; }
int port_num(const std::string &s) {
    if (s.empty() || s.size() > 5 || s.find_first_not_of("0123456789") != std::string::npos) return 0;
    const int p = atoi(s.c_str());
    return p > 0 && p < 65536 ? p : 0;
}
bool plain(const std::string &s, size_t max, bool spaces) {   // (printable ASCII; no quotes, no control characters)
    if (s.empty() || s.size() > max) return false;
    for (char c : s)
        if ((unsigned char)c < 0x20 || (unsigned char)c > 0x7e || c == '"' || (!spaces && c == ' ')) return false;
    return true;
}
bool name_ok(const std::string &s) {   // (a player name: any UTF-8 text, no control characters or quotes)
    if (s.empty() || s.size() > 128) return false;
    for (char c : s)
        if ((unsigned char)c < 0x20 || c == '"' || c == 0x7f) return false;
    return true;
}
bool hex32(const std::string &s) { return s.size() == 32 && s.find_first_not_of("0123456789abcdef") == std::string::npos; }
bool room_ok(const std::string &s) {
    return !s.empty() && s.size() <= 32 &&
           s.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_.-") == std::string::npos;
}
std::wstring dir_of(const std::wstring &p) {
    const size_t cut = p.find_last_of(L"\\/");
    return cut == std::wstring::npos ? std::wstring(L".") : p.substr(0, cut);
}
std::wstring upper(std::wstring s) {
    for (wchar_t &c : s) c = (wchar_t)towupper(c);
    return s;
}
// every line of a small text file (UTF-8 with or without BOM, or UTF-16), without its line end
bool lines_in(const std::wstring &path, std::vector<std::string> &out) {
    std::string t;
    out.clear();
    if (!read_file(path, t, 65536)) return false;
    if (t.compare(0, 3, "\xEF\xBB\xBF") == 0) t.erase(0, 3);
    else if (t.size() >= 2 && (unsigned char)t[0] == 0xFF && (unsigned char)t[1] == 0xFE)
        t = u8(std::wstring((const wchar_t *)(t.data() + 2), (t.size() - 2) / 2));
    size_t at = 0;
    while (at < t.size()) {
        size_t end = t.find('\n', at);
        if (end == std::string::npos) end = t.size();
        std::string l = t.substr(at, end - at);
        if (!l.empty() && l.back() == '\r') l.pop_back();
        out.push_back(l);
        at = end + 1;
    }
    return true;
}
bool client_name(const std::string &s) {   // (PLAY-BETA.cmd :addclient: findstr /r /i /x "v[0-9][0-9]*")
    return s.size() >= 2 && s.size() <= 16 && (s[0] == 'v' || s[0] == 'V') &&
           s.find_first_not_of("0123456789", 1) == std::string::npos;
}
// the test clients PLAY-BETA.cmd offers (:addclient, in user\beta\channels.txt's order): a line's first word, a name
// v<digits>, not offered before, at most 8, and <package>\<name>\eglantine-netpatch.exe there
std::vector<std::string> offered_clients(const std::wstring &pkg) {
    std::vector<std::string> got, ls;
    lines_in(pkg + L"\\user\\beta\\channels.txt", ls);
    for (const auto &l : ls) {
        const std::vector<std::string> w = words(l);
        if (w.empty() || w[0][0] == ';' || !client_name(w[0])) continue;   // (for /f skips ';' lines)
        bool seen = false;
        for (const auto &g : got) seen = seen || _stricmp(g.c_str(), w[0].c_str()) == 0;
        if (seen || got.size() >= 8) continue;
        if (is_file(pkg + L"\\" + w16(w[0]) + L"\\eglantine-netpatch.exe")) got.push_back(w[0]);
    }
    return got;
}
// beta\client_prepare.ps1: a file the channel brings itself is listed in <client>\channel_files.txt (trimmed, '\' = '/',
// any case); the package's runtime files it does not list are linked into <client>\ before the start
bool channel_owns(const std::wstring &dir, const std::string &name) {
    std::vector<std::string> ls;
    lines_in(dir + L"\\channel_files.txt", ls);
    for (std::string l : ls) {
        const size_t a = l.find_first_not_of(" \t\v\f"), b = l.find_last_not_of(" \t\v\f");
        l = a == std::string::npos ? std::string() : l.substr(a, b - a + 1);
        std::replace(l.begin(), l.end(), '\\', '/');
        if (!l.empty() && _stricmp(l.c_str(), name.c_str()) == 0) return true;
    }
    return false;
}
std::wstring roaming_dir(const Options &o) {   // (Lichii: Common::FS::GetAppDataRoamingDirectory)
    if (!o.roaming.empty()) return o.roaming;
    PWSTR p = NULL;
    std::wstring r;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_RoamingAppData, 0, NULL, &p)) && p) r = p;
    CoTaskMemFree(p);
    return r;
}

// the nx2_switches.txt files the client's emulator reads at its start (Lichii src/lichii/nx2_switches.h LoadNx2Switches:
// <its exe's folder>\nx2_switches.txt, then %APPDATA%\lichii\nx2_switches.txt; a later file wins, a variable already in the
// environment always wins) -> p.switches for AG_PLUGIN_SWITCHES (host/hos_plugin.c applies the EDEN_NX2_* lines the same
// way). The normal client's exe is <package>\eglantine-netpatch.exe. A test client's is <package>\v<n>\..., and before
// its start beta\client_prepare.ps1 links the package's nx2_switches.txt into v<n>\ unless the channel brings its own.
// false + why: a --online-client the package does not offer. Logs names and sources, never a value or a path.
bool switches(const Options &o, Plan &p, std::vector<std::string> &lines, std::string &why) {
    std::string client;
    if (!o.client.empty()) {
        const std::string want = u8(o.client);
        for (const auto &c : offered_clients(o.package))
            if (_stricmp(c.c_str(), want.c_str()) == 0) client = c;
        if (client.empty()) {
            why = "test client " + (client_name(want) ? want : std::string("(not a v<number> name)")) +
                  " is not one this package offers: PLAY-BETA.cmd offers the names in user\\beta\\channels.txt whose folder "
                  "holds eglantine-netpatch.exe (start PLAY-BETA.cmd once: its sign-in writes the list, its update brings the "
                  "folder).";
            return false;
        }
        lines.push_back("online package: client " + client + " (a test client of the package: user\\beta\\channels.txt)");
    } else {
        lines.push_back("online package: the normal client");
    }
    if (!env(L"AG_PLUGIN_SWITCHES").empty()) {
        lines.push_back("online package: switches: AG_PLUGIN_SWITCHES from the launcher's settings (kept: they win)");
        return true;
    }
    if (!o.switches) {
        lines.push_back("online package: switches: none (--online-switches off)");
        return true;
    }
    std::vector<std::pair<std::wstring, std::string>> files;   // (the path, the name logged)
    const std::wstring root = o.package + L"\\nx2_switches.txt";
    if (client.empty()) {
        if (is_file(root)) files.push_back({root, "nx2_switches.txt (the package's)"});
    } else {
        const std::wstring dir = o.package + L"\\" + w16(client), own = dir + L"\\nx2_switches.txt";
        const bool owns = channel_owns(dir, "nx2_switches.txt");
        if (owns || !is_file(root)) {
            if (is_file(own))
                files.push_back({own, client + "\\nx2_switches.txt (" +
                                          (owns ? std::string("the channel's own") : "the package has none") + ")"});
        } else {
            files.push_back({root, "nx2_switches.txt (the package's: client_prepare.ps1 links it into " + client + ")"});
        }
    }
    const std::wstring roam = roaming_dir(o);
    if (!roam.empty() && is_file(roam + L"\\lichii\\nx2_switches.txt"))
        files.push_back({roam + L"\\lichii\\nx2_switches.txt", "%APPDATA%\\lichii\\nx2_switches.txt (this user's, read after it)"});
    std::string names;
    for (const auto &f : files) {
        if (f.first.find(L';') != std::wstring::npos || f.first.size() >= 1024) {   // (hos_plugin.c: ';'-list, 1023 max)
            lines.push_back("online package: switches: " + f.second + " left out (its path holds a ';' or is too long)");
            continue;
        }
        p.switches += (p.switches.empty() ? L"" : L";") + f.first;
        names += (names.empty() ? "" : ", then ") + f.second;
    }
    lines.push_back("online package: switches (AG_PLUGIN_SWITCHES: the game applies their EDEN_NX2_* lines before the plugin "
                    "loads; the launcher's own settings win; the game logs names, never values): " +
                    (names.empty() ? std::string("none (no nx2_switches.txt)") : names));
    if (!p.switches.empty())
        lines.push_back(env(L"EDEN_NX2_DUSK_VOICE").empty()
                            ? "online package: EDEN_NX2_DUSK_VOICE=0 for the game, whatever the files say (the port's voice "
                              "is untested: no microphone; launcher_env.txt EDEN_NX2_DUSK_VOICE=1 turns it on)"
                            : "online package: EDEN_NX2_DUSK_VOICE from the launcher's settings (kept)");
    return true;
}

typedef std::vector<std::pair<std::wstring, std::wstring>> Vars;

// this process's environment without the names in set / drop, plus set: a sorted CREATE_UNICODE_ENVIRONMENT block
std::vector<wchar_t> env_block(const Vars &set, const std::vector<std::wstring> &drop) {
    std::vector<std::wstring> gone;
    for (const auto &kv : set) gone.push_back(upper(kv.first));
    for (const auto &n : drop) gone.push_back(upper(n));
    std::vector<std::wstring> entries;
    wchar_t *all = GetEnvironmentStringsW();
    for (const wchar_t *e = all; e && *e; e += wcslen(e) + 1) {
        const std::wstring kv = e;
        const size_t eq = kv.find(L'=', 1);   // (entries such as "=C:=C:\..." start with '=')
        const std::wstring name = upper(eq == std::wstring::npos ? kv : kv.substr(0, eq));
        if (std::find(gone.begin(), gone.end(), name) == gone.end()) entries.push_back(kv);
    }
    if (all) FreeEnvironmentStringsW(all);
    for (const auto &kv : set) entries.push_back(kv.first + L"=" + kv.second);
    std::sort(entries.begin(), entries.end(), [](const std::wstring &a, const std::wstring &b) {
        return _wcsicmp(a.substr(0, a.find(L'=', 1)).c_str(), b.substr(0, b.find(L'=', 1)).c_str()) < 0;
    });
    std::vector<wchar_t> block;
    for (const auto &kv : entries) block.insert(block.end(), kv.c_str(), kv.c_str() + kv.size() + 1);
    block.push_back(0);
    if (block.size() == 1) block.push_back(0);
    for (auto &kv : entries) SecureZeroMemory(&kv[0], kv.size() * sizeof(wchar_t));
    return block;
}
void wipe(std::vector<wchar_t> &b) {
    if (!b.empty()) SecureZeroMemory(b.data(), b.size() * sizeof(wchar_t));
}

bool hmac256(const std::string &key, const char *label, unsigned char out[32]) {
    BCRYPT_ALG_HANDLE alg = NULL;
    BCRYPT_HASH_HANDLE h = NULL;
    const bool ok = BCRYPT_SUCCESS(BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, NULL, BCRYPT_ALG_HANDLE_HMAC_FLAG)) &&
                    BCRYPT_SUCCESS(BCryptCreateHash(alg, &h, NULL, 0, (PUCHAR)key.data(), (ULONG)key.size(), 0)) &&
                    BCRYPT_SUCCESS(BCryptHashData(h, (PUCHAR)label, (ULONG)strlen(label), 0)) &&
                    BCRYPT_SUCCESS(BCryptFinishHash(h, out, 32, 0));
    if (h) BCryptDestroyHash(h);
    if (alg) BCryptCloseAlgorithmProvider(alg, 0);
    return ok;
}
std::string hex_of(const unsigned char *b, size_t n) {
    static const char d[] = "0123456789abcdef";
    std::string s;
    for (size_t i = 0; i < n; i++) s += d[b[i] >> 4], s += d[b[i] & 15];
    return s;
}

// the game's online settings (values; HOS_CRASH_HIDE lists the names a report must hide)
Vars game_vars(const Plan &p, unsigned tcp, unsigned udp) {
    Vars v;
    const std::wstring tcpw = std::to_wstring(tcp);
    v.push_back({L"HOS_FORCE_ONLINE", L"1"});
    v.push_back({L"HOS_NPLN_CA", p.ca});
    v.push_back({L"HOS_FRONTDOOR_PORT", tcpw});   // (the forcing's 443 -> 127.0.0.1:<this port> = ag_bridge)
    v.push_back({L"EDEN_NX2_ONLINE_SERVER", L"127.0.0.1:" + tcpw});   // (where the bytes go: arms the plugin's prologue)
    v.push_back({L"EDEN_NX2_PLUGIN", p.plugin});
    v.push_back({L"EDEN_NX2_DUSK_SHARE", L"net://127.0.0.1:" + std::to_wstring(udp) + L"/" + w16(p.room)});
    v.push_back({L"EDEN_NX2_DUSK_TOKEN", w16(p.pass)});
    v.push_back({L"EDEN_NX2_DUSK_SELF_KEY", w16(p.name)});
    if (!p.server_id.empty()) v.push_back({L"EDEN_NX2_DUSK_SERVER_ID", w16(p.server_id)});
    if (!p.console.empty()) v.push_back({L"EDEN_NX2_DUSK_CONSOLE", w16(p.console)});
    v.push_back({L"EDEN_NX2_DUSK_PEER_RELAY", L"1"});
    if (p.noself) v.push_back({L"EDEN_NX2_DUSK_PEER_NOSELF", L"1"});
    if (!p.npln_code.empty()) v.push_back({L"HOS_NPLN_CODE", w16(p.npln_code)});
    if (!p.npln_secret.empty()) v.push_back({L"HOS_NPLN_SECRET", w16(p.npln_secret)});
    if (!p.nsa_id.empty()) v.push_back({L"HOS_NSA_ID", w16(p.nsa_id)});
    v.push_back({L"EDEN_NX2_BIND_IP", w16(p.loopback)});
    if (p.loopback != "127.0.0.1") v.push_back({L"AG_PLUGIN_NET", L"1"});   // (a second game on 127.x: the clamp, 8c)
    v.push_back({L"EDEN_APPDATA_ROAMING", p.appdata});
    if (!p.switches.empty()) {   // (the client's nx2_switches.txt: switches())
        v.push_back({L"AG_PLUGIN_SWITCHES", p.switches});
        // (a channel's VOICE=1 would open the microphone through the port's untested voice engine: off unless the
        //  launcher's settings name it; the variable wins over the file in hos_plugin.c)
        if (env(L"EDEN_NX2_DUSK_VOICE").empty()) v.push_back({L"EDEN_NX2_DUSK_VOICE", L"0"});
    }
    const std::wstring before = env(L"HOS_CRASH_HIDE");
    v.push_back({L"HOS_CRASH_HIDE", (before.empty() ? L"" : before + L",") + w16(HIDDEN)});
    return v;
}
const std::vector<std::wstring> GAME_DROP = {L"AG_BRIDGE_FRONTDOOR", L"AG_BRIDGE_RELAY", L"AG_PLUGIN_REAL_NET", L"AG_PLUGIN_NET",
                                             L"EDEN_NX2_DUSK_SERVER_ID", L"EDEN_NX2_DUSK_CONSOLE", L"EDEN_NX2_DUSK_PEER_NOSELF"};

}  // namespace

bool identity(const std::string &pass, std::string &code, std::string &secret, std::string &nsa_id) {
    unsigned char a[32], b[32], c[32];
    code.clear(), secret.clear(), nsa_id.clear();
    if (pass.empty() || !hmac256(pass, "afterglow-npln-code-v1", a) || !hmac256(pass, "afterglow-npln-secret-v1", b) ||
        !hmac256(pass, "afterglow-nsa-id-v1", c))
        return false;
    unsigned long long n = 0;
    for (int i = 0; i < 8; i++) n = n << 8 | a[i];
    char digits[16];
    snprintf(digits, sizeof digits, "%012llu", 100000000000ULL + n % 900000000000ULL);   // (12 digits, not 0: parse_identity)
    code = digits;
    secret = hex_of(b, 16);                  // (32 characters; the stub wants 16 or more)
    nsa_id = "01" + hex_of(c, 7);            // (16 hex digits, never 0: host/nn_applet.c HOS_NSA_ID)
    SecureZeroMemory(a, sizeof a), SecureZeroMemory(b, sizeof b), SecureZeroMemory(c, sizeof c);
    return true;
}

bool checkin(const Options &o, DWORD flags, std::vector<std::string> &lines, std::string &problem) {
    const std::wstring script = o.package + L"\\beta\\beta_signin.ps1";
    if (!is_file(script)) {
        lines.push_back("online package: no beta\\beta_signin.ps1 in it: the files of its last sign-in are used");
        return true;
    }
    std::string server, src = "user\\beta\\server.txt", t;
    if (!line_of(o.package + L"\\user\\beta\\server.txt", server) || server.empty()) {
        server.clear();
        // its first `set "SERVER=<address>"`; PLAY-BETA.cmd.new first: an update waiting to be swapped in (PLAY-BETA.cmd
        // swaps it at its next start; this launcher only reads it, so a moved server is followed as PLAY-BETA would)
        for (const wchar_t *name : {L"PLAY-BETA.cmd.new", L"PLAY-BETA.cmd"}) {
            if (!server.empty() || !read_file(o.package + L"\\" + name, t, 1 << 20)) continue;
            src = u8(name);
            size_t at = 0;
            while (at < t.size() && server.empty()) {
                const size_t e = t.find('\n', at);
                std::string ln = t.substr(at, e == std::string::npos ? std::string::npos : e - at);
                at = e == std::string::npos ? t.size() : e + 1;
                ln.erase(0, ln.find_first_not_of(" \t"));
                std::string low = ln.substr(0, 12);
                for (char &ch : low) ch = (char)tolower((unsigned char)ch);
                const size_t q = ln.find('"', 12);
                if (low == "set \"server=" && q != std::string::npos) server = ln.substr(12, q - 12);
            }
            SecureZeroMemory(&t[0], t.size());
        }
    }
    if (server.empty() || server == "__SERVER__" || !plain(server, 255, false)) {
        problem = "Online: the package names no server (user\\beta\\server.txt, PLAY-BETA.cmd).";
        return false;
    }
    if (!on_pc(server) && !o.real) {
        SecureZeroMemory(&server[0], server.size());
        problem = "Online: the package's servers are not on this PC. Playing the PC port against our servers is not open yet "
                  "(owner gate G-real); --online-real allows it.";
        return false;
    }
    // beta\relays.txt: front doors the sign-in tries BEFORE -Server ("address [port]" per line, '#' = comment; its
    // Select-FrontDoor probes each with /hello). One that is not on this PC (or a line that is not a 127.x address)
    // would be dialled, so it needs o.real as well.
    std::string rl;
    bool relays_off = false;
    if (read_file(o.package + L"\\beta\\relays.txt", rl, 1 << 16)) {
        size_t at = 0;
        while (at < rl.size()) {
            const size_t e = rl.find('\n', at);
            std::string ln = rl.substr(at, e == std::string::npos ? std::string::npos : e - at);
            at = e == std::string::npos ? rl.size() : e + 1;
            for (char &ch : ln)
                if (ch == '\r') ch = ' ';
            const std::vector<std::string> w = words(ln);
            if (!w.empty() && w[0][0] != '#' && !on_pc(w[0])) relays_off = true;
            SecureZeroMemory(&ln[0], ln.size());
        }
        SecureZeroMemory(&rl[0], rl.size());
    }
    if (relays_off && !o.real) {
        SecureZeroMemory(&server[0], server.size());
        problem = "Online: the package's sign-in would try front doors that are not on this PC (beta\\relays.txt). Playing "
                  "the PC port against our servers is not open yet (owner gate G-real); --online-real allows it.";
        return false;
    }
    wchar_t sys[MAX_PATH];
    const UINT n = GetSystemDirectoryW(sys, MAX_PATH);
    const std::wstring ps = std::wstring(sys, n < MAX_PATH ? n : 0) + L"\\WindowsPowerShell\\v1.0\\powershell.exe";
    std::wstring cmd = L"\"" + ps + L"\" -NoProfile -ExecutionPolicy Bypass -File \"" + script + L"\" -Server \"" + w16(server) +
                       L"\" -Folder \"" + o.package + L"\\.\"";
    SecureZeroMemory(&server[0], server.size());
    lines.push_back("online package: its sign-in first (beta\\beta_signin.ps1, as PLAY-BETA.cmd runs it; server from " + src +
                    ")");
    STARTUPINFOEXW si = {};
    si.StartupInfo.cb = sizeof si;
    PROCESS_INFORMATION pi = {};
    // CREATE_NO_WINDOW (the launcher's test switch AG_LAUNCHER_NO_CONSOLE): no window to read, so the lines its window would
    // show go to <user>\launcher_signin.txt; it inherits that file and NUL, nothing else
    const bool quiet = (flags & CREATE_NO_WINDOW) != 0;
    const std::wstring out_file = o.user + L"\\launcher_signin.txt";
    HANDLE in = INVALID_HANDLE_VALUE, out = INVALID_HANDLE_VALUE, inherit[2] = {};   // (inherit: alive until the list is deleted)
    std::vector<char> attr;
    if (quiet) {
        SECURITY_ATTRIBUTES sa = {sizeof sa, NULL, TRUE};
        in = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, NULL);
        out = CreateFileW(out_file.c_str(), GENERIC_WRITE, FILE_SHARE_READ, &sa, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
        if (in == INVALID_HANDLE_VALUE || out == INVALID_HANDLE_VALUE) {
            const DWORD e = GetLastError();
            for (HANDLE h : {in, out})
                if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
            SecureZeroMemory(&cmd[0], cmd.size() * sizeof(wchar_t));
            problem = "Online: no file for the sign-in's lines (" + u8(out_file) + ", Windows error " + std::to_string(e) + ").";
            return false;
        }
        SIZE_T asz = 0;
        InitializeProcThreadAttributeList(NULL, 1, 0, &asz);
        attr.resize(asz);
        si.lpAttributeList = (LPPROC_THREAD_ATTRIBUTE_LIST)attr.data();
        InitializeProcThreadAttributeList(si.lpAttributeList, 1, 0, &asz);
        inherit[0] = in, inherit[1] = out;
        UpdateProcThreadAttribute(si.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherit, sizeof inherit, NULL, NULL);
        si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
        si.StartupInfo.hStdInput = in, si.StartupInfo.hStdOutput = out, si.StartupInfo.hStdError = out;
        lines.push_back("online package: the sign-in has no window (AG_LAUNCHER_NO_CONSOLE): its lines go to " + u8(out_file));
    }
    const BOOL ok = CreateProcessW(ps.c_str(), &cmd[0], NULL, NULL, quiet ? TRUE : FALSE,
                                   flags | (quiet ? EXTENDED_STARTUPINFO_PRESENT : 0), NULL, o.package.c_str(), &si.StartupInfo, &pi);
    const DWORD err = GetLastError();
    SecureZeroMemory(&cmd[0], cmd.size() * sizeof(wchar_t));
    if (quiet) {
        DeleteProcThreadAttributeList(si.lpAttributeList);
        CloseHandle(in), CloseHandle(out);
    }
    if (!ok) {
        problem = "Online: the package's sign-in could not be started (Windows error " + std::to_string(err) + ").";
        return false;
    }
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread), CloseHandle(pi.hProcess);
    if (code != 0) {
        problem = "Online: the package's sign-in did not go through (exit " + std::to_string(code) +
                  (quiet ? "; launcher_signin.txt says why" : "; its window said why") + "). Nothing was started.";
        return false;
    }
    lines.push_back("online package: signed in");
    return true;
}

bool plan(const Options &o, Plan &p, std::vector<std::string> &lines, std::string &problem) {
    p = Plan();
    const std::wstring beta = o.package + L"\\beta", ub = o.package + L"\\user\\beta";
    auto fail = [&](const std::string &why) {
        problem = "Online: " + why;
        p = Plan();   // (no value stays behind)
        return false;
    };
    lines.push_back("online package: " + u8(o.package) + " (values are read at the start and never shown)");
    if (!is_dir(ub)) return fail(u8(ub) + " is missing: start PLAY-BETA.cmd in that package once (it signs in there).");
    p.ca = beta + L"\\ca.der";
    std::string t;
    if (!read_file(p.ca, t, 65536) || t.size() < 100 || t.size() >= 65536 || (unsigned char)t[0] != 0x30)
        return fail("the package's beta\\ca.der is missing or not a certificate.");
    if (!line_of(ub + L"\\pass.txt", p.pass) || !plain(p.pass, 256, false))
        return fail("no pass in the package's user\\beta\\pass.txt: start PLAY-BETA.cmd once (it signs in).");
    if (!line_of(ub + L"\\name.txt", p.name) || !name_ok(p.name))
        return fail("no player name in the package's user\\beta\\name.txt: start PLAY-BETA.cmd once (it signs in).");
    // the front door: the address the last good sign-in reached (frontdoor.txt), else this copy's own server.txt
    std::string fd_src = "frontdoor.txt";
    std::vector<std::string> w;
    if (line_of(ub + L"\\frontdoor.txt", t)) w = words(t);
    if (w.empty() || !ipv4(w[0])) {
        fd_src = "server.txt";
        w.clear();
        if (line_of(ub + L"\\server.txt", t)) w = words(t);
    }
    if (w.empty() || !ipv4(w[0]))
        return fail("no front door address in the package's user\\beta\\frontdoor.txt: start PLAY-BETA.cmd once (a good "
                    "sign-in writes it).");
    p.fd_host = w[0];
    p.fd_port = w.size() > 1 && port_num(w[1]) ? port_num(w[1]) : 18443;
    // the Host channel: beta\host_share.txt "<port> <room>" (PLAY-BETA.cmd's defaults), the relay picked at sign-in
    p.relay_host = p.fd_host, p.relay_port = 27030, p.room = "lab";
    std::string room_src = "PLAY-BETA.cmd's default", relay_src = "the front door's address", id_src = "none";
    if (line_of(beta + L"\\host_share.txt", t) && !(w = words(t)).empty() && port_num(w[0])) {
        p.relay_port = port_num(w[0]);
        room_src = "beta\\host_share.txt";
        if (w.size() > 1) p.room = w[1];
    }
    if (!room_ok(p.room)) return fail("the package's beta\\host_share.txt names no usable room.");
    if (line_of(beta + L"\\server_id.txt", t) && !t.empty()) {
        if (plain(t, 128, false)) p.server_id = t, id_src = "beta\\server_id.txt";
        else lines.push_back("online package: beta\\server_id.txt is not a server id: left out");
    }
    if (line_of(ub + L"\\relay.txt", t) && (w = words(t)).size() >= 2 && ipv4(w[0]) && port_num(w[1])) {
        p.relay_host = w[0], p.relay_port = port_num(w[1]);
        relay_src = "user\\beta\\relay.txt";
        if (w.size() > 2 && plain(w[2], 128, false)) p.server_id = w[2], id_src = "user\\beta\\relay.txt";
    }
    if (line_of(ub + L"\\console.txt", t) && !t.empty()) {
        if (hex32(t)) p.console = t;
        else lines.push_back("online package: user\\beta\\console.txt is not a console ticket: left out");
    }
    p.noself = line_of(beta + L"\\peer_noself.txt", t) && t == "1";
    // this port's NPLN identity: from the pass, unless the launcher's settings name one (HOS_NPLN_CODE: a test)
    std::string ident_src = "from the launcher's settings (HOS_NPLN_CODE)";
    if (env(L"HOS_NPLN_CODE").empty()) {
        if (!identity(p.pass, p.npln_code, p.npln_secret, p.nsa_id)) return fail("this PC could not make the port's sign-in id.");
        if (!env(L"HOS_NPLN_SECRET").empty()) p.npln_secret.clear();   // (a set name stays as the settings have it)
        if (!env(L"HOS_NSA_ID").empty()) p.nsa_id.clear();
        ident_src = "this port's own (from the pass)";
    }
    // the game's loopback address: HOS_LOOPBACK_IP (a second game on this PC, section 8c), else 127.0.0.1
    p.loopback = "127.0.0.1";
    const std::string lb = u8(env(L"HOS_LOOPBACK_IP"));
    if (on_pc(lb) && lb != "127.0.0.0" && lb != "127.255.255.255") p.loopback = lb;
    p.plugin = o.plugin, p.bridge = o.bridge;
    if (!is_file(p.plugin)) return fail("no dusk_plugin.dll at " + u8(o.plugin) + " (--online-plugin).");
    if (!is_file(p.bridge)) return fail("no ag_bridge.exe at " + u8(o.bridge) + " (--online-bridge).");
    p.appdata = o.user + L"\\online_plugin";
    p.bridge_log = o.user + L"\\launcher_bridge_log.txt";
    p.off_pc = !on_pc(p.fd_host) || !on_pc(p.relay_host);
    lines.push_back("online package: front door from user\\beta\\" + fd_src + ", relay from " + relay_src + ", room from " +
                    room_src + ", server id from " + id_src + ", console ticket " +
                    (p.console.empty() ? std::string("none") : std::string("from user\\beta\\console.txt")) +
                    (p.noself ? ", peer_noself on" : "") + ", CA beta\\ca.der, NPLN identity: " + ident_src);
    lines.push_back(std::string("online package: servers ") +
                    (p.off_pc ? "off this PC" + std::string(o.real ? " (--online-real)" : "") : "on this PC (127.x: a test)"));
    if (p.off_pc && !o.real)
        return fail("the package's servers are not on this PC. Playing the PC port against our servers is not open yet "
                    "(owner gate G-real); --online-real allows it.");
    std::string why;
    if (!switches(o, p, lines, why)) return fail(why);
    std::string names;
    for (const auto &kv : game_vars(p, 1, 1)) names += (names.empty() ? "" : " ") + u8(kv.first);
    lines.push_back("online: ag_bridge carries the front door (TCP) and the relay (UDP) from loopback ports; the game stays "
                    "on " + p.loopback + (p.loopback != "127.0.0.1" ? " (AG_PLUGIN_NET=1)" : "") + " and gets " + names +
                    " at the start (values not shown)");
    p.on = true;
    return true;
}

bool start_game(const Plan &p, const std::wstring &exe, std::wstring cmd, const std::wstring &cwd, DWORD flags,
                PROCESS_INFORMATION &pi, std::vector<std::string> &lines, std::string &problem, HANDLE std_in, HANDLE std_out) {
    memset(&pi, 0, sizeof pi);
    if (!p.on) {
        problem = "Online: no package was read.";
        return false;
    }
    CreateDirectoryW(dir_of(p.bridge_log).c_str(), NULL);
    CreateDirectoryW(p.appdata.c_str(), NULL);
    // ---- ag_bridge: its own environment carries the two server addresses (never the game's, never a file) ----
    SECURITY_ATTRIBUTES sa = {sizeof sa, NULL, TRUE};
    HANDLE in_r = NULL, in_w = NULL, out_r = NULL, out_w = NULL;
    HANDLE nul = CreateFileW(L"NUL", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, NULL);
    if (!CreatePipe(&in_r, &in_w, &sa, 0) || !CreatePipe(&out_r, &out_w, &sa, 0) || nul == INVALID_HANDLE_VALUE) {
        problem = "Online: no pipe for ag_bridge (Windows error " + std::to_string(GetLastError()) + ").";
        for (HANDLE h : {in_r, in_w, out_r, out_w}) if (h) CloseHandle(h);
        if (nul != INVALID_HANDLE_VALUE) CloseHandle(nul);
        return false;
    }
    SetHandleInformation(in_w, HANDLE_FLAG_INHERIT, 0);
    SetHandleInformation(out_r, HANDLE_FLAG_INHERIT, 0);
    SIZE_T asz = 0;
    InitializeProcThreadAttributeList(NULL, 1, 0, &asz);
    std::vector<char> attr(asz);
    LPPROC_THREAD_ATTRIBUTE_LIST list = (LPPROC_THREAD_ATTRIBUTE_LIST)attr.data();
    HANDLE inherit[3] = {in_r, out_w, nul};   // (the bridge inherits these three handles, nothing else)
    InitializeProcThreadAttributeList(list, 1, 0, &asz);
    UpdateProcThreadAttribute(list, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherit, sizeof inherit, NULL, NULL);
    STARTUPINFOEXW bsi = {};
    bsi.StartupInfo.cb = sizeof bsi;
    bsi.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    bsi.StartupInfo.hStdInput = in_r, bsi.StartupInfo.hStdOutput = out_w, bsi.StartupInfo.hStdError = nul;
    bsi.lpAttributeList = list;
    Vars bv = {{L"AG_BRIDGE_FRONTDOOR", w16(p.fd_host + ":" + std::to_string(p.fd_port))},
               {L"AG_BRIDGE_RELAY", w16(p.relay_host + ":" + std::to_string(p.relay_port))}};
    std::vector<wchar_t> bblock = env_block(bv, {L"EDEN_NX2_DUSK_TOKEN", L"EDEN_NX2_DUSK_CONSOLE", L"HOS_NPLN_SECRET"});
    for (auto &kv : bv) SecureZeroMemory(&kv.second[0], kv.second.size() * sizeof(wchar_t));
    std::wstring bcmd = L"\"" + p.bridge + L"\" --listen 127.0.0.1:0 --relay-listen 127.0.0.1:0 --stdio --hide-address --log \"" +
                        p.bridge_log + L"\"";
    PROCESS_INFORMATION bpi = {};
    const BOOL bok = CreateProcessW(p.bridge.c_str(), &bcmd[0], NULL, NULL, TRUE,
                                    CREATE_NO_WINDOW | CREATE_UNICODE_ENVIRONMENT | EXTENDED_STARTUPINFO_PRESENT, bblock.data(),
                                    dir_of(p.bridge).c_str(), &bsi.StartupInfo, &bpi);
    const DWORD berr = GetLastError();
    wipe(bblock);
    DeleteProcThreadAttributeList(list);
    CloseHandle(in_r), CloseHandle(out_w), CloseHandle(nul);
    if (!bok) {
        problem = "Online: ag_bridge could not be started (Windows error " + std::to_string(berr) + ").";
        CloseHandle(in_w), CloseHandle(out_r);
        return false;
    }
    auto stop_bridge = [&]() {   // (stdin closed without a pid: the bridge stops by itself; else it is ended)
        if (in_w) CloseHandle(in_w), in_w = NULL;
        if (WaitForSingleObject(bpi.hProcess, 3000) != WAIT_OBJECT_0) TerminateProcess(bpi.hProcess, 1);
        CloseHandle(out_r), CloseHandle(bpi.hThread), CloseHandle(bpi.hProcess);
    };
    // ---- its ready line: "ag_bridge ready tcp=<port> udp=<port>" ----
    std::string got;
    const ULONGLONG t0 = GetTickCount64();
    while (GetTickCount64() - t0 < 10000 && got.find('\n') == std::string::npos && got.size() < 200) {
        DWORD avail = 0;
        if (!PeekNamedPipe(out_r, NULL, 0, NULL, &avail, NULL)) break;   // (the bridge has ended)
        if (avail) {
            char b[200];
            DWORD n = 0;
            if (!ReadFile(out_r, b, avail < sizeof b ? avail : (DWORD)sizeof b, &n, NULL) || !n) break;
            got.append(b, n);
        } else if (WaitForSingleObject(bpi.hProcess, 20) == WAIT_OBJECT_0) break;
    }
    unsigned tcp = 0, udp = 0;
    if (sscanf(got.c_str(), "ag_bridge ready tcp=%u udp=%u", &tcp, &udp) != 2 || !tcp || !udp || tcp > 65535 || udp > 65535) {
        DWORD code = STILL_ACTIVE;
        GetExitCodeProcess(bpi.hProcess, &code);
        problem = "Online: ag_bridge did not get ready (" +
                  (code == STILL_ACTIVE ? std::string("no answer in 10 s") : "exit code " + std::to_string(code)) +
                  "; its log: " + u8(p.bridge_log) + ").";
        stop_bridge();
        return false;
    }
    lines.push_back("online: ag_bridge ready (process " + std::to_string(bpi.dwProcessId) + "): front door on 127.0.0.1:" +
                    std::to_string(tcp) + ", relay on 127.0.0.1:" + std::to_string(udp) + " (its log: " + u8(p.bridge_log) +
                    ", no addresses)");
    // ---- the game, with its own environment block ----
    Vars gv = game_vars(p, tcp, udp);
    std::vector<wchar_t> gblock = env_block(gv, GAME_DROP);
    for (auto &kv : gv) SecureZeroMemory(&kv.second[0], kv.second.size() * sizeof(wchar_t));
    STARTUPINFOEXW si = {};
    si.StartupInfo.cb = std_in && std_out ? sizeof si : sizeof si.StartupInfo;
    std::vector<char> gattr;
    HANDLE ghandles[2] = {std_in, std_out};
    if (std_in && std_out) {   // (the launcher's game log: these two inherited, nothing else)
        SIZE_T gsz = 0;
        InitializeProcThreadAttributeList(NULL, 1, 0, &gsz);
        gattr.resize(gsz);
        si.lpAttributeList = (LPPROC_THREAD_ATTRIBUTE_LIST)gattr.data();
        InitializeProcThreadAttributeList(si.lpAttributeList, 1, 0, &gsz);
        UpdateProcThreadAttribute(si.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, ghandles, sizeof ghandles, NULL, NULL);
        si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
        si.StartupInfo.hStdInput = std_in, si.StartupInfo.hStdOutput = std_out, si.StartupInfo.hStdError = std_out;
    }
    const BOOL ok = CreateProcessW(exe.c_str(), &cmd[0], NULL, NULL, si.lpAttributeList != NULL,
                                   flags | CREATE_UNICODE_ENVIRONMENT | (si.lpAttributeList ? EXTENDED_STARTUPINFO_PRESENT : 0),
                                   gblock.data(), cwd.c_str(), &si.StartupInfo, &pi);
    const DWORD gerr = GetLastError();
    if (si.lpAttributeList) DeleteProcThreadAttributeList(si.lpAttributeList);
    wipe(gblock);
    if (!ok) {
        problem = "The game could not be started (Windows error " + std::to_string(gerr) + ").";
        memset(&pi, 0, sizeof pi);
        stop_bridge();
        return false;
    }
    char line[48];
    const int n = snprintf(line, sizeof line, "pid %lu\n", (unsigned long)pi.dwProcessId);
    DWORD put = 0;
    const BOOL handed = WriteFile(in_w, line, (DWORD)n, &put, NULL) && put == (DWORD)n;
    CloseHandle(in_w), in_w = NULL;
    CloseHandle(out_r), CloseHandle(bpi.hThread), CloseHandle(bpi.hProcess);
    lines.push_back(handed ? "online: game process " + std::to_string(pi.dwProcessId) + " handed to ag_bridge (it stops with the game)"
                           : "online: the game's process id did not reach ag_bridge: it stops now, the game stays offline");
    return true;
}

std::vector<std::string> secrets(const std::wstring &package) {
    std::vector<std::string> v;
    const std::wstring beta = package + L"\\beta", ub = package + L"\\user\\beta";
    auto add = [&](const std::wstring &file) {   // (a port is no secret: hiding "27030" would hide it in any number)
        std::string t;
        if (line_of(file, t))
            for (const std::string &w : words(t))
                if (!(w.size() <= 5 && w.find_first_not_of("0123456789") == std::string::npos)) v.push_back(w);
    };
    for (const wchar_t *f : {L"\\pass.txt", L"\\name.txt", L"\\console.txt", L"\\frontdoor.txt", L"\\server.txt", L"\\relay.txt"})
        add(ub + f);
    for (const wchar_t *f : {L"\\server_id.txt", L"\\host_share.txt"}) add(beta + f);
    std::string pass, code, secret, nsa;
    if (line_of(ub + L"\\pass.txt", pass) && !pass.empty() && identity(pass, code, secret, nsa))
        v.push_back(code), v.push_back(secret), v.push_back(nsa);
    SecureZeroMemory(&pass[0], pass.size());
    return v;
}

}  // namespace online
