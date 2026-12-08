// (afterglow) The game's log in a file when the launcher starts it: see game_log.h.
#include "game_log.h"

#include <algorithm>
#include <stdio.h>
#include <string.h>

namespace gamelog {

namespace {

std::string u8(const std::wstring &w) {
    if (w.empty()) return std::string();
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), NULL, 0, NULL, NULL);
    std::string s(n, 0);
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), &s[0], n, NULL, NULL);
    return s;
}
std::string env8(const char *name) {
    wchar_t buf[4096];
    const std::wstring w(name, name + strlen(name));
    const DWORD n = GetEnvironmentVariableW(w.c_str(), buf, 4096);
    return n && n < 4096 ? u8(std::wstring(buf, n)) : std::string();
}
char fold(char c) {   // (ASCII lower case; "/" as "\")
    if (c >= 'A' && c <= 'Z') return (char)(c - 'A' + 'a');
    return c == '/' ? '\\' : c;
}
bool alnum(unsigned char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); }
bool word_char(unsigned char c) { return alnum(c) || c == '_' || c == '-' || c >= 0x80; }
// (a folder's name goes on past the match: C:\Users\Ann is not C:\Users\Ann2; a sentence's full stop is not a name)
bool name_goes_on(const std::string &s, size_t at) {
    if (at >= s.size()) return false;
    const unsigned char c = (unsigned char)s[at];
    if (c == '.') return at + 1 < s.size() && word_char((unsigned char)s[at + 1]);
    return word_char(c);
}
bool sep(char c) { return c == '\\' || c == '/'; }

// an IPv4 address at s[at] (not part of a longer dotted number such as a version): its length, else 0
size_t ipv4_at(const std::string &s, size_t at, bool &keep) {
    if (at && (s[at - 1] == '.' || (s[at - 1] >= '0' && s[at - 1] <= '9') || alnum((unsigned char)s[at - 1]))) return 0;
    size_t i = at;
    int part[4];
    for (int k = 0; k < 4; k++) {
        if (k) {
            if (i >= s.size() || s[i] != '.') return 0;
            i++;
        }
        const size_t d0 = i;
        int v = 0;
        while (i < s.size() && s[i] >= '0' && s[i] <= '9' && i - d0 < 4) v = v * 10 + (s[i++] - '0');
        if (i == d0 || i - d0 > 3 || v > 255) return 0;
        part[k] = v;
    }
    if (i < s.size() && ((s[i] >= '0' && s[i] <= '9') || alnum((unsigned char)s[i]) ||
                         (s[i] == '.' && i + 1 < s.size() && s[i + 1] >= '0' && s[i + 1] <= '9')))
        return 0;
    keep = part[0] == 127 || (!part[0] && !part[1] && !part[2] && !part[3]);
    return i - at;
}

Relay *g_shown;   // (the relay whose console the launcher joined: the console's close waits for its last lines)
HANDLE g_finished;
BOOL WINAPI on_console(DWORD kind) {
    if (kind == CTRL_C_EVENT || kind == CTRL_BREAK_EVENT) return TRUE;   // (the game's own window: the game decides)
    if (g_finished) WaitForSingleObject(g_finished, 4000);   // (the window closes: the file gets the game's last lines first)
    return FALSE;
}

}  // namespace

// ---- Redact ----
void Redact::add(Kind k, const std::string &from, const std::string &as) {
    std::string f = from;
    if (k == PATH)
        while (f.size() > 3 && sep(f.back())) f.pop_back();
    if (f.size() < (k == VALUE ? 4u : k == PATH ? 4u : k == NAME ? 2u : 3u)) return;   // (too short to hide safely)
    Rule r{k, f, as};
    if (k != VALUE)
        for (char &c : r.from) c = fold(c);
    // (values first; then folders, the longest first, so a folder inside another gets its own label)
    auto at = std::find_if(rules.begin(), rules.end(), [&](const Rule &o) {
        return o.kind > k || (o.kind == k && o.from.size() < r.from.size());
    });
    rules.insert(at, r);
    const std::string base = k == PATH ? r.from : f;   // (a folder folded: "/" counts as "\")
    if ((k == PATH || k == VALUE) && base.find('\\') != std::string::npos && base.find("\\\\") == std::string::npos) {
        std::string j;   // (converter_state.json and other JSON: each "\" written as "\\")
        for (char c : base) j += c == '\\' ? std::string("\\\\") : std::string(1, c);
        add(k, j, as);
    }
}
void Redact::path(const std::string &folder, const std::string &as) { add(PATH, folder, as); }
void Redact::name(const std::string &user, const std::string &as) { add(NAME, user, as); }
void Redact::word(const std::string &w, const std::string &as) { add(WORD, w, as); }
void Redact::value(const std::string &v, const std::string &as) { add(VALUE, v, as); }

void Redact::this_pc(const char *hidden_names) {
    path(env8("USERPROFILE"), "%USERPROFILE%");
    std::string user = env8("USERNAME");
    if (user.empty()) {
        wchar_t b[256];
        DWORD n = 256;
        if (GetUserNameW(b, &n) && n) user = u8(std::wstring(b, n - 1));
    }
    name(user, "<user>");
    word(env8("COMPUTERNAME"), "<pc>");
    for (const char *p = hidden_names; p && *p;) {
        const char *e = strchr(p, ',');
        const std::string n = e ? std::string(p, e) : std::string(p);
        if (!n.empty()) value(env8(n.c_str()), "<hidden>");
        if (!e) break;
        p = e + 1;
    }
}

size_t Redact::match(const std::string &s, size_t at, const Rule &r) const {
    const size_t n = r.from.size();
    if (at + n > s.size()) return 0;
    if (r.kind == VALUE) return s.compare(at, n, r.from) == 0 ? n : 0;
    if (r.kind == NAME && (!at || !sep(s[at - 1]))) return 0;
    if (r.kind == WORD && at && word_char((unsigned char)s[at - 1])) return 0;
    for (size_t k = 0; k < n; k++)
        if (fold(s[at + k]) != r.from[k]) return 0;
    if (r.kind == WORD ? (at + n < s.size() && word_char((unsigned char)s[at + n])) : name_goes_on(s, at + n)) return 0;
    return n;
}

std::string Redact::apply(const std::string &line) const {
    std::string s = line, out;
    for (const Rule &r : rules) {
        const char first = r.from[0];   // (folded, but for a value)
        bool any = false;
        out.clear();
        for (size_t i = 0; i < s.size();) {
            const size_t n = (r.kind == VALUE ? s[i] == first : fold(s[i]) == first) ? match(s, i, r) : 0;
            if (n) out += r.as, i += n, any = true;
            else out += s[i++];
        }
        if (any) s.swap(out);
    }
    out.clear();
    bool changed = false;
    for (size_t i = 0; i < s.size();) {
        bool keep = true;
        const size_t n = s[i] >= '0' && s[i] <= '9' ? ipv4_at(s, i, keep) : 0;
        if (n && !keep) out += "<ip>", i += n, changed = true;
        else if (n) out.append(s, i, n), i += n;
        else out += s[i++];
    }
    return changed ? out : s;
}

bool enabled() {
    wchar_t b[8];
    const DWORD n = GetEnvironmentVariableW(L"AG_GAME_LOG", b, 8);
    return !(n == 1 && b[0] == L'0');
}

BOOL create_process(const wchar_t *exe, wchar_t *cmd, DWORD flags, void *env, const wchar_t *cwd, HANDLE in, HANDLE out,
                    PROCESS_INFORMATION &pi) {
    SIZE_T size = 0;
    InitializeProcThreadAttributeList(NULL, 1, 0, &size);
    std::vector<char> attr(size);
    LPPROC_THREAD_ATTRIBUTE_LIST list = (LPPROC_THREAD_ATTRIBUTE_LIST)attr.data();
    if (!InitializeProcThreadAttributeList(list, 1, 0, &size)) return FALSE;
    HANDLE inherit[2] = {in, out};   // (the game inherits these two, nothing else of the launcher's)
    UpdateProcThreadAttribute(list, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherit, sizeof inherit, NULL, NULL);
    STARTUPINFOEXW si = {};
    si.StartupInfo.cb = sizeof si;
    si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    si.StartupInfo.hStdInput = in, si.StartupInfo.hStdOutput = out, si.StartupInfo.hStdError = out;
    si.lpAttributeList = list;
    const BOOL ok = CreateProcessW(exe, cmd, NULL, NULL, TRUE, flags | EXTENDED_STARTUPINFO_PRESENT, env, cwd, &si.StartupInfo, &pi);
    const DWORD err = GetLastError();
    DeleteProcThreadAttributeList(list);
    SetLastError(err);
    return ok;
}

// ---- Relay ----
Relay::~Relay() {
    if (read_.joinable()) read_.detach();
    if (show_.joinable()) show_.detach();
}

bool Relay::open(const std::wstring &dir, const Redact &r, const std::string &header, std::string &problem) {
    red_ = r;
    path_ = dir + L"\\afterglow_log.txt";
    // (as the game keeps them, host/hos_main.c log_start: the four runs before as .1 (the last) to .4)
    for (int k = 4; k >= 1; k--) {
        const std::wstring from = k == 1 ? path_ : dir + L"\\afterglow_log." + std::to_wstring(k - 1) + L".txt";
        MoveFileExW(from.c_str(), (dir + L"\\afterglow_log." + std::to_wstring(k) + L".txt").c_str(), MOVEFILE_REPLACE_EXISTING);
    }
    // (CREATE_NEW: a file still there is another game's, still open; it is not cut short)
    file_ = CreateFileW(path_.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_DELETE, NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL,
                        NULL);
    if (file_ == INVALID_HANDLE_VALUE) {
        problem = "the game's log file " + u8(path_) + " could not be made (Windows error " + std::to_string(GetLastError()) +
                  "): the game's lines show in its window only";
        return false;
    }
    SECURITY_ATTRIBUTES sa = {sizeof sa, NULL, TRUE};
    nul_ = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, NULL);
    // (1 MB: the game writes its log lines itself into the pipe, it never waits on the launcher's reading)
    if (nul_ == INVALID_HANDLE_VALUE || !CreatePipe(&r_, &w_, &sa, 1 << 20)) {
        problem = "no pipe for the game's log (Windows error " + std::to_string(GetLastError()) +
                  "): the game's lines show in its window only";
        if (nul_ == INVALID_HANDLE_VALUE) nul_ = NULL;
        abandon();
        DeleteFileW(path_.c_str());
        return false;
    }
    SetHandleInformation(r_, HANDLE_FLAG_INHERIT, 0);
    put(header + "\r\n");
    return true;
}

void Relay::put(const std::string &s) {
    DWORD done = 0;
    if (file_ != INVALID_HANDLE_VALUE && !s.empty()) WriteFile(file_, s.data(), (DWORD)s.size(), &done, NULL);
}

void Relay::abandon() {
    for (HANDLE *h : {&r_, &w_, &nul_})
        if (*h) CloseHandle(*h), *h = NULL;
    if (file_ != INVALID_HANDLE_VALUE) {
        put("[launcher] the game could not be started\r\n");
        CloseHandle(file_), file_ = INVALID_HANDLE_VALUE;
    }
}

void Relay::started(const PROCESS_INFORMATION &pi, bool show) {
    CloseHandle(w_), w_ = NULL;   // (the game's copies keep the pipe open: it ends with the game)
    CloseHandle(nul_), nul_ = NULL;
    DuplicateHandle(GetCurrentProcess(), pi.hProcess, GetCurrentProcess(), &proc_, SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION,
                    FALSE, 0);
    read_done_ = CreateEventW(NULL, TRUE, FALSE, NULL);
    pid_ = pi.dwProcessId, keep_ = show;
    read_ = std::thread([this] { reader(); });
}

void Relay::show() {
    if (!keep_) return;
    FreeConsole();   // (the window launcher has none; ag_launcher's: the terminal it was started from)
    if (AttachConsole(pid_))
        con_ = CreateFileW(L"CONOUT$", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
    if (con_ == INVALID_HANDLE_VALUE) {   // (no console: a GUI game, or it has ended; the file has every line)
        AcquireSRWLockExclusive(&mu_);
        keep_ = false, queue_.clear(), queue_.shrink_to_fit();
        ReleaseSRWLockExclusive(&mu_);
        return;
    }
    g_finished = CreateEventW(NULL, TRUE, FALSE, NULL);
    g_shown = this;
    SetConsoleCtrlHandler(on_console, TRUE);
    show_ = std::thread([this] { shower(); });
}

void Relay::reader() {
    SetThreadDescription(GetCurrentThread(), L"launcher game log");
    std::vector<char> buf(65536);
    for (;;) {
        DWORD n = 0;
        if (!ReadFile(r_, buf.data(), (DWORD)buf.size(), &n, NULL) || !n) break;   // (every write end closed: the game ended)
        AcquireSRWLockExclusive(&mu_);
        if (keep_ && queue_.size() < (8u << 20)) queue_.append(buf.data(), n);
        else if (keep_) dropped_ += n;
        ReleaseSRWLockExclusive(&mu_);
        WakeConditionVariable(&cv_);
        write_lines(buf.data(), n, false);
    }
    write_lines(NULL, 0, true);
    SetEvent(read_done_);
}

std::string Lines::feed(const Redact &r, const char *p, size_t n, bool last) {
    if (n) part_.append(p, n);
    std::string out;
    size_t at = 0;
    for (size_t nl; (nl = part_.find('\n', at)) != std::string::npos; at = nl + 1) {
        const size_t end = nl > at && part_[nl - 1] == '\r' ? nl - 1 : nl;
        out += r.apply(part_.substr(at, end - at));
        out.append(part_, end, nl + 1 - end);
    }
    part_.erase(0, at);
    if (!part_.empty() && (last || part_.size() >= (1u << 20))) {
        out += r.apply(part_) + (last ? "\r\n" : "");
        part_.clear();
    }
    return out;
}

// complete lines to the file, each with its private parts hidden; the line ends as the game wrote them
void Relay::write_lines(const char *p, size_t n, bool last) {
    const std::string out = lines_.feed(red_, p, n, last);
    AcquireSRWLockExclusive(&file_mu_);
    put(out);
    ReleaseSRWLockExclusive(&file_mu_);
}

void Relay::shower() {
    std::string chunk;
    for (;;) {
        size_t dropped = 0;
        AcquireSRWLockExclusive(&mu_);
        while (queue_.empty() && !show_end_) SleepConditionVariableSRW(&cv_, &mu_, INFINITE, 0);
        chunk.swap(queue_), queue_.clear();
        std::swap(dropped, dropped_);
        const bool end = show_end_ && chunk.empty();
        ReleaseSRWLockExclusive(&mu_);
        if (end) return;
        DWORD done = 0;
        WriteFile(con_, chunk.data(), (DWORD)chunk.size(), &done, NULL);
        if (dropped) {
            const std::string s = "[launcher] " + std::to_string(dropped >> 10) +
                                  " KB of the game's lines not shown here (all are in afterglow_log.txt)\r\n";
            WriteFile(con_, s.data(), (DWORD)s.size(), &done, NULL);
        }
        chunk.clear();
    }
}

DWORD Relay::finish() {
    if (!proc_) return STILL_ACTIVE;
    WaitForSingleObject(proc_, INFINITE);
    DWORD code = STILL_ACTIVE;
    GetExitCodeProcess(proc_, &code);
    // (a process the game started may still hold the pipe: its lines up to now, then the file is closed)
    if (WaitForSingleObject(read_done_, 3000) != WAIT_OBJECT_0) CancelSynchronousIo(read_.native_handle());
    if (WaitForSingleObject(read_done_, 2000) == WAIT_OBJECT_0) read_.join();
    else read_.detach();
    char line[200];
    snprintf(line, sizeof line, "[launcher] the game ended, exit code 0x%08lx%s\r\n", (unsigned long)code,
             code >= 0xC0000000ul ? " (a crash: please send this file and afterglow_crash.txt beside it)" : "");
    AcquireSRWLockExclusive(&file_mu_);   // (a reader that was not stopped writes nothing more)
    put(line);
    CloseHandle(file_), file_ = INVALID_HANDLE_VALUE;
    ReleaseSRWLockExclusive(&file_mu_);
    if (show_.joinable()) {   // (the window's last lines, briefly: the window closes with the launcher)
        AcquireSRWLockExclusive(&mu_);
        show_end_ = true;
        ReleaseSRWLockExclusive(&mu_);
        WakeConditionVariable(&cv_);
        const ULONGLONG t0 = GetTickCount64();
        AcquireSRWLockExclusive(&mu_);
        while (!queue_.empty() && GetTickCount64() - t0 < 1000) {
            ReleaseSRWLockExclusive(&mu_);
            Sleep(10);
            AcquireSRWLockExclusive(&mu_);
        }
        ReleaseSRWLockExclusive(&mu_);
        show_.detach();
    }
    if (g_shown == this && g_finished) SetEvent(g_finished);
    CloseHandle(proc_), proc_ = NULL;
    if (r_) CloseHandle(r_), r_ = NULL;
    return code;
}

}  // namespace gamelog
