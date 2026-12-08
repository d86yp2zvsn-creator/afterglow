// (afterglow) "Test my controller" (launcher 0.3.4): the controllers the game would see and what each press would be in the
// game, keys too, without starting it. The reading is the game's own: host/hid_map.h (the controls from
// afterglow_options.ini, XInput) and host/pad_sdl.c + host/hos_sdl.c (SDL, from the game folder's SDL3.dll), built in
// with pad_shim.h. The log gets "pad check: XInput 0 connected, SDL: 1 controller(s) (<name>)" and the first presses.
// Test knobs (off by default): AG_PADTEST_XINPUT=off (XInput not read) or <buttons hex>[,lx,ly,rx,ry,lt,rt] (a scripted
// pad 0 instead); AG_PADTEST_KEYS=<key>,... (held keys: a letter or digit, or a key code).
#ifndef UNICODE
#define UNICODE
#endif
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <ctype.h>
#include <stdio.h>
#include <atomic>
#include <mutex>
#include <set>
#include <string>
#include <vector>
#include "pad_check.h"
#include "../../host/hid_map.h"

// ---- what host/pad_sdl.c and host/hos_sdl.c take from the game's host (pad_shim.h) ----
static std::mutex g_mu;
static std::vector<std::string> g_lines;   // (their log lines, from SDL's thread: the window's timer passes them on)
static std::vector<std::string> g_sdl_names;   // (the controllers SDL opened, from those lines)
static std::atomic<int> g_sdl_said{0};   // (SDL started, or said why not)
static int g_inv_x, g_inv_y, g_background;   // (afterglow_options.ini: the Insert menu's Invert camera X / Y, Controller in background)

extern "C" void hos_log(const char *fmt, ...) {
    char line[512];
    va_list a;
    va_start(a, fmt);
    vsnprintf(line, sizeof line, fmt, a);
    va_end(a);
    const std::string s = line;
    std::lock_guard<std::mutex> k(g_mu);
    const size_t q = s.find('"'), e = s.rfind("\" connected (SDL)"), d = s.rfind("\" disconnected (SDL)");
    if (q != std::string::npos && e != std::string::npos && e > q) g_sdl_names.push_back(s.substr(q + 1, e - q - 1));
    if (q != std::string::npos && d != std::string::npos && d > q)
        for (size_t i = 0; i < g_sdl_names.size(); i++)
            if (g_sdl_names[i] == s.substr(q + 1, d - q - 1)) { g_sdl_names.erase(g_sdl_names.begin() + i); break; }
    if (s.find("controller support ready") != std::string::npos || s.find("could not start") != std::string::npos ||
        s.find("no SDL") != std::string::npos)
        g_sdl_said = 1;
    g_lines.push_back(s);
}
extern "C" int64_t hos_now_ns(void) {
    static LARGE_INTEGER f;
    if (!f.QuadPart) QueryPerformanceFrequency(&f);
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    return (int64_t)((double)c.QuadPart * 1e9 / (double)f.QuadPart);
}
extern "C" int rx_option(int id, int otherwise) { return id == 16 ? g_inv_x : id == 17 ? g_inv_y : id == 4 ? g_background : otherwise; }
extern "C" void hos_host_thread_register_self(const char *) {}
extern "C" int hos_display_owns_sdl(void) { return 0; }   // (no game window: pad_sdl.c polls on a thread of its own)
extern "C" int hos_sdl_pads(uint64_t *buttons, int32_t stick[4]);   // host/pad_sdl.c

namespace padcheck {
namespace {

const char *const SW_NAME[HOS_SW_N] = {"A", "B", "X", "Y", "L-stick click", "R-stick click", "L", "R", "ZL", "ZR", "Plus",
                                       "Minus", "D-pad left", "D-pad up", "D-pad right", "D-pad down"};
const char *const PAD_NAME[HOS_PAD_N] = {"bottom button", "right button", "left button", "top button", "Back (View)",
                                         "Guide", "Start (Menu)", "left stick click", "right stick click", "left shoulder",
                                         "right shoulder", "d-pad up", "d-pad down", "d-pad left", "d-pad right",
                                         "left trigger", "right trigger"};

LONG g_pad[HOS_SW_N], g_key[HOS_KEY_N][2];
int g_from_file;   // (controls afterglow_options.ini set)
typedef DWORD(WINAPI *XInputGetStateFn)(DWORD, XINPUT_STATE *);
XInputGetStateFn g_xinput;
bool g_xinput_off, g_xinput_script;
XINPUT_GAMEPAD g_script_pad;
bool g_keys_script;
std::set<int> g_held;   // (AG_PADTEST_KEYS)
int g_sdl = -1;   // -1 off (HOS_NO_SDL), 0 not found / not started, 1 running
std::string g_sdl_why;
int64_t g_retry[XUSER_MAX_COUNT];
bool g_keys_now;   // (this window is in front: the keyboard counts, as in the game)

std::string env_a(const char *name) {
    char buf[512];
    const DWORD n = GetEnvironmentVariableA(name, buf, sizeof buf);
    return n && n < sizeof buf ? std::string(buf, n) : std::string();
}
std::string key_name(int vk) {
    if ((vk >= 'A' && vk <= 'Z') || (vk >= '0' && vk <= '9')) return std::string(1, (char)vk);
    switch (vk) {
    case VK_LBUTTON: return "left mouse button";
    case VK_RBUTTON: return "right mouse button";
    case VK_MBUTTON: return "middle mouse button";
    case 0x05: return "mouse button 4";
    case 0x06: return "mouse button 5";
    case VK_SHIFT: return "Shift";
    case VK_CONTROL: return "Ctrl";
    case VK_MENU: return "Alt";
    case VK_SPACE: return "Space";
    case VK_TAB: return "Tab";
    case VK_RETURN: return "Enter";
    case VK_ESCAPE: return "Esc";
    case VK_BACK: return "Backspace";
    case VK_UP: return "Up arrow";
    case VK_DOWN: return "Down arrow";
    case VK_LEFT: return "Left arrow";
    case VK_RIGHT: return "Right arrow";
    }
    if (vk >= VK_F1 && vk <= VK_F24) return "F" + std::to_string(vk - VK_F1 + 1);
    char name[64] = "";
    const UINT sc = MapVirtualKeyA((UINT)vk, MAPVK_VK_TO_VSC);
    if (sc && GetKeyNameTextA((LONG)(sc << 16), name, sizeof name) > 0) return name;
    char code[16];
    snprintf(code, sizeof code, "key 0x%02X", vk);
    return code;
}
bool is_mouse(int vk) { return vk == VK_LBUTTON || vk == VK_RBUTTON || vk == VK_MBUTTON || vk == 0x05 || vk == 0x06; }

// a key the game would see down: the real key while this window is in front (the game: its own window), or a scripted one
int key_down(int vk) {
    if (g_keys_script) return g_held.count(hid_key_at_position(vk)) != 0;
    return g_keys_now && (GetAsyncKeyState(hid_key_at_position(vk)) & 0x8000) != 0;
}

void read_options(const std::wstring &game) {
    hid_binds_default(g_pad, g_key);
    FILE *f = _wfopen((game + L"\\afterglow_options.ini").c_str(), L"r");
    if (!f) return;
    g_from_file = hid_binds_read(f, g_pad, g_key);
    rewind(f);
    char line[80];
    while (fgets(line, sizeof line, f)) {   // (the menu's rows the reading uses: gpu/vk/vk_menu.cpp ini_key)
        char *eq = strchr(line, '=');
        if (!eq) continue;
        *eq = 0;
        const int v = atoi(eq + 1) != 0;
        if (!strcmp(line, "invert_camera_x")) g_inv_x = v;
        else if (!strcmp(line, "invert_camera_y")) g_inv_y = v;
        else if (!strcmp(line, "controller_in_background")) g_background = v;
    }
    fclose(f);
}

void start_xinput() {
    const std::string s = env_a("AG_PADTEST_XINPUT");
    if (s == "off") { g_xinput_off = true; return; }
    if (!s.empty()) {   // (a scripted pad 0: buttons in hex, then the sticks and triggers)
        int v[7] = {0};
        sscanf(s.c_str(), "%x,%d,%d,%d,%d,%d,%d", (unsigned *)&v[0], &v[1], &v[2], &v[3], &v[4], &v[5], &v[6]);
        g_script_pad.wButtons = (WORD)v[0];
        g_script_pad.sThumbLX = (SHORT)v[1], g_script_pad.sThumbLY = (SHORT)v[2];
        g_script_pad.sThumbRX = (SHORT)v[3], g_script_pad.sThumbRY = (SHORT)v[4];
        g_script_pad.bLeftTrigger = (BYTE)v[5], g_script_pad.bRightTrigger = (BYTE)v[6];
        g_xinput_script = true;
        return;
    }
    HMODULE x = LoadLibraryA("xinput1_4.dll");   // (as host/nn_hid.c)
    if (!x) x = LoadLibraryA("xinput9_1_0.dll");
    if (x) g_xinput = (XInputGetStateFn)(void *)GetProcAddress(x, "XInputGetState");
}

void start_keys() {
    const std::string s = env_a("AG_PADTEST_KEYS");
    if (s.empty()) return;
    g_keys_script = true;
    size_t at = 0;
    while (at <= s.size()) {
        size_t end = s.find(',', at);
        if (end == std::string::npos) end = s.size();
        std::string t = s.substr(at, end - at);
        at = end + 1;
        if (t.size() == 1 && isalnum((unsigned char)t[0])) g_held.insert(toupper((unsigned char)t[0]));
        else if (!t.empty()) g_held.insert((int)strtol(t.c_str(), NULL, 0));
    }
}

// SDL from the game's folder (the game loads it from beside itself, else from the system: hos_sdl.c load_one)
void start_sdl(const std::wstring &game) {
    if (!env_a("HOS_NO_SDL").empty()) { g_sdl = -1, g_sdl_why = "off (HOS_NO_SDL)"; return; }
    for (const wchar_t *n : {L"SDL3.dll", L"SDL2.dll"}) {
        const std::wstring p = game + L"\\" + n;
        if (GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES) LoadLibraryExW(p.c_str(), NULL, LOAD_WITH_ALTERED_SEARCH_PATH);
    }
    uint64_t b = 0;
    int32_t st[4] = {0};
    hos_sdl_pads(&b, st);   // (starts SDL's thread; its first scan opens the controllers there are)
    for (int i = 0; i < 150 && !g_sdl_said; i++) Sleep(20);
    Sleep(150);   // (the first scan and poll)
    std::lock_guard<std::mutex> k(g_mu);
    g_sdl = 0;
    for (const std::string &l : g_lines)
        if (l.find("controller support ready") != std::string::npos) g_sdl = 1;
    if (!g_sdl) g_sdl_why = "not available (no SDL3.dll or SDL2.dll found, or it did not start)";
}

struct Reading {
    unsigned connected = 0;            // XInput pads, 1 << n
    uint64_t pad_sw[XUSER_MAX_COUNT] = {}, sdl_sw = 0, key_sw = 0, all_sw = 0;   // (1 << HOS_SW_*)
    int32_t pad_st[XUSER_MAX_COUNT][4] = {}, sdl_st[4] = {}, key_st[4] = {}, all_st[4] = {};
    int sdl_n = 0;
    int key_vk[HOS_KEY_N] = {};       // the key that holds each control down
};
void stick_max(int32_t s[4], const int32_t v[4]) {
    for (int i = 0; i < 4; i++)
        if ((v[i] < 0 ? -v[i] : v[i]) > (s[i] < 0 ? -s[i] : s[i])) s[i] = v[i];
}
Reading read_all() {
    Reading r;
    uint64_t raw_all = 0;
    const int64_t now = hos_now_ns();
    for (int p = 0; p < XUSER_MAX_COUNT; p++) {
        XINPUT_STATE xs = {};
        bool ok = false;
        if (g_xinput_script) ok = p == 0, xs.Gamepad = g_script_pad;
        else if (g_xinput && now >= g_retry[p]) {
            ok = g_xinput((DWORD)p, &xs) == ERROR_SUCCESS;
            if (!ok) g_retry[p] = now + 1000000000LL;   // (an empty slot once a second, as the game)
        }
        if (!ok) continue;
        r.connected |= 1u << p;
        uint64_t raw = 0;
        hid_xinput_read(&xs.Gamepad, g_inv_x, g_inv_y, &raw, r.pad_st[p]);
        r.pad_sw[p] = hid_pad_buttons(raw, g_pad);
        raw_all |= raw;
        stick_max(r.all_st, r.pad_st[p]);
    }
    if (g_sdl > 0) {
        uint64_t raw = 0;
        r.sdl_n = hos_sdl_pads(&raw, r.sdl_st);
        r.sdl_sw = hid_pad_buttons(raw, g_pad);
        raw_all |= raw;
        stick_max(r.all_st, r.sdl_st);
    }
    r.all_sw = hid_pad_buttons(raw_all, g_pad);
    for (int i = 0; i < HOS_KEY_N; i++)   // (host/nn_hid.c bound_down without the mouse: a key, not Enter with Alt)
        for (int k = 0; k < 2 && !r.key_vk[i]; k++) {
            const int vk = (int)g_key[i][k];
            if (vk > 0 && !is_mouse(vk) && hid_kmap_down(vk, key_down)) r.key_vk[i] = vk;
        }
    for (int i = 0; i < HOS_SW_N; i++)
        if (r.key_vk[i]) r.key_sw |= 1ULL << i;
    auto on = [&](int i) { return r.key_vk[i] ? 1 : 0; };   // (host/nn_hid.c read_input: the left stick's and the camera's keys)
    const int32_t keys[4] = {(on(HOS_KEY_MOVE_RIGHT) - on(HOS_KEY_MOVE_LEFT)) * 32767, (on(HOS_KEY_MOVE_UP) - on(HOS_KEY_MOVE_DOWN)) * 32767,
                             (on(HOS_KEY_CAM_RIGHT) - on(HOS_KEY_CAM_LEFT)) * 32767, (on(HOS_KEY_CAM_UP) - on(HOS_KEY_CAM_DOWN)) * 32767};
    memcpy(r.key_st, keys, sizeof keys);
    r.all_sw |= r.key_sw;
    stick_max(r.all_st, r.key_st);
    return r;
}

std::string summary(const Reading &r, bool log_form) {
    std::string x;
    for (int p = 0; p < XUSER_MAX_COUNT; p++)
        if (r.connected >> p & 1) x += (x.empty() ? "" : ", ") + std::to_string(p);
    std::vector<std::string> names;
    {
        std::lock_guard<std::mutex> k(g_mu);
        names = g_sdl_names;
    }
    std::string sdl;
    if (g_sdl <= 0) sdl = "SDL: " + g_sdl_why;
    else {
        sdl = "SDL: " + std::to_string(r.sdl_n) + " controller(s)";
        std::string n;
        for (const std::string &s : names) n += (n.empty() ? "" : "; ") + s;
        if (!n.empty()) sdl += " (" + n + ")";
    }
    const std::string xi = x.empty() ? "XInput: none" : "XInput " + x + " connected";
    if (r.connected || r.sdl_n) return xi + ", " + sdl;
    return log_form ? "no controller found (" + xi + ", " + sdl + ")" : "No controller found (" + xi + ", " + sdl + ").";
}

std::string sw_list(uint64_t sw) {
    std::string s;
    for (int i = 0; i < HOS_SW_N; i++)
        if (sw >> i & 1) s += (s.empty() ? "" : ", ") + std::string(SW_NAME[i]);
    return s.empty() ? "(nothing)" : s;
}
std::string keys_of(int i) {
    std::string s;
    for (int k = 0; k < 2; k++)
        if (g_key[i][k] > 0) s += (s.empty() ? "" : " or ") + key_name((int)g_key[i][k]);
    return s.empty() ? "(none)" : s;
}
std::string axis(int32_t v) {
    char b[16];
    snprintf(b, sizeof b, "%+.2f", v / 32767.0);
    return b;
}

// ---- the window ----
enum { ID_CLOSE = 201, TIMER_POLL = 1, WM_STARTED = WM_APP + 21 };
const Run *g_run;
enum { PART_LIVE, PART_HEAD, PART_LEFT, PART_RIGHT, PART_FOOT, PARTS };   // (the window's texts, top to bottom)
HWND g_part[PARTS], g_close;
HFONT g_font;
int g_lh = 20;   // (a line of text at the window's font)
std::string g_shown[PARTS];
std::vector<std::string> g_last;   // (the newest presses, newest first)
int g_logged, g_presses;
std::set<std::string> g_moved;
Reading g_prev;
bool g_started;
ULONGLONG g_t0;

void say(const std::string &s) {
    if (g_run && g_run->say) g_run->say(s);
}
void pass_lines() {   // (SDL's lines into the log)
    std::vector<std::string> l;
    {
        std::lock_guard<std::mutex> k(g_mu);
        l.swap(g_lines);
    }
    for (const std::string &s : l) say("pad check: " + s);
}
void note_press(const std::string &what) {
    g_presses++;
    g_last.insert(g_last.begin(), what);
    if (g_last.size() > 3) g_last.pop_back();
    if (g_logged < 40) say("pad check: press " + what);
    else if (g_logged == 40) say("pad check: (more presses not logged)");
    g_logged++;
}
void note_moves(const char *source, const int32_t st[4]) {
    for (int s = 0; s < 2; s++)
        if ((st[2 * s] || st[2 * s + 1]) && g_moved.insert(std::string(source) + (s ? " camera" : " left")).second)
            say(std::string("pad check: ") + (s ? "camera stick" : "left stick") + " moved (" + source + ")");
}
void log_changes(const Reading &r) {
    for (int p = 0; p < XUSER_MAX_COUNT; p++) {
        if ((r.connected >> p & 1) != (g_prev.connected >> p & 1))
            say("pad check: XInput " + std::to_string(p) + ((r.connected >> p & 1) ? " connected" : " disconnected"));
        const uint64_t down = r.pad_sw[p] & ~g_prev.pad_sw[p];
        for (int i = 0; i < HOS_SW_N; i++)
            if (down >> i & 1) note_press(std::string(SW_NAME[i]) + " (XInput " + std::to_string(p) + ": " + PAD_NAME[g_pad[i]] + ")");
        note_moves(("XInput " + std::to_string(p)).c_str(), r.pad_st[p]);
    }
    const uint64_t sdl_down = r.sdl_sw & ~g_prev.sdl_sw;
    for (int i = 0; i < HOS_SW_N; i++)
        if (sdl_down >> i & 1) note_press(std::string(SW_NAME[i]) + " (SDL controller: " + PAD_NAME[g_pad[i]] + ")");
    note_moves("SDL controller", r.sdl_st);
    const uint64_t key_down_now = r.key_sw & ~g_prev.key_sw;
    for (int i = 0; i < HOS_SW_N; i++)
        if (key_down_now >> i & 1) note_press(std::string(SW_NAME[i]) + " (key " + key_name(r.key_vk[i]) + ")");
    note_moves("keys", r.key_st);
    g_prev = r;
}

std::string part_text(int part, const Reading &r) {
    std::string s;
    if (part == PART_LIVE) {
        s = g_started ? summary(r, false) : "Looking for controllers...";
        s += "\r\nPress buttons and move the sticks: below is what the game would read. A controller plugged in or switched on "
             "now shows within a second or two.";
        s += "\r\n\r\nPressed now: " + sw_list(r.all_sw);
        s += "\r\nLeft stick: " + axis(r.all_st[0]) + " " + axis(r.all_st[1]) + "     Camera stick: " + axis(r.all_st[2]) + " " +
             axis(r.all_st[3]);
        s += "\r\nLast presses:";
        for (size_t i = 0; i < g_last.size(); i++) s += (i ? ";  " : " ") + g_last[i];
        if (g_last.empty()) s += " (none yet)";
    } else if (part == PART_HEAD) {
        s = std::string("The controls (keys | controller), ") + (g_from_file ? "yours from afterglow_options.ini" : "the defaults") +
            ". " + (g_keys_now || g_keys_script ? "The keys count while this window is in front, as they do while the game's is."
                                                 : "Click this window to try the keys: the game reads them while its window is in front.");
    } else if (part == PART_LEFT || part == PART_RIGHT) {
        for (int i = part == PART_LEFT ? 0 : 8, n = i + 8; i < n; i++)
            s += std::string(s.empty() ? "" : "\r\n") + SW_NAME[i] + ":  " + keys_of(i) + "   |   " +
                 (g_pad[i] >= 0 && g_pad[i] < HOS_PAD_N ? PAD_NAME[g_pad[i]] : "(none)");
    } else {
        s = "Move: " + keys_of(HOS_KEY_MOVE_UP) + " " + keys_of(HOS_KEY_MOVE_LEFT) + " " + keys_of(HOS_KEY_MOVE_DOWN) + " " +
            keys_of(HOS_KEY_MOVE_RIGHT) + ".  Camera: " + keys_of(HOS_KEY_CAM_UP) + ", " + keys_of(HOS_KEY_CAM_LEFT) + ", " +
            keys_of(HOS_KEY_CAM_DOWN) + ", " + keys_of(HOS_KEY_CAM_RIGHT) + ".  Mouse buttons count in the game after a click in "
            "its window. The game's Insert menu (Controls page) changes all of these.";
        if (!g_background) s += " In the game a controller counts while the game's window is in front (Insert menu: Controller in background).";
    }
    return s;
}

void show(int part, const std::string &t) {
    if (t == g_shown[part]) return;
    g_shown[part] = t;
    std::wstring w(MultiByteToWideChar(CP_UTF8, 0, t.c_str(), (int)t.size(), NULL, 0), 0);   // (SDL's names are UTF-8)
    MultiByteToWideChar(CP_UTF8, 0, t.c_str(), (int)t.size(), &w[0], (int)w.size());
    SetWindowTextW(g_part[part], w.c_str());
}

void refresh() {
    if (!g_started) return;
    DWORD pid = 0;
    const HWND front = GetForegroundWindow();
    if (front) GetWindowThreadProcessId(front, &pid);
    g_keys_now = pid == GetCurrentProcessId();
    const Reading r = read_all();
    pass_lines();
    log_changes(r);
    for (int i = 0; i < PARTS; i++) show(i, part_text(i, r));
}

DWORD WINAPI start_thread(LPVOID w) {
    start_sdl(g_run->game);
    PostMessageW((HWND)w, WM_STARTED, 0, 0);
    return 0;
}

int scale(HWND w, int v) {
    typedef UINT(WINAPI * DpiFor)(HWND);
    static DpiFor dpi_for = (DpiFor)(void *)GetProcAddress(GetModuleHandleW(L"user32.dll"), "GetDpiForWindow");
    return MulDiv(v, dpi_for && w ? (int)dpi_for(w) : 96, 96);
}
// (lines of each part: the live text 7, the heading 2, the columns 8, the footer 3)
int client_height(HWND w) { return 3 * scale(w, 14) + scale(w, 32) + scale(w, 20) + 20 * g_lh; }
void place(HWND w) {
    RECT r;
    GetClientRect(w, &r);
    const int pad = scale(w, 14), bh = scale(w, 32), bw = scale(w, 120), gap = scale(w, 10), width = r.right - 2 * pad;
    int y = pad;
    MoveWindow(g_part[PART_LIVE], pad, y, width, 7 * g_lh, TRUE);
    y += 7 * g_lh + gap;
    MoveWindow(g_part[PART_HEAD], pad, y, width, 2 * g_lh, TRUE);
    y += 2 * g_lh;
    MoveWindow(g_part[PART_LEFT], pad, y, (width - pad) / 2, 8 * g_lh, TRUE);
    MoveWindow(g_part[PART_RIGHT], pad + (width + pad) / 2, y, (width - pad) / 2, 8 * g_lh, TRUE);
    y += 8 * g_lh + gap;
    MoveWindow(g_part[PART_FOOT], pad, y, width, r.bottom - 2 * pad - bh - y, TRUE);
    MoveWindow(g_close, r.right - pad - bw, r.bottom - pad - bh, bw, bh, TRUE);
}
void set_font(HWND w) {
    NONCLIENTMETRICSW m = {};
    m.cbSize = sizeof m;
    SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof m, &m, 0);
    m.lfMessageFont.lfHeight = -scale(w, 15);
    if (g_font) DeleteObject(g_font);
    g_font = CreateFontIndirectW(&m.lfMessageFont);
    for (HWND c : g_part) SendMessageW(c, WM_SETFONT, (WPARAM)g_font, TRUE);
    SendMessageW(g_close, WM_SETFONT, (WPARAM)g_font, TRUE);
    HDC dc = GetDC(w);
    HGDIOBJ old = SelectObject(dc, g_font);
    TEXTMETRICW tm;
    if (GetTextMetricsW(dc, &tm)) g_lh = tm.tmHeight + tm.tmExternalLeading;
    SelectObject(dc, old);
    ReleaseDC(w, dc);
}

LRESULT CALLBACK proc(HWND w, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_CREATE: {
        const HINSTANCE inst = ((CREATESTRUCTW *)lp)->hInstance;
        for (HWND &c : g_part)
            c = CreateWindowExW(0, L"STATIC", L"", WS_CHILD | WS_VISIBLE | SS_LEFT | SS_NOPREFIX, 0, 0, 0, 0, w, NULL, inst, NULL);
        show(PART_LIVE, "Looking for controllers...");
        g_close = CreateWindowExW(0, L"BUTTON", L"Close", WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_DEFPUSHBUTTON, 0, 0, 0, 0, w,
                                  (HMENU)(INT_PTR)ID_CLOSE, inst, NULL);
        set_font(w);
        place(w);
        HANDLE t = CreateThread(NULL, 0, start_thread, w, 0, NULL);
        if (t) CloseHandle(t);
        else PostMessageW(w, WM_STARTED, 0, 0);
        return 0;
    }
    case WM_STARTED: {
        g_started = true;
        pass_lines();
        g_prev = Reading();
        const Reading r = read_all();
        say("pad check: " + summary(r, true));
        g_prev.connected = r.connected;   // (the pads found now are in the summary; their presses still count as presses)
        refresh();
        SetTimer(w, TIMER_POLL, 30, NULL);
        return 0;
    }
    case WM_TIMER:
        refresh();
        if (g_run->seconds > 0 && GetTickCount64() - g_t0 >= (ULONGLONG)(g_run->seconds * 1000)) DestroyWindow(w);
        return 0;
    case WM_COMMAND:
        if (LOWORD(wp) == ID_CLOSE) DestroyWindow(w);
        return 0;
    case WM_SIZE: place(w); return 0;
    case WM_DPICHANGED: {
        const RECT *r = (const RECT *)lp;
        SetWindowPos(w, NULL, r->left, r->top, r->right - r->left, r->bottom - r->top, SWP_NOZORDER | SWP_NOACTIVATE);
        set_font(w);
        place(w);
        return 0;
    }
    case WM_CTLCOLORSTATIC: SetBkMode((HDC)wp, TRANSPARENT); return (LRESULT)GetSysColorBrush(COLOR_WINDOW);
    case WM_DESTROY:
        KillTimer(w, TIMER_POLL);
        pass_lines();
        say("pad check: closed; " + std::to_string(g_presses) + " press(es) seen");
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(w, msg, wp, lp);
}

}  // namespace

int run_window(HINSTANCE inst, const Run &r) {
    g_run = &r;
    g_t0 = GetTickCount64();
    read_options(r.game);
    start_xinput();
    start_keys();
    say("pad check: controls " + std::string(g_from_file ? "from afterglow_options.ini" : "the defaults") +
        (g_keys_script ? "; keys scripted (AG_PADTEST_KEYS)" : "") +
        (g_xinput_off ? "; XInput not read (AG_PADTEST_XINPUT=off)" : g_xinput_script ? "; XInput pad 0 scripted (AG_PADTEST_XINPUT)" : ""));
    WNDCLASSEXW c = {};
    c.cbSize = sizeof c, c.lpfnWndProc = proc, c.hInstance = inst, c.hCursor = LoadCursorW(NULL, IDC_ARROW);
    c.hbrBackground = GetSysColorBrush(COLOR_WINDOW), c.lpszClassName = L"AfterglowDuskbloodsPadCheck";
    c.hIcon = LoadIconW(inst, MAKEINTRESOURCEW(1));
    if (!c.hIcon) c.hIcon = LoadIconW(NULL, IDI_APPLICATION);
    RegisterClassExW(&c);
    const DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;
    HWND w = CreateWindowExW(0, c.lpszClassName, L"Duskbloods PC - Test my controller", style, CW_USEDEFAULT, CW_USEDEFAULT, 780, 560,
                             NULL, NULL, inst, NULL);
    if (!w) {
        say("pad check: the window could not be made (Windows error " + std::to_string(GetLastError()) + ")");
        return 1;
    }
    RECT rc = {0, 0, scale(w, 780), client_height(w)};
    AdjustWindowRectEx(&rc, style, FALSE, 0);
    SetWindowPos(w, NULL, 0, 0, rc.right - rc.left, rc.bottom - rc.top, SWP_NOMOVE | SWP_NOZORDER);
    if (!r.hidden) ShowWindow(w, SW_SHOWNORMAL);   // (a test's window is never shown)
    MSG m;
    while (GetMessageW(&m, NULL, 0, 0) > 0)
        if (!IsDialogMessageW(w, &m)) TranslateMessage(&m), DispatchMessageW(&m);
    return 0;
}

}  // namespace padcheck
