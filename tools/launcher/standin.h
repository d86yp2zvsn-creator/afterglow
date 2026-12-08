// (afterglow) The launcher's --standin <folder> (or AG_STANDIN_DIR): the port signs in to the stand-in servers that
// scripts/online_standin.py runs on this PC (127.0.0.1 only), the offline way to the hub and to Bot Match. Read only: the
// folder's standin.json (there while they run) gives the front door's port and the CA; with the stand-in's relay its
// game_env.cmd (the port's settings for the first test pass) is used whole. Nothing is started, nothing is dialled.
#pragma once
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <string>
#include <utility>
#include <vector>

namespace standin {

typedef std::vector<std::pair<std::wstring, std::wstring>> Vars;   // (an empty value: the name is removed)

struct Plan {
    Vars vars;                          // the game's settings, in order
    std::vector<std::string> secrets;   // values a log must hide (test passes, tickets, NPLN secrets)
    unsigned port = 0;                  // the front door's TCP port on 127.0.0.1
    bool relay = false;                 // game_env.cmd used (the stand-in runs its relay)
};

// reads <dir> and checks that the stand-in runs: its front door's process is alive and something listens on
// 127.0.0.1:<port>. game: the game folder (online\dusk_plugin.dll for the relay form). Settings that name an address off
// this PC are refused (servers off this PC: --online-package --online-real, owner gate G-real). lines: what to log
// (names only); false + problem in plain words when it cannot be used.
bool plan(const std::wstring &dir, const std::wstring &game, Plan &p, std::vector<std::string> &lines, std::string &problem);

}  // namespace standin
