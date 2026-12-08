// (afterglow) "Convert my game": the launcher runs H7's converter (scripts/converter/agconvert.py, frozen as
// <root>\converter\agconvert\agconvert.exe) on the player's own dump when there is no duskbloods_game.exe yet.
#pragma once
#include <string>

namespace convert {

struct Sink {   // (the launcher's log, and the line the window shows while it runs)
    virtual void log(const std::string &line) = 0;
    virtual void progress(const std::string &text) = 0;
    virtual ~Sink() {}
};

struct Job {
    std::wstring tool;       // agconvert.exe
    std::wstring dump;       // the player's game: the folder holding exefs and romfs (or its romfs, as game.txt holds it)
    std::wstring game_txt;   // <root>\converter\game.txt: the check writes the dump's romfs folder there
    std::wstring out, user;  // <root>\game, <root>\user
    bool older_cpu = false;  // --march v2 (only after the processor check said so and the player chose it)
    bool simulate = false;   // the converter's --dry-run: the dump and processor checks and the steps; nothing is written
};

struct Result {
    int code = -1;           // the converter's exit code (-1: not started)
    std::string heading;     // one line in plain words
    std::string detail;      // the converter's own reason, and what to do
    enum Next { NONE, RETRY, PICK, OLDER } next = NONE;   // what the window's button offers next
};

// the game the converter is given: converter\game.txt, then ..\THE DUSKBLOODS NETWORK TEST VER, then a tester
// package's user\beta\game.txt (Convert.cmd's order); empty: ask the player. from = where it was found.
std::wstring find_dump(const std::wstring &root, std::string &from);

bool run(const Job &j, Sink &s, Result &r);

}  // namespace convert
