// (afterglow) "Collect my logs" (Windows only): the port's logs in one zip for a tester to send, every line hidden as the
// launcher's game log is (game_log.h). The zip is written beside the game; nothing is uploaded.
#pragma once
#include "game_log.h"

#include <string>
#include <vector>

namespace collect {

struct Entry {
    std::string name;     // its name in the zip ("game/afterglow_log.txt")
    std::wstring path;    // a file on this PC (missing: left out); empty: text below
    std::string text;     // (a text the launcher wrote, as is)
};

struct Result {
    std::vector<std::string> put;   // the names written
    std::string problem;            // why the zip was not written
};

// writes zip (through zip + ".part", then replaced). A file is read with every line hidden by r; one bigger than max_bytes
// keeps its last max_bytes (from a line start) after a note; a zip may not reach 4 GB (no ZIP64): later files are left out.
bool write_zip(const std::wstring &zip, const std::vector<Entry> &entries, const gamelog::Redact &r, unsigned long long max_bytes,
               Result &res);

}  // namespace collect
