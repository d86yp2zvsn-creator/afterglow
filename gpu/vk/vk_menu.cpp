// The Insert menu. Drawn on the CPU (GDI text into a bitmap) and copied over the window's image at the last step of a present,
// so it costs nothing while closed and it never touches the game's picture, nor what frame interpolation sees. Keys: Insert
// opens and closes it, Up and Down choose, Left and Right change, Esc closes; the game gets no keyboard input while it is open.
// (afterglow) A gamepad's Home button, or Select and Start together, opens it too; the D-pad chooses and changes, the bottom
// face button changes too, the right one closes. The game gets no gamepad input while it is open either.
// Its Controls page binds the Switch's buttons to gamepad inputs and keys.
// (afterglow) The mouse is free while it is open (the window lets it go: WM_APP + 8, host/display.c and
// host/posix/display_sdl.c): the row under the cursor is selected, a click on a tab shows it, on a value's left or right
// half changes it down or up, on a toggle flips it, on a slider's track sets it (or drag it); the wheel changes the value
// under the cursor, else moves the selection; a right click is Esc. On the options and controls pages a click is Enter (on a
// choice's or an amount's left or right half, Left or Right) and a right click goes back. vk_menu_hit.h has the layout.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cmath>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#ifdef _WIN32
#include <io.h>       // (_commit: the options file on the disk before it replaces the old one)
#else
#include <unistd.h>   // (fsync)
#endif

#include "vk_paths.h"
#include "vk_menu.h"
#include "vk_menu_hit.h"
#include "vk_plugin_ui.h"
#include "vk_work.h"   // (after the others: counts the commands that do GPU work, for full_barrier)
#ifdef _WIN32
// (W10) the embedded serif as bytes: GDI has no face by that name until it is registered (the posix shim loads the same
// bytes itself); by path, because host/posix is not on the Windows include list (its windows.h is the shim)
#include "../../host/posix/menu_font_serif.h"
#endif
#include "../../host/swkbd_text.h"

#ifdef _WIN32
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>   // (GetProcAddress, for the host's exports)
#elif defined(__linux__)
#include <dlfcn.h>     // (dlsym, for the same)
#endif
/* (UC7) host/uw_defaults.c resolves the ultrawide mode; this module asks the executable for it by name
   (scripts/build.py exports hos_uw_*): no export, no row value, and the row keeps its parsed value. */
typedef int (*UwModeFn)(void);
static UwModeFn uw_exe_fn(const char *name) {
#ifdef _WIN32
    return (UwModeFn)(void *)GetProcAddress(GetModuleHandleW(nullptr), name);
#elif defined(__linux__)
    return (UwModeFn)dlsym(RTLD_DEFAULT, name);
#else
    (void)name;
    return nullptr;
#endif
}
static int uw_ini_row(int fallback) { static const UwModeFn f = uw_exe_fn("hos_uw_ini_mode"); return f ? f() : fallback; }
static int uw_effective(void) { static const UwModeFn f = uw_exe_fn("hos_uw_effective_mode"); return f ? f() : -1; }

#ifndef AFTERGLOW_VERSION   // (nx2/build.py gives it to this file: nx2/version.py)
#define AFTERGLOW_VERSION "unknown"
#endif

namespace agvk {
HWND app_window();

// ---- (M1b) the byte order of a destination image: a menu bitmap is a 32-bit DIB (B,G,R,0), a staging copy converts
// nothing, so the order is decided per destination (the swapchain's B8G8R8A8 or R8G8B8A8, the shot's R8G8B8A8) ----
const char* swap_format_name(VkFormat f) {
    switch (f) {
    case VK_FORMAT_B8G8R8A8_UNORM: return "B8G8R8A8_UNORM";
    case VK_FORMAT_B8G8R8A8_SRGB: return "B8G8R8A8_SRGB";
    case VK_FORMAT_R8G8B8A8_UNORM: return "R8G8B8A8_UNORM";
    case VK_FORMAT_R8G8B8A8_SRGB: return "R8G8B8A8_SRGB";
    default: return "not an 8-bit RGBA format";
    }
}
bool swap_format_rgba(VkFormat f) {
    return f != VK_FORMAT_B8G8R8A8_UNORM && f != VK_FORMAT_B8G8R8A8_SRGB;
}

Options opts;

namespace {

enum MenuTab {
    TAB_GRAPHICS = 0,
    TAB_GAMEPLAY = 1,
    TAB_CONTROLS = 2,
    TAB_ONLINE = 3,
    TAB_PLUGIN = 4,   // (a plugin's settings pages, vk_plugin_ui.h: shown while one that has them is installed)
    TAB_COUNT = 5
};

struct Row {
    MenuTab tab = TAB_COUNT;   // (TAB_COUNT: hidden)
    const char* name = "";
    int* value;
    int lo, hi, step;
    const char* (*text)(int v);
    const char* help = "";   // (shown under the list while the row is selected)
    const char* key;    // (afterglow: the ini's key, when it is not the name: the fx_ rows, host/gparam_fx_cache.c)
    const int* needs = nullptr;   // (M3b) the value this row cannot act without: 0 draws it dimmed and its keys do nothing
    char* typed = nullptr;        // a typed text of kTypedMax bytes instead of a value (the Online tab)
    bool check = false;           // the Check server row: Enter asks the host
    const struct PlugRow* plug = nullptr;   // a plugin's setting (TAB_PLUGIN): it keeps the value, not the ini
};
/// A plugin's setting as the menu keeps it: the texts in the bytes this file draws
struct PlugRow {
    uint32_t kind = 0, flags = 0, id = 0;   // (kind 0: the way back to the page before)
    int value = 0;
    std::string name, text, help, url;
    std::vector<std::string> choices;
    bool operator==(const PlugRow&) const = default;
};
/// The Online tab's settings, as the ini has them (host/nn_online.h reads them at the game's start)
constexpr size_t kTypedMax = 512;   // (the host's own limit for one)
int online_on = 0;
char online_door[kTypedMax], online_ca[kTypedMax], online_ticket[kTypedMax], online_pass[kTypedMax];
/// (M3b) a row that cannot act yet (Frame pacing with Frame generation off). Its value is kept: it acts again when the
/// row it needs is on. The help line says what it needs, so a second wired row needs its own reason here.
bool row_off(const Row& r) { return r.plug ? (r.plug->flags & PLUGIN_MENU_DISABLED) != 0 : r.needs && !*r.needs; }
const char* tx_framegen(int v) {
    static const char* t[] = {"Off", "", "2x", "3x", "4x", "5x", "6x", "7x", "8x"};
    return t[v];
}
const char* tx_onoff(int v) { return v ? "On" : "Off"; }
const char* tx_mousecam(int v) { return v ? "Native" : "As the stick"; }
const char* tx_sens(int v) {
    static char b[12];
    snprintf(b, sizeof b, "%.2f", v / 100.0);
    return b;
}
const char* tx_upscale(int v) {
    static const char* t[] = {"Off", "Catmull-Rom", "Lanczos"};
    if ((unsigned)v >= sizeof t / sizeof t[0]) return t[0];   // (a setting past the row: the label, not the next bytes)
    return t[v];
}
const char* tx_percent(int v) {
    static char b[8];
    snprintf(b, sizeof b, "%d%%", v);
    return b;
}
// (afterglow) the Render resolution row: the ini keeps the height (render_height), which host/hos_render_pct.c reads
constexpr int kRenderHeights[4] = {0, 1080, 1440, 2160};
const char* tx_render_res(int v) {
    static const char* t[] = {"Render scale", "1920x1080", "2560x1440", "3840x2160 (4K)"};
    return (unsigned)v < 4 ? t[v] : t[0];
}
const char* tx_window_mode(int v) {
    static const char* t[] = {"Windowed", "Borderless fullscreen", "Exclusive fullscreen"};
    return (unsigned)v < 3 ? t[v] : t[0];
}
const char* tx_window_size(int v) {
    static const char* t[] = {"1280x720 default", "1920x1080", "2560x1440", "3840x2160"};
    return (unsigned)v < 4 ? t[v] : t[0];
}
const char* tx_present_mode(int v) {
    static const char* t[] = {"Auto (mailbox)", "VSync (FIFO)", "Uncapped (immediate)"};
    return (unsigned)v < 3 ? t[v] : t[0];
}
const char* tx_speed(int v) { return v ? "Real time" : "Per frame"; }
/// (M4b) HOS_LIVE_HANDHELD=1: the Handheld profile row applies while the game runs, so it does not say (restart)
static bool handheld_live_knob() {
    static const bool on = getenv("HOS_LIVE_HANDHELD") && atoi(getenv("HOS_LIVE_HANDHELD")) != 0;
    return on;
}
const char* tx_handheld(int v) {
    if (handheld_live_knob()) return v ? "On" : "Off";
    return v ? "On (restart)" : "Off (restart)";
}
const char* tx_ultrawide(int v) {
    /* 1 re-anchors the in-game HUD on the wide canvas, 2 keeps it and the menus in a centred 16:9 band, -1 is Auto. */
    static const char* t[] = {"Off (16:9, restart)", "Wide UI (restart)", "16:9 UI (restart)"};
    if (v < 0) {
        const int m = uw_effective();   /* (the host did not export it: say Auto and nothing more) */
        return m < 0 ? "Auto" : m == 1 ? "Auto (Wide UI)" : m >= 2 ? "Auto (16:9 UI)" : "Auto (Off, restart)";
    }
    return (unsigned)v < 3 ? t[v] : t[0];
}
int gpu_device_at_start = 0;   // (the row's value the game started with: menu_set_gpu_count)
const char* tx_gpu(int v) {
    static char buf[300];
    const int idx = v - 1;
    if (v <= 0) snprintf(buf, sizeof buf, "Auto");
    else if (idx < (int)gpu_device_names.size()) snprintf(buf, sizeof buf, "%d: %s", idx, gpu_device_names[idx].c_str());
    else snprintf(buf, sizeof buf, "%d: Device %d", idx, idx);
    // (a GPU other than the one in use: it takes a restart, said where the choice is, as Handheld and Ultrawide say it.
    // The whole name shows: the selected row slides through it, see marquee_pos)
    if (v != gpu_device_at_start) strncat(buf, " (restart)", sizeof buf - strlen(buf) - 1);
    return buf;
}
const char* tx_pad_layout(int v);
const char* tx_pad_type(int v);
const char* tx_robust(int v) {
    // (M4b) a device with VK_EXT_pipeline_robustness: the row applies while the game runs (RX_VK_LIVE_ROBUST=0 restarts)
    static const char* live[] = {"Auto", "Off", "On"};
    static const char* restart[] = {"Auto (restart)", "Off (restart)", "On (restart)"};
    const char** t = robust_live() ? live : restart;
    return (unsigned)v < 3 ? t[v] : t[0];
}
const char* tx_preset(int v) {
    static const char* t[] = {"Custom", "Minimum (4GB)", "Low (6GB)", "Balanced (8GB)", "High (12GB)", "Ultra (16GB+)"};
    return t[std::min(std::max(v, 0), 5)];
}
void sync_preset_budgets(int p) {
    switch (p) {
    case 1: opts.vram_mb = 2200;  opts.mirror_mb = 256;  break;
    case 2: opts.vram_mb = 3600;  opts.mirror_mb = 1280; break;
    case 3: opts.vram_mb = 4800;  opts.mirror_mb = 2048; break;
    case 4: opts.vram_mb = 7500;  opts.mirror_mb = 2048; break;
    case 5: opts.vram_mb = 11000; opts.mirror_mb = 3072; break;
    default: opts.vram_mb = 0;    opts.mirror_mb = 0;    break;
    }
}
// (M7) A preset sets only what a player sees change at once: the Handheld row it used to set is hidden (sync_row_tabs)
// and the mode it writes changes nothing a player sees, so no preset writes it.
void apply_preset(int p) {
    switch (p) {
    case 1: // Minimum (4GB VRAM / iGPU)
        opts.upscale = 2; opts.sharpness = 50;
        opts.framegen = 2;   opts.pace = 1;    opts.realtime = 1;
        break;
    case 2: // Low (6GB VRAM)
        opts.upscale = 2; opts.sharpness = 35;
        opts.framegen = 2;   opts.pace = 1;    opts.realtime = 1;
        break;
    case 3: // Balanced (8GB VRAM)
        opts.upscale = 1; opts.sharpness = 25;
        opts.framegen = 2;   opts.pace = 1;    opts.realtime = 1;
        break;
    case 4: // High (12GB VRAM)
        opts.upscale = 2; opts.sharpness = 30;
        opts.framegen = 2;   opts.pace = 1;    opts.realtime = 1;
        break;
    case 5: // Ultra (16GB+ VRAM)
        opts.upscale = 2; opts.sharpness = 40;
        opts.framegen = 3;   opts.pace = 1;    opts.realtime = 1;
        break;
    default:
        break;
    }
    sync_preset_budgets(p);
}

static const int fps_presets[8] = {0, 30, 60, 90, 120, 144, 165, 240};
static std::vector<int> fps_customs;
static int clamp_fps_hz(int hz) { return hz <= 0 ? 0 : (hz < 10 ? 10 : (hz > 500 ? 500 : hz)); }
static void remember_fps_custom(int hz) {
    if (hz <= 0) return;
    for (int p : fps_presets) if (p == hz) return;
    for (int c : fps_customs) if (c == hz) return;
    fps_customs.push_back(hz);
    std::sort(fps_customs.begin(), fps_customs.end());
}
static std::vector<int> fps_menu_list(void) {
    std::vector<int> out(fps_presets, fps_presets + 8);
    out.insert(out.end(), fps_customs.begin(), fps_customs.end());
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
}
const char* tx_fps_limit(int v) {
    static char b[16];
    if (v <= 0) return "Off";
    snprintf(b, sizeof b, "%d", v);
    return b;
}
void apply_reverb(void) { if (host && host->set_no_reverb) host->set_no_reverb(!opts.reverb); }
void apply_fps_limit(void) {
    if (host && host->set_fps_limit) host->set_fps_limit(clamp_fps_hz(opts.fps_limit));
}
// (afterglow) the display's own modes, largest first: the host lists them (HOS_DISPLAY_MODES, on by default), the row picks one and
// the ini keeps it as display_mode=WxH because that is what host/posix/display_sdl.c parses.
static int disp_modes[64][2];
static int disp_count = -1;
static bool disp_mode_known = false;   /* (afterglow) the ini named a mode that exists: only then is the key written back */
int display_mode_count(void) {
    if (disp_count < 0) {
        disp_count = (host && host->display_modes) ? host->display_modes(&disp_modes[0][0], 64) : 0;
        logf("vk: menu: %d display modes", disp_count);   // (M4a) the count the Resolution row's range comes from
    }
    return disp_count;
}
const char* tx_display_mode(int v) {
    static char b[32];
    const int n = display_mode_count();
    if (!n) return "Default";
    const int i = std::min(std::max(v, 0), n - 1);
    snprintf(b, sizeof b, "%dx%d", disp_modes[i][0], disp_modes[i][1]);
    return b;
}
void display_mode_from_ini(void);   /* (afterglow) defined below, ini_path() is there */
constexpr int kPlugRows = PLUGIN_MENU_MAX_ITEMS + 1;
Row rows[48 + kPlugRows] = {   // (the last kPlugRows are the plugin's: plug_load)
    // Graphics (15 rows show: Resolution and the fx_ rows stay off unless their knob is set)
    {TAB_GRAPHICS, "Quality preset", &opts.preset, 0, 5, 1, tx_preset,
     "Sets upscaling, sharpness, frame generation, frame pacing, game speed and the VRAM budget, for your GPU tier."},
    {TAB_GRAPHICS, "Window mode", &opts.window_mode, 0, 2, 1, tx_window_mode,
     "Windowed runs in a movable window. Borderless fills the monitor without borders. Exclusive allows mode changes."},
    {TAB_GRAPHICS, "Window size", &opts.window_size, 0, 3, 1, tx_window_size,
     "The size of the game's window in windowed mode. Applies after a restart."},
    {TAB_GRAPHICS, "GPU device", &opts.gpu_device, 0, 8, 1, tx_gpu,
     "Selects which graphics card Vulkan uses. Auto picks the best dedicated GPU. Applies after restart."},
    {TAB_GRAPHICS, "Frame generation", &opts.framegen, 0, 8, 1, tx_framegen,
     "Makes extra frames between the game's own (2x up to 8x), for smoother motion. Adds a little input delay, and fast motion or camera cuts "
     "can show artifacts."},
    {TAB_GRAPHICS, "Frame pacing", &opts.pace, 0, 1, 1, tx_onoff,
     "Shows each frame at an even interval instead of as soon as it is ready. Less stutter, at up to one frame of delay.",
     nullptr, &opts.framegen},
    {TAB_GRAPHICS, "Present mode", &opts.present_mode, 0, 2, 1, tx_present_mode,
     "Auto picks mailbox when available. VSync waits for the display. Uncapped presents frames immediately."},
    {TAB_GRAPHICS, "FPS limit", &opts.fps_limit, 0, 500, 1, tx_fps_limit,
     "The frame rate the game is paced at. Off leaves it uncapped; pick a preset or type any rate (10-500)."},
    {TAB_GRAPHICS, "Resolution", &opts.display_mode, 0, 63, 1, tx_display_mode,
     "The display mode the game runs in, from the display's own list. Applies after a restart."},
    {TAB_GRAPHICS, "Reverb", &opts.reverb, 0, 1, 1, tx_onoff,
     "The audio's reverb. Off leaves the dry signal only, for headphones or a quiet room. Applies at once."},
    {TAB_GRAPHICS, "Render resolution", &opts.render_res, 0, 3, 1, tx_render_res,
     "Internal render resolution (1080p, 1440p, or 4K), or Render scale to use the percentage below. Applies at once.",
     "render_height"},
    {TAB_GRAPHICS, "Render scale", &opts.render_pct, 25, 100, 5, tx_percent,
     "The internal resolution the game renders at, as a percentage of the game's own size. Applies at once."},
    {TAB_GRAPHICS, "Upscaling", &opts.upscale, 0, 2, 1, tx_upscale,
     "The filter that scales the picture to your window. Off is the plain copy. Catmull-Rom is sharper, Lanczos sharper still."},
    {TAB_GRAPHICS, "Sharpness", &opts.sharpness, 0, 100, 10, tx_percent,
     "Sharpens the picture as it goes to the window, with or without an upscaling filter. Too much shows halos around edges."},
    {TAB_GRAPHICS, "Handheld profile", &opts.handheld, 0, 1, 1, tx_handheld,
     "Runs the game as if the console were undocked: lower resolutions, lighter on the GPU. Applies after a restart."},
    {TAB_GRAPHICS, "Ultrawide", &opts.ultrawide, -1, 2, 1, tx_ultrawide,
     "Widens the camera to fill a screen wider than 16:9. Wide UI runs the in-game HUD on the wide canvas; "
     "16:9 UI keeps the HUD and menus in a centred 16:9 band. Auto follows the monitor. Applies after a restart."},
    {TAB_GRAPHICS, "Robust buffers", &opts.robust, 0, 2, 1, tx_robust,
     "Bounds-checked buffer reads: a read past a buffer's end is dropped instead of stopping the GPU. Auto is on, on every card; "
     "Off can be faster on some NVIDIA cards. Applies after restart."},

    // (afterglow) the four effect keys of the gparam cache (host/gparam_fx_cache.c): 1 the game's own value, 0 off. The
    // cache is built at boot, so the pick is read then; HOS_GPARAM_FX shows them (sync_row_tabs)
    {TAB_GRAPHICS, "Vignette", &opts.fx_vignette, 0, 1, 1, tx_onoff,
     "The darkened corners of the picture. Off removes them. Applies after a restart.", "fx_vignette"},
    {TAB_GRAPHICS, "Chromatic aberration", &opts.fx_ca, 0, 1, 1, tx_onoff,
     "The colour fringing along the edges of the picture. Off removes it. Applies after a restart.", "fx_ca"},
    {TAB_GRAPHICS, "Depth of field", &opts.fx_dof, 0, 1, 1, tx_onoff,
     "The blur of what is far from where the camera looks. Off keeps the whole picture sharp. Applies after a restart.", "fx_dof"},
    {TAB_GRAPHICS, "Motion blur", &opts.fx_motion_blur, 0, 1, 1, tx_onoff,
     "The blur that trails fast motion, as in a pan. Off keeps fast motion sharp. Applies after a restart.", "fx_motion_blur"},

    // Gameplay (2 rows)
    {TAB_GAMEPLAY, "FPS counter", &opts.show_fps, 0, 1, 1, tx_onoff,
     "Shows frames per second in the top right corner. With frame generation on, it also shows the game's own rate."},
    {TAB_GAMEPLAY, "Game speed", &opts.realtime, 0, 1, 1, tx_speed,
     "Per frame: the game slows down whenever it runs below 60 fps. Real time: it keeps normal speed down to 15 fps by taking "
     "longer steps."},

    // Controls (9 rows)
    {TAB_CONTROLS, "Controller in background", &opts.pad_background, 0, 1, 1, tx_onoff,
     "On: the controller keeps playing the game while another window has the focus, for streaming or playing beside other "
     "apps. The keyboard and mouse still need the game's window."},
    {TAB_CONTROLS, "Mouse camera", &opts.mouse_native, 0, 1, 1, tx_mousecam,
     "Native: the captured mouse turns the camera itself, one to one, as in a PC game. As the stick: the mouse stands in for "
     "the right stick, with its curve and top speed."},
    {TAB_CONTROLS, "Mouse sensitivity", &opts.mouse_sens, 10, 500, 10, tx_sens,
     "How far the camera turns for a given mouse movement, for either Mouse camera. At 1.00 native look turns a tenth of a "
     "degree a count. The - and = keys change it in the game too."},
    {TAB_CONTROLS, "Invert mouse vertical", &opts.mouse_invert, 0, 1, 1, tx_onoff,
     "Swaps up and down for the mouse: moving it forward tilts the camera down."},
    {TAB_CONTROLS, "Invert camera X", &opts.invert_cam_x, 0, 1, 1, tx_onoff,
     "Inverts horizontal look (left/right) on the right analog stick."},
    {TAB_CONTROLS, "Invert camera Y", &opts.invert_cam_y, 0, 1, 1, tx_onoff,
     "Inverts vertical look (up/down) on the right analog stick."},
    {TAB_CONTROLS, "Layout preset", &opts.pad_layout, 0, 3, 1, tx_pad_layout,
     "Nintendo (default Switch order), Xbox / PC (A for action/talk), or Swap Face. Individual bindings switch this to Custom."},
    {TAB_CONTROLS, "Controller type", &opts.pad_type, 0, 3, 1, tx_pad_type,
     "Which pad the button hints are drawn for. Auto follows the controller: an Xbox pad's letters, a PlayStation's shapes, "
     "a Switch's letters where that pad puts them. Pick a family by hand to see another pad's marks."},
    {TAB_CONTROLS, "Controls", nullptr, 0, 0, 0, nullptr,   // (afterglow: opens its page)
     "Which gamepad button and which keys press each of the Switch's buttons."},

    // Online (6 rows): host/nn_online.c reads the keys
    {TAB_ONLINE, "Online", &online_on, 0, 1, 1, tx_onoff,
     "On: the game signs in to the server below. Off: it stays on the built-in offline server. Applies after a restart.", "online"},
    {TAB_ONLINE, "Server", nullptr, 0, 0, 0, nullptr,
     "The server's address and port, like 127.0.0.1:18443. Empty: this PC. Applies after a restart.", "online_frontdoor", nullptr,
     online_door},
    {TAB_ONLINE, "Server CA", nullptr, 0, 0, 0, nullptr,
     "The path of the server's certificate file, ca.der. Applies after a restart.", "online_ca", nullptr, online_ca},
    {TAB_ONLINE, "Ticket file", nullptr, 0, 0, 0, nullptr,
     "The path of the file with your console ticket, if the server wants one. Applies after a restart.", "online_console", nullptr,
     online_ticket},
    {TAB_ONLINE, "Pass file", nullptr, 0, 0, 0, nullptr,
     "The path of the file with your pass, which makes your player identity. Applies after a restart.", "online_pass", nullptr,
     online_pass},
    {TAB_ONLINE, "Check server", nullptr, 0, 0, 0, nullptr,
     "Connects once with the settings above, and says whether a server for this game answers and takes them.", nullptr, nullptr, nullptr,
     true},
};
constexpr int kRows = sizeof rows / sizeof rows[0], kPlugFirst = kRows - kPlugRows;
constexpr int kMenuWidth = menu_hit::kWidth;   // (at a scale of 1: 720 lines)

int cur_tab = TAB_GRAPHICS;
int tab_selected[TAB_COUNT] = {};

bool plug_tab = false;   // (a plugin with settings pages is there)
std::string plug_title;  // (its own name for them: the tab's)
/// The tabs shown: a plugin's comes last
int tabs_shown() { return plug_tab ? TAB_COUNT : TAB_PLUGIN; }
const char* tab_title(int t) {
    static const char* const own[TAB_PLUGIN] = {"GRAPHICS", "GAMEPLAY", "CONTROLS", "ONLINE"};
    return t < TAB_PLUGIN ? own[t] : plug_title.c_str();
}
int tab_row_count(int t) {
    int c = 0;
    for (int i = 0; i < kRows; i++) if (rows[i].tab == (MenuTab)t) c++;
    return c;
}
/// The most rows a tab has: the menu keeps that height whichever tab is shown
int max_tab_rows() {
    int most = 0;
    for (int t = 0; t < TAB_COUNT; t++) most = std::max(most, tab_row_count(t));
    return most;
}

int tab_row_to_global(int t, int local_idx) {
    int count = 0;
    for (int i = 0; i < kRows; i++) {
        if (rows[i].tab == (MenuTab)t) {
            if (count == local_idx) return i;
            count++;
        }
    }
    return 0;
}

std::atomic<bool> open_now{false};
std::atomic<bool> swkbd_ui{false};   // the software keyboard overlay owns the screen and input
bool menu_refresh = false;
// (a value too long for its row, a GPU's name: the selected row's slides through it, a character a step, resting at
// each end; the other rows end it with "...". paint_menu says how far it can slide, menu_tick moves it)
int marquee_pos = 0, marquee_max = 0;
int64_t marquee_next = 0;
constexpr int64_t kMarqueeStep = 150000000LL, kMarqueeRest = 1200000000LL;   // (ns)
// (afterglow) the mouse (menu_tick): the tab strip's part under the cursor (a tab, TAB_COUNT the previous, TAB_COUNT + 1 the
// next; -1 none); paint_menu's record of each shown row's value's left edge (as with its arrows, whether shown or not) and of the
// rows a slider's track was drawn on; the slider held with the left button (its row in the tab, -1 none)
int hover_tab = -1;
bool last_pad = false;   // (M1) the last input was the pad: the hint line shows its buttons
int row_value_l[kRows];
bool row_slider[kRows];
int drag_row = -1;
bool mouse_read = false;   // (the menu has read the mouse since it opened)
// (the options page's record of each shown row's value's left edge: the menu's width, none)
int list_value_l[24];
bool is_slider(const Row& r) { return r.plug ? r.plug->kind == PLUGIN_MENU_SLIDER : r.value == &opts.sharpness || r.value == &opts.mouse_sens; }
std::string ini_path() { return ini_read_path(); }
const char* ini_key(const Row& r) {
    if (r.key) return r.key;   // (afterglow) a row whose key is not its name: the fx_ ones keep the host's names
    static char k[32];
    if (r.value == &opts.render_pct) return "render_pct";   /* (E23c) the key host/hos_render_pct.c reads, and the
                                                               percentage the row's steps are, so the name is not used */
    size_t n = 0;
    for (const char* p = r.name; *p && n + 1 < sizeof k; p++) k[n++] = *p == ' ' ? '_' : (char)tolower(*p);
    k[n] = 0;
    return k;
}
// (afterglow) the ini's display_mode=WxH -> the row's index, so the menu opens on the mode in force
void display_mode_from_ini(void) {
    const int n = display_mode_count();
    if (!n) return;
    std::string path = ini_path();   /* (ini_path is defined below the rows) */
    if (FILE* f = fopen(path.c_str(), "r")) {
        char line[256];
        while (fgets(line, sizeof line, f))
            if (!strncmp(line, "display_mode=", 13)) {
                int w = 0, h = 0;
                if (sscanf(line + 13, "%dx%d", &w, &h) == 2)
                    for (int i = 0; i < n; i++)
                        if (disp_modes[i][0] == w && disp_modes[i][1] == h) { opts.display_mode = i; disp_mode_known = true; }
                break;
            }
        fclose(f);
    }
}
// (afterglow) the controls, kept by the host (host/nn_hid.c reads them back from here): pad_<button>, key_<button>
const char* const bind_names[HOS_KEY_N] = {"a", "b", "x", "y", "ls", "rs", "l", "r", "zl", "zr", "plus", "minus",
                                           "left", "up", "right", "down", "move_up", "move_down", "move_left",
                                           "move_right", "cam_up", "cam_down", "cam_left", "cam_right"};
bool can_bind() { return host && host->binding && host->bind && host->pad_raw; }
const char* tx_pad_layout(int v) {
    static const char* t[] = {"Nintendo (Def)", "Xbox / PC", "Swap Face", "Custom"};
    return t[std::min(std::max(v, 0), 3)];
}
int pad_family_now(void);   /* (U13) below, beside the glyphs: the pad the prompts are drawn for */
const char* tx_pad_type(int v) {
    static const char* t[] = {"Xbox / PC", "PlayStation", "Switch"};
    if (v >= 1 && v <= 3) return t[v - 1];
    static char b[24];
    const int f = pad_family_now();
    snprintf(b, sizeof b, "Auto (%s)", f == HOS_PAD_FAMILY_PLAYSTATION ? "PlayStation"
                                  : f == HOS_PAD_FAMILY_SWITCH ? "Switch" : "Xbox");
    return b;
}
void apply_pad_layout(int layout) {
    if (!can_bind()) return;
    if (layout == 0) { // Nintendo (Default: Bottom=B, Right=A, Top=X, Left=Y)
        host->bind(HOS_BIND_PAD, HOS_SW_A, 0, HOS_PAD_EAST);
        host->bind(HOS_BIND_PAD, HOS_SW_B, 0, HOS_PAD_SOUTH);
        host->bind(HOS_BIND_PAD, HOS_SW_X, 0, HOS_PAD_NORTH);
        host->bind(HOS_BIND_PAD, HOS_SW_Y, 0, HOS_PAD_WEST);
    } else if (layout == 1) { // Xbox / PC Standard (Bottom=A, Right=B, Left=X, Top=Y)
        host->bind(HOS_BIND_PAD, HOS_SW_A, 0, HOS_PAD_SOUTH);
        host->bind(HOS_BIND_PAD, HOS_SW_B, 0, HOS_PAD_EAST);
        host->bind(HOS_BIND_PAD, HOS_SW_X, 0, HOS_PAD_WEST);
        host->bind(HOS_BIND_PAD, HOS_SW_Y, 0, HOS_PAD_NORTH);
    } else if (layout == 2) { // Swap Face Buttons (Bottom=A, Right=B, Top=X, Left=Y)
        host->bind(HOS_BIND_PAD, HOS_SW_A, 0, HOS_PAD_SOUTH);
        host->bind(HOS_BIND_PAD, HOS_SW_B, 0, HOS_PAD_EAST);
        host->bind(HOS_BIND_PAD, HOS_SW_X, 0, HOS_PAD_NORTH);
        host->bind(HOS_BIND_PAD, HOS_SW_Y, 0, HOS_PAD_WEST);
    }
}
int detect_pad_layout() {
    if (!can_bind()) return opts.pad_layout;
    const int a = host->binding(HOS_BIND_PAD, HOS_SW_A, 0);
    const int b = host->binding(HOS_BIND_PAD, HOS_SW_B, 0);
    const int x = host->binding(HOS_BIND_PAD, HOS_SW_X, 0);
    const int y = host->binding(HOS_BIND_PAD, HOS_SW_Y, 0);
    if (a == HOS_PAD_EAST && b == HOS_PAD_SOUTH && x == HOS_PAD_NORTH && y == HOS_PAD_WEST) return 0;
    if (a == HOS_PAD_SOUTH && b == HOS_PAD_EAST && x == HOS_PAD_WEST && y == HOS_PAD_NORTH) return 1;
    if (a == HOS_PAD_SOUTH && b == HOS_PAD_EAST && x == HOS_PAD_NORTH && y == HOS_PAD_WEST) return 2;
    return 3;
}
// (afterglow) the rows that only exist under a knob: a hidden row sits in no tab, so the ini never sees it
/// (T86) on by default: the knob's row is off only when it is set non-empty to 0 (HOS_...=0)
bool opt_default_on(const char* name) {
    const char* e = getenv(name);
    return !e || !*e || atoi(e) != 0;
}
// (M4a) the Window size row (and the Resolution row, when HOS_DISPLAY_MODES lists the modes) resizes the window at
// once, not at the next start; (T86) on by default, HOS_LIVE_RESIZE=0 turns that off.
static bool live_resize() {
    static int on = -1;
    if (on < 0) on = opt_default_on("HOS_LIVE_RESIZE");
    return on != 0;
}
/// (M4c) on only when the environment sets it, off by default: HOS_HANDHELD_OPT shows the Handheld profile row
bool opt_on(const char* name) {
    const char* e = getenv(name);
    return e && atoi(e) != 0;
}
// Matches host/hos_render_pct.c hos_render_max_h(): explicit HOS_RENDER_MAX_H=<1082..2160>,
// or auto-enabled to 2160 when the ini already had render_height > 1080 at boot (HOS_RENDER_MAX_H=0 opts out).
int render_max_h() {
    static const int v = [] {
        const char* e = getenv("HOS_RENDER_MAX_H");
        if (e) {
            int h = atoi(e) & ~1;
            return (h > 1080 && h <= 2160) ? h : 0;
        }
        int ih = 0;
        if (FILE* f = fopen(ini_path().c_str(), "r")) {
            char line[128];
            while (fgets(line, sizeof line, f))
                if (!strncmp(line, "render_height=", 14)) ih = atoi(line + 14);
            fclose(f);
        }
        return (ih > 1080 && ih <= 2160) ? 2160 : 0;
    }();
    return v;
}
bool render_res_disabled() {
    const char* e = getenv("HOS_RENDER_MAX_H");
    return e != nullptr && render_max_h() == 0;
}
void sync_row_tabs(void) {
    for (Row& r : rows) if (r.value == &opts.fps_limit) r.tab = opt_default_on("HOS_FPS_LIMIT_OPT") ? TAB_GRAPHICS : (MenuTab)TAB_COUNT;
    for (Row& r : rows) if (r.value == &opts.reverb) r.tab = opt_default_on("HOS_REVERB_OPT") ? TAB_GRAPHICS : (MenuTab)TAB_COUNT;
    // (M4c) the Handheld profile row is hidden unless HOS_HANDHELD_OPT=1: this game renders the same size docked and
    // handheld (its size table is 30/30 and nothing reads the mode it sets), so the row changes nothing a player sees
    for (Row& r : rows) if (r.value == &opts.handheld) r.tab = opt_on("HOS_HANDHELD_OPT") ? TAB_GRAPHICS : (MenuTab)TAB_COUNT;
    // (afterglow) the effect rows show unless HOS_GPARAM_FX=0 turns the cache they feed off
    for (Row& r : rows) if (r.value == &opts.fx_vignette || r.value == &opts.fx_ca || r.value == &opts.fx_dof ||
                            r.value == &opts.fx_motion_blur)
        r.tab = opt_default_on("HOS_GPARAM_FX") ? TAB_GRAPHICS : (MenuTab)TAB_COUNT;
    // (afterglow) the Render resolution row is visible unless HOS_RENDER_MAX_H is explicitly set out of range (e.g. 0).
    // With targets above 1080p allocated at boot, switching is live; otherwise above 1080p applies after a restart.
    for (Row& r : rows) if (r.value == &opts.render_res) {
        if (render_res_disabled()) {
            r.tab = (MenuTab)TAB_COUNT;
        } else {
            r.tab = TAB_GRAPHICS;
            const int mh = render_max_h();
            if (mh > 1080) {
                r.hi = mh >= 2160 ? 3 : mh >= 1440 ? 2 : 1;
                r.help = "Internal render resolution (1080p, 1440p, or 4K), or Render scale to use the percentage below. Applies at once.";
            } else {
                r.hi = 3;
                r.help = "Internal render resolution (1080p, 1440p, or 4K). Above 1080p applies after a restart, then switches live.";
            }
        }
    }
    // (afterglow) the Resolution row shows unless HOS_DISPLAY_MODES=0, and its range is the modes that exist
    for (Row& r : rows) if (r.value == &opts.display_mode) {
        r.tab = opt_default_on("HOS_DISPLAY_MODES") ? TAB_GRAPHICS : (MenuTab)TAB_COUNT;
        r.hi = std::max(display_mode_count() - 1, 0);
    }
    // (M4a) the two size rows say when they apply, as the row that applies them reads it
    if (live_resize()) for (Row& r : rows) {
        if (r.value == &opts.window_size) r.help = "The size of the game's window in windowed mode. Applies at once.";
        if (r.value == &opts.display_mode)
            r.help = "The display mode the game runs in, from the display's own list. Applies at once.";
    }
}
// (afterglow) HOS_OPTIONS_ATOMIC=1: the ini is written to <ini>.tmp and replaces the old one only once written whole,
// so a crash or a full disk mid-save keeps the old settings (off: written in place, as before)
bool options_atomic() {
    static const bool on = getenv("HOS_OPTIONS_ATOMIC") && atoi(getenv("HOS_OPTIONS_ATOMIC")) != 0;
    return on;
}
// (the .tmp on the disk before the rename: after a power cut the ini is the old one or the new one, never empty)
bool sync_to_disk(FILE* f) {
#ifdef _WIN32
    return _commit(_fileno(f)) == 0;
#else
    return fsync(fileno(f)) == 0;
#endif
}
// A key this save() writes itself; any other line of the ini (knob-hidden rows, kbm_prompts, a launcher's) is kept
bool save_owns(const char* key) {
    if (!strcmp(key, "options_version") || !strcmp(key, "render_scale") || !strcmp(key, "fps_limit")) return true;
    if (can_bind() && (!strncmp(key, "pad_", 4) || !strncmp(key, "key_", 4))) return true;
    if (!strcmp(key, "display_mode")) return display_mode_count() > 0 && disp_mode_known && opt_default_on("HOS_DISPLAY_MODES");
    for (const Row& r : rows)
        if ((r.value || r.typed) && !r.plug && r.tab < TAB_COUNT && r.value != &opts.display_mode && !strcmp(key, ini_key(r))) return true;
    return false;
}
void save() {
    apply_fps_limit();   /* (afterglow) the ini's FPS limit reaches the host's pacing */
    sync_row_tabs();
    apply_reverb();
    // (M4a) the ini's WxH is not read back here once the row knows its mode: doing so put the row back on the ini's
    // mode inside every save(), so a pick never survived it (f9bb5 run6). A mode list that arrives late still lands.
    if (!disp_mode_known) display_mode_from_ini();
    std::string kept;   // (the lines save_owns says are not this save's, as they were)
    if (FILE* f = fopen(ini_path().c_str(), "r")) {
        char line[1024];
        while (fgets(line, sizeof line, f)) {
            const char* eq = strchr(line, '=');
            if (!eq || save_owns(std::string(line, (size_t)(eq - line)).c_str())) continue;
            kept += line;
            if (kept.back() != '\n') kept += '\n';
        }
        fclose(f);
    }
    const std::string path = ini_write_path(), tmp = path + ".tmp";
    if (FILE* f = fopen((options_atomic() ? tmp : path).c_str(), "w")) {
        for (const Row& r : rows) {
            if (r.plug || (r.tab >= TAB_COUNT && r.value != &opts.fps_limit)) continue;   // hidden rows stay out of the ini except migrated fps_limit
            if (r.value == &opts.ultrawide && *r.value < 0) continue;   /* Auto writes no key: an absent ultrawide= is Auto */
            if (r.value == &opts.display_mode) {   /* (afterglow) the host parses WxH; written only for a known mode,
                                                      so a menu save never invents one (index 0 is the largest) */
                const int n = display_mode_count(), i = std::min(std::max(opts.display_mode, 0), n > 0 ? n - 1 : 0);
                if (n > 0 && disp_mode_known && opt_default_on("HOS_DISPLAY_MODES")) fprintf(f, "display_mode=%dx%d\n", disp_modes[i][0], disp_modes[i][1]);
            } else if (r.value == &opts.render_res) {
                fprintf(f, "render_height=%d\n", kRenderHeights[std::min(std::max(opts.render_res, 0), 3)]);
            } else if (r.value == &online_on) {
                if (online_on) fputs("online=real\n", f);
            } else if (r.value) fprintf(f, "%s=%d\n", ini_key(r), *r.value);
            else if (r.typed && r.typed[0]) fprintf(f, "%s=%s\n", ini_key(r), r.typed);
        }
        // (2: game_speed below 2 was only ever the old default, see menu_init; 3: the mouse's buttons are bindings, see
        // host/nn_hid.c binds_load)
        fprintf(f, "options_version=6\n");
        fputs(kept.c_str(), f);
        for (int i = 0; i < HOS_KEY_N && can_bind(); i++) {   // (the keys-only controls, HOS_KEY_*, have no pad_ line)
            if (i < HOS_SW_N) fprintf(f, "pad_%s=%d\n", bind_names[i], host->binding(HOS_BIND_PAD, i, 0));
            fprintf(f, "key_%s=%d,%d\n", bind_names[i], host->binding(HOS_BIND_KEY, i, 0), host->binding(HOS_BIND_KEY, i, 1));
        }
        const bool whole = fflush(f) == 0 && !ferror(f) && (!options_atomic() || sync_to_disk(f));
        if (fclose(f) == 0 && whole && options_atomic()) {
            if (!MoveFileExA(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
                remove(tmp.c_str());
                if (host && host->log) host->log("menu: afterglow_options.ini.tmp could not replace afterglow_options.ini; the old options stay");
            }
        } else if (options_atomic()) {
            remove(tmp.c_str());
            if (host && host->log) host->log("menu: afterglow_options.ini was not written whole; the old options stay");
        }
    }
}

/// The Online tab's rows from the ini: at the start and at each opening (the launcher writes them too)
void online_from_ini() {
    online_on = 0;
    for (const Row& r : rows) if (r.typed && !r.plug) r.typed[0] = 0;
    FILE* f = fopen(ini_path().c_str(), "r");
    if (!f) return;
    char line[1024];
    while (fgets(line, sizeof line, f)) {
        size_t n = strcspn(line, "\r\n");
        while (n && (line[n - 1] == ' ' || line[n - 1] == '\t')) n--;
        line[n] = 0;
        char* eq = strchr(line, '=');
        if (!eq) continue;
        *eq = 0;
        if (!strcmp(line, "online")) online_on = !strcmp(eq + 1, "real");
        for (const Row& r : rows) if (r.typed && !r.plug && !strcmp(line, r.key)) snprintf(r.typed, kTypedMax, "%s", eq + 1);
    }
    fclose(f);
}

// ---- the Check server row: the host's hos_online_check on a thread, as it can take seconds ----
std::mutex check_mu;
int check_run = 0;          // (a changed setting moves it on: an older check's answer is dropped)
bool check_busy = false, check_ok = false, check_new = false;   // (new: an answer the menu has not drawn)
char check_msg[256] = "";   // ("" no answer yet)
void check_forget() {
    std::lock_guard lk(check_mu);
    check_run++, check_busy = false, check_msg[0] = 0;
}
void check_start() {
    std::lock_guard lk(check_mu);
    if (check_busy) return;
    if (!host || !host->online_check) {
        check_ok = false, snprintf(check_msg, sizeof check_msg, "This build cannot check a server.");
        return;
    }
    check_busy = true, check_msg[0] = 0;
    std::thread([run = ++check_run, door = std::string(online_door), ca = std::string(online_ca),
                 ticket = std::string(online_ticket), pass = std::string(online_pass)] {
        char msg[sizeof check_msg] = "";
        const bool ok = host->online_check(door.c_str(), ca.c_str(), ticket.c_str(), pass.c_str(), msg, sizeof msg) != 0;
        logf("menu: check server: %s", msg);
        std::lock_guard lk(check_mu);
        if (run != check_run) return;
        check_busy = false, check_ok = ok, check_new = true;
        memcpy(check_msg, msg, sizeof msg);
    }).detach();
}
const char* check_text() {
    std::lock_guard lk(check_mu);
    return check_busy ? "Checking..." : !check_msg[0] ? ">" : check_ok ? "Connected" : "Failed";
}

/// A row whose values are numbers (a percentage, a scale): its arrows stop at the ends, as the wheel does. A row whose
/// values are a list (a mode, a rate, a preset) goes round, as a list does.
bool is_number(const Row& r) {
    if (r.plug) return is_slider(r);
    return r.value == &opts.sharpness || r.value == &opts.render_pct || r.value == &opts.mouse_sens;
}
// (afterglow) a row that stops at its ends instead of going round: a number, and the Resolution row, whose hi is the
// count of the display's modes (sync_row_tabs): Right at the last mode leaves it there, as Left at the first does
bool stops_at_ends(const Row& r) { return is_number(r) || r.value == &opts.display_mode; }

// ---- a plugin's settings pages: read from the plugin when the menu opens, after a change, and twice a second (what they
// show can change on its own); a change goes to the plugin at once, which keeps it ----
PlugRow plug_rows[kPlugRows];
int plug_values[kPlugRows];
char plug_typed[kPlugRows][kTypedMax];
uint32_t plug_page = 0, plug_parent = 0;
int plug_came_from[8] = {};   // (the row each page was left on)
std::string plug_heading;     // (a page's own title; "" on the first page)
int plug_generation = 0;      // (the rows changed: their help is measured again)
/// UTF-8 as the bytes TextOutA takes
std::string plug_bytes(const char* t) {
    if (!t) return "";
#ifdef _WIN32
    wchar_t w[512];
    const int n = MultiByteToWideChar(CP_UTF8, 0, t, -1, w, 512);
    char a[1024];
    if (n > 0 && WideCharToMultiByte(CP_ACP, 0, w, n, a, sizeof a, nullptr, nullptr) > 0) return a;
#endif
    return t;
}
/// The plugin's page as rows; true when what is shown changed
bool plug_load() {
    PluginMenuPage p;
    if (!plugin_menu_page(plug_page, p) && !(plug_page && plugin_menu_page(plug_page = 0, p))) {
        const bool was = plug_tab;
        plug_tab = false;
        for (int i = 0; i < kPlugRows; i++) rows[kPlugFirst + i] = Row{};
        if (cur_tab == TAB_PLUGIN) cur_tab = TAB_GRAPHICS;
        return was;
    }
    bool changed = !plug_tab;
    plug_tab = true, plug_parent = p.parent;
    const std::string title = plug_bytes(p.title);
    if (!plug_page) {
        std::string t = title;
        for (char& c : t) c = (char)toupper((unsigned char)c);
        changed |= t != plug_title;
        plug_title = t, plug_heading.clear();
    } else {
        changed |= title != plug_heading, plug_heading = title;
    }
    int n = 0;
    auto put = [&](PlugRow r, const PluginMenuItem* i) {
        Row row{};
        row.tab = TAB_PLUGIN;
        if (i && (r.kind == PLUGIN_MENU_CHOICE || r.kind == PLUGIN_MENU_SLIDER)) {
            plug_values[n] = i->value;
            row.value = &plug_values[n], row.lo = i->lo, row.hi = i->hi, row.step = std::max(i->step, 1);
        } else if (r.kind == PLUGIN_MENU_TEXT) {
            snprintf(plug_typed[n], kTypedMax, "%s", i->text ? i->text : "");
            row.typed = plug_typed[n], row.key = "";
        }
        if (!(plug_rows[n] == r) || rows[kPlugFirst + n].tab != TAB_PLUGIN) changed = true, plug_rows[n] = std::move(r);
        row.name = plug_rows[n].name.c_str(), row.help = plug_rows[n].help.c_str(), row.plug = &plug_rows[n];
        rows[kPlugFirst + n++] = row;
    };
    for (uint32_t k = 0; k < p.count && n < kPlugRows - 1; k++) {
        const PluginMenuItem& i = p.items[k];
        if (i.kind == PLUGIN_MENU_SIGNIN) continue;   // (a launcher's)
        PlugRow r;
        r.kind = i.kind, r.flags = i.flags, r.id = i.id, r.value = i.value;
        r.name = plug_bytes(i.name), r.text = plug_bytes(i.text), r.help = plug_bytes(i.help), r.url = i.url ? i.url : "";
        if (i.kind == PLUGIN_MENU_CHOICE && i.choices)
            for (int c = 0; c <= i.hi - i.lo && c < 256; c++) r.choices.push_back(plug_bytes(i.choices[c]));
        put(std::move(r), &i);
    }
    if (plug_page) {
        PlugRow back;
        back.value = (int)plug_parent, back.name = "Back", back.help = "Back to the page before, as Esc.";
        put(std::move(back), nullptr);
    }
    if (n == 0) {
        const bool was = plug_tab;
        plug_tab = false;
        for (int i = 0; i < kPlugRows; i++) rows[kPlugFirst + i] = Row{};
        if (cur_tab == TAB_PLUGIN) cur_tab = TAB_GRAPHICS;
        return was;
    }
    for (int i = n; i < kPlugRows; i++) {
        if (rows[kPlugFirst + i].tab == TAB_PLUGIN) changed = true;
        rows[kPlugFirst + i] = Row{};
    }
    int& sel = tab_selected[TAB_PLUGIN];
    sel = std::min(std::max(sel, 0), std::max(n - 1, 0));
    if (changed) plug_generation++;
    return changed;
}
void plug_open(uint32_t to) {
    plug_came_from[plug_page & 7] = tab_selected[TAB_PLUGIN];
    const bool back = to == plug_parent && plug_page;
    plug_page = to;
    tab_selected[TAB_PLUGIN] = back ? plug_came_from[to & 7] : 0;
    plug_load();
    logf("menu: page %s", plug_page ? plug_heading.c_str() : plug_title.c_str());
}
/// Enter, or a click, on a plugin's row that is no value
void plug_press(const Row& r) {
    const PlugRow p = *r.plug;
    if (p.flags & PLUGIN_MENU_DISABLED) return;
    if (p.kind == PLUGIN_MENU_PAGE || !p.kind) plug_open((uint32_t)p.value);
    else if (p.kind == PLUGIN_MENU_LINK) plugin_menu_open_link(p.url.c_str());
    else if (p.kind == PLUGIN_MENU_ACTION) {
        logf("menu: %s", p.name.c_str());
        plugin_menu_change(p.id, 1, nullptr), plug_load();
    }
}
/// What a row's value reads as
std::string row_text(const Row& r) {
    if (r.plug) {
        if (r.plug->kind == PLUGIN_MENU_CHOICE) {
            const size_t i = (size_t)(*r.value - r.lo);
            return i < r.plug->choices.size() ? r.plug->choices[i] : r.plug->text;
        }
        if (r.typed) return r.typed[0] ? r.typed : "Not set";
        if (!r.plug->kind) return "<";
        return r.plug->text.empty() && r.plug->kind != PLUGIN_MENU_INFO ? ">" : r.plug->text;
    }
    return r.value ? r.text(*r.value) : r.check ? check_text() : r.typed && !r.typed[0] ? "Not set" : r.typed ? r.typed : ">";   // (">": a page)
}

/// A row's new value v, as the arrows set it (dir: 1 up, -1 down, for the rows that skip or wrap), saved unless !keep
/// (a slider's drag: saved once it is let go)
void set_row(Row& r, int v, int dir, bool keep = true) {
    if (row_off(r)) return;   /* (M3b) a row whose need is off changes nothing, by any input */
    if (r.plug) {
        const int nv = menu_hit::step_value(v, r.lo, r.hi, is_slider(r));
        if (!r.value || nv == *r.value) return;
        *r.value = nv;
        plugin_menu_change(r.plug->id, nv, nullptr);
        plug_load();
        logf("menu: set %s: %s", r.name, row_text(r).c_str());
        return;
    }
    const int before = r.value ? *r.value : 0;   // (M4b: the row's value as it was, for the log line at the end)
    if (r.value == &opts.display_mode) r.hi = std::max(display_mode_count() - 1, 0);   /* (the mode list can arrive late) */
    if (r.value == &opts.framegen && v == 1) v = dir > 0 ? 2 : 0;   // (off, 2x ... 8x)
    if (r.value == &opts.pad_layout) {
        if (v > 2) v = dir > 0 ? 0 : 2;
        if (v < 0) v = 2;
        *r.value = v;
        apply_pad_layout(*r.value);
    } else if (r.value == &opts.preset) {
        *r.value = v > r.hi ? r.lo : v < r.lo ? r.hi : v;
        apply_preset(*r.value);
    } else if (r.value == &opts.fps_limit) {
        int nv = clamp_fps_hz(v);
        if (dir != 0) {
            const std::vector<int> list = fps_menu_list();
            const int n = (int)list.size();
            int idx = 0;
            for (int i = 0; i < n; i++) if (list[i] == *r.value) { idx = i; break; }
            nv = list[(idx + dir + n) % n];
        }
        if (nv != *r.value) {
            *r.value = nv;
            opts.preset = 0;
            sync_preset_budgets(0);
        }
        remember_fps_custom(*r.value);
    } else {
        const int nv = menu_hit::step_value(v, r.lo, r.hi, stops_at_ends(r));
        if (nv != *r.value) {   // (an arrow past the end of a number leaves everything alone, the preset included)
            *r.value = nv;
            if (r.value != &opts.window_mode && r.value != &opts.window_size && r.value != &opts.present_mode &&
                r.value != &opts.show_fps && r.value != &opts.gpu_device &&
                r.value != &opts.invert_cam_x && r.value != &opts.invert_cam_y && r.value != &opts.mouse_native &&
                r.value != &opts.mouse_sens && r.value != &opts.mouse_invert && r.value != &online_on) {   // (the controls are not the preset's)
                opts.preset = 0; // Custom
                sync_preset_budgets(0);
            }
        }
    }
    if (r.value && *r.value != before) {   // (M4b: what a row was changed to, and from what; M7: the ini key it commits)
        logf("vk: menu: %s: %d -> %d", r.name, before, *r.value);
        logf("menu: set %s=%d", ini_key(r), *r.value);   /* (M7) one line per committed change, from the one place every
                                                            input (keys, pad, wheel, slider drag) goes through */
    }
    if (r.value == &opts.present_mode && dev.swap_extent.width && dev.swap_extent.height)
        dev.swap_resize.store((uint64_t)dev.swap_extent.width << 32 | dev.swap_extent.height, std::memory_order_release);
    // (M4a) the two size rows apply at once: the window is resized here, and its own pixel-size change remakes the
    // swapchain (display_sdl's HOS_SDL_EV_RESIZED), so the menu never names a size the surface does not have.
    if (live_resize() && (r.value == &opts.window_size || r.value == &opts.display_mode) && host && host->window_resize) {
        int w = 0, h = 0;
        if (r.value == &opts.window_size) {
            static const int sizes[4][2] = {{1280, 720}, {1920, 1080}, {2560, 1440}, {3840, 2160}};
            const int i = std::min(std::max(opts.window_size, 0), 3);
            w = sizes[i][0], h = sizes[i][1];
        } else if (const int n = display_mode_count()) {
            const int i = std::min(std::max(opts.display_mode, 0), n - 1);
            w = disp_modes[i][0], h = disp_modes[i][1];
        }
        if (w >= 64 && h >= 64) host->window_resize(w, h);
    }
    if (keep) save();
}

// ---- (afterglow) the Controls page: what presses each of the Switch's buttons, a gamepad input and up to two keys ----
struct Control {
    int button;   // HOS_SW_*, or HOS_KEY_* (keys only)
    const char* name;
};
const Control controls[] = {{HOS_SW_A, "A"}, {HOS_SW_B, "B"}, {HOS_SW_X, "X"}, {HOS_SW_Y, "Y"}, {HOS_SW_L, "L"},
                            {HOS_SW_R, "R"}, {HOS_SW_ZL, "ZL"}, {HOS_SW_ZR, "ZR"}, {HOS_SW_PLUS, "Plus"},
                            {HOS_SW_MINUS, "Minus"}, {HOS_SW_LS, "Left stick press"}, {HOS_SW_RS, "Right stick press"},
                            {HOS_SW_UP, "D-pad up"}, {HOS_SW_DOWN, "D-pad down"}, {HOS_SW_LEFT, "D-pad left"},
                            {HOS_SW_RIGHT, "D-pad right"}, {HOS_KEY_MOVE_UP, "Move forward"},
                            {HOS_KEY_MOVE_DOWN, "Move back"}, {HOS_KEY_MOVE_LEFT, "Move left"},
                            {HOS_KEY_MOVE_RIGHT, "Move right"}, {HOS_KEY_CAM_UP, "Camera up"},
                            {HOS_KEY_CAM_DOWN, "Camera down"}, {HOS_KEY_CAM_LEFT, "Camera left"},
                            {HOS_KEY_CAM_RIGHT, "Camera right"}};
constexpr int kControls = sizeof controls / sizeof controls[0];   // (then "Reset to defaults")
bool keys_only(int i) { return i < kControls && controls[i].button >= HOS_SW_N; }   // (no gamepad input for those)
const char* pad_name(int p) {
    static const char* t[HOS_PAD_N] = {"Bottom button", "Right button", "Left button", "Top button", "Select / Back",
                                       "Home", "Start", "Left stick press", "Right stick press", "L1 / LB", "R1 / RB",
                                       "D-pad up", "D-pad down", "D-pad left", "D-pad right", "L2 / LT", "R2 / RT"};
    return p >= 0 && p < HOS_PAD_N ? t[p] : "None";
}
const char* key_name(int vk) {
    static char b[16];
    if ((vk >= 'A' && vk <= 'Z') || (vk >= '0' && vk <= '9')) return b[0] = (char)vk, b[1] = 0, b;
    if (vk >= VK_F1 && vk <= VK_F12) return snprintf(b, sizeof b, "F%d", vk - VK_F1 + 1), b;
    if (vk >= VK_NUMPAD0 && vk <= VK_NUMPAD0 + 9) return snprintf(b, sizeof b, "Num %d", vk - VK_NUMPAD0), b;
    switch (vk) {
    case VK_SPACE: return "Space";
    case VK_SHIFT: return "Shift";
    case VK_CONTROL: return "Ctrl";
    case VK_MENU: return "Alt";
    case VK_TAB: return "Tab";
    case VK_RETURN: return "Enter";
    case VK_BACK: return "Backspace";
    case VK_CAPITAL: return "Caps Lock";
    case VK_UP: return "Up";
    case VK_DOWN: return "Down";
    case VK_LEFT: return "Left";
    case VK_RIGHT: return "Right";
    case VK_HOME: return "Home";
    case VK_END: return "End";
    case VK_PRIOR: return "Page Up";
    case VK_NEXT: return "Page Down";
    case VK_ADD: return "Num +";
    case VK_SUBTRACT: return "Num -";
    case VK_MULTIPLY: return "Num *";
    case VK_DIVIDE: return "Num /";
    case VK_DECIMAL: return "Num .";
    case VK_OEM_1: return ";";
    case VK_OEM_PLUS: return "=";
    case VK_OEM_COMMA: return ",";
    case VK_OEM_MINUS: return "-";
    case VK_OEM_PERIOD: return ".";
    case VK_OEM_2: return "/";
    case VK_OEM_3: return "`";
    case VK_OEM_4: return "[";
    case VK_OEM_5: return "\\";
    case VK_OEM_6: return "]";
    case VK_OEM_7: return "'";
    case VK_LBUTTON: return "Left click";
    case VK_RBUTTON: return "Right click";
    case VK_MBUTTON: return "Middle click";
    case 0x05: return "Mouse 4";   // (VK_XBUTTON1)
    case 0x06: return "Mouse 5";
    }
    return snprintf(b, sizeof b, "Key %d", vk), b;
}
// the keys a binding can take (Esc cancels, Insert and F1 are the menu's, Delete clears)
const std::vector<int>& bindable_keys() {
    static std::vector<int> k;
    if (k.empty()) {
        for (int c = 'A'; c <= 'Z'; c++) k.push_back(c);
        for (int c = '0'; c <= '9'; c++) k.push_back(c);
        for (int c = VK_F2; c <= VK_F12; c++) k.push_back(c);
        for (int c = VK_NUMPAD0; c <= VK_NUMPAD0 + 9; c++) k.push_back(c);
        for (int c : {VK_SPACE, VK_SHIFT, VK_CONTROL, VK_MENU, VK_TAB, VK_RETURN, VK_BACK, VK_CAPITAL, VK_UP, VK_DOWN,
                      VK_LEFT, VK_RIGHT, VK_HOME, VK_END, VK_PRIOR, VK_NEXT, VK_ADD, VK_SUBTRACT, VK_MULTIPLY,
                      VK_DIVIDE, VK_DECIMAL, VK_OEM_1, VK_OEM_PLUS, VK_OEM_COMMA, VK_OEM_MINUS, VK_OEM_PERIOD,
                      VK_OEM_2, VK_OEM_3, VK_OEM_4, VK_OEM_5, VK_OEM_6, VK_OEM_7, VK_LBUTTON, VK_RBUTTON, VK_MBUTTON,
                      0x05, 0x06})   // (the mouse's buttons too: they count while the mouse is captured)
            k.push_back(c);
    }
    return k;
}
int page = 0;          // 0 the options, 1 the controls
int csel = 0, ccol = 0;   // the controls' row (kControls: reset) and column (0 the gamepad, 1 the keyboard)
int listening = 0;     // waiting for the new input: 1 a gamepad's, 2 a key
bool listen_armed = false;   // (once what started it was let go)
int64_t listen_end = 0;
bool fps_edit = false, fps_drop = false, fps_replace = false;
char fps_buf[8] = {};
int fps_drop_sel = 0;
struct FpsDropRect { int x, y, w, h, item_h, pad, first, shown, count; bool valid; } fps_drop_rect = {};
Row* fps_row(void) {
    for (Row& r : rows) if (r.value == &opts.fps_limit && r.tab < TAB_COUNT) return &r;
    return nullptr;
}
bool fps_row_selected(void) {
    if (page != 0 || cur_tab != TAB_GRAPHICS) return false;
    const Row& r = rows[tab_row_to_global(cur_tab, tab_selected[cur_tab])];
    return r.value == &opts.fps_limit && !row_off(r);
}
void fps_commit_buf(bool keep) {
    if (!fps_edit) return;
    fps_edit = false;
    fps_replace = false;
    if (Row* r = fps_row()) {
        if (fps_buf[0]) set_row(*r, clamp_fps_hz(atoi(fps_buf)), 0, keep);
    }
    fps_buf[0] = 0;
}
void fps_start_edit(char first_digit) {
    fps_edit = true;
    fps_drop = false;
    if (first_digit) {
        fps_buf[0] = first_digit, fps_buf[1] = 0, fps_replace = false;
    } else {
        if (opts.fps_limit > 0) snprintf(fps_buf, sizeof fps_buf, "%d", opts.fps_limit);
        else fps_buf[0] = 0;
        fps_replace = true;
    }
}
void fps_handle_digit(int d) {
    if (!fps_edit) { fps_start_edit((char)('0' + d)); return; }
    if (fps_replace) { fps_buf[0] = (char)('0' + d), fps_buf[1] = 0, fps_replace = false; return; }
    const size_t n = strlen(fps_buf);
    if (n < 3) fps_buf[n] = (char)('0' + d), fps_buf[n + 1] = 0;
}
void fps_open_drop(void) {
    fps_commit_buf(true);
    fps_drop = !fps_drop;
    if (fps_drop) {
        const std::vector<int> list = fps_menu_list();
        fps_drop_sel = 0;
        for (int i = 0; i < (int)list.size(); i++) if (list[i] == opts.fps_limit) { fps_drop_sel = i; break; }
    }
}
// ---- a typed row being edited: Enter keeps the text, Esc drops it, Delete empties it ----
Row* edit_row = nullptr;
std::string edit_text;
/// What was typed since the last call (the host's, from the window's text events)
std::string typed_chars() {
    std::string out;
    while (const int c = host->typed_char()) if (c >= 0x20 && c != 0x7f) out += (char)c;
    return out;
}
void edit_begin(Row& r) {
    edit_row = &r, edit_text = r.typed;
    typed_chars();   // (what came before is not typed into it)
    PostMessageA(app_window(), WM_APP + 9, 1, 0);
}
void edit_end(bool keep) {
    if (!edit_row) return;
    Row& r = *edit_row;
    edit_row = nullptr;
    PostMessageA(app_window(), WM_APP + 9, 0, 0);
    const size_t a = edit_text.find_first_not_of(' '), b = edit_text.find_last_not_of(' ');
    const std::string t = a == std::string::npos ? "" : edit_text.substr(a, b - a + 1);
    if (!keep || t == r.typed) return;
    if (r.plug) {
        plugin_menu_change(r.plug->id, 0, t.c_str());
        plug_load();
        return;
    }
    snprintf(r.typed, kTypedMax, "%s", t.c_str());
    check_forget();
    logf("menu: set %s", r.key);   // (not its text: a path names the player's folders)
    save();
}
std::string keys_text(int button) {
    const int a = host->binding(HOS_BIND_KEY, button, 0), b = host->binding(HOS_BIND_KEY, button, 1);
    std::string t = a ? key_name(a) : "";
    if (b) t += std::string(a ? ", " : "") + key_name(b);
    return t.empty() ? "None" : t;
}

// ---- what is drawn: bitmaps of the menu and the counter, in the DIB's byte order (B,G,R,0: copy_over swaps them) ----
struct Bitmap {
    uint32_t w = 0, h = 0;
    std::vector<uint8_t> px;
    uint64_t version = 0;
    bool keyed = false;                   // (black is see-through: copied as the runs of pixels in between)
    std::vector<VkBufferImageCopy> runs;
};
Bitmap menu_bmp, fps_bmp;
std::mutex bmp_mu;
int scale_of(uint32_t h) { return std::max(1u, h / 720); }

void gdi_draw(Bitmap& out, uint32_t w, uint32_t h, void (*paint)(HDC, uint32_t, uint32_t, int), int scale) {
    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof bi.bmiHeader;
    bi.bmiHeader.biWidth = (LONG)w;
    bi.bmiHeader.biHeight = -(LONG)h;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    HDC dc = CreateCompatibleDC(nullptr);
    void* bits = nullptr;
    HBITMAP bmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!bmp) { DeleteDC(dc); return; }
    HGDIOBJ old = SelectObject(dc, bmp);
    paint(dc, w, h, scale);
    GdiFlush();
    if (const char* dir = &out == &menu_bmp ? getenv("RX_VK_MENU_DUMP") : nullptr) {   // (test runs: each drawing of the menu, as menu_<n>.bmp)
        static int n = 0;
        char path[1024];
        snprintf(path, sizeof path, "%s/menu_%03d.bmp", dir, n++);
        if (FILE* f = fopen(path, "wb")) {   // (the 14-byte file header and the 40-byte info header, little-endian: 32-bit, top-down)
            uint8_t hd[54] = {'B', 'M'};
            auto put = [&](int at, uint32_t v, int bytes) { for (int i = 0; i < bytes; i++) hd[at + i] = (uint8_t)(v >> (8 * i)); };
            put(2, 54 + w * h * 4, 4), put(10, 54, 4), put(14, 40, 4), put(18, w, 4), put(22, (uint32_t)-(int32_t)h, 4), put(26, 1, 2),
                put(28, 32, 2);
            fwrite(hd, 1, sizeof hd, f), fwrite(bits, 4, (size_t)w * h, f);
            fclose(f);
        }
    }
    // (the pixels stay in the DIB's own order, B,G,R,0: the dump above writes those bytes as they are, and copy_over swaps
    // them for an image that takes R,G,B,A. One order cannot serve the swapchain's image and the shot's image both)
    std::lock_guard lk(bmp_mu);
    out.w = w, out.h = h;
    out.px.assign((const uint8_t*)bits, (const uint8_t*)bits + (size_t)w * h * 4);
    if (out.keyed) {
        out.runs.clear();
        for (uint32_t y = 0; y < h; y++) {
            for (uint32_t x = 0; x < w;) {
                const uint8_t* p = out.px.data() + ((size_t)y * w + x) * 4;
                if (!(p[0] | p[1] | p[2])) { x++; continue; }
                uint32_t e = x + 1;
                for (; e < w; e++) {
                    const uint8_t* q = out.px.data() + ((size_t)y * w + e) * 4;
                    if (!(q[0] | q[1] | q[2])) break;
                }
                VkBufferImageCopy c{};
                c.bufferOffset = ((uint64_t)y * w + x) * 4;
                c.bufferRowLength = w;
                c.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
                c.imageOffset = {(int32_t)x, (int32_t)y, 0};
                c.imageExtent = {e - x, 1, 1};
                out.runs.push_back(c);
                x = e;
            }
        }
    }
    for (size_t i = 3; i < out.px.size(); i += 4) out.px[i] = 255;   // (opaque: a panel, and the counter's runs are of its
                                                                    // lit pixels, which the runs above already found)
    out.version++;
    SelectObject(dc, old);
    DeleteObject(bmp);
    DeleteDC(dc);
}
// (M1d) The menu's face: a serif for the title, the tabs and the row names (EB Garamond, embedded: menu_font_serif.h),
// the system sans for values and help; the serif runs a size up to keep the same optical weight.
#ifdef _WIN32
// (W10) the embedded serif is a private font here: registered with GDI once, so CreateFontA finds "EB Garamond" with
// nothing installed (host/posix/gdi_posix.c does the same off Windows)
static void serif_font_register() {
    static std::once_flag once;
    std::call_once(once, [] {
        DWORD nr = 0, nb = 0;
        AddFontMemResourceEx((void*)kSerifRegular, (DWORD)sizeof kSerifRegular, NULL, &nr);
        AddFontMemResourceEx((void*)kSerifBold, (DWORD)sizeof kSerifBold, NULL, &nb);
        logf("[vk] menu fonts: serif EB Garamond embedded (%u + %u bytes of font, %lu + %lu faces); sans the system's",
             (unsigned)sizeof kSerifRegular, (unsigned)sizeof kSerifBold, (unsigned long)nr, (unsigned long)nb);
    });
}
#endif
HFONT font(int px, int weight, bool serif = false) {
#ifdef _WIN32
    serif_font_register();
#endif
    return CreateFontA(-px, 0, 0, 0, weight, 0, 0, 0, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                       DEFAULT_PITCH, serif ? "EB Garamond" : "Segoe UI");
}
int help_px = 0;   // (the help text's height: measure_help)
/// (M4b) The help line: for the two rows the live knobs change, what it says about a restart is only true without them
const char* row_help(const Row& r) {
    if (r.check) {
        static char msg[sizeof check_msg];
        std::lock_guard lk(check_mu);
        if (check_msg[0]) return memcpy(msg, check_msg, sizeof msg), msg;
    }
    if (r.value == &opts.handheld && handheld_live_knob())
        return "Runs the game as if the console were undocked: lower resolutions, lighter on the GPU. Applies at once.";
    if (r.value == &opts.robust && robust_live())
        return "Bounds-checked buffer reads: a read past a buffer's end is dropped instead of stopping the GPU. Auto is on, on "
               "every card; Off can be faster on some NVIDIA cards. Applies at once.";
    return r.help;
}
// (M3b) the text of a row that cannot act yet: dim, but still readable on the dark panel. (M1: a muted grey-brown, so it
// reads as switched off on the oxblood panel rather than as the green-grey it was)
constexpr COLORREF kRowOffText = RGB(126, 110, 96);
// ---- (M1) the Duskbloods-style palette: a near-black panel, oxblood bars and rules, off-white text. Sampled from the
// game's own System menu (its title bar, its row bars and its value fields), so the Insert menu reads as part of it.
constexpr COLORREF kPanelTop = RGB(27, 16, 16), kPanelBottom = RGB(11, 7, 7);
constexpr COLORREF kTitleTop = RGB(46, 22, 21), kTitleBottom = RGB(26, 13, 12);
constexpr COLORREF kRuleWarm = RGB(122, 52, 42);   // (the thin dark-red rule under the title bar)
constexpr COLORREF kRuleDim = RGB(84, 44, 38);
constexpr COLORREF kTextWarm = RGB(232, 222, 212);
constexpr COLORREF kTextMuted = RGB(168, 152, 140);
constexpr COLORREF kTabStrip = RGB(20, 12, 12);
constexpr COLORREF kAmber = RGB(198, 132, 74);     // (the selection's rule, as the game's title menu marks its own)
constexpr COLORREF kBarTop = RGB(28, 14, 14), kBarMid = RGB(41, 21, 21), kBarBot = RGB(25, 12, 12);
constexpr COLORREF kBarEdge = RGB(58, 30, 27);
// (M1b) the selected row is the same bar lit, about a quarter brighter, and nothing else: the amber frame and the amber rule
// at its left are gone, as the game's own rows have neither. The lit panel and the field are what mark the row.
constexpr COLORREF kSelTop = RGB(58, 29, 28), kSelMid = RGB(82, 42, 40), kSelBot = RGB(50, 25, 24);
constexpr COLORREF kFieldFill = RGB(34, 18, 19), kFieldEdge = RGB(78, 43, 39);   // (the value's field: darker than the bar)
constexpr COLORREF kSliderTrack = RGB(198, 182, 168), kKnob = RGB(252, 246, 238);   // (M1b: a thin near-white track)
constexpr COLORREF kScrollTrack = RGB(64, 36, 34), kScrollKnob = RGB(160, 104, 74);
constexpr COLORREF kHelpText = RGB(198, 186, 174);
/// The tallest tab's rows as last drawn (redraw_menu): their height and how many of them fit. The menu keeps that height
/// whichever tab is shown, so the menu never changes size as the tabs are switched.
menu_hit::Rows menu_fit;
int menu_win_h = 0;   // (the window's height the fit was made for)
/// The current tab's rows as drawn: at most menu_fit.shown of them, from first, the selected one among them
struct ShownRows {
    int shown;
    int first;
};
ShownRows rows_now() {
    const int count = tab_row_count(cur_tab);
    const int sel = count > 0 ? std::min(std::max(tab_selected[cur_tab], 0), count - 1) : 0;
    ShownRows r;
    r.shown = std::min(count, menu_fit.shown);
    r.first = std::min(std::max(sel - r.shown / 2, 0), std::max(0, count - r.shown));
    return r;
}
/// The help text word-wrapped to width, a TextOutA a line (the POSIX GDI stand-in has no DrawTextA), drawn at (x, y)
/// when draw: its height in pixels either way
int wrap_help(HDC dc, const char* text, int width, int x, int y, bool draw) {
    SIZE sz{};
    GetTextExtentPoint32A(dc, "Ag", 2, &sz);
    const int line_h = (int)sz.cy;
    int lines = 0;
    for (const char* p = text; *p;) {
        int n = 0;   // (the most whole words that fit; one word at least, however long)
        for (int end = 0;; end++) {
            while (p[end] && p[end] != ' ') end++;
            GetTextExtentPoint32A(dc, p, end, &sz);
            if (n && sz.cx > width) break;
            n = end;
            if (!p[end]) break;
        }
        if (draw) TextOutA(dc, x, y + lines * line_h, p, n);
        lines++;
        p += n;
        while (*p == ' ') p++;
    }
    return lines * line_h;
}
void fill(HDC dc, int x, int y, int w, int h, COLORREF c) {
    RECT r{x, y, x + w, y + h};
    HBRUSH b = CreateSolidBrush(c);
    FillRect(dc, &r, b);
    DeleteObject(b);
}
int red_of(COLORREF c) { return (int)(c & 0xFF); }
int green_of(COLORREF c) { return (int)(c >> 8 & 0xFF); }
int blue_of(COLORREF c) { return (int)(c >> 16 & 0xFF); }
COLORREF mix(COLORREF a, COLORREF b, int t) {   // (t 0 to 255)
    return RGB(red_of(a) + (red_of(b) - red_of(a)) * t / 255, green_of(a) + (green_of(b) - green_of(a)) * t / 255,
               blue_of(a) + (blue_of(b) - blue_of(a)) * t / 255);
}
/// A vertical gradient: h one-pixel bands from top to bottom (the GDI stand-in fills rectangles only, so the bands are it)
void vgrad(HDC dc, int x, int y, int w, int h, COLORREF top, COLORREF bottom) {
    for (int i = 0; i < h; i++) fill(dc, x, y + i, w, 1, mix(top, bottom, h > 1 ? i * 255 / (h - 1) : 0));
}
void vgrad3(HDC dc, int x, int y, int w, int h, COLORREF a, COLORREF b, COLORREF c) {   // (a bar: darker at both ends)
    const int half = h / 2;
    vgrad(dc, x, y, w, half, a, b);
    vgrad(dc, x, y + half, w, h - half, b, c);
}
/// A rectangle's outline, t pixels thick, inside x, y, w, h
void frame(HDC dc, int x, int y, int w, int h, int t, COLORREF c) {
    fill(dc, x, y, w, t, c);
    fill(dc, x, y + h - t, w, t, c);
    fill(dc, x, y + t, t, h - 2 * t, c);
    fill(dc, x + w - t, y + t, t, h - 2 * t, c);
}
/// A thin circle: the game's own hints ring their buttons, (B) and (A)
void circle_outline(HDC dc, int cx, int cy, int r, int t, COLORREF c) {
    for (int dy = -r; dy <= r; dy++) {
        const int dx = (int)(sqrtf((float)(r * r - dy * dy)) + 0.5f);
        fill(dc, cx - dx, cy + dy, t, 1, c);
        fill(dc, cx + dx - t + 1, cy + dy, t, 1, c);
    }
}

// ---- (U13) the controller glyphs: the menu's button hints as the game's own menus draw them. Measured off the game's
// System menu footer at 720p: a dim ring 20 px across with a 1.2-1.5 px stroke, a dark disc inside it ((28,22,22) on the
// (42,31,32) panel behind), a thin bright mark 9-10 px tall with a 1-1.5 px stem, and the ring at two thirds of the
// label's brightness. All of it is FillRect and TextOutA, so the letters come from the menu's own embedded serif (EB
// Garamond, bold: 8x9 px at 1x, which measures 0.94 of the game's own mark weight) and nothing is baked into the .so.
constexpr COLORREF kGlyphRing = RGB(156, 148, 140);   // (0.675 x kTextWarm: where the game's ring sits)
constexpr COLORREF kGlyphDisc = RGB(28, 22, 22);      // (measured inside the game's own ring)
/// A filled disc of radius r, a row of pixels at a time (the GDI stand-in fills rectangles only)
void disc(HDC dc, int cx, int cy, int r, COLORREF c) {
    for (int dy = -r; dy <= r; dy++) {
        const int dx = (int)(sqrtf((float)(r * r - dy * dy)) + 0.5f);
        fill(dc, cx - dx, cy + dy, 2 * dx + 1, 1, c);
    }
}
/// The family the prompts are drawn for: the Controller type row's pick, or what the pad says it is (Auto). A run with no
/// controller has no family, and the Xbox letters are the ones the game's own Switch prompts read as.
int pad_family_now(void) {
    if (opts.pad_type) return opts.pad_type;   /* (1 Xbox, 2 PlayStation, 3 Switch: HOS_PAD_FAMILY_*'s own numbers) */
    const int f = host && host->version >= 14 && host->pad_family ? host->pad_family() : HOS_PAD_FAMILY_UNKNOWN;
    return f ? f : HOS_PAD_FAMILY_XBOX;
}
/// Where the hint's guest button sits on the pad: the binding when there is one, else the layout preset's own numbers
/// (apply_pad_layout: a headless run has no bindings, and its prompts must still show the preset it was given).
int pad_position(int sw) {
    if (can_bind()) return host->binding(HOS_BIND_PAD, sw, 0);
    static const int nintendo[4] = {HOS_PAD_EAST, HOS_PAD_SOUTH, HOS_PAD_NORTH, HOS_PAD_WEST};   /* A B X Y */
    static const int xbox[4] = {HOS_PAD_SOUTH, HOS_PAD_EAST, HOS_PAD_WEST, HOS_PAD_NORTH};
    static const int swap[4] = {HOS_PAD_SOUTH, HOS_PAD_EAST, HOS_PAD_NORTH, HOS_PAD_WEST};
    const int* t = opts.pad_layout == 0 ? nintendo : opts.pad_layout == 2 ? swap : xbox;
    return t[sw >= 0 && sw <= 3 ? sw : 0];
}
/// The marks: 0-3 are the letters A B X Y, 4-7 the PlayStation shapes
enum { GLYPH_CROSS = 4, GLYPH_CIRCLE, GLYPH_SQUARE, GLYPH_TRIANGLE };
/// The mark for (family, position): a picture of the button the thumb presses, not the guest letter the hint names. Under
/// the Nintendo preset on an Xbox pad the game's A is the pad's B, and the mark says B.
int pad_glyph_mark(int family, int position) {
    static const int xbox[4] = {0, 1, 2, 3};                                    /* SOUTH A, EAST B, WEST X, NORTH Y */
    static const int switchpad[4] = {1, 0, 3, 2};                               /* SOUTH B, EAST A, WEST Y, NORTH X */
    static const int ps[4] = {GLYPH_CROSS, GLYPH_CIRCLE, GLYPH_SQUARE, GLYPH_TRIANGLE};
    if (position < 0 || position > 3) position = HOS_PAD_SOUTH;
    if (family == HOS_PAD_FAMILY_PLAYSTATION) return ps[position];
    return (family == HOS_PAD_FAMILY_SWITCH ? switchpad : xbox)[position];
}
/// One prompt glyph centred at (cx, cy) in a box x box cell: the disc, the ring, then the mark
void pad_glyph(HDC dc, int cx, int cy, int box, int s, int mark) {
    const int r = box / 2 - 1, t = std::max(1, s);
    disc(dc, cx, cy, std::max(1, r - t), kGlyphDisc);
    circle_outline(dc, cx, cy, r, t, kGlyphRing);
    if (mark < GLYPH_CROSS) {
        const char letter[2] = {(char)('A' + mark), 0};
        HFONT f = font(13 * s, FW_BOLD, true);   /* (the menu's serif, bold: the game's own mark weight) */
        HGDIOBJ old = SelectObject(dc, f);
        SetTextColor(dc, kTextWarm);
        SIZE gs{};
        GetTextExtentPoint32A(dc, letter, 1, &gs);
        TextOutA(dc, cx - gs.cx / 2, cy - gs.cy / 2, letter, 1);
        SelectObject(dc, old);
        DeleteObject(f);
        return;
    }
    SetTextColor(dc, kTextWarm);
    const int h = 3 * s, w = 4 * s;   /* (a shape's half height and half width: the letters' 9 px at 1x) */
    if (mark == GLYPH_CIRCLE) {
        circle_outline(dc, cx, cy, 3 * s, t, kTextWarm);
    } else if (mark == GLYPH_SQUARE) {
        frame(dc, cx - 3 * s, cy - 3 * s, 7 * s, 7 * s, t, kTextWarm);
    } else if (mark == GLYPH_CROSS) {
        for (int d = -h; d <= h; d++) {
            fill(dc, cx + d, cy + d, t, t, kTextWarm);
            fill(dc, cx + d, cy - d, t, t, kTextWarm);
        }
    } else {
        for (int d = 0; d <= 2 * h; d++) {   /* (the triangle: two thin edges, then its base) */
            const int x = d * w / (2 * h);
            fill(dc, cx - x, cy - h + d, t, 1, kTextWarm);
            fill(dc, cx + x - t + 1, cy - h + d, t, 1, kTextWarm);
        }
        fill(dc, cx - w, cy + h - t + 1, 2 * w, t, kTextWarm);
    }
}

struct Hint {
    const char* glyph;
    const char* label;
};
/// A hint line as the game's own menus draw it ("(B) Close   (A) OK"), right-aligned at right, y its top: a one-letter
/// glyph in a thin ring, a key's name in parentheses; returns its width, the gap after its leftmost hint included.
/// (U13) With pad glyphs on (the default, HOS_PAD_GLYPHS=0 turns it off), the ring is the game's own prompt: a dark disc inside it and the mark of the button
/// the thumb presses (pad_glyph). The ring's box is the same either way, so the line's width does not change with it.
int hint_line(HDC dc, int right, int y, const Hint* hints, int n, int s, bool dry = false) {
    HFONT f = font(13 * s, FW_NORMAL);
    HGDIOBJ old = SelectObject(dc, f);
    SIZE line{};
    GetTextExtentPoint32A(dc, "Ag", 2, &line);
    const int gap = 20 * s, box = 18 * s;
    int x = right;
    for (int i = n - 1; i >= 0; i--) {
        const char* g = hints[i].glyph;
        const char* l = hints[i].label;
        SIZE ls{}, gs{};
        GetTextExtentPoint32A(dc, l, (int)strlen(l), &ls);
        GetTextExtentPoint32A(dc, g, (int)strlen(g), &gs);
        const bool ringed = strlen(g) == 1;
        const int gw = ringed ? box : gs.cx + 4 * s;
        x -= ls.cx;
        if (!dry) {
            SetTextColor(dc, kTextWarm);
            TextOutA(dc, x, y, l, (int)strlen(l));
        }
        x -= 8 * s + gw;
        if (ringed) {
            const int cx = x + gw / 2, cy = y + line.cy / 2;
            if (!dry && opts.pad_glyphs) {
                const int sw = g[0] == 'B' ? HOS_SW_B : g[0] == 'X' ? HOS_SW_X : g[0] == 'Y' ? HOS_SW_Y : HOS_SW_A;
                pad_glyph(dc, cx, cy, gw, s, pad_glyph_mark(pad_family_now(), pad_position(sw)));
            } else if (!dry) {
                circle_outline(dc, cx, cy, gw / 2 - 1, std::max(1, s), RGB(150, 130, 118));
                SetTextColor(dc, kTextMuted);
                TextOutA(dc, cx - gs.cx / 2, y + (line.cy - gs.cy) / 2, g, 1);
            }
        } else if (!dry) {
            SetTextColor(dc, kTextMuted);
            TextOutA(dc, x + 2 * s, y, g, (int)strlen(g));
        }
        x -= gap;
    }
    SelectObject(dc, old);
    DeleteObject(f);
    return right - x;
}
void paint_menu(HDC dc, uint32_t w, uint32_t h, int s) {
    // (the panel: near-black, warmer at the top, as the game's own menus are)
    vgrad(dc, 0, 0, (int)w, (int)h, kPanelTop, kPanelBottom);
    SetBkMode(dc, TRANSPARENT);
    HFONT title = font(25 * s, FW_SEMIBOLD, true), body = font(18 * s, FW_NORMAL);   // (M1b: a size up, and tracked out)
    HFONT name_font = font(21 * s, FW_NORMAL, true);   // (M1d: the row names in the serif; the values stay sans)
    HGDIOBJ old = SelectObject(dc, title);
    // (the title bar: a maroon band, the thin dark-red rule under it, the title in off-white)
    const int band = menu_hit::kTabY * s;
    vgrad(dc, 0, 0, (int)w, band, kTitleTop, kTitleBottom);
    fill(dc, 0, band - 2 * s, (int)w, 2 * s, kRuleWarm);
    SetTextColor(dc, kTextWarm);
    const char* heading = page == 1 ? "Controls" : cur_tab == TAB_PLUGIN && !plug_heading.empty() ? plug_heading.c_str() : "Afterglow";
    SetTextCharacterExtra(dc, 2 * s);
    TextOutA(dc, 16 * s, 10 * s, heading, (int)strlen(heading));
    {   // (which build, beside the title, so a report can say it without opening the log; the release alone when the whole
        // line would run into the title)
        SIZE tsz{};
        GetTextExtentPoint32A(dc, heading, (int)strlen(heading), &tsz);   // (tracked: the room left is what is left of it)
        SetTextCharacterExtra(dc, 0);
        HFONT small = font(12 * s, FW_NORMAL);
        SelectObject(dc, small);
        SetTextColor(dc, kTextMuted);
        std::string ver = AFTERGLOW_VERSION;
        const int room = (int)w - 32 * s - tsz.cx - 12 * s;
        SIZE sz{};
        GetTextExtentPoint32A(dc, ver.c_str(), (int)ver.size(), &sz);
        if (sz.cx > room && ver.find(" (") != std::string::npos) {
            ver.resize(ver.find(" ("));
            GetTextExtentPoint32A(dc, ver.c_str(), (int)ver.size(), &sz);
        }
        if (sz.cx <= room) TextOutA(dc, (int)w - 16 * s - sz.cx, 18 * s, ver.c_str(), (int)ver.size());
        SelectObject(dc, title);
        DeleteObject(small);
    }
    SelectObject(dc, body);
    if (page == 1) {   // (afterglow) the Controls page
        HFONT ctl = font(16 * s, FW_NORMAL);   // (the options page's 18 would fill the 24 px rows' height)
        SelectObject(dc, ctl);
        const int rh = menu_hit::kCtlRowH * s, top = menu_hit::kCtlTop * s, xpad = menu_hit::kCtlPad * s,
                  xkey = menu_hit::kCtlKey * s;
        fill(dc, 0, band + 18 * s, (int)w, std::max(1, s), kRuleDim);   // (a rule under the column headers)
        SetTextColor(dc, kTextMuted);
        TextOutA(dc, 16 * s, 44 * s, "Button", 6);
        TextOutA(dc, xpad, 44 * s, "Gamepad", 7);
        TextOutA(dc, xkey, 44 * s, "Keyboard", 8);
        for (int i = 0; i <= kControls; i++) {
            const int y = top + i * rh;
            const bool sel = i == csel;
            const int bx = 8 * s, bw = (int)w - 16 * s, by = y + std::max(1, s), bh = rh - 2 * std::max(1, s);
            // (each row a maroon bar; the selected one lit, as the options page's rows are (M1b))
            vgrad3(dc, bx, by, bw, bh, sel ? kSelTop : kBarTop, sel ? kSelMid : kBarMid, sel ? kSelBot : kBarBot);
            frame(dc, bx, by, bw, bh, std::max(1, s), kBarEdge);
            SetTextColor(dc, sel ? kTextWarm : RGB(214, 202, 190));
            if (i == kControls) {
                const char* t = "Reset to defaults";
                TextOutA(dc, 16 * s, y + 3 * s, t, (int)strlen(t));
                continue;
            }
            const Control& c = controls[i];
            TextOutA(dc, 16 * s, y + 3 * s, c.name, (int)strlen(c.name));
            for (int col = 0; col < 2; col++) {
                std::string v = col == 0 ? (keys_only(i) ? "-" : pad_name(host->binding(HOS_BIND_PAD, c.button, 0)))
                                         : keys_text(c.button);
                if (sel && col == ccol && listening) v = col == 0 ? "Press a button..." : "Press a key...";
                SIZE sz{};
                GetTextExtentPoint32A(dc, v.c_str(), (int)v.size(), &sz);
                if (sel && col == ccol) {   // (the cell under the cursor: a field, amber while it waits for the new input)
                    const int cx = (col ? xkey : xpad) - menu_hit::kCtlCellPad * s;
                    fill(dc, cx, y + 2 * s, (int)sz.cx + 12 * s, rh - 4 * s, listening ? RGB(96, 66, 34) : kFieldFill);
                    frame(dc, cx, y + 2 * s, (int)sz.cx + 12 * s, rh - 4 * s, std::max(1, s), listening ? kAmber : kFieldEdge);
                }
                SetTextColor(dc, sel && col == ccol ? kTextWarm : RGB(210, 198, 186));
                TextOutA(dc, col ? xkey : xpad, y + 3 * s, v.c_str(), (int)v.size());
            }
        }
        SetTextColor(dc, kTextMuted);
        const char* hint = listening ? "Press the new one   Esc cancels"
                                     : "Enter binds   Delete clears   Esc goes back";
        const char* hint2 = "Gamepad: D-pad moves, bottom button binds, right one goes back";
        TextOutA(dc, 16 * s, top + (kControls + 1) * rh + 6 * s, hint, (int)strlen(hint));
        TextOutA(dc, 16 * s, top + (kControls + 1) * rh + 26 * s, hint2, (int)strlen(hint2));
        SelectObject(dc, old);
        DeleteObject(ctl);
        DeleteObject(title);
        DeleteObject(body);
        return;
    }
    // the tab strip: Graphics, Gameplay, Controls, Online (Q and E, the bumpers or Tab change it: menu_tick)
    const int tab_y = menu_hit::kTabY * s;
    const int tab_h = menu_hit::kTabH * s;
    fill(dc, 0, tab_y, (int)w, tab_h, kTabStrip);
    HFONT small_font = font(12 * s, FW_SEMIBOLD);
    SelectObject(dc, small_font);
    SetTextColor(dc, hover_tab == TAB_COUNT ? kTextWarm : kTextMuted);   // (lighter under the cursor: a click goes there)
    const int tabs = tabs_shown();
    const char* lb_hint = tabs > TAB_PLUGIN ? "Q" : "[Q / LB]";
    TextOutA(dc, 16 * s, tab_y + 8 * s, lb_hint, (int)strlen(lb_hint));
    const char* rb_hint = tabs > TAB_PLUGIN ? "E" : "[E / RB]";
    SIZE rbsz{};
    GetTextExtentPoint32A(dc, rb_hint, (int)strlen(rb_hint), &rbsz);
    SetTextColor(dc, hover_tab == TAB_COUNT + 1 ? kTextWarm : kTextMuted);
    TextOutA(dc, (int)w - 16 * s - rbsz.cx, tab_y + 8 * s, rb_hint, (int)strlen(rb_hint));
    const char* tab_titles[TAB_COUNT];
    for (int t = 0; t < tabs; t++) tab_titles[t] = tab_title(t);
    const int center_start = menu_hit::tab_side(tabs) * s;
    const int tab_slot_w = menu_hit::tab_slot_w(s, (int)w, tabs);
    // (M1c: the labels must not run together: the widest keeps tab_gap px of its slot to itself. The tracking comes down
    // from 2 to 0 until it does, then the font from 16 px to 11)
    const int tab_gap = 10;
    int tab_px = 16, tab_track = 0, tab_widest = 0;
    HFONT tab_font = nullptr;   // (M1b: tracked out, as the game's tabs are wide; M1d: serif)
    for (int track = 2;; track > 0 ? track-- : tab_px--) {
        HFONT f = font(tab_px * s, FW_BOLD, true);
        SelectObject(dc, f);
        if (tab_font) DeleteObject(tab_font);
        tab_font = f, tab_track = track * s;
        SetTextCharacterExtra(dc, tab_track);
        tab_widest = 0;
        for (int t = 0; t < tabs; t++) {
            SIZE z{};
            GetTextExtentPoint32A(dc, tab_titles[t], (int)strlen(tab_titles[t]), &z);
            tab_widest = std::max(tab_widest, (int)z.cx);
        }
        if (tab_slot_w - tab_widest >= tab_gap * s || tab_px <= 11) break;
    }
    SetTextCharacterExtra(dc, tab_track);
    {   // (for a report: what the strip came out as, once per scale)
        static int said = -1;
        if (said != s)
            logf("menu: tab strip slot %d px, widest label %d px, gap %d px (font %d, tracking %d)", tab_slot_w, tab_widest,
                 tab_slot_w - tab_widest, tab_px * s, tab_track);
        said = s;
    }
    for (int t = 0; t < tabs; t++) {
        const bool active = (t == cur_tab);
        int slot_x = center_start + t * tab_slot_w;
        SIZE tsz{};
        GetTextExtentPoint32A(dc, tab_titles[t], (int)strlen(tab_titles[t]), &tsz);
        int text_x = slot_x + (tab_slot_w - tsz.cx) / 2;
        int text_y = tab_y + (8 + (16 - tab_px) / 2) * s;
        if (active) {   // (the amber rule under it, as the game's title menu marks the line it is on)
            fill(dc, text_x - 12 * s, tab_y + tab_h - 3 * s, tsz.cx + 24 * s, 2 * s, kAmber);
            SetTextColor(dc, kTextWarm);
        } else if (t == hover_tab) {   // (under the cursor: a dimmer band)
            fill(dc, text_x - 12 * s, tab_y + 4 * s, tsz.cx + 24 * s, tab_h - 8 * s, RGB(30, 17, 17));
            SetTextColor(dc, RGB(214, 198, 184));
        } else {
            SetTextColor(dc, kTextMuted);
        }
        TextOutA(dc, text_x, text_y, tab_titles[t], (int)strlen(tab_titles[t]));
    }
    SetTextCharacterExtra(dc, 0);
    SelectObject(dc, body);
    DeleteObject(tab_font);
    DeleteObject(small_font);
    fill(dc, 0, tab_y + tab_h, (int)w, std::max(1, s), kRuleDim);

    const int rh = menu_fit.row_h, top = menu_hit::rows_top(s);
    const int tab_count = tab_row_count(cur_tab);
    const ShownRows sr = rows_now();
    const int shown = sr.shown, first = sr.first;
    // (M1b) the value's field is the same panel on every row: from kFieldL to kValueRight, the value centred, a slider's
    // number above its track; the name takes what is left, cut with "..." if it would run into it.
    const int field_l = menu_hit::kFieldL * s, field_r = (int)w - menu_hit::kValueRight * s;
    const int field_w = field_r - field_l, name_room = field_l - 26 * s;
    const int tr_l = menu_hit::kSliderL * s, tr_r = menu_hit::kSliderR * s;
    SIZE ext{};
    GetTextExtentPoint32A(dc, "Ag", 2, &ext);
    const int text_h = (int)ext.cy;   // (the body font's line height: it centres the name, and the value in its field)
    SelectObject(dc, name_font);      // (M1d) the serif's own line height centres the name
    SIZE next{};
    GetTextExtentPoint32A(dc, "Ag", 2, &next);
    const int name_h = (int)next.cy;
    marquee_max = 0;   // (set again below while the selected row's value is too long)
    auto width = [&](const std::string& t) {
        SIZE z{};
        GetTextExtentPoint32A(dc, t.c_str(), (int)t.size(), &z);
        return (int)z.cx;
    };
    auto cut = [&](std::string t, int room) {   // (the longest piece that fits, with "..." after it)
        if (width(t) <= room) return t;
        while (t.size() > 1 && width(t + "...") > room) {
            t.pop_back();
            while (!t.empty() && t.back() == ' ') t.pop_back();
        }
        return t + "...";
    };
    auto tail = [&](std::string t, int room) {   // (a path's end says more than its start)
        if (width(t) <= room) return t;
        while (t.size() > 1 && width("..." + t) > room)
            do t.erase(0, 1); while (t.size() > 1 && (t[0] & 0xC0) == 0x80);
        return "..." + t;
    };
    {   // (what the layout came out as, once: the row text's height and the widest name against the room it has)
        static int said = -1;
        if (said != text_h) {
            said = text_h;
            int widest = 0;
            const char* which = "";
            SetTextCharacterExtra(dc, s);
            for (const Row& r : rows) {
                SIZE z{};
                GetTextExtentPoint32A(dc, r.name, (int)strlen(r.name), &z);
                if ((int)z.cx > widest) widest = (int)z.cx, which = r.name;
            }
            SetTextCharacterExtra(dc, 0);
            logf("vk: menu: row text %d px high, the name's room %d px, the widest name \"%s\" %d px (name font %d px, "
                 "tracking %d)", text_h, name_room, which, widest, 21 * s, s);
            // (M1d: which row names the room cuts, so a build can be checked without reading pixels)
            for (const Row& r : rows) {
                const std::string c = cut(r.name, name_room);
                if (c != r.name) logf("vk: menu: the room cuts the name \"%s\" to \"%s\"", r.name, c.c_str());
            }
        }
    }
    int fps_popup_y = -1, fps_popup_h = 0;
    fps_drop_rect.valid = false;
    for (int k = 0; k < shown; k++) {
        const int i = first + k;
        const Row& r = rows[tab_row_to_global(cur_tab, i)];
        const int y = top + k * rh;
        const bool sel = i == tab_selected[cur_tab];
        const bool is_fps = r.value == &opts.fps_limit;
        const std::string label = row_text(r);
        const bool arrows = r.value && sel && !row_off(r) && !is_fps;   // (a dimmed row does not offer the arrows it cannot use)
        SelectObject(dc, body);         // (M1d: the slider's fit test below is the sans's, as it was before the serif)
        SetTextCharacterExtra(dc, s);   // (M1b: the game's face is tracked out a little; the values stay plain, so that the
        SIZE nsz{};                     // longest of them still fits the field)
        GetTextExtentPoint32A(dc, r.name, (int)strlen(r.name), &nsz);
        SetTextCharacterExtra(dc, 0);
        const int drop_w = is_fps ? 22 * s : 0;
        const int room = field_w - drop_w - 16 * s;
        std::string v = is_fps && fps_edit ? (std::string(fps_buf) + "|") : (arrows ? "<  " + label + "  >" : label);
        if (width(v) > room && arrows) {   // (slides: the longest piece from marquee_pos that fits)
            size_t start = label.size();   // (the last start that still shows the value's end)
            while (start > 0 && width("<  " + label.substr(start - 1) + "  >") <= room) start--;
            marquee_max = (int)start;
            const size_t from = (size_t)std::min(marquee_pos, marquee_max);
            size_t n = label.size() - from;
            while (n > 1 && width("<  " + label.substr(from, n) + "  >") > room) n--;
            v = "<  " + label.substr(from, n) + "  >";
        } else if (r.typed) {
            v = tail(&r == edit_row ? edit_text + "|" : label, room);
        } else {
            v = cut(v, room), marquee_max = 0;   // (not selected, or too long for the field: cut with "...")
        }
        // (the row's bar: a maroon band, lit when selected. No amber frame and no amber rule at its left (M1b), as the game's
        // own rows have neither: the lit panel, the field and the text are what mark the row)
        const int bx = menu_hit::kRowX * s, bw = (int)w - 2 * menu_hit::kRowX * s, by = y + std::max(1, s),
                  bh = rh - 2 * std::max(1, s);
        vgrad3(dc, bx, by, bw, bh, sel ? kSelTop : kBarTop, sel ? kSelMid : kBarMid, sel ? kSelBot : kBarBot);
        frame(dc, bx, by, bw, bh, std::max(1, s), kBarEdge);
        // (the name: drawn before the field, so the field's panel covers whatever would have run into it)
        SetTextCharacterExtra(dc, s);
        SelectObject(dc, name_font);   // (M1d: the name in the serif, measured and cut in it, then the value in the sans)
        const std::string name = cut(r.name, name_room);
        SetTextColor(dc, row_off(r) ? kRowOffText : sel ? kTextWarm : RGB(224, 214, 204));
        TextOutA(dc, 18 * s, y + (rh - name_h) / 2, name.c_str(), (int)name.size());
        SetTextCharacterExtra(dc, 0);
        SelectObject(dc, body);
        // (the field: an inset panel, darker than the bar)
        const int fy = y + 4 * s, fh = rh - 8 * s;
        if (field_w > 8 * s) {
            fill(dc, field_l, fy, field_w, fh, kFieldFill);
            const COLORREF fedge = (is_fps && (fps_edit || fps_drop)) || &r == edit_row ? kAmber : kFieldEdge;
            frame(dc, field_l, fy, field_w, fh, std::max(1, s), fedge);
            if (is_fps) {
                fill(dc, field_r - drop_w, fy + std::max(1, s), std::max(1, s), fh - 2 * std::max(1, s), kFieldEdge);
                if (fps_edit && fps_replace && fps_buf[0])
                    fill(dc, field_l + 6 * s, fy + 2 * s, field_w - drop_w - 12 * s, fh - 4 * s, RGB(78, 45, 36));
                SetTextColor(dc, row_off(r) ? kRowOffText : fps_drop ? kAmber : kTextMuted);
                const char* arrow_g = fps_drop ? "^" : "v";
                TextOutA(dc, field_r - drop_w + (drop_w - width(arrow_g)) / 2, y + (rh - text_h) / 2, arrow_g, 1);
                fps_popup_y = fy, fps_popup_h = fh;
            }
        }
        // (the value: centred in the field, or for a slider just above its track)
        const bool track = is_slider(r) && 18 * s + (int)nsz.cx + 8 * s <= tr_l;
        SetTextColor(dc, row_off(r) ? kRowOffText : kTextWarm);
        TextOutA(dc, field_l + (field_w - drop_w - width(v)) / 2, track ? fy + s : y + (rh - text_h) / 2, v.c_str(), (int)v.size());
        // (the mouse's: the whole field is the value's, so that a click's half does not move as the row is selected; a
        // slider's track is the row's, inside that field)
        row_value_l[i] = field_l;
        row_slider[i] = track;
        if (track) {
            // (M1b: a thin near-white track with a small diamond at the value, as the game's own sliders have)
            const int knob = tr_l + (tr_r - tr_l) * menu_hit::slider_permille(*r.value, r.lo, r.hi) / 1000, kr = 3 * s;
            const int track_y = y + rh - menu_hit::kSliderFromBottom * s;
            fill(dc, tr_l, track_y, tr_r - tr_l, std::max(1, s), kSliderTrack);
            for (int dy = -kr; dy <= kr; dy++) {
                const int half = kr - (dy < 0 ? -dy : dy);
                fill(dc, knob - half, track_y + dy, 2 * half + 1, 1, kKnob);
            }
        }
    }
    if (shown < tab_count) {   // (the rows scroll: a bar at their right edge, its knob the shown ones)
        const int bx = (int)w - 6 * s, bh = shown * rh, kh = std::max(8 * s, bh * shown / tab_count);
        fill(dc, bx, top, 2 * s, bh, kScrollTrack);
        fill(dc, bx - s, top + (bh - kh) * first / std::max(1, tab_count - shown), 4 * s, kh, kScrollKnob);
    }
    const int help_top = top + menu_fit.shown * rh + 8 * s;   // (the same height whichever tab is shown)
    fill(dc, 16 * s, help_top - 4 * s, (int)w - 32 * s, std::max(1, s), kRuleDim);
    HFONT help = font(14 * s, FW_NORMAL);
    SelectObject(dc, help);
    SetTextColor(dc, kHelpText);
    const Row& shown_row = rows[tab_row_to_global(cur_tab, tab_selected[cur_tab])];
    wrap_help(dc, row_off(shown_row) && !shown_row.plug ? "Needs Frame generation" : row_help(shown_row), (int)w - 32 * s, 16 * s, help_top + 4 * s, true);
    SelectObject(dc, body);
    // (the hints, bottom right as the game's own: the pad's ringed buttons after a pad press, the keys' names otherwise)
    // (M1b) Select+Start and Esc close the menu; both lines must fit the panel at the narrowest window, 1280x720.
    static const Hint pad_hints[] = {{"A", "Change"}, {"LB/RB", "Tabs"}, {"B", "Close"}, {"Select+Start", "Close"}};
    static const Hint key_hints[] = {{"Arrows", "Change"}, {"Q/E", "Tabs"}, {"Esc/Ins/F1/Home", "Close"}};
    static const Hint back_pad[] = {{"A", "Change"}, {"LB/RB", "Tabs"}, {"B", "Back"}};
    static const Hint back_key[] = {{"Arrows", "Change"}, {"Q/E", "Tabs"}, {"Esc", "Back"}};
    static const Hint edit_hints[] = {{"Enter", "Keep"}, {"Delete", "Empty"}, {"Esc", "Cancel"}};
    const int hint_y = help_top + 4 * s + help_px + 10 * s, hint_right = (int)w - 16 * s;
    {   // (for a report: both lines' spans, whichever is drawn, against the panel's margins)
        static int logged_at = 0;
        const int kw = hint_line(dc, hint_right, hint_y, key_hints, 3, s, true),
                  pw = hint_line(dc, hint_right, hint_y, pad_hints, 4, s, true);
        if (logged_at != s)
            logf("menu: hint line key %d px (%d..%d), pad %d px (%d..%d), panel %d..%d at scale %d", kw, hint_right - kw,
                 hint_right, pw, hint_right - pw, hint_right, 16 * s, hint_right, s);
        logged_at = s;
    }
    if (edit_row) hint_line(dc, hint_right, hint_y, edit_hints, 3, s);
    else if (cur_tab == TAB_PLUGIN && plug_page) hint_line(dc, hint_right, hint_y, last_pad ? back_pad : back_key, 3, s);
    else hint_line(dc, hint_right, hint_y, last_pad ? pad_hints : key_hints, last_pad ? 4 : 3, s);
    if (fps_drop && cur_tab == TAB_GRAPHICS && fps_popup_y >= 0) {
        const std::vector<int> list = fps_menu_list();
        const int n = (int)list.size(), item_h = 20 * s, pad = 2 * s;
        const int below = (int)h - (fps_popup_y + fps_popup_h + std::max(1, s)) - 6 * s;
        const int above = fps_popup_y - std::max(1, s) - 6 * s;
        const int max_vis = std::max(1, (std::max(below, above) - 2 * pad) / item_h);
        const int shown_n = std::min(n, max_vis);
        const int first_i = std::min(std::max(fps_drop_sel - shown_n / 2, 0), std::max(0, n - shown_n));
        const int pop_h = shown_n * item_h + 2 * pad;
        const bool go_up = shown_n * item_h + 2 * pad > below && above > below;
        const int pop_y = go_up ? std::max(4 * s, fps_popup_y - std::max(1, s) - pop_h)
                                : (fps_popup_y + fps_popup_h + std::max(1, s));
        fill(dc, field_l, pop_y, field_w, pop_h, RGB(24, 13, 14));
        frame(dc, field_l, pop_y, field_w, pop_h, std::max(1, s), kAmber);
        SelectObject(dc, body);
        for (int idx = 0; idx < shown_n; idx++) {
            const int li = first_i + idx, iy = pop_y + pad + idx * item_h;
            if (li == fps_drop_sel) fill(dc, field_l + 2 * s, iy, field_w - 4 * s, item_h, kSelMid);
            SetTextColor(dc, list[li] == opts.fps_limit ? kAmber : kTextWarm);
            const std::string t = tx_fps_limit(list[li]);
            if (list[li] == opts.fps_limit) TextOutA(dc, field_l + 10 * s, iy + (item_h - text_h) / 2, "*", 1);
            TextOutA(dc, field_l + (field_w - width(t)) / 2, iy + (item_h - text_h) / 2, t.c_str(), (int)t.size());
        }
        fps_drop_rect = {field_l, pop_y, field_w, pop_h, item_h, pad, first_i, shown_n, n, true};
    }
    SelectObject(dc, old);
    DeleteObject(title);
    DeleteObject(body);
    DeleteObject(name_font);
    DeleteObject(help);
}
char fps_text[48] = "";
char fps_sub[32] = "";
/// The usual overlay: a bold green number with a dark edge, nothing behind it. Hard-edged letters: see-through pixels are copied or not.
void outlined(HDC dc, int x, int y, const char* text, COLORREF colour, int edge) {
    SetTextColor(dc, RGB(6, 8, 6));
    const int n = (int)strlen(text);
    for (int dy = -edge; dy <= edge; dy++)
        for (int dx = -edge; dx <= edge; dx++)
            if (dx || dy) TextOutA(dc, x + dx, y + dy, text, n);
    SetTextColor(dc, colour);
    TextOutA(dc, x, y, text, n);
}
HFONT hard_font(int px, int weight) {
    return CreateFontA(-px, 0, 0, 0, weight, 0, 0, 0, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, NONANTIALIASED_QUALITY,
                       DEFAULT_PITCH, "Segoe UI");
}
void paint_fps(HDC dc, uint32_t w, uint32_t h, int s) {
    fill(dc, 0, 0, (int)w, (int)h, RGB(0, 0, 0));
    SetBkMode(dc, TRANSPARENT);
    SetTextAlign(dc, TA_RIGHT | TA_TOP);
    const COLORREF green = RGB(72, 255, 110);
    const int right = (int)w - 2 * s;
    HFONT label = hard_font(13 * s, FW_BOLD), big = hard_font(28 * s, FW_BOLD);
    HGDIOBJ old = SelectObject(dc, label);
    outlined(dc, right, 14 * s, "FPS", green, s);
    SelectObject(dc, big);
    outlined(dc, right - 30 * s, 0, fps_text, green, s);
    if (fps_sub[0]) {
        SelectObject(dc, label);
        outlined(dc, right, 32 * s, fps_sub, RGB(226, 232, 226), s);
    }
    SelectObject(dc, old);
    DeleteObject(label);
    DeleteObject(big);
}
/// The tallest help text at scale s, in pixels: the menu keeps that height whichever row is selected
int measure_help(int s) {
    HDC dc = CreateCompatibleDC(nullptr);
    HFONT f = font(14 * s, FW_NORMAL);
    HGDIOBJ old = SelectObject(dc, f);
    int most = 0;
    for (const Row& r : rows) most = std::max(most, wrap_help(dc, row_help(r), (kMenuWidth - 32) * s, 0, 0, false));
    SelectObject(dc, old);
    DeleteObject(f);
    DeleteDC(dc);
    return most;
}
void redraw_menu(int s, int win_h) {
    if (page == 1) {
        gdi_draw(menu_bmp, 600u * s, (uint32_t)((64 + (kControls + 1) * 24 + 52) * s), paint_menu, s);
        return;
    }
    static int measured_at = 0, measured_plug = 0;
    if (measured_at != s) help_px = measure_help(s), measured_at = s, measured_plug = plug_generation;
    if (measured_plug != plug_generation) help_px = std::max(help_px, measure_help(s)), measured_plug = plug_generation;   // (never shorter: the menu keeps its height)
    menu_win_h = win_h;
    // (the rows of the tallest tab, shrunk or scrolled to fit the window: vk_menu_hit.h)
    menu_fit = menu_hit::fit_rows(s, win_h, help_px, max_tab_rows(), 0);
    const int mh = menu_hit::chrome_px(s, help_px) + menu_fit.shown * menu_fit.row_h;
    // (title, the tab strip, the rows, the rule and the help text, the hint line)
    gdi_draw(menu_bmp, (uint32_t)(kMenuWidth * s), (uint32_t)mh, paint_menu, s);
    // (E24) what the menu fits into, for a report: the window's height against the menu's, and which of the tab's rows
    // are on it (a taller row list shows up as a shorter row height, or as a range that ends before the last row).
    static int lw = -1, lm = -1, lr = -1, ls = -1, lf = -1, lc = -1;
    const ShownRows sr = rows_now();
    const int shown = sr.shown, first = sr.first;
    const int count = tab_row_count(cur_tab);
    if (win_h != lw || mh != lm || menu_fit.row_h != lr || shown != ls || first != lf || count != lc) {
        lw = win_h, lm = mh, lr = menu_fit.row_h, ls = shown, lf = first, lc = count;
        logf("vk: menu: window %d high, menu %d high, rows %d-%d of %d, row height %d, help %d (this tab's rows at %d "
             "would be %d high)", win_h, mh, first + 1, first + shown, count, menu_fit.row_h, help_px, menu_hit::kRowH * s,
             menu_hit::chrome_px(s, help_px) + count * menu_hit::kRowH * s);
    }
}

std::atomic<int64_t> game_frames{0}, shown_frames{0};
int cur_scale = 1;

struct Upload {
    VkBuffer buf = VK_NULL_HANDLE;
    VmaAllocation alloc = nullptr;
    void* map = nullptr;
    uint64_t size = 0, version = 0;
};
// (M1b) the destination's byte order, then the menu's and the counter's, then a frame in flight's each: one staging buffer
// per order.
Upload ups[2][2][3];

void copy_over(VkCommandBuffer cmd, VkImage dst, Bitmap& b, Upload& u, int x, int y, uint32_t w, uint32_t h, bool dst_rgba) {
    std::lock_guard lk(bmp_mu);
    if (!b.w || (uint32_t)x + b.w > w || (uint32_t)y + b.h > h) return;
    const uint64_t size = (uint64_t)b.w * b.h * 4;
    if (u.size < size) {
        if (!create_buffer(size, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, true, u.buf, u.alloc, &u.map)) return;
        u.size = size, u.version = 0;
    }
    if (u.version != b.version) {
        std::memcpy(u.map, b.px.data(), size);
        if (dst_rgba) {   // (the DIB's B,G,R,0 as the image wants it: R,G,B,A)
            uint8_t* p = (uint8_t*)u.map;
            for (uint64_t i = 0; i + 3 < size; i += 4) std::swap(p[i], p[i + 2]);
        }
        u.version = b.version;
    }
    if (b.keyed) {
        static thread_local std::vector<VkBufferImageCopy> at;
        at = b.runs;
        for (auto& r : at) r.imageOffset.x += x, r.imageOffset.y += y;
        if (!at.empty()) vkCmdCopyBufferToImage(cmd, u.buf, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, (uint32_t)at.size(), at.data());
        return;
    }
    VkBufferImageCopy c{};
    c.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    c.imageOffset = {x, y, 0};
    c.imageExtent = {b.w, b.h, 1};
    vkCmdCopyBufferToImage(cmd, u.buf, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c);
}

} // namespace

void menu_init() {
    static bool done;
    if (done) return;
    done = true;
    bool has_options = false;
    sync_row_tabs();   /* (afterglow) before the ini is read: a hidden row does not read it either */
    if (FILE* f = fopen(ini_path().c_str(), "r")) {
        has_options = true;
        char line[1024];
        bool v2 = false, pct_seen = false;
        int old_rs = -1, ini_ver = 0;
        while (fgets(line, sizeof line, f)) {
            char* eq = strchr(line, '=');
            if (!eq) continue;
            *eq = 0;
            for (Row& r : rows)
                if (r.value && r.tab < TAB_COUNT && !strcmp(line, ini_key(r))) *r.value = std::min(std::max(atoi(eq + 1), r.lo), r.hi);
            if (!strcmp(line, "render_height")) {   /* (a height, not the row's index) */
                const int h = atoi(eq + 1);
                const int mh = render_max_h();
                const int max_hi = mh > 1080 ? (mh >= 2160 ? 3 : mh >= 1440 ? 2 : 1) : 3;
                opts.render_res = std::min(h == 2160 ? 3 : h == 1440 ? 2 : h == 1080 ? 1 : 0, max_hi);
            }
            if (!strcmp(line, "fps_limit")) opts.fps_limit = atoi(eq + 1);
            if (!strcmp(line, "options_version")) v2 = true, ini_ver = atoi(eq + 1);
            pct_seen |= !strcmp(line, "render_pct");
            if (!strcmp(line, "render_scale")) old_rs = atoi(eq + 1);   /* (E23c) the key this row wrote before */
        }
        fclose(f);
        if (ini_ver < 6 && opts.fps_limit >= 0 && opts.fps_limit < 8) opts.fps_limit = fps_presets[opts.fps_limit];
        opts.fps_limit = clamp_fps_hz(opts.fps_limit);
        remember_fps_custom(opts.fps_limit);
        if (!pct_seen && old_rs >= 0) opts.render_pct = old_rs == 1 ? 80 : old_rs == 2 ? 65 : 100;
        if (!v2) opts.realtime = 1;
        opts.ultrawide = uw_ini_row(opts.ultrawide);   /* Auto/upgraded ini mode when exported, else keep parsed ini row */
    }
    online_from_ini();
    display_mode_from_ini();   /* (M3b) the ini's display_mode=WxH picks the row's index here too, not only on the next save */
    // An opt-in profile for 4 GB cards: keep existing options authoritative, but make a first run usable on
    // low-VRAM hardware without requiring the menu to render first.
    if (!has_options && getenv("RX_VK_LOW_SPEC") && atoi(getenv("RX_VK_LOW_SPEC")) != 0) {
        apply_preset(1);
        opts.framegen = 0;
        opts.upscale = 0;
        opts.sharpness = 0;
    }
    if (opts.preset > 0) sync_preset_budgets(opts.preset);
    if (opts.framegen == 1) opts.framegen = 2;
    if (const char* e = getenv("RX_VK_FRAMEGEN_MULT")) opts.framegen = std::min(std::max(atoi(e), 2), 8);
    if (const char* e = getenv("RX_VK_PACE")) opts.pace = atoi(e) != 0;
    if (const char* e = getenv("RX_VK_UPSCALE"))
        for (Row& r : rows)
            if (r.value == &opts.upscale) *r.value = std::min(std::max(atoi(e), r.lo), r.hi);
    if (const char* e = getenv("HOS_REALTIME_STEP")) opts.realtime = atoi(e) != 0;
    if (const char* e = getenv("HOS_RENDER_SCALE")) {   /* (E23c) the old 0|1|2 knob, as the percentages it stood for */
        const int v = std::min(std::max(atoi(e), 0), 2);
        opts.render_pct = v == 1 ? 80 : v == 2 ? 65 : 100;
    }
    if (const char* e = getenv("HOS_WINDOW_MODE")) opts.window_mode = std::min(std::max(atoi(e), 0), 2);
    else if (const char* e = getenv("HOS_FULLSCREEN")) opts.window_mode = atoi(e) != 0 ? 1 : 0;
    if (const char* e = getenv("HOS_WINDOW_SIZE")) {
        int w = 0, h = 0;
        if (sscanf(e, "%dx%d", &w, &h) == 2) {
            if (w >= 3840) opts.window_size = 3;
            else if (w >= 2560) opts.window_size = 2;
            else if (w >= 1920) opts.window_size = 1;
            else opts.window_size = 0;
        } else {
            opts.window_size = std::min(std::max(atoi(e), 0), 3);
        }
    }
    if (const char* e = getenv("RX_VK_PRESENT_MODE")) opts.present_mode = std::min(std::max(atoi(e), 0), 2);
    if (getenv("RX_VK_FIFO")) opts.present_mode = 1;
    if (getenv("RX_VK_IMMEDIATE")) opts.present_mode = 2;
    // (U13) HOS_PAD_GLYPHS draws the hints as the game's prompts (on by default, =0 turns it off); HOS_PAD_TYPE=0|1|2|3 forces the row's family
    if (const char* e = getenv("HOS_PAD_GLYPHS")) opts.pad_glyphs = atoi(e) != 0;
    if (const char* e = getenv("HOS_PAD_TYPE")) opts.pad_type = std::min(std::max(atoi(e), 0), 3);
    logf("vk: menu: controller glyphs %s, controller type %s", opts.pad_glyphs ? "on" : "off",
         opts.pad_type == 1 ? "Xbox / PC" : opts.pad_type == 2 ? "PlayStation" : opts.pad_type == 3 ? "Switch" : "Auto");
    apply_fps_limit();
}

void menu_set_gpu_count(int count) {
    for (Row& r : rows) {
        if (r.value == &opts.gpu_device) {
            r.hi = count;
            if (opts.gpu_device > count) opts.gpu_device = 0;
        }
    }
    gpu_device_at_start = opts.gpu_device;
}

bool menu_is_open() {
    return open_now.load(std::memory_order_relaxed) || swkbd_ui.load(std::memory_order_relaxed) || plugin_overlay_takes_input();
}

void menu_note_frame(bool game_frame) {
    shown_frames.fetch_add(1, std::memory_order_relaxed);
    if (game_frame) game_frames.fetch_add(1, std::memory_order_relaxed);
}

// The Window mode row and F11: 0 windowed, 1 borderless fullscreen, 2 exclusive fullscreen
void fullscreen_tick() {
    static int applied = 0, settle = 0;
    const HWND main_window = app_window();
    if (!main_window) return;
    static const bool env = getenv("HOS_FULLSCREEN") != nullptr || getenv("HOS_WINDOW_MODE") != nullptr;
    if (env) return;
    if (opts.window_mode != applied) {
        applied = opts.window_mode;
        settle = 60;
        PostMessageA(main_window, WM_APP + 7, (WPARAM)applied, 0);
        return;
    }
    if (settle > 0) { settle--; return; }
    const int is_fs = !(GetWindowLongA(main_window, GWL_STYLE) & WS_CAPTION);
    if (!is_fs && applied != 0) {
        opts.window_mode = applied = 0;
        menu_refresh = true;
        save();
    } else if (is_fs && applied == 0) {
        opts.window_mode = applied = 1;
        menu_refresh = true;
        save();
    }
}

/// A rate over the half-second that just ended. The first call only starts that interval: the frames since launch,
/// divided by one second, were shown as the rate the moment the counter was turned on.
bool fps_take(int64_t now, int64_t shown, int64_t game, int64_t* next, int64_t* last_shown, int64_t* last_game,
              double* shown_rate, double* game_rate) {
    if (now < *next) return false;
    const bool have = *next != 0;
    if (have) {
        const double secs = (now - *next + 500000000) / 1e9;
        *shown_rate = (shown - *last_shown) / secs;
        *game_rate = (game - *last_game) / secs;
    }
    *last_shown = shown;
    *last_game = game;
    *next = now + 500000000;
    return have;
}

void menu_option_set(int id, int value) {
    if (id != 7) return;
    opts.mouse_sens = std::min(std::max(value, 10), 500);   // (the keys work while the menu is closed: it shows it when opened)
    save();
}

// ---- the software keyboard overlay: 6 columns x 7 rows (A-Z, 0-9, SPACE, BACK, DONE, CANCEL, SHIFT) ----
constexpr int kSwkbdCols = 6, kSwkbdRows = 7;
static const char* const kSwkbdKeys[kSwkbdRows][kSwkbdCols] = {
    {"A", "B", "C", "D", "E", "F"},
    {"G", "H", "I", "J", "K", "L"},
    {"M", "N", "O", "P", "Q", "R"},
    {"S", "T", "U", "V", "W", "X"},
    {"Y", "Z", "0", "1", "2", "3"},
    {"4", "5", "6", "7", "8", "9"},
    {"SPACE", "BACK", "DONE", "CANCEL", "SHIFT", ""},
};
static int swkbd_sel = 0, swkbd_seq_seen = 0;
static bool swkbd_shift = false;   // false: uppercase labels (the grid's default), true: lowercase letters
static std::string swkbd_text, swkbd_header, swkbd_sub, swkbd_guide;
static bool swkbd_redraw = false;
static int swkbd_max = 0, swkbd_min = 0;   // the game's length limits, in UTF-16 units
static bool swkbd_refused = false;   // DONE was pressed below the minimum: the field says so until the text changes
static bool swkbd_kbd = false;   // a text box for keyboard players; the first pad press turns it into the grid

static size_t swkbd_units(const std::string& t) { return swkbd_utf8_units(t.c_str()); }
// UTF-8 text through GDI: the real one reads TextOutA in the ANSI code page
static void text_out(HDC dc, int x, int y, const std::string& t) {
#ifdef _WIN32
    wchar_t w[512];
    const int n = MultiByteToWideChar(CP_UTF8, 0, t.data(), (int)t.size(), w, 512);
    TextOutW(dc, x, y, w, n);
#else
    TextOutA(dc, x, y, t.c_str(), (int)t.size());
#endif
}

static void paint_swkbd(HDC dc, uint32_t w, uint32_t h, int s) {
    vgrad(dc, 0, 0, (int)w, (int)h, kPanelTop, kPanelBottom);
    SetBkMode(dc, TRANSPARENT);
    HFONT title = font(22 * s, FW_SEMIBOLD, true), body = font(16 * s, FW_NORMAL), meta = font(14 * s, FW_NORMAL);
    HGDIOBJ old = SelectObject(dc, title);
    vgrad(dc, 0, 0, (int)w, 36 * s, kTitleTop, kTitleBottom);
    fill(dc, 0, 34 * s, (int)w, 2 * s, kRuleWarm);
    SetTextColor(dc, kTextWarm);
    const char* heading = "Text Entry";
    TextOutA(dc, 16 * s, 7 * s, heading, (int)strlen(heading));
    SelectObject(dc, meta);
    SetTextColor(dc, kTextMuted);
    if (!swkbd_header.empty()) {
        text_out(dc, 16 * s, 39 * s, swkbd_header.substr(0, swkbd_utf8_fit(swkbd_header.c_str(), 72)));
    }
    if (!swkbd_sub.empty()) {
        text_out(dc, 16 * s, 55 * s, swkbd_sub.substr(0, swkbd_utf8_fit(swkbd_sub.c_str(), 72)));
    }
    if (!swkbd_guide.empty() && swkbd_text.empty()) {
        text_out(dc, 16 * s, 71 * s, swkbd_guide.substr(0, swkbd_utf8_fit(swkbd_guide.c_str(), 84)));
    }
    // the text field
    const int fy = 90 * s, fh = 30 * s;
    fill(dc, 16 * s, fy, (int)w - 32 * s, fh, kFieldFill);
    frame(dc, 16 * s, fy, (int)w - 32 * s, fh, std::max(1, s), kFieldEdge);
    SelectObject(dc, body);
    SetTextColor(dc, kTextWarm);
    std::string shown = swkbd_text.size() > 56 ? swkbd_text.substr(swkbd_utf8_fit(swkbd_text.c_str(), swkbd_text.size() - 56)) : swkbd_text;
    if (shown.empty()) shown = "(empty)";
    text_out(dc, 24 * s, fy + 7 * s, shown);
    {   // the count against the limit, or why DONE did nothing
        char note[64];
        const int need = std::max(swkbd_min, 1);
        if (swkbd_refused) snprintf(note, sizeof note, "at least %d character%s", need, need == 1 ? "" : "s");
        else snprintf(note, sizeof note, "%zu/%d", swkbd_units(swkbd_text), swkbd_max);
        SIZE nz{};
        GetTextExtentPoint32A(dc, note, (int)strlen(note), &nz);
        SetTextColor(dc, swkbd_refused ? kAmber : kTextMuted);
        TextOutA(dc, (int)w - 24 * s - nz.cx, fy + 7 * s, note, (int)strlen(note));
    }
    if (swkbd_kbd) {
        SelectObject(dc, body);
        SetTextColor(dc, kTextMuted);
        const char* hint = "Enter confirm   Esc cancel";
        TextOutA(dc, 16 * s, 126 * s, hint, (int)strlen(hint));
        SelectObject(dc, old);
        DeleteObject(meta);
        DeleteObject(title);
        DeleteObject(body);
        return;
    }
    // the key grid
    const int gap = 6 * s, grid_y = 128 * s;
    const int cw = ((int)w - 32 * s - (kSwkbdCols - 1) * gap) / kSwkbdCols, ch = 42 * s;
    HFONT key_font = font(15 * s, FW_NORMAL);
    SelectObject(dc, key_font);
    for (int r = 0; r < kSwkbdRows; r++) {
        for (int c = 0; c < kSwkbdCols; c++) {
            const char* k = kSwkbdKeys[r][c];
            if (!k || !*k) continue;
            char lower[2] = {0};
            const char* label = k;
            if (swkbd_shift && k[0] >= 'A' && k[0] <= 'Z' && !k[1]) {
                lower[0] = (char)(k[0] - 'A' + 'a');
                label = lower;
            }
            const int x = 16 * s + c * (cw + gap), y = grid_y + r * (ch + 4 * s);
            const bool sel = r * kSwkbdCols + c == swkbd_sel;
            vgrad3(dc, x, y, cw, ch, sel ? kSelTop : kBarTop, sel ? kSelMid : kBarMid, sel ? kSelBot : kBarBot);
            frame(dc, x, y, cw, ch, std::max(1, s), sel ? kAmber : kBarEdge);
            SetTextColor(dc, sel ? kTextWarm : RGB(214, 202, 190));
            SIZE sz{};
            GetTextExtentPoint32A(dc, label, (int)strlen(label), &sz);
            TextOutA(dc, x + (cw - sz.cx) / 2, y + (ch - sz.cy) / 2, label, (int)strlen(label));
        }
    }
    SelectObject(dc, body);
    SetTextColor(dc, kTextMuted);
    // the physical buttons swkbd_tick reads, named for the pad's family
    static const char* const shape[4] = {"Cross", "Circle", "Square", "Triangle"};
    const int fam = pad_family_now();
    auto face = [&](int pos) -> std::string {
        const int mk = pad_glyph_mark(fam, pos);
        return mk < GLYPH_CROSS ? std::string(1, (char)('A' + mk)) : shape[mk - GLYPH_CROSS];
    };
    const bool ps = fam == HOS_PAD_FAMILY_PLAYSTATION, sw = fam == HOS_PAD_FAMILY_SWITCH;
    const std::string hint = "D-pad/stick move   " + face(HOS_PAD_SOUTH) + " select   " + face(HOS_PAD_EAST) + " backspace   " +
                             (ps ? "Options" : sw ? "+" : "Menu") + " submit   " + (ps ? "Share/Create" : sw ? "-" : "View") + " cancel";
    TextOutA(dc, 16 * s, 464 * s, hint.c_str(), (int)hint.size());
    SelectObject(dc, old);
    DeleteObject(meta);
    DeleteObject(key_font);
    DeleteObject(title);
    DeleteObject(body);
}
static void redraw_swkbd(int s) {
    gdi_draw(menu_bmp, 640u * s, (swkbd_kbd ? 148u : 500u) * s, paint_swkbd, s);
}

static void swkbd_backspace() {
    if (!swkbd_text.empty()) swkbd_text.resize(swkbd_utf8_fit(swkbd_text.c_str(), swkbd_text.size() - 1));
}

static void swkbd_hide(void) {
    swkbd_ui = false;
    swkbd_seq_seen = 0;
    swkbd_shift = false;
    swkbd_redraw = false;
    if (app_window()) PostMessageA(app_window(), WM_APP + 9, plugin_overlay_takes_input(), 0);   // (a plugin text box keeps its input)
    if (app_window()) PostMessageA(app_window(), WM_APP + 8, plugin_overlay_takes_input(), 0);
}
static void swkbd_complete(int result) {
    if (host && host->swkbd_finish) host->swkbd_finish(swkbd_seq_seen, result, result == 0 ? swkbd_text.c_str() : "");
    logf("swkbd: overlay %s (%zu bytes)", result ? "cancel" : "submit", swkbd_text.size());
    swkbd_hide();
}

// appends a code point at a time while it fits the game's limit (and the host's 1000-byte copy)
static void swkbd_append(const std::string& add) {
    static int logged;
    size_t dropped = 0, units = swkbd_units(swkbd_text);
    for (size_t i = 0; i < add.size();) {
        uint32_t cp;
        const size_t len = swkbd_utf8_next((const unsigned char*)add.c_str() + i, &cp), u = cp >= 0x10000 ? 2 : 1;
        if (units + u <= (size_t)swkbd_max && swkbd_text.size() + len <= 1000) swkbd_text.append(add, i, len), units += u;
        else dropped++;
        i += len;
    }
    if (dropped && logged++ < 8) logf("swkbd: input clamped at max length %d (%zu dropped)", swkbd_max, dropped);
    swkbd_refused = false;
}

// DONE and START: refused below the minimum (empty is always below)
static bool swkbd_submit() {
    const size_t n = swkbd_units(swkbd_text);
    const int need = std::max(swkbd_min, 1);
    if (n >= (size_t)need) return swkbd_complete(0), true;
    static int logged;
    if (logged++ < 8) logf("swkbd: DONE refused: %zu characters, at least %d needed", n, need);
    swkbd_refused = true;
    return false;
}

// the Insert menu's close: a typed FPS value is kept, and the next open starts on the options page
static void menu_close(const char* why) {
    fps_commit_buf(true), fps_drop = false;
    open_now = false;
    page = 0, listening = 0;
    logf("menu: closed (%s)", why);
}

static void swkbd_poll_host() {
    if (!host || !host->swkbd_pending) return;
    const int seq = host->swkbd_pending();
    if (!seq) {
        if (swkbd_ui.load()) swkbd_hide();
        return;
    }
    if (seq == swkbd_seq_seen) return;
    if (!host->swkbd_request) return;
    char init[1024] = {0}, hdr[512] = {0}, sub[512] = {0}, guide[1024] = {0};
    int len_max = 0, len_min = 0, keyboard = 0;
    const int got = host->swkbd_request(init, sizeof init, hdr, sizeof hdr, sub, sizeof sub, guide, sizeof guide, &len_max, &len_min, &keyboard);
    if (got != seq) return;   // (the request timed out or was unplugged before we read it)
    swkbd_seq_seen = seq;
    swkbd_max = len_max, swkbd_min = len_min;
    swkbd_kbd = keyboard != 0;
    swkbd_text.clear();
    swkbd_append(init);
    swkbd_header = hdr;
    swkbd_sub = sub;
    swkbd_guide = guide;
    swkbd_sel = 0;
    swkbd_shift = false;
    edit_end(false);
    edit_text.clear();
    if (open_now.load()) menu_close("swkbd");
    swkbd_ui = true;
    swkbd_redraw = true;
    typed_chars();
    if (app_window()) PostMessageA(app_window(), WM_APP + 9, 1, 0);
    if (app_window()) PostMessageA(app_window(), WM_APP + 8, 1, 0);
    logf("swkbd: overlay open (request %d, %s)", seq, swkbd_kbd ? "text box" : "grid");
}


static void swkbd_tick(int scale, bool mine, const bool press[17], uint32_t pad_press) {
    if (swkbd_redraw) {
        swkbd_redraw = false;
        redraw_swkbd(scale);
        return;
    }
    bool changed = false;
    if (mine) {
        const std::string chars = typed_chars();
        if (!chars.empty()) {
            swkbd_append(chars);
            changed = true;
        }
    }
    if (swkbd_kbd && pad_press) {   // (a stick past the menu threshold counts too, as it does for the prompts)
        swkbd_kbd = false;
        if (host && host->swkbd_style) host->swkbd_style(swkbd_seq_seen, 0);
        logf("swkbd: pad press, text box -> grid");
        redraw_swkbd(scale);
        return;
    }
    int r = swkbd_sel / kSwkbdCols, c = swkbd_sel % kSwkbdCols;
    if (!swkbd_kbd) {
        if (press[1] && r > 0) r--, changed = true;
        if (press[2] && r < kSwkbdRows - 1) r++, changed = true;
        if (press[3] && c > 0) c--, changed = true;
        if (press[4] && c < kSwkbdCols - 1) c++, changed = true;
    }
    if (r == kSwkbdRows - 1 && c > 4) c = 4;
    swkbd_sel = r * kSwkbdCols + c;
    if (press[8] || press[9] || (pad_press & (1u << HOS_PAD_EAST))) {
        swkbd_backspace();
        swkbd_refused = false;
        changed = true;
    }
    if (press[7] || (pad_press & (1u << HOS_PAD_START))) {
        if (swkbd_submit()) return;
        changed = true;
    }
    if (press[5] || (pad_press & (1u << HOS_PAD_BACK))) {
        swkbd_complete(0x29F);
        return;
    }
    if (pad_press & (1u << HOS_PAD_SOUTH)) {
        const char* k = kSwkbdKeys[r][c];
        if (k && *k) {
            if (!strcmp(k, "SPACE")) swkbd_append(" "), changed = true;
            else if (!strcmp(k, "BACK")) swkbd_backspace(), swkbd_refused = false, changed = true;
            else if (!strcmp(k, "DONE")) { if (swkbd_submit()) return; changed = true; }
            else if (!strcmp(k, "CANCEL")) { swkbd_complete(0x29F); return; }
            else if (!strcmp(k, "SHIFT")) { swkbd_shift = !swkbd_shift; changed = true; }
            else if (k[0] >= 'A' && k[0] <= 'Z' && !k[1]) {
                const char one[2] = {swkbd_shift ? (char)(k[0] - 'A' + 'a') : k[0], 0};
                swkbd_append(one);
                changed = true;
            } else swkbd_append(k), changed = true;
        }
    }
    if (changed) redraw_swkbd(scale);
}

static void fps_tick(int scale);
void menu_tick() {
    fullscreen_tick();
    swkbd_poll_host();
    enum { K_N = 17 };
    static bool held[K_N];
    static const int keys[K_N] = {VK_INSERT, VK_UP, VK_DOWN, VK_LEFT, VK_RIGHT, VK_ESCAPE, VK_F1,   // (F1: for keyboards without Insert)
                                  VK_RETURN, VK_DELETE, VK_BACK,
                                  'Q', 'E', VK_TAB,   // (the tabs: Q and E, Tab and Shift+Tab)
                                  VK_PRIOR, VK_NEXT, VK_HOME, VK_END};   // (the long lists: a page, the ends)
    HWND fg = GetForegroundWindow();
    DWORD pid = 0;
    if (fg) GetWindowThreadProcessId(fg, &pid);
#ifdef _WIN32
    const HWND main_w = app_window();
    const bool mine = main_w ? (fg == main_w) : (pid == GetCurrentProcessId());
#else
    const bool mine = pid == GetCurrentProcessId();
#endif
    bool press[K_N] = {};
    for (int i = 0; i < K_N; i++) {
        const bool down = mine && (GetAsyncKeyState(keys[i]) & 0x8000) != 0;
        const bool queued = host && host->take_key_press && host->take_key_press(keys[i]);
        press[i] = mine && (queued || (down && !held[i]));   // the key queue is never fed on Windows: count the polled edge too
        held[i] = down;
    }
    // (afterglow) the gamepads, by position: Home, or Select and Start together, as Insert; the D-pad as the arrows,
    // the bottom face button as Enter, the right one as Esc (not while a binding waits for its button)
    static uint32_t pad_held = 0;
    const uint32_t raw = host && host->pad_raw ? host->pad_raw() : 0;
    uint32_t pad_press = raw & ~pad_held;
    // (M1) which input drew the menu last: the hint line shows the pad's buttons after a pad press, the keys' names otherwise
    bool key_press = false;
    for (int i = 0; i < K_N; i++) key_press = key_press || press[i];
    bool hint_flip = false;
    if (key_press && last_pad) last_pad = false, hint_flip = true;
    if (pad_press && !last_pad) last_pad = true, hint_flip = true;
    const uint32_t chord = 1u << HOS_PAD_BACK | 1u << HOS_PAD_START;
    static int64_t chord_since = 0;
    static bool chord_fired = false;
    bool chord_now = false;
    if ((raw & chord) == chord) {
        const int64_t t = prof_now();
        if (!chord_since) chord_since = t;
        else if (!chord_fired && t - chord_since >= 500000000LL) chord_fired = true, chord_now = true;
    } else {
        chord_since = 0, chord_fired = false;
    }
    pad_held = raw;
    auto pad = [&](int p) { return listening != 1 && (pad_press >> p & 1) != 0; };
    if (pad(HOS_PAD_GUIDE) || chord_now) press[0] = true;
    {   // holding an arrow, D-pad, or left stick repeats it: after 0.35 s, 12/s, then 30/s after 1.5 s
        static int64_t held_since[5], next_repeat[5];
        const int pads[5] = {0, HOS_PAD_UP, HOS_PAD_DOWN, HOS_PAD_LEFT, HOS_PAD_RIGHT};
        const int lstick[5] = {0, 24, 25, 26, 27};
        const int64_t t = prof_now();
        // (M5b) HOS_MENU_REPEAT_GAP=1: after a poll gap over 150 ms a tap still reads as down and would step twice,
        // so held keys restart their hold instead
        static const bool gap_knob = getenv("HOS_MENU_REPEAT_GAP") && atoi(getenv("HOS_MENU_REPEAT_GAP")) != 0;
        static int64_t last_poll;
        static int gap_logged;
        const int64_t gap = last_poll ? t - last_poll : 0;
        const bool stalled = gap_knob && gap > 150000000LL;
        last_poll = t;
        if (stalled && gap_logged++ < 8) logf("vk: menu: %.0f ms since the last poll, held keys restart", (double)gap / 1e6);
        for (int i = 1; i <= 4; i++) {
            const bool down = held[i] || ((open_now.load() || swkbd_ui.load()) && listening != 1 && ((raw >> pads[i] & 1) || (raw >> lstick[i] & 1)));
            if (!down) { held_since[i] = 0; continue; }
            if (stalled && held_since[i]) { held_since[i] = t, next_repeat[i] = t + 350000000LL; continue; }
            if (!held_since[i]) { held_since[i] = t, next_repeat[i] = t + 350000000LL; continue; }
            if (t >= next_repeat[i] && (open_now.load() || swkbd_ui.load()) && listening == 0) {
                press[i] = true;
                next_repeat[i] = t + (t - held_since[i] > 1500000000LL ? 33000000LL : 83000000LL);
            }
        }
    }
    if ((open_now.load() || swkbd_ui.load()) && listening != 1) {
        press[1] |= pad(HOS_PAD_UP) || pad(24), press[2] |= pad(HOS_PAD_DOWN) || pad(25);
        press[3] |= pad(HOS_PAD_LEFT) || pad(26), press[4] |= pad(HOS_PAD_RIGHT) || pad(27);
    }
    if (open_now.load() && listening != 1) {
        press[5] |= pad(HOS_PAD_EAST), press[7] |= pad(HOS_PAD_SOUTH);
    }
    if (swkbd_ui.load()) {
        swkbd_tick(scale_of(dev.swap_extent.height), mine, press, pad_press);
        fps_tick(scale_of(dev.swap_extent.height));
        return;
    }
    {   // RX_VK_MENU_SCRIPT (test runs, which never have the focus): timed menu keys,
        // "<seconds>:<INS|F1|UP|DOWN|LEFT|RIGHT|ESC|ENTER|Q|E|TAB|PGUP|PGDN|HOME|END>,..."
        static const char* next = getenv("RX_VK_MENU_SCRIPT");
        static const int64_t start = prof_now();
        double at;
        char key[8];
        int n = 0;
        if (next && sscanf(next, "%lf:%7[A-Z0-9]%n", &at, key, &n) == 2 && (prof_now() - start) / 1e9 >= at) {
            // (M1c: the menu's own keys, by press[] index. F1 and HOME are here for the keyboard runs: a test run has no
            // focus, so the window's key state never reaches the menu, and Q/E are the same indices as TABL/TABR)
            static const char* names[17] = {"INS", "UP", "DOWN", "LEFT", "RIGHT", "ESC", "F1", "ENTER", "", "", "Q", "E",
                                            "TAB", "PGUP", "PGDN", "HOME", "END"};
            for (int i = 0; i < 17; i++) press[i] |= *names[i] && !strcmp(key, names[i]);
            if (!strcmp(key, "TABL")) press[10] = true;   // (the spellings the runs before M1c used, kept)
            if (!strcmp(key, "TABR")) press[12] = true;
            logf("vk: menu: RX_VK_MENU_SCRIPT key %s at %.1f s", key, at);   // (M4b: which of the timed keys fired, and when)
            next = next[n] == ',' ? next + n + 1 : nullptr;
        }
    }
    bool tab_left = press[10] || pad(HOS_PAD_LSHOULDER) || pad(HOS_PAD_LTRIGGER);
    bool tab_right = press[11] || press[12] || pad(HOS_PAD_RSHOULDER) || pad(HOS_PAD_RTRIGGER);
    if (press[12] && (GetAsyncKeyState(VK_SHIFT) & 0x8000)) tab_left = true, tab_right = false;
    const int scale = scale_of(dev.swap_extent.height), win_h = (int)dev.swap_extent.height;
    bool changed = scale != cur_scale || win_h != menu_win_h || menu_refresh || hint_flip;
    menu_refresh = false;
    cur_scale = scale;
    // (afterglow) the mouse, while the menu is open: the cursor in the menu's pixels (mx, my), whether it moved since the
    // last frame, and its clicks and wheel since then (vk_menu_hit.h)
    AgVkPointer ptr{};
    int mx = -1, my = -1, mw = 0, mh = 0;
    bool mouse = false, moved = false;
    if (open_now.load() && host && host->pointer) {
        mouse = host->pointer(&ptr) != 0;
        {
            std::lock_guard lk(bmp_mu);
            mw = (int)menu_bmp.w, mh = (int)menu_bmp.h;
        }
        int ix = 0, iy = 0, x0 = 0, y0 = 0;
        menu_hit::to_image(ptr.x, ptr.y, ptr.width, ptr.height, (int)dev.swap_extent.width, (int)dev.swap_extent.height,
                           &ix, &iy);
        menu_hit::origin((int)dev.swap_extent.width, (int)dev.swap_extent.height, mw, mh, &x0, &y0);
        if (mouse) mx = ix - x0, my = iy - y0;
        static int last_x = -1, last_y = -1, last_map[6] = {-1, -1, -1, -1, -1, -1};
        // (M4a-4: a live resize moves the menu under a still cursor; re-baseline instead of selecting the row under it)
        const int map[6] = {ptr.width, ptr.height, (int)dev.swap_extent.width, (int)dev.swap_extent.height, mw, mh};
        bool remapped = false;
        for (int i = 0; i < 6; i++) remapped = remapped || map[i] != last_map[i], last_map[i] = map[i];
        moved = mouse && mouse_read && !remapped && (mx != last_x || my != last_y);   // (not the first read: a resting
        last_x = mx, last_y = my, mouse_read = true;                                  // cursor is not a move)
        if (!mouse) ptr.pressed = 0, ptr.wheel = 0;
    }
    static bool digit_held[10] = {};
    int digit_hit = -1;
    for (int d = 0; d < 10; d++) {
        const int vk_top = '0' + d, vk_pad = VK_NUMPAD0 + d;
        const bool down = mine && (((GetAsyncKeyState(vk_top) & 0x8000) != 0) || ((GetAsyncKeyState(vk_pad) & 0x8000) != 0));
        const bool queued = host && host->take_key_press && (host->take_key_press(vk_top) || host->take_key_press(vk_pad));
        if (mine && (queued || (down && !digit_held[d]))) digit_hit = d;
        digit_held[d] = down;
    }
    if (press[0] || press[6]) {
        if (open_now.load()) fps_commit_buf(true), fps_drop = false, edit_end(true);
        open_now = !open_now.load(), changed = true;
        page = 0, listening = 0;
        // (the layout row shows the controls as they are: host/nn_hid.c keeps them, the ini's pad_ lines, and a saved
        // layout is not applied over them at start)
        if (open_now.load()) opts.pad_layout = detect_pad_layout(), online_from_ini(), check_forget(), plug_page = 0, plug_load();
        logf("menu: %s (%s)", open_now.load() ? "opened" : "closed", chord_now ? "pad MINUS+PLUS" : pad(HOS_PAD_GUIDE) ? "pad HOME" : "key");
    }
    if (open_now.load() && press[15] && !edit_row) press[5] = true;   // (Home closes, as the hint line says: it never opens the menu)
    if (open_now.load() && page == 1) {   // (afterglow) the Controls page
        if (!can_bind()) page = 0;
        else if (listening) {
            if (press[5] || prof_now() > listen_end) listening = 0, changed = true;   // (Esc, or nothing for a while)
            else if (listening == 1) {
                const uint32_t btn_mask = ((1u << HOS_PAD_N) - 1u) & ~(1u << HOS_PAD_GUIDE);
                if (!listen_armed) listen_armed = (raw & btn_mask) == 0;
                else if (const uint32_t p = pad_press & btn_mask) {
                    int bit = 0;
                    while (!(p >> bit & 1)) bit++;
                    host->bind(HOS_BIND_PAD, controls[csel].button, 0, bit);
                    listening = 0, changed = true;
                    opts.pad_layout = detect_pad_layout();
                    save();
                }
            } else {
                int down = 0;
                for (int k : bindable_keys())
                    if (mine && (GetAsyncKeyState(k) & 0x8000)) {
                        down = k;
                        break;
                    }
                if (!listen_armed) listen_armed = !down;
                else if (down) {
                    host->bind(HOS_BIND_KEY, controls[csel].button, 0, down);
                    host->bind(HOS_BIND_KEY, controls[csel].button, 1, 0);
                    listening = 0, changed = true;
                    save();
                }
            }
        } else {
            if (mouse) {   // (the mouse: the row under it selected, a click on a binding listens for its new input, on
                           // Reset resets; the wheel moves the selection, a right click goes back)
                const menu_hit::Hit hit = menu_hit::controls(mx, my, scale, mw, mh, kControls);
                const bool on = hit.part == menu_hit::kCtlRow || hit.part == menu_hit::kCtlCell;
                if (on && (moved || ptr.pressed)) {
                    if (hit.index != csel) csel = hit.index, changed = true;
                    if (hit.part == menu_hit::kCtlCell && !keys_only(csel) && ccol != hit.side) ccol = hit.side, changed = true;
                }
                if (ptr.pressed & HOS_MOUSE_LEFT) {
                    if (hit.part == menu_hit::kCtlCell || (hit.part == menu_hit::kCtlRow && hit.index == kControls))
                        press[7] = true;   // (as Enter)
                }
                if (ptr.pressed & HOS_MOUSE_RIGHT) press[5] = true;
                if (ptr.wheel) csel = ((csel - ptr.wheel) % (kControls + 1) + kControls + 1) % (kControls + 1), changed = true;
            }
            if (press[5]) page = 0, changed = true;
            if (press[1]) csel = (csel + kControls) % (kControls + 1), changed = true;
            if (press[2]) csel = (csel + 1) % (kControls + 1), changed = true;
            if ((press[3] || press[4]) && csel < kControls && !keys_only(csel)) ccol ^= 1, changed = true;
            if (keys_only(csel)) ccol = 1;   // (the stick's and the camera's directions: keys only)
            if (press[7]) {
                if (csel == kControls) {
                    host->bind(HOS_BIND_PAD, -1, 0, 0);
                    opts.pad_layout = 0;
                    save();
                }
                else listening = ccol ? 2 : 1, listen_armed = false, listen_end = prof_now() + 6000000000LL;
                changed = true;
            }
            if ((press[8] || press[9]) && csel < kControls) {
                if (ccol == 0) {
                    host->bind(HOS_BIND_PAD, controls[csel].button, 0, -1);
                    opts.pad_layout = detect_pad_layout();
                }
                else for (int k = 0; k < 2; k++) host->bind(HOS_BIND_KEY, controls[csel].button, k, 0);
                changed = true;
                save();
            }
        }
        if (changed) redraw_menu(scale, win_h);
    } else if (open_now.load()) {
        if (std::lock_guard lk(check_mu); check_new) check_new = false, changed = true;
        {   // (a plugin's page, as it is now)
            static int64_t plug_next = 0;
            if (const int64_t t = prof_now(); t >= plug_next && !edit_row && drag_row < 0)
                plug_next = t + 500000000LL, changed |= plug_load();
        }
        if (edit_row && mouse && (ptr.pressed & HOS_MOUSE_LEFT)) edit_end(true), changed = true;   // (and the click does what it does)
        if (edit_row) {   // (every key is the text's)
            const std::string chars = mine ? typed_chars() : "";
            const size_t room = kTypedMax - 1 - edit_text.size();
            edit_text += chars.substr(0, room);
            if (press[8]) edit_text.clear();
            if (press[9] && !edit_text.empty()) {
                while (edit_text.size() > 1 && (edit_text.back() & 0xC0) == 0x80) edit_text.pop_back();
                edit_text.pop_back();
            }
            changed |= !chars.empty() || press[7] || press[8] || press[9];
            if (press[5] || (mouse && (ptr.pressed & HOS_MOUSE_RIGHT))) edit_end(false), changed = true;
            else if (press[7]) edit_end(true);
            memset(press, 0, sizeof press);
            tab_left = tab_right = mouse = false, digit_hit = -1;
        }
        bool swallow_fps = false, just_closed_fps_drop = false;
        if (fps_drop && fps_drop_rect.valid && mouse) {
            const bool inside = mx >= fps_drop_rect.x && mx < fps_drop_rect.x + fps_drop_rect.w &&
                                my >= fps_drop_rect.y && my < fps_drop_rect.y + fps_drop_rect.h;
            if (inside) {
                swallow_fps = true;
                const int idx = agvk::menu_hit::dropdown_index(
                    my, fps_drop_rect.y, fps_drop_rect.pad, fps_drop_rect.item_h, fps_drop_rect.shown);
                if (idx >= 0 && (moved || ptr.pressed)) {
                    const int li = fps_drop_rect.first + idx;
                    if (li != fps_drop_sel) fps_drop_sel = li, changed = true;
                }
                if ((ptr.pressed & HOS_MOUSE_LEFT) && idx >= 0) {
                    const std::vector<int> list = fps_menu_list();
                    const int li = fps_drop_rect.first + idx;
                    if (Row* r = fps_row(); r && li >= 0 && li < (int)list.size()) set_row(*r, list[li], 0);
                    fps_drop = false, changed = true;
                }
                if (ptr.wheel) {
                    fps_drop_sel = (fps_drop_sel - ptr.wheel % fps_drop_rect.count + fps_drop_rect.count) % fps_drop_rect.count;
                    changed = true;
                }
            } else if (ptr.pressed & (HOS_MOUSE_LEFT | HOS_MOUSE_RIGHT)) {
                fps_drop = false, just_closed_fps_drop = true, changed = true;
                if (ptr.pressed & HOS_MOUSE_RIGHT) swallow_fps = true;
            }
        }
        if (fps_edit && mouse && (ptr.pressed & HOS_MOUSE_RIGHT)) {
            fps_edit = false, fps_replace = false, fps_buf[0] = 0, swallow_fps = true, changed = true;
        }
        if (mouse && !swallow_fps) {   // (the mouse: see the top of this file)
            const int count = tab_row_count(cur_tab);
            const ShownRows sr = rows_now();
            const menu_hit::Hit hit = menu_hit::options(mx, my, scale, mw, mh, tabs_shown(),
                                                       menu_hit::Rows{menu_fit.row_h, sr.shown, sr.first}, row_value_l, row_slider);
            const int ht = hit.part == menu_hit::kTab ? hit.index : hit.part == menu_hit::kTabPrev ? TAB_COUNT
                         : hit.part == menu_hit::kTabNext ? TAB_COUNT + 1 : -1;
            if (ht != hover_tab) hover_tab = ht, changed = true;
            int& sel = tab_selected[cur_tab];
            const bool on_row = hit.part == menu_hit::kRow || hit.part == menu_hit::kSlider;
            if (drag_row >= 0) {   // (a slider held: it follows the cursor's x until let go)
                Row& d = rows[tab_row_to_global(cur_tab, drag_row)];
                if (!(ptr.held & HOS_MOUSE_LEFT) || !d.value) {
                    drag_row = -1;
                    save();
                } else {
                    const int v = menu_hit::slider_value(menu_hit::slider_drag(mx, scale), d.lo, d.hi, d.step);
                    if (v != *d.value) set_row(d, v, v > *d.value ? 1 : -1, false), changed = true;
                }
            } else if (on_row && (moved || ptr.pressed) && hit.index != sel) {
                sel = hit.index, changed = true;
            }
            if ((ptr.pressed & HOS_MOUSE_LEFT) && drag_row < 0) {
                if (hit.part == menu_hit::kTabPrev) tab_left = true;
                else if (hit.part == menu_hit::kTabNext) tab_right = true;
                else if (hit.part == menu_hit::kTab && hit.index != cur_tab) cur_tab = hit.index, changed = true;
                else if (hit.part == menu_hit::kSlider) {
                    Row& d = rows[tab_row_to_global(cur_tab, hit.index)];
                    drag_row = hit.index;
                    const int v = menu_hit::slider_value(hit.permille, d.lo, d.hi, d.step);
                    if (v != *d.value) set_row(d, v, v > *d.value ? 1 : -1, false);
                    changed = true;
                } else if (hit.part == menu_hit::kRow) {
                    Row& d = rows[tab_row_to_global(cur_tab, hit.index)];
                    if (d.value != &opts.fps_limit) fps_commit_buf(true);
                    if (d.value == &opts.fps_limit && !row_off(d)) {
                        const int field_r = mw - menu_hit::kValueRight * scale;
                        const int drop_x = field_r - 22 * scale;
                        if (mx >= menu_hit::kFieldL * scale && mx < drop_x) {
                            if (!fps_edit) fps_start_edit(0);
                        } else if (!just_closed_fps_drop) {
                            fps_open_drop();
                        }
                        changed = true;
                    } else if (!d.value) press[7] = true;   // (a page, a typed row, the check: as Enter)
                    else if (d.hi - d.lo == d.step || hit.side >= 0) press[4] = true;   // (a toggle flips; the right half, or the name, as Right)
                    else press[3] = true;                                               // (the left half as Left)
                }
            }
            if (!swallow_fps && (ptr.pressed & HOS_MOUSE_RIGHT)) press[5] = true;   // (as Esc)
            if (ptr.wheel && drag_row < 0) {
                Row& d = rows[tab_row_to_global(cur_tab, sel)];
                const bool on_value = on_row && hit.index == sel && d.value &&
                                      (hit.part == menu_hit::kSlider || hit.side != 0);
                if (hit.part == menu_hit::kTab || hit.part == menu_hit::kTabPrev || hit.part == menu_hit::kTabNext) {
                    if (ptr.wheel > 0) tab_left = true;
                    else tab_right = true;
                } else if (on_value) {   // (over a value: it changes, up for the wheel away; a slider stops at its ends)
                    const int dir = ptr.wheel > 0 ? 1 : -1;
                    for (int n = ptr.wheel > 0 ? ptr.wheel : -ptr.wheel; n > 0; n--) {
                        const int v = *d.value + dir * d.step;
                        if (stops_at_ends(d) && (v < d.lo || v > d.hi)) break;
                        set_row(d, v, dir);
                    }
                    changed = true;
                } else if (on_row || hit.part == menu_hit::kNone) {   // (elsewhere on the menu: the selection moves)
                    sel = ((sel - ptr.wheel) % count + count) % count, changed = true;
                }
            }
        }
        if (fps_drop) {
            const std::vector<int> list = fps_menu_list();
            const int n = (int)list.size();
            if (press[5]) fps_drop = false, press[5] = false, changed = true;
            if (press[1] && n) fps_drop_sel = (fps_drop_sel + n - 1) % n, press[1] = false, changed = true;
            if (press[2] && n) fps_drop_sel = (fps_drop_sel + 1) % n, press[2] = false, changed = true;
            if (press[7] && n) {
                if (Row* r = fps_row()) set_row(*r, list[fps_drop_sel], 0);
                fps_drop = false, press[7] = false, changed = true;
            }
            if (digit_hit >= 0) fps_start_edit((char)('0' + digit_hit)), changed = true;
            press[3] = press[4] = false;
        } else if (fps_edit) {
            if (press[5] || (mouse && (ptr.pressed & HOS_MOUSE_RIGHT)))
                fps_edit = false, fps_replace = false, fps_buf[0] = 0, press[5] = false, changed = true;
            if (press[7]) fps_commit_buf(true), press[7] = false, changed = true;
            if (digit_hit >= 0) fps_handle_digit(digit_hit), changed = true;
            if (press[9]) {
                if (fps_replace) fps_buf[0] = 0, fps_replace = false;
                else if (const size_t n = strlen(fps_buf)) fps_buf[n - 1] = 0;
                changed = true;
            }
            press[3] = press[4] = false;
        } else if (fps_row_selected()) {
            if (digit_hit >= 0) fps_handle_digit(digit_hit), changed = true;
            else if (press[9]) {
                fps_start_edit(0);
                if (const size_t n = strlen(fps_buf)) fps_buf[n - 1] = 0;
                fps_replace = false, changed = true;
            }
        }
        if (press[5] && !press[15] && cur_tab == TAB_PLUGIN && plug_page) plug_open(plug_parent), press[5] = false, changed = true;
        if (press[5]) menu_close(pad(HOS_PAD_EAST) ? "pad B" : press[15] ? "home" : "esc");   // (Esc, and Home through press[5])
        // (the tabs: LB and RB, Q and E, or Tab)
        if (tab_left || tab_right || press[1] || press[2]) fps_commit_buf(true), fps_drop = false;
        if (tab_left) cur_tab = (cur_tab + tabs_shown() - 1) % tabs_shown(), changed = true;
        else if (tab_right) cur_tab = (cur_tab + 1) % tabs_shown(), changed = true;
        if (tab_left || tab_right) logf("menu: tab %s (row %d/%d)", tab_title(cur_tab), tab_selected[cur_tab] + 1, tab_row_count(cur_tab));
        const int tab_count = tab_row_count(cur_tab);
        int& selected = tab_selected[cur_tab];
        if (tab_count > 0) {
            if (press[1]) selected = (selected + tab_count - 1) % tab_count, changed = true;
            if (press[2]) selected = (selected + 1) % tab_count, changed = true;
        }
        if ((press[1] || press[2]) && tab_count)   // (M4b: the row the arrows land on, by name)
            logf("vk: menu: row %d of %d: %s", selected + 1, tab_count, rows[tab_row_to_global(cur_tab, selected)].name);
        if (tab_count > 0) {
            Row& r = rows[tab_row_to_global(cur_tab, selected)];
            if (press[1] || press[2]) logf("menu: row %s", r.name);
            if (press[7] && r.plug && !r.value && !(r.typed && !row_off(r))) plug_press(r), press[7] = press[3] = press[4] = false, changed = true;
            else if (press[7] && r.typed) edit_begin(r), changed = true;
            else if (press[7] && r.check) check_start(), changed = true;
            else if (press[7] && !r.value && !r.plug && can_bind()) page = 1, csel = 0, ccol = 0, changed = true;
            if (press[7] && r.value == &opts.fps_limit && !row_off(r)) {
                fps_open_drop();
                changed = true;
                press[7] = false;
            }
            if ((press[3] || press[4] || press[7]) && r.value) {   // (Enter, or the bottom face button, as Right)
                if (press[7]) press[4] = true;
                /* (M4a) a pick is a mode the user wants kept, and set_row's save() must not read the ini back over it:
                   set that before set_row, not after, or the first pick is the one save() still reverts */
                if (r.value == &opts.display_mode) disp_mode_known = true;
                set_row(r, *r.value + (press[4] ? r.step : -r.step), press[4] ? 1 : -1);   /* (M7: set_row logs the pick) */
                changed = true;
            }
        }
        const int64_t now = prof_now();
        if (changed) {   // (a new row or value: its name from the start, after a rest)
            marquee_pos = 0, marquee_next = now + kMarqueeRest;
        } else if (marquee_max > 0 && now >= marquee_next) {
            if (marquee_pos >= marquee_max) marquee_pos = 0, marquee_next = now + kMarqueeRest;   // (back to the start)
            else if (++marquee_pos >= marquee_max) marquee_next = now + kMarqueeRest;            // (rest at the end)
            else marquee_next = now + kMarqueeStep;
            changed = true;
        }
        if (changed) redraw_menu(scale, win_h);
    }
    {   // (afterglow) the window lets the mouse go while the menu is open, and takes it back after (host/display.c)
        static bool told = false;
        const bool now_open = open_now.load();
        if (!now_open) {
            if (drag_row >= 0) save();   // (a slider let go off the window: kept now)
            fps_commit_buf(true), edit_end(true);
            fps_drop = false, fps_drop_rect.valid = false;
            hover_tab = -1, drag_row = -1, mouse_read = false;
        }
        plugin_overlay_tick(mine, now_open);
        const bool free = now_open || plugin_overlay_takes_input();   // (a plugin's text box needs the cursor too)
        if (free != told && app_window()) {
            told = free;
            PostMessageA(app_window(), WM_APP + 8, (WPARAM)free, 0);
        }
    }
    fps_tick(scale);
}

static void fps_tick(int scale) {
    if (opts.show_fps) {
        static int64_t next = 0, last_game = 0, last_shown = 0;
        const int64_t now = prof_now();
        double shown = 0, game = 0;
        if (fps_take(now, shown_frames.load(), game_frames.load(), &next, &last_shown, &last_game, &shown, &game)) {
            snprintf(fps_text, sizeof fps_text, "%.0f", shown);
            if (opts.framegen >= 2) snprintf(fps_sub, sizeof fps_sub, "game %.0f", game);
            else fps_sub[0] = 0;
            fps_bmp.keyed = true;
            gdi_draw(fps_bmp, 120u * scale, 54u * scale, paint_fps, scale);
        }
    }
}

void menu_record(VkCommandBuffer cmd, VkImage dst, int slot, uint32_t w, uint32_t h, VkFormat format, bool shot) {
    const bool dst_rgba = swap_format_rgba(format);
    plugin_overlay_record(cmd, dst, format, slot, w, h, shot);
    if (opts.show_fps) {
        // The game image was just blitted (or cleared) into dst. Its write must
        // finish before the FPS pixels overwrite it; command order alone does
        // not order these transfer writes. The menu below has its own barrier.
        VkMemoryBarrier2 mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
        mb.srcStageMask = mb.dstStageMask = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT;
        mb.srcAccessMask = mb.dstAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
        VkDependencyInfo di{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        di.memoryBarrierCount = 1, di.pMemoryBarriers = &mb;
        vkCmdPipelineBarrier2(cmd, &di);
        std::unique_lock lk(bmp_mu);
        const uint32_t fw = fps_bmp.w;
        lk.unlock();
        if (fw) copy_over(cmd, dst, fps_bmp, ups[dst_rgba ? 1 : 0][1][slot], (int)w - (int)fw - (int)(12 * cur_scale), (int)(10 * cur_scale), w, h,
                          dst_rgba);
    }
    if (open_now.load(std::memory_order_relaxed) || swkbd_ui.load(std::memory_order_relaxed)) {
        std::unique_lock lk(bmp_mu);
        const uint32_t mw = menu_bmp.w, mh = menu_bmp.h;
        lk.unlock();
        // (one copy finished before the next: on a Radeon the menu came out with its top torn away beside the FPS counter)
        VkMemoryBarrier2 mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
        mb.srcStageMask = mb.dstStageMask = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT;
        mb.srcAccessMask = mb.dstAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
        VkDependencyInfo di{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        di.memoryBarrierCount = 1, di.pMemoryBarriers = &mb;
        vkCmdPipelineBarrier2(cmd, &di);
        if (mw) copy_over(cmd, dst, menu_bmp, ups[dst_rgba ? 1 : 0][0][slot], (int)(w - mw) / 2, (int)(h - mh) / 2, w, h, dst_rgba);
    }
}

} // namespace agvk
