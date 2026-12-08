// (afterglow) "Test my controller" (launcher 0.3.4, pad_check.cpp): the controllers and keys as the game reads them, without
// the game.
#pragma once
#include <windows.h>
#include <functional>
#include <string>

namespace padcheck {
struct Run {
    std::wstring game;                              // the game's folder: its SDL3.dll and afterglow_options.ini
    double seconds = 0;                             // > 0: the check ends by itself after that long
    bool hidden = false;                            // (tests) the window is never shown
    std::function<void(const std::string &)> say;   // the launcher's log (launcher_log.txt, the console)
};
int run_window(HINSTANCE inst, const Run &r);   // the check's window, until it is closed; 0
}
