// (afterglow) The game's log in a file when the launcher starts it (Windows only): <game>\afterglow_log.txt, the four runs
// before kept as afterglow_log.1.txt (the last) to .4.txt as the game itself keeps them, for COLLECT-LOGS and crash reports.
// The game's stdout and stderr go to a pipe; the launcher writes each line to the file with folders, names, addresses and
// passes hidden (Redact), shows them unchanged in the game's own console window, and stays until the game ends.
// AG_GAME_LOG=0: as before (the game's lines in its window only, no file).
#pragma once
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <string>
#include <thread>
#include <vector>

namespace gamelog {

// what a log file must not hold, replaced by a label. Case does not matter for paths, names and words; "/" and "\" are one;
// a folder or value with "\" is also found as JSON writes it ("\\").
class Redact {
public:
    void path(const std::string &folder, const std::string &as);   // a folder and everything under it
    void name(const std::string &user, const std::string &as);     // a user name as a part of a path (\name\, /name)
    void word(const std::string &w, const std::string &as);        // a whole word (the computer's name)
    void value(const std::string &v, const std::string &as);       // a secret, wherever it is (exact)
    // %USERPROFILE%, the user name, the computer's name, the values of these comma-separated names set here
    void this_pc(const char *hidden_names);
    // the line with all of the above replaced (longest folder first), then IPv4 addresses other than 127.x.x.x and 0.0.0.0
    std::string apply(const std::string &line) const;

private:
    enum Kind { VALUE, PATH, NAME, WORD };
    struct Rule {
        Kind kind;
        std::string from, as;
    };
    std::vector<Rule> rules;
    void add(Kind k, const std::string &from, const std::string &as);
    size_t match(const std::string &s, size_t at, const Rule &r) const;
};

// a text in pieces as whole lines, each hidden by a Redact, the line ends as written; a line not finished yet waits for the
// next piece (last: it goes out with "\r\n"; a line over 1 MB goes out in parts)
class Lines {
public:
    std::string feed(const Redact &r, const char *p, size_t n, bool last);

private:
    std::string part_;
};

bool enabled();   // AG_GAME_LOG is not 0

// CreateProcessW with in / out as the child's stdin and stdout + stderr, and only those two handles inherited
BOOL create_process(const wchar_t *exe, wchar_t *cmd, DWORD flags, void *env, const wchar_t *cwd, HANDLE in, HANDLE out,
                    PROCESS_INFORMATION &pi);

class Relay {
public:
    ~Relay();
    // rotates <dir>\afterglow_log.txt and makes it new with header as its first line, and the pipe; false + problem: the game
    // starts as before
    bool open(const std::wstring &dir, const Redact &r, const std::string &header, std::string &problem);
    HANDLE child_in() const { return nul_; }    // (inheritable: NUL)
    HANDLE child_out() const { return w_; }     // (inheritable: the pipe's write end, for stdout and stderr)
    // after CreateProcess with them; the lines go to the file from now on. show: the game has a console window of its own
    // (CREATE_NEW_CONSOLE): its lines are kept for show()
    void started(const PROCESS_INFORMATION &pi, bool show);
    void abandon();   // CreateProcess failed: the file says so, nothing is left open
    bool active() const { return proc_ != NULL; }
    // the launcher leaves its own console (if any) and joins the game's: the lines show there as the game wrote them
    void show();
    // waits for the game's end and its last lines, writes the exit code line; the exit code
    DWORD finish();
    const std::wstring &path() const { return path_; }

private:
    void reader();
    void shower();
    void write_lines(const char *p, size_t n, bool last);
    void put(const std::string &s);
    Redact red_;
    std::wstring path_;
    HANDLE file_ = INVALID_HANDLE_VALUE, r_ = NULL, w_ = NULL, nul_ = NULL, proc_ = NULL, con_ = INVALID_HANDLE_VALUE;
    HANDLE read_done_ = NULL;
    DWORD pid_ = 0;
    bool keep_ = false;   // (lines kept for the console: until show() joins it or cannot)
    std::thread read_, show_;
    Lines lines_;
    SRWLOCK file_mu_ = SRWLOCK_INIT;
    SRWLOCK mu_ = SRWLOCK_INIT;
    CONDITION_VARIABLE cv_ = CONDITION_VARIABLE_INIT;
    std::string queue_;   // (for the console; dropped past 8 MB, the file has every line)
    size_t dropped_ = 0;
    bool show_end_ = false;
};

}  // namespace gamelog
