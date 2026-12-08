// (afterglow) "Convert my game" (convert.h): agconvert's two steps as Convert.cmd runs them, hidden, with its lines turned
// into plain words for the window. Exit codes agreed with H7 (TESTER_CONVERTER.md): 0 done, 1 a step failed, 2 the dump
// refused, 3 disk space, 4 the lift's check against the manifest, 5 the processor, 64 a command line it does not take.
#ifndef UNICODE
#define UNICODE
#endif
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <string>
#include <vector>
#include "convert.h"

namespace {

std::string utf8(const std::wstring &w) {
    if (w.empty()) return std::string();
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), NULL, 0, NULL, NULL);
    std::string s(n, 0);
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), &s[0], n, NULL, NULL);
    return s;
}
std::wstring wide(const std::string &s) {
    if (s.empty()) return std::wstring();
    UINT cp = CP_UTF8;
    int n = MultiByteToWideChar(cp, MB_ERR_INVALID_CHARS, s.c_str(), (int)s.size(), NULL, 0);
    if (n <= 0) cp = CP_ACP, n = MultiByteToWideChar(cp, 0, s.c_str(), (int)s.size(), NULL, 0);
    std::wstring w(n, 0);
    MultiByteToWideChar(cp, 0, s.c_str(), (int)s.size(), &w[0], n);
    return w;
}
bool is_file(const std::wstring &p) {
    const DWORD a = GetFileAttributesW(p.c_str());
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}
std::wstring parent(const std::wstring &p) {
    const size_t cut = p.find_last_of(L"\\/");
    return cut == std::wstring::npos ? std::wstring() : p.substr(0, cut);
}
std::string first_line(const std::wstring &path) {   // (game.txt: UTF-8, maybe with a BOM; quotes and blanks trimmed)
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE) return std::string();
    char buf[8192];
    DWORD got = 0;
    const BOOL ok = ReadFile(h, buf, sizeof buf, &got, NULL);
    CloseHandle(h);
    std::string s = ok ? std::string(buf, got) : std::string();
    if (s.compare(0, 3, "\xEF\xBB\xBF") == 0) s.erase(0, 3);
    s = s.substr(0, s.find_first_of("\r\n"));
    const char *ws = " \t\"";
    s.erase(0, s.find_first_not_of(ws));
    const size_t e = s.find_last_not_of(ws);
    s.erase(e == std::string::npos ? 0 : e + 1);
    return s;
}
std::wstring quote(const std::wstring &s) {   // (a trailing backslash, as in "E:\", is doubled: it would escape the quote)
    return L"\"" + s + (!s.empty() && s.back() == L'\\' ? L"\\\"" : L"\"");
}

// one run of the tool: no window, below normal priority, its output (stdout + stderr) line by line to `line`; a job
// object ends it and its compilers if the launcher goes away (the converter carries on at its next start)
struct Run {
    DWORD code = 0;
    DWORD error = 0;   // (CreateProcess failed: GetLastError)
};
template <class F> Run run_tool(const std::wstring &tool, const std::wstring &args, F line) {
    Run r;
    SECURITY_ATTRIBUTES sa = {sizeof sa, NULL, TRUE};
    HANDLE rd = NULL, wr = NULL;
    if (!CreatePipe(&rd, &wr, &sa, 0)) { r.error = GetLastError(); return r; }
    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
    HANDLE nul = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, NULL);
    STARTUPINFOW si = {};
    si.cb = sizeof si;
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = nul, si.hStdOutput = wr, si.hStdError = wr;
    PROCESS_INFORMATION pi = {};
    std::wstring cmd = quote(tool) + L" " + args;
    // (its Python writes each line at once and in UTF-8 into the pipe)
    SetEnvironmentVariableW(L"PYTHONUNBUFFERED", L"1");
    SetEnvironmentVariableW(L"PYTHONIOENCODING", L"utf-8");
    HANDLE job = CreateJobObjectW(NULL, NULL);
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION li = {};
    li.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (job) SetInformationJobObject(job, JobObjectExtendedLimitInformation, &li, sizeof li);
    const BOOL ok = CreateProcessW(tool.c_str(), &cmd[0], NULL, NULL, TRUE,
                                   CREATE_NO_WINDOW | BELOW_NORMAL_PRIORITY_CLASS | CREATE_SUSPENDED, NULL,
                                   parent(tool).c_str(), &si, &pi);
    if (!ok) r.error = GetLastError();
    SetEnvironmentVariableW(L"PYTHONUNBUFFERED", NULL);
    SetEnvironmentVariableW(L"PYTHONIOENCODING", NULL);
    CloseHandle(wr);
    if (nul != INVALID_HANDLE_VALUE) CloseHandle(nul);
    if (!ok) {
        CloseHandle(rd);
        if (job) CloseHandle(job);
        return r;
    }
    if (job) AssignProcessToJobObject(job, pi.hProcess);
    ResumeThread(pi.hThread);
    CloseHandle(pi.hThread);
    std::string pending;
    char buf[4096];
    DWORD got = 0;
    while (ReadFile(rd, buf, sizeof buf, &got, NULL) && got) {
        pending.append(buf, got);
        size_t nl;
        while ((nl = pending.find('\n')) != std::string::npos) {
            std::string l = pending.substr(0, nl);
            pending.erase(0, nl + 1);
            while (!l.empty() && (l.back() == '\r' || l.back() == ' ')) l.pop_back();
            line(l);
        }
    }
    while (!pending.empty() && (pending.back() == '\r' || pending.back() == ' ')) pending.pop_back();
    if (!pending.empty()) line(pending);
    CloseHandle(rd);
    WaitForSingleObject(pi.hProcess, INFINITE);
    GetExitCodeProcess(pi.hProcess, &r.code);
    CloseHandle(pi.hProcess);
    if (job) CloseHandle(job);
    return r;
}

bool starts(const std::string &s, const char *p) { return s.compare(0, strlen(p), p) == 0; }
std::string flat(std::string d) {   // (a result's detail on the log's one line)
    for (size_t at; (at = d.find("\r\n")) != std::string::npos;) d.replace(at, 2, " ");
    return d.empty() ? d : " " + d;
}

// what one step's output said: the refusal, the last lines (for a failure), and the progress line in plain words
struct Watch {
    convert::Sink &s;
    const bool dry;   // (--dry-run: every line is the answer, logged as it is; no progress)
    std::string refused;
    std::vector<std::string> tail;
    bool compiled_all = false;
    Watch(convert::Sink &sink, bool dry_run = false) : s(sink), dry(dry_run) {}
    void operator()(const std::string &l) {
        if (l.empty()) return;
        tail.push_back(l);
        if (tail.size() > 12) tail.erase(tail.begin());
        int n = 0, m = 0, p = 0;
        if (starts(l, "REFUSED: ")) refused = l.substr(9);
        if (dry || starts(l, "REFUSED: ")) s.log("converter: " + l);
        else if (starts(l, "Game: ") || starts(l, "Processor: ") || starts(l, "Extras: ") || starts(l, "Successfully linked") ||
                 starts(l, "Done.") || starts(l, "Start the game with") || l.find(" failed") != std::string::npos)
            s.log("converter: " + l);
        else if (starts(l, "Lift: ")) {
            s.log("converter: " + l);
            s.progress(l.find("already done") != std::string::npos ? "Step 1 of 3: the game's code is already turned into C."
                                                                    : "Step 1 of 3: turning the game's code into C. This step shows no count; "
                                                                      "your PC stays usable meanwhile.");
        } else if (starts(l, "Compile: ")) {
            s.log("converter: " + l);
            s.progress("Step 2 of 3: compiling (" + l.substr(9) + ")");
        } else if (sscanf(l.c_str(), "[%d/%d] %d%%", &n, &m, &p) == 3 && m > 0) {
            s.progress("Step 2 of 3: compiling, " + std::to_string(n) + " of " + std::to_string(m) + " files (" +
                       std::to_string(p) + " %).");
            if (n == m) compiled_all = true, s.log("converter: compiled " + std::to_string(m) + " files"),
                        s.progress("Step 3 of 3: linking the game.");
        } else if (starts(l, "Link") || starts(l, "*** LINK")) {
            s.log("converter: " + l);
            if (starts(l, "Link")) s.progress("Step 3 of 3: linking the game.");
        }
    }
    std::string last_lines(size_t k) const {
        std::string t;
        for (size_t i = tail.size() > k ? tail.size() - k : 0; i < tail.size(); i++) t += (t.empty() ? "" : "\r\n") + tail[i];
        return t;
    }
};

void explain(int code, const Watch &w, const convert::Job &j, convert::Result &r) {
    const std::string logs = "converter_log.txt and converter_state.json from " + utf8(j.out);
    r.code = code;
    switch (code) {
    case 0: r.heading = "Your game is converted."; r.next = convert::Result::NONE; return;
    case 2:
        r.heading = "This game folder cannot be converted.";
        r.detail = (w.refused.empty() ? w.last_lines(3) : w.refused) +
                   "\r\nPress \"Choose my game folder\" and pick your unpacked game: the folder that holds exefs and romfs.";
        r.next = convert::Result::PICK;
        return;
    case 3:
        r.heading = "Not enough free disk space for the conversion.";
        r.detail = (w.refused.empty() ? w.last_lines(3) : w.refused) + "\r\nFree some space on that drive, then press Convert again.";
        r.next = convert::Result::RETRY;
        return;
    case 4:
        r.heading = "The conversion did not come out as expected (a check after the first step failed).";
        r.detail = w.last_lines(4) + "\r\nPlease send " + logs + " to the organiser.";
        r.next = convert::Result::RETRY;
        return;
    case 5:
        r.heading = "This PC's processor needs the build for older processors.";
        r.detail = (w.refused.empty() ? w.last_lines(3) : w.refused) + "\r\nPress \"Convert for an older processor\".";
        r.next = convert::Result::OLDER;
        return;
    case 64:
        r.heading = "The converter does not understand the launcher (code 64).";
        r.detail = w.last_lines(2) + "\r\nUnpack the whole zip again: the converter and the launcher must come from the same bundle.";
        r.next = convert::Result::NONE;
        return;
    default: {
        char c[32];
        snprintf(c, sizeof c, code > 255 || code < 0 ? "0x%08X" : "%d", (unsigned)code);
        r.heading = std::string("The conversion stopped (code ") + c + ").";
        r.detail = w.last_lines(6) + "\r\nPress Convert again: it carries on where it stopped. If it stops again, send " + logs +
                   " to the organiser.";
        r.next = convert::Result::RETRY;
    }
    }
}

}  // namespace

namespace convert {

std::wstring find_dump(const std::wstring &root, std::string &from) {
    const std::wstring up = parent(root);
    std::string g = first_line(root + L"\\converter\\game.txt");
    if (!g.empty()) { from = "converter\\game.txt"; return wide(g); }
    const std::wstring nt = up + L"\\THE DUSKBLOODS NETWORK TEST VER";
    if (is_file(nt + L"\\base\\exefs\\main")) { from = "the folder beside the launcher's"; return nt; }
    g = first_line(up + L"\\user\\beta\\game.txt");
    if (!g.empty()) { from = "the tester package's user\\beta\\game.txt"; return wide(g); }
    return std::wstring();
}

bool run(const Job &j, Sink &s, Result &r) {
    r = Result();
    if (!is_file(j.tool)) {
        r.heading = "The converter is missing.";
        r.detail = utf8(j.tool) + " was not found: unpack the whole zip again.";
        s.log(r.heading + " " + r.detail);
        return false;
    }
    if (j.dump.empty()) {
        r.heading = "Your game was not found.";
        r.detail = "Choose the folder that holds your unpacked game (exefs and romfs).";
        r.next = Result::PICK;
        s.log(r.heading);
        return false;
    }
    const std::wstring march = j.older_cpu ? L" --march v2" : L"";
    s.progress("Checking your game (" + utf8(j.dump) + ")...");
    if (j.simulate) {   // (one --dry-run: the dump and processor checks, then the steps; the converter writes nothing)
        const std::wstring dry = L"--game " + quote(j.dump) + L" --dry-run --out " + quote(j.out) + L" --user " + quote(j.user) +
                                 L" --play-cmd" + march;
        s.log("convert: " + utf8(j.tool) + " " + utf8(dry));
        Watch wd(s, true);
        const Run rd = run_tool(j.tool, dry, [&](const std::string &l) { wd(l); });
        if (rd.error) {
            r.heading = "The converter could not be started (Windows error " + std::to_string(rd.error) + ").";
            r.detail = utf8(j.tool);
            s.log(r.heading);
            return false;
        }
        explain((int)rd.code, wd, j, r);
        if (rd.code == 0) r.heading = "Your game passes the check (simulate: nothing was converted or written).";
        s.log("convert: " + r.heading + flat(r.detail));
        return rd.code == 0;
    }
    // 1. the dump check: writes the dump's romfs folder into game.txt when it passes
    const std::wstring check = L"--game " + quote(j.dump) + L" --check-only" + march + L" --out " + quote(j.out) +
                               L" --game-txt " + quote(j.game_txt) + L" --log";
    s.log("convert: " + utf8(j.tool) + " " + utf8(check));
    Watch w1(s);
    Run r1 = run_tool(j.tool, check, [&](const std::string &l) { w1(l); });
    if (r1.error) {
        r.heading = "The converter could not be started (Windows error " + std::to_string(r1.error) + ").";
        r.detail = utf8(j.tool);
        s.log(r.heading);
        return false;
    }
    if (r1.code != 0) {
        explain((int)r1.code, w1, j, r);
        s.log("convert: " + r.heading + flat(r.detail));
        return false;
    }
    std::wstring game = wide(first_line(j.game_txt));
    if (game.empty()) game = j.dump;
    // 2. lift, compile, link, the play .cmd (Convert.cmd's line); a stop carries on at the next run
    const std::wstring all = L"--game " + quote(game) + L" --out " + quote(j.out) + L" --user " + quote(j.user) +
                             L" --play-cmd --play-log --log" + march;
    s.log("convert: " + utf8(j.tool) + " " + utf8(all));
    s.progress("Your game passed the check. Converting...");
    Watch w2(s);
    Run r2 = run_tool(j.tool, all, [&](const std::string &l) { w2(l); });
    if (r2.error) {
        r.heading = "The converter could not be started (Windows error " + std::to_string(r2.error) + ").";
        s.log(r.heading);
        return false;
    }
    explain((int)r2.code, w2, j, r);
    s.log("convert: " + r.heading + flat(r.detail));
    return r2.code == 0;
}

}  // namespace convert
