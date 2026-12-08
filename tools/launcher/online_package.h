// (afterglow) The launcher's --online-package: the port online with a tester's own package folder (Windows only).
// The values the emulator package uses (PLAY-BETA.cmd, beta_signin.ps1, Duskbloods.exe --start-game) are read from that
// folder at the start and go only into the environment of two processes: ag_bridge (tools/bridge/ag_bridge.c: the front
// door's TCP and the relay's UDP from loopback ports) and the game. Nothing is written to a file, the logs name settings and
// sources, never values. Servers off this PC need --online-real (owner gate G-real, notes/afterglow/OWNER_GATES.md).
#pragma once
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <string>
#include <vector>

namespace online {

struct Options {
    std::wstring package;   // the tester package folder (PLAY-BETA.cmd, beta\, user\beta\); empty = off
    std::wstring plugin;    // dusk_plugin.dll (the launcher's default: <game>\online\dusk_plugin.dll)
    std::wstring bridge;    // ag_bridge.exe (the launcher's default: <game>\online\ag_bridge.exe)
    std::wstring user;      // the launcher's user folder: the plugin's data, the bridge's log
    bool real = false;      // --online-real: a front door / relay off this PC is allowed
    std::wstring client;    // --online-client v<n>: one of the package's test clients (PLAY-BETA.cmd's version pick);
                            // empty = the normal client. It decides which nx2_switches.txt the game gets.
    bool switches = true;   // --online-switches off: no nx2_switches.txt for the game (AG_PLUGIN_SWITCHES unset)
    std::wstring roaming;   // (tests) instead of this user's roaming AppData folder (Lichii's %APPDATA%\lichii\)
};

struct Plan {   // read from the package; values stay in memory
    bool on = false;
    std::wstring ca, plugin, bridge, appdata, bridge_log;
    std::wstring switches;   // AG_PLUGIN_SWITCHES: the client's nx2_switches.txt files, ';'-joined (empty = none)
    std::string fd_host, relay_host, room, pass, name, console, server_id, loopback;
    std::string npln_code, npln_secret, nsa_id;   // (this port's NPLN identity, from the pass; empty = the launcher's own)
    int fd_port = 0, relay_port = 0;
    bool noself = false, off_pc = false;
};

// the environment names whose values must never appear in a log or a crash report (HOS_CRASH_HIDE, comma-separated)
extern const char HIDDEN[];

// this port's own NPLN sign-in for a pass: a 12-digit friend code, a 32-hex secret and a network service account id
// (16 hex), each HMAC-SHA256(pass, label). Stable for a pass, different between passes; nothing is stored.
bool identity(const std::string &pass, std::string &code, std::string &secret, std::string &nsa_id);

// the package's own sign-in, as PLAY-BETA.cmd runs it before every start: powershell -File beta\beta_signin.ps1 -Server
// <user\beta\server.txt, else PLAY-BETA.cmd's set "SERVER=..."> -Folder <package>\. with these creation flags (the
// launcher: CREATE_NEW_CONSOLE, the tester answers its questions there; with its test switch AG_LAUNCHER_NO_CONSOLE=1:
// CREATE_NO_WINDOW, no window, its lines go to <user>\launcher_signin.txt, the only handle it inherits besides NUL),
// waiting for it. It checks in with the front door
// (the gate admits a game connection only from an address that checked in, with the console ticket it hands out) and
// rewrites user\beta\frontdoor.txt, console.txt, relay.txt: call plan() after it. A package without the script: true,
// nothing run. A server off this PC, or a front door in beta\relays.txt off this PC, without o.real: false, nothing run
// (owner gate G-real).
bool checkin(const Options &o, DWORD flags, std::vector<std::string> &lines, std::string &problem);

// reads the package and checks it; lines = what to log (names and sources only); false + problem when it cannot be used.
// It also picks the nx2_switches.txt files the client's emulator would read (o.client, o.switches) for AG_PLUGIN_SWITCHES
// (host/hos_plugin.c applies their EDEN_NX2_* lines before dusk_plugin loads; the environment wins over them).
bool plan(const Options &o, Plan &p, std::vector<std::string> &lines, std::string &problem);

// starts ag_bridge (its own environment: the two server addresses), waits for its loopback ports, starts the game with
// CreateProcessW(exe, cmd, ..., flags, <the game's environment>, cwd) and hands the game's process id to the bridge, which
// stops with the game. On a failure nothing is left running. std_in / std_out (the launcher's game log, game_log.h): the
// game's stdin and stdout + stderr, the only handles it inherits; NULL: none.
bool start_game(const Plan &p, const std::wstring &exe, std::wstring cmd, const std::wstring &cwd, DWORD flags,
                PROCESS_INFORMATION &pi, std::vector<std::string> &lines, std::string &problem, HANDLE std_in = NULL,
                HANDLE std_out = NULL);

// what a tester package holds that a log must not show ("Collect my logs", collect_logs.h): the words of its pass, name,
// console ticket, front door, server, relay, server id and room files (not the ports), and this port's NPLN identity
std::vector<std::string> secrets(const std::wstring &package);

}  // namespace online
