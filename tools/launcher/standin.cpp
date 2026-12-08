// (afterglow) --standin: the stand-in servers of scripts/online_standin.py for the port's start (standin.h).
#include "standin.h"
#include <winsock2.h>
#include <iphlpapi.h>
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

namespace standin {
namespace {

std::string u8(const std::wstring &w) {
    if (w.empty()) return std::string();
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), NULL, 0, NULL, NULL);
    std::string s(n, 0);
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), &s[0], n, NULL, NULL);
    return s;
}
std::wstring w16(const std::string &s) {   // (UTF-8, else the ANSI code page: game_env.cmd is written by Python's default)
    if (s.empty()) return std::wstring();
    UINT cp = CP_UTF8;
    int n = MultiByteToWideChar(cp, MB_ERR_INVALID_CHARS, s.c_str(), (int)s.size(), NULL, 0);
    if (n <= 0) cp = CP_ACP, n = MultiByteToWideChar(cp, 0, s.c_str(), (int)s.size(), NULL, 0);
    std::wstring w(n, 0);
    MultiByteToWideChar(cp, 0, s.c_str(), (int)s.size(), &w[0], n);
    return w;
}
bool read_file(const std::wstring &path, std::string &out) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING,
                           0, NULL);
    if (h == INVALID_HANDLE_VALUE) return false;
    static char buf[1 << 20];
    DWORD got = 0;
    const BOOL ok = ReadFile(h, buf, sizeof buf, &got, NULL);
    CloseHandle(h);
    if (!ok) return false;
    out.assign(buf, got);
    if (out.compare(0, 3, "\xEF\xBB\xBF") == 0) out.erase(0, 3);
    return true;
}
ULONGLONG written(const std::wstring &p) {
    WIN32_FILE_ATTRIBUTE_DATA d;
    if (!GetFileAttributesExW(p.c_str(), GetFileExInfoStandard, &d)) return 0;
    return ((ULONGLONG)d.ftLastWriteTime.dwHighDateTime << 32) | d.ftLastWriteTime.dwLowDateTime;
}
bool is_file(const std::wstring &p) {
    const DWORD a = GetFileAttributesW(p.c_str());
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}
std::wstring env(const wchar_t *name) {
    wchar_t buf[4096];
    const DWORD n = GetEnvironmentVariableW(name, buf, 4096);
    return n && n < 4096 ? std::wstring(buf, n) : std::wstring();
}

// ---- the top level of standin.json (Python's json.dump of a dict): enough JSON to read its members ----
size_t ws(const std::string &s, size_t i) {
    while (i < s.size() && strchr(" \t\r\n", s[i])) i++;
    return i;
}
size_t end_of_string(const std::string &s, size_t i) {   // (i at the opening quote; the index after the closing one)
    for (i++; i < s.size(); i++)
        if (s[i] == '\\') i++;
        else if (s[i] == '"') return i + 1;
    return std::string::npos;
}
size_t end_of_value(const std::string &s, size_t i) {
    if (i >= s.size()) return std::string::npos;
    if (s[i] == '"') return end_of_string(s, i);
    if (s[i] == '{' || s[i] == '[') {
        int depth = 0;
        while (i < s.size()) {
            if (s[i] == '"') {
                i = end_of_string(s, i);
                if (i == std::string::npos) return i;
                continue;
            }
            if (s[i] == '{' || s[i] == '[') depth++;
            else if ((s[i] == '}' || s[i] == ']') && --depth == 0) return i + 1;
            i++;
        }
        return std::string::npos;
    }
    while (i < s.size() && !strchr(",}] \t\r\n", s[i])) i++;
    return i;
}
void put_utf8(std::string &o, unsigned c) {
    if (c < 0x80) o += (char)c;
    else if (c < 0x800) o += (char)(0xc0 | c >> 6), o += (char)(0x80 | (c & 0x3f));
    else if (c < 0x10000) o += (char)(0xe0 | c >> 12), o += (char)(0x80 | (c >> 6 & 0x3f)), o += (char)(0x80 | (c & 0x3f));
    else o += (char)(0xf0 | c >> 18), o += (char)(0x80 | (c >> 12 & 0x3f)), o += (char)(0x80 | (c >> 6 & 0x3f)), o += (char)(0x80 | (c & 0x3f));
}
bool as_string(const std::string &raw, std::string &o) {   // (a JSON string, quotes included, to UTF-8)
    if (raw.size() < 2 || raw[0] != '"' || raw.back() != '"') return false;
    o.clear();
    for (size_t i = 1; i + 1 < raw.size(); i++) {
        if (raw[i] != '\\') { o += raw[i]; continue; }
        const char e = raw[++i];
        const char *simple = strchr("\"\\/bfnrt", e);
        if (simple && e) { o += "\"\\/\b\f\n\r\t"[simple - "\"\\/bfnrt"]; continue; }
        if (e != 'u' || i + 4 >= raw.size()) return false;
        unsigned c = (unsigned)strtoul(raw.substr(i + 1, 4).c_str(), NULL, 16);
        i += 4;
        if (c >= 0xd800 && c < 0xdc00 && i + 6 < raw.size() && raw[i + 1] == '\\' && raw[i + 2] == 'u') {
            const unsigned lo = (unsigned)strtoul(raw.substr(i + 3, 4).c_str(), NULL, 16);
            if (lo >= 0xdc00 && lo < 0xe000) c = 0x10000 + ((c - 0xd800) << 10) + (lo - 0xdc00), i += 6;
        }
        put_utf8(o, c);
    }
    return true;
}
bool member(const std::string &obj, const std::string &key, std::string &raw) {   // (a member of a JSON object, raw)
    size_t i = ws(obj, 0);
    if (i >= obj.size() || obj[i] != '{') return false;
    for (i = ws(obj, i + 1); i < obj.size() && obj[i] == '"';) {
        const size_t k = end_of_string(obj, i);
        std::string name;
        if (k == std::string::npos || !as_string(obj.substr(i, k - i), name)) return false;
        i = ws(obj, k);
        if (i >= obj.size() || obj[i] != ':') return false;
        i = ws(obj, i + 1);
        const size_t v = end_of_value(obj, i);
        if (v == std::string::npos) return false;
        if (name == key) { raw = obj.substr(i, v - i); return true; }
        i = ws(obj, v);
        if (i >= obj.size() || obj[i] != ',') return false;
        i = ws(obj, i + 1);
    }
    return false;
}
unsigned as_uint(const std::string &raw) {   // (0: not a number)
    char *end = NULL;
    const unsigned long v = strtoul(raw.c_str(), &end, 10);
    return end && end != raw.c_str() && !*end && v <= 0xffffffffUL ? (unsigned)v : 0;
}

// ---- running: the front door's process alive, a listener on 127.0.0.1:<port> (read from Windows' table, never dialled) ----
bool alive(DWORD pid) {
    HANDLE h = OpenProcess(SYNCHRONIZE, FALSE, pid);
    if (!h) return false;
    const bool on = WaitForSingleObject(h, 0) == WAIT_TIMEOUT;
    CloseHandle(h);
    return on;
}
bool listening(unsigned port) {
    ULONG size = 0;
    GetExtendedTcpTable(NULL, &size, FALSE, AF_INET, TCP_TABLE_OWNER_PID_LISTENER, 0);
    std::vector<unsigned char> buf(size + 16384);
    size = (ULONG)buf.size();
    if (GetExtendedTcpTable(buf.data(), &size, FALSE, AF_INET, TCP_TABLE_OWNER_PID_LISTENER, 0) != NO_ERROR) return false;
    const MIB_TCPTABLE_OWNER_PID *t = (const MIB_TCPTABLE_OWNER_PID *)buf.data();
    for (DWORD i = 0; i < t->dwNumEntries; i++) {
        const MIB_TCPROW_OWNER_PID &r = t->table[i];
        const unsigned p = (r.dwLocalPort & 0xff) << 8 | (r.dwLocalPort >> 8 & 0xff);   // (network order)
        if (p == port && ((r.dwLocalAddr & 0xff) == 127 || r.dwLocalAddr == 0)) return true;
    }
    return false;
}

// ---- game_env.cmd: "set NAME=VALUE" / set "NAME=" lines ----
bool loopback_ip(const std::string &h) { return h == "localhost" || h.compare(0, 4, "127.") == 0; }
// an address off this PC in a value: any IPv4 literal outside 127.x, or the host of the two server settings
bool off_pc(const std::string &name, const std::string &v) {
    for (size_t i = 0; i < v.size(); i++) {
        if (!isdigit((unsigned char)v[i]) || (i && (isdigit((unsigned char)v[i - 1]) || v[i - 1] == '.'))) continue;
        size_t j = i;
        int dots = 0;
        while (j < v.size() && (isdigit((unsigned char)v[j]) || (v[j] == '.' && dots < 3 && ++dots))) j++;
        if (dots == 3 && v.compare(i, 4, "127.") != 0) return true;
        i = j;
    }
    std::string host;
    if (name == "EDEN_NX2_ONLINE_SERVER") host = v.substr(0, v.rfind(':'));
    else if (name == "EDEN_NX2_DUSK_SHARE" && v.compare(0, 6, "net://") == 0) host = v.substr(6, v.find_first_of(":/", 6) - 6);
    else return false;
    return !loopback_ip(host);
}
bool settings_name(const std::string &n) {
    for (const char *p : {"HOS_", "EDEN_", "AG_", "DUSK_"})
        if (n.compare(0, strlen(p), p) == 0) return true;
    return false;
}
std::string trim(std::string s) {
    s.erase(0, s.find_first_not_of(" \t\r\n"));
    const size_t e = s.find_last_not_of(" \t\r\n");
    s.erase(e == std::string::npos ? 0 : e + 1);
    return s;
}
bool game_env(const std::string &text, Plan &p, std::string &names, std::string &problem) {
    size_t at = 0;
    while (at < text.size()) {
        size_t end = text.find('\n', at);
        if (end == std::string::npos) end = text.size();
        std::string line = trim(text.substr(at, end - at));
        at = end + 1;
        std::string low = line.substr(0, 5);
        for (char &c : low) c = (char)tolower((unsigned char)c);
        if (low.compare(0, 4, "set ") != 0) continue;   // (@rem, rem, :: and anything else)
        line = trim(line.substr(4));
        if (!line.empty() && line[0] == '"') line = line.substr(1, line.rfind('"') > 0 ? line.rfind('"') - 1 : std::string::npos);
        const size_t eq = line.find('=');
        const std::string name = eq == std::string::npos ? line : trim(line.substr(0, eq)), value = eq == std::string::npos ? "" : line.substr(eq + 1);
        if (eq == std::string::npos || !settings_name(name)) continue;
        if (name.compare(0, 10, "AG_BRIDGE_") == 0 || off_pc(name, value)) {
            problem = "The stand-in's game_env.cmd sends " + name + " off this PC; the stand-in is for this PC only (servers off "
                      "this PC: --online-package with --online-real, owner gate G-real).";
            return false;
        }
        p.vars.push_back({w16(name), w16(value)});
        for (const char *s : {"EDEN_NX2_DUSK_TOKEN", "EDEN_NX2_DUSK_SELF_KEY", "EDEN_NX2_DUSK_CONSOLE", "HOS_NPLN_SECRET", "HOS_NPLN_CODE"})
            if (name == s && !value.empty()) p.secrets.push_back(value);
        names += (names.empty() ? "" : " ") + name;
    }
    return true;
}

}  // namespace

bool plan(const std::wstring &dir, const std::wstring &game, Plan &p, std::vector<std::string> &lines, std::string &problem) {
    p = Plan();
    const std::wstring json = dir + L"\\standin.json", envf = dir + L"\\game_env.cmd";
    std::string text, raw, pids, ca;
    if (!read_file(json, text)) {
        problem = "The stand-in servers in " + u8(dir) + " are not running (no standin.json there): start them first (python "
                  "scripts\\online_standin.py start --dir <that folder>).";
        return false;
    }
    if (member(text, "port", raw)) p.port = as_uint(raw);
    if (!p.port || p.port > 65535 || !member(text, "ca", raw) || !as_string(raw, ca) || ca.empty()) {
        problem = "The stand-in's standin.json in " + u8(dir) + " names no front door port or CA.";
        return false;
    }
    if (!is_file(w16(ca))) {
        problem = "The stand-in's CA is missing (" + ca + "): start the stand-in again.";
        return false;
    }
    unsigned fd_pid = 0;
    if (member(text, "pids", pids) && member(pids, "frontdoor", raw)) fd_pid = as_uint(raw);
    if ((fd_pid && !alive(fd_pid)) || !listening(p.port)) {
        problem = "The stand-in servers in " + u8(dir) + " are not running (" +
                  (fd_pid && !alive(fd_pid) ? std::string("its front door has ended")
                                            : "nothing listens on 127.0.0.1:" + std::to_string(p.port)) +
                  "): start them again.";
        return false;
    }
    std::string names;
    const bool relay = member(text, "relay", raw);
    if (relay && is_file(envf) && written(envf) >= written(json)) {   // (written after standin.json at that start)
        std::string e;
        if (!read_file(envf, e) || !game_env(e, p, names, problem)) {
            if (problem.empty()) problem = "The stand-in's game_env.cmd could not be read.";
            return false;
        }
        p.relay = true;
        bool plugin = !env(L"EDEN_NX2_PLUGIN").empty();
        for (const auto &kv : p.vars) plugin = plugin || kv.first == L"EDEN_NX2_PLUGIN";
        const std::wstring dll = game + L"\\online\\dusk_plugin.dll";
        if (!plugin && is_file(dll)) p.vars.push_back({L"EDEN_NX2_PLUGIN", dll}), names += " EDEN_NX2_PLUGIN";
        else if (!plugin) lines.push_back("stand-in: no online\\dusk_plugin.dll beside the game: it starts without the plugin "
                                          "(a match needs it; the sign-in and Bot Match do not)");
        lines.push_back("stand-in: front door on 127.0.0.1:" + std::to_string(p.port) + " with the relay; the settings of "
                        "game_env.cmd (its first test pass)");
    } else {   // (sign-in only: what the stand-in prints at its start, and the front door's port)
        p.vars = {{L"HOS_FORCE_ONLINE", L"1"}, {L"HOS_NPLN_CA", w16(ca)}, {L"HOS_FRONTDOOR_PORT", std::to_wstring(p.port)}};
        names = "HOS_FORCE_ONLINE HOS_NPLN_CA HOS_FRONTDOOR_PORT";
        if (relay) lines.push_back("stand-in: its relay runs, but game_env.cmd is missing or older than this start: sign-in only");
        lines.push_back("stand-in: front door on 127.0.0.1:" + std::to_string(p.port) + ", sign-in only (no relay)");
    }
    lines.push_back("stand-in: the game gets " + names + " (values not shown)");
    return true;
}

}  // namespace standin
