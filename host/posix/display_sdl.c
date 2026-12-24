/* (linux) The game's window on SDL (host/hos_sdl.c: SDL3, Wayland when there is one, else X11; or SDL2): what
   host/display.c is on Windows. The window lives on the process's main thread, as SDL wants it (hos_main.c runs the
   game on a thread of its own on Linux); the Vulkan back end makes its surface through SDL (gpu/vk/vk_api.h
   AgVkWindow), on a thread of its own so the window keeps answering while the shaders are prepared.

   The keyboard's state goes to hos_posix_keys (GetAsyncKeyState, for nn_hid.c and the Insert menu), the window's focus
   and the screen's size to hos_posix_window (GetForegroundWindow, GetSystemMetrics).
   HOS_HEADLESS=1: no window. HOS_WINDOW_SIZE=<w>x<h>: its size (default 1280x720). F11: fullscreen (HOS_FULLSCREEN=1 to
   start so). Mouse: a click in the window captures it (relative motion, for nn_hid.c), Esc or leaving releases it.
   While the Insert menu is open the mouse is free (the cursor shown, for the menu's clicks: hos_mouse_pointer) and
   the game gets none of it; the capture it had comes back when the menu closes.
   (windows) The same window there: the renderer draws into its HWND, and the Insert menu's messages and key presses
   come through SDL's message hook (win_message). */
#include "../hos.h"
#include "../hos_sdl.h"
#include "../hos_paths.h"

/* (the window's app id: the applications menu's entry names it as its StartupWMClass, builder/linux/afterglow_builder.py) */
#define HOS_APP_ID "io.github.ARandomFromFan.Afterglow"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if !defined(_WIN32)
#include <strings.h>
#endif
#include <windows.h>
#include "../../gpu/vk/vk_api.h"

int rx_start(void *hwnd);
void rx_resize(int width, int height);
int hos_sdl_display_modes(int *wh, int max);   /* (host/hos_sdl.c: the display's modes, largest first) */
int hos_posix_display_modes(int *wh, int max);   /* (M4a) the same list, cached on the thread that set SDL up */
int hos_posix_window_resize(int width, int height);   /* (M4a) the Insert menu's size rows (HOS_LIVE_RESIZE) */
int rx_idle(uint64_t timeout_ns);   /* (RX_VK_EXIT_IDLE: the renderer stops submitting and waits, bounded) */
static int exit_idle_on(void) {   /* (on by default, RX_VK_EXIT_IDLE=0 turns it off; vk_replay.cpp reads it the same way) */
    static int on = -1;
    if (on < 0) { const char* v = getenv("RX_VK_EXIT_IDLE"); on = !v || strcmp(v, "0"); }
    return on;
}
void hos_sdl_pads_pump(void);   /* host/pad_sdl.c: controllers, on this thread, as SDL's queue wants */
void hos_sdl_pads_start_early(void);   /* (IN104) host/pad_sdl.c: start them with the window, not the first npad read */

volatile LONG64 hos_present_count;   /* (nvn_native.c: the game's presents) */
__attribute__((visibility("default"))) volatile uint8_t hos_posix_keys[256];
__attribute__((visibility("default"))) volatile int hos_posix_window[5];   /* focused, screen width, screen height, fullscreen, dpi */

static volatile LONG mouse_dx, mouse_dy, mouse_captured;
int hos_mouse_take(int32_t *dx, int32_t *dy) {
    *dx = InterlockedExchange(&mouse_dx, 0);
    *dy = InterlockedExchange(&mouse_dy, 0);
    return mouse_captured;
}

/* (mouse_native.c) motion taken and not used, put back for the next taker (the stick's, while no camera is found) */
void hos_mouse_give_back(int32_t dx, int32_t dy) {
    InterlockedExchangeAdd(&mouse_dx, dx);
    InterlockedExchangeAdd(&mouse_dy, dy);
}

/* ---- the free mouse, for the Insert menu (gpu/vk/vk_api.h AgVkPointer): set on the main thread, read on the renderer's ---- */
static volatile LONG ptr_x, ptr_y, ptr_in, ptr_held, ptr_pressed, ptr_wheel;   /* (x, y in window units; wheel in 1/120 notches) */
static volatile int menu_open;   /* (WM_APP + 8: the menu's state, as the window last heard it) */
static void *window;
int hos_mouse_pointer(AgVkPointer *out) {
    memset(out, 0, sizeof *out);
    if (!window || mouse_captured) return 0;
    int ww = 0, wh = 0, pw = 0, ph = 0;
    hos_sdl_window_size(window, &ww, &wh);   /* (SDL's position is in the window's units: scaled to its pixels) */
    hos_sdl_pixel_size(window, &pw, &ph);
    if (ww <= 0 || wh <= 0 || pw <= 0 || ph <= 0) return 0;
    out->x = (int32_t)((int64_t)ptr_x * pw / ww), out->y = (int32_t)((int64_t)ptr_y * ph / wh);
    out->width = pw, out->height = ph;
    out->held = (uint32_t)ptr_held;
    out->pressed = (uint32_t)InterlockedExchange(&ptr_pressed, 0);
    const LONG wheel = InterlockedExchange(&ptr_wheel, 0);
    out->wheel = wheel / 120;
    if (wheel % 120) InterlockedExchangeAdd(&ptr_wheel, wheel % 120);   /* (a part of a notch: kept for the next) */
    return ptr_in && hos_posix_window[0];
}
static uint32_t sdl_button_bit(int b) { return b == 1 ? HOS_MOUSE_LEFT : b == 3 ? HOS_MOUSE_RIGHT : b == 2 ? HOS_MOUSE_MIDDLE : 0; }

/* ---- keys: SDL's scancodes (USB HID usages) as Windows' virtual keys ---- */
static void keys_update(void) {
    int n = 0;
    const uint8_t *k = hos_sdl_keys(&n);
    uint8_t v[256];
    memset(v, 0, sizeof v);
    if (k && hos_posix_window[0]) {
#define K(sc) ((sc) < n && k[sc])
        for (int i = 0; i < 26; i++) v['A' + i] = K(4 + i);
        for (int i = 0; i < 9; i++) v['1' + i] = K(30 + i);
        v['0'] = K(39);
        v[VK_RETURN] = K(40) || K(88), v[VK_ESCAPE] = K(41), v[VK_BACK] = K(42), v[VK_TAB] = K(43), v[VK_SPACE] = K(44);
        v[VK_OEM_MINUS] = K(45), v[VK_OEM_PLUS] = K(46), v[VK_OEM_1] = K(51), v[VK_OEM_3] = K(53);
        v[VK_OEM_COMMA] = K(54), v[VK_OEM_PERIOD] = K(55), v[VK_OEM_2] = K(56), v[VK_CAPITAL] = K(57);
        v[VK_OEM_4] = K(47), v[VK_OEM_6] = K(48), v[VK_OEM_5] = K(49), v[VK_OEM_7] = K(52);   /* ([ ] \ ') */
        for (int i = 0; i < 12; i++) v[VK_F1 + i] = K(58 + i);
        v[VK_PAUSE] = K(72), v[VK_INSERT] = K(73), v[VK_HOME] = K(74), v[VK_PRIOR] = K(75), v[VK_DELETE] = K(76);
        v[VK_END] = K(77), v[VK_NEXT] = K(78), v[VK_RIGHT] = K(79), v[VK_LEFT] = K(80), v[VK_DOWN] = K(81), v[VK_UP] = K(82);
        v[VK_DIVIDE] = K(84), v[VK_MULTIPLY] = K(85), v[VK_SUBTRACT] = K(86), v[VK_ADD] = K(87);
        for (int i = 0; i < 9; i++) v[VK_NUMPAD0 + 1 + i] = K(89 + i);
        v[VK_NUMPAD0] = K(98), v[VK_DECIMAL] = K(99);
        v[VK_LCONTROL] = K(224), v[VK_LSHIFT] = K(225), v[VK_LMENU] = K(226);
        v[VK_RCONTROL] = K(228), v[VK_RSHIFT] = K(229), v[VK_RMENU] = K(230);
#undef K
        v[VK_CONTROL] = v[VK_LCONTROL] || v[VK_RCONTROL];
        v[VK_SHIFT] = v[VK_LSHIFT] || v[VK_RSHIFT];
        v[VK_MENU] = v[VK_LMENU] || v[VK_RMENU];
        const uint32_t b = hos_sdl_mouse_buttons();
        v[VK_LBUTTON] = (b & 1) != 0, v[VK_MBUTTON] = (b & 2) != 0, v[VK_RBUTTON] = (b & 4) != 0;
    }
    for (int i = 0; i < 256; i++) hos_posix_keys[i] = v[i];
}

/* ---- the window ---- */
static volatile int renderer;   /* the renderer presents into the window */
static HANDLE renderer_up;   /* (set once rx_start has returned, ready or not: hos_renderer_wait) */
static int fullscreen;

#ifdef _WIN32
#define RX_WINDOW hos_sdl_hwnd(window)   /* (the Windows renderer takes the HWND and makes its own surface) */
#else
static int create_surface(void *w, void *instance, void *surface) { return hos_sdl_vulkan_surface(w, instance, surface); }
static void drawable_size(void *w, int *width, int *height) { hos_sdl_pixel_size(w, width, height); }
static AgVkWindow vk_window = {AGVK_WINDOW_VERSION, create_surface, drawable_size, NULL};
#define RX_WINDOW (&vk_window)
#endif

static void mouse_capture(int on) {
    if (on == (int)mouse_captured) return;
    mouse_captured = on;
    InterlockedExchange(&mouse_dx, 0);
    InterlockedExchange(&mouse_dy, 0);
    hos_sdl_relative_mouse(window, on);
}
static void set_fullscreen(int on) {
    if (on == fullscreen) return;
    fullscreen = on;
    hos_posix_window[3] = on != 0;
    hos_sdl_fullscreen(window, on);
    hos_log("display: %s", on == 2 ? "exclusive fullscreen" : on ? "fullscreen (F11 for a window)" : "windowed");
}

static DWORD WINAPI renderer_main(void *p) {
    SetThreadDescription(GetCurrentThread(), L"hos display");
    (void)p;
    const int ok = rx_start(RX_WINDOW);
    if (!ok) hos_log("display: the renderer did not start: the window stays black");
    renderer = ok;
    if (ok) {   /* (a size change while it started) */
        int w = 0, h = 0;
        hos_sdl_pixel_size(window, &w, &h);
        if (w > 0 && h > 0) rx_resize(w, h);
    }
    SetEvent(renderer_up);
    return 0;
}

/* (afterglow) host/display.c's: the game's first work for the GPU waits for the renderer (nvn_native.c), so nothing it submits while
   the shaders are prepared is lost. Without a window the renderer starts on the game's own thread, before this is asked */
void hos_renderer_wait(void) {
    { const char *e = getenv("HOS_NO_RENDERER_WAIT"); if (e && atoi(e) != 0) return; }
    if (renderer_up) WaitForSingleObject(renderer_up, INFINITE);
}

static volatile int start_asked;
static volatile int fullscreen_asked = -1;   /* (the Insert menu's row, from the renderer's thread: applied on this one) */
static volatile int menu_asked = -1;         /* (the Insert menu opened or closed, likewise) */

static volatile int cursor_asked = -1;       /* (the cursor's shape over a plugin's overlay) */
static int text_on;                          /* (typed text is wanted: the last text_asked) */
static volatile int text_asked = -1;         /* (a text row of the Insert menu is being typed in, or no longer) */
static char typed[256];                      /* (its text: this thread writes at typed_in, the renderer's reads at typed_out) */
static unsigned typed_in, typed_out;
static void typed_add(const char *t) {
    unsigned in = typed_in;
    for (; *t && in - __atomic_load_n(&typed_out, __ATOMIC_ACQUIRE) < sizeof typed; t++) typed[in++ % sizeof typed] = *t;
    __atomic_store_n(&typed_in, in, __ATOMIC_RELEASE);
}
int hos_typed_char(void) {
    const unsigned out = typed_out;
    if (out == __atomic_load_n(&typed_in, __ATOMIC_ACQUIRE)) return 0;
    const int c = (unsigned char)typed[out % sizeof typed];
    __atomic_store_n(&typed_out, out + 1, __ATOMIC_RELEASE);
    return c;
}

/* PostMessageA to the window (host/posix/win32_posix.c): WM_APP + 7, the Insert menu's Fullscreen row, WM_APP + 8 the
   menu opened or closed (host/display.c's), WM_APP + 9 a text row typed in or no longer, WM_APP + 10 the cursor's shape
   (PLUGIN_OVERLAY_CURSOR_*, gpu/vk/plugin_overlay.h) */
__attribute__((visibility("default"))) void hos_posix_post_message(uint32_t msg, uintptr_t wp, intptr_t lp) {
    (void)lp;
    if (msg == WM_APP + 7) __atomic_store_n(&fullscreen_asked, (int)wp, __ATOMIC_RELEASE);
    if (msg == WM_APP + 8) __atomic_store_n(&menu_asked, wp ? 1 : 0, __ATOMIC_RELEASE);
    if (msg == WM_APP + 9) __atomic_store_n(&text_asked, wp ? 1 : 0, __ATOMIC_RELEASE);
    if (msg == WM_APP + 10) __atomic_store_n(&cursor_asked, (int)wp, __ATOMIC_RELEASE);
}
/* the menu opened: the mouse let go (its capture kept for later); closed: the capture back, if the window still has the focus */
static int captured_before_menu;
static void menu_mouse(int open) {
    if (open == menu_open) return;
    menu_open = open;
    if (open) {
        captured_before_menu = (int)mouse_captured;
        mouse_capture(0);
        InterlockedExchange(&ptr_pressed, 0), InterlockedExchange(&ptr_wheel, 0);
    } else {
        if (captured_before_menu && hos_posix_window[0]) mouse_capture(1);
        captured_before_menu = 0;
    }
}
#ifdef _WIN32
void hos_vk_note_key_press(unsigned key);   /* host/rx_backend.c: the Insert menu's key presses */
/* (windows) what host/display.c's window procedure did: the renderer's WM_APP + 7 to + 10, and each key press for the menu */
static int win_message(void *user, void *m) {
    const MSG *msg = (const MSG *)m;
    (void)user;
    if (msg->message >= WM_APP + 7 && msg->message <= WM_APP + 10) {
        hos_posix_post_message(msg->message, msg->wParam, msg->lParam);
        return 0;
    }
    if (msg->message == WM_KEYDOWN || msg->message == WM_SYSKEYDOWN) hos_vk_note_key_press((unsigned)msg->wParam);
    return 1;
}
#endif
#if !defined(_WIN32) && !defined(__APPLE__)
static const char *driver_order(void) {   /* ("" under gamescope, Steam Deck game mode: SDL's own order) */
    const char *desktop = getenv("XDG_CURRENT_DESKTOP");
    return desktop && strstr(desktop, "gamescope") ? "" : "wayland,x11";
}
static int listed(const char *list, const char *name) {   /* (name is one of list's comma-separated entries) */
    const size_t n = strlen(name);
    for (const char *p = list; p; p = strchr(p, ',') ? strchr(p, ',') + 1 : NULL)
        if (strcspn(p, ",") == n && !strncasecmp(p, name, n)) return 1;
    return 0;
}
/* driver_order() without the forced driver(s): "" (SDL's own order) when none is left */
static const char *fallback_order(const char *forced) {
    static char out[64];
    char buf[64], *save = NULL;
    snprintf(buf, sizeof buf, "%s", driver_order());
    out[0] = 0;
    for (char *d = strtok_r(buf, ",", &save); d; d = strtok_r(NULL, ",", &save))
        if (!listed(forced, d)) snprintf(out + strlen(out), sizeof out - strlen(out), "%s%s", *out ? "," : "", d);
    return out;
}
static int fallback_on(void) {
    const char *fb = getenv("HOS_DISPLAY_FALLBACK");
    return fb && atoi(fb) != 0;
}
#endif
void hos_no_window(void);   /* (hos_main.c: the message, then exit 1) */
static int tried_fallback;   /* (a forced driver failed and the fallback list was tried: once per run) */
/* (a forced driver that cannot open, as Wayland in an X11 session: fallback_order() once more; HOS_DISPLAY_FALLBACK=1: on) */
static int fall_back(const char *what, int video_up) {
#if !defined(_WIN32) && !defined(__APPLE__)
    const int three = hos_sdl_load() == 3;
    const char *forced = getenv(three ? "SDL_VIDEO_DRIVER" : "SDL_VIDEODRIVER");
    if (!forced) forced = getenv(three ? "SDL_VIDEODRIVER" : "SDL_VIDEO_DRIVER");
    if (tried_fallback || !forced || !*forced || !fallback_on()) return 0;   /* (empty = SDL's own order: not forced) */
    tried_fallback = 1;
    const char *order = fallback_order(forced);
    hos_log("display: %s failed: %s: %s; falling back to %s", forced, what, hos_sdl_error(),
            *order ? order : "SDL's own order");
    if (video_up) hos_sdl_quit_video();
    /* (hints, not unsetenv: at SDL_CreateWindow the game's thread may be reading the environment) */
    hos_sdl_hint_override("SDL_VIDEO_DRIVER", order);
    hos_sdl_hint_override("SDL_VIDEODRIVER", order);
    if (!hos_sdl_init(HOS_SDL_VIDEO | HOS_SDL_EVENTS)) return 0;
    hos_log("display: opened %s", hos_sdl_video_driver());
    return 1;
#else
    (void)what, (void)video_up;
    return 0;
#endif
}
static int sdl_ready;
int hos_display_owns_sdl(void) { return sdl_ready; }   /* (controllers stay on this thread while it runs SDL) */

/* main(), before the game: SDL's video on this, the main, thread; the screen's size for GetSystemMetrics */
int hos_display_init(void) {
    if (getenv("HOS_HEADLESS")) return 0;
    if (!hos_sdl_load()) {
        hos_log("display: no SDL: no window");
        return 0;
    }
    hos_sdl_identity("Afterglow", HOS_APP_ID);
    hos_sdl_hint("SDL_VIDEO_X11_NET_WM_BYPASS_COMPOSITOR", "0");
    hos_sdl_hint("SDL_JOYSTICK_ALLOW_BACKGROUND_EVENTS", "1");
    /* (bundled SDL tries x11 before wayland. NVIDIA's X11 surface has no mailbox, and an immediate
       present then drops vblank for every output. Wayland has mailbox. SDL_VIDEODRIVER (SDL3: SDL_VIDEO_DRIVER) still wins.
       Under gamescope (XDG_CURRENT_DESKTOP names it: Steam Deck game mode) SDL keeps its own order. macOS has neither:
       forced there, SDL_Init failed and the game ran with no window, so SDL picks its own (cocoa).) */
#if !defined(_WIN32) && !defined(__APPLE__)
    if (!getenv("SDL_VIDEODRIVER") && !getenv("SDL_VIDEO_DRIVER") && *driver_order())
        hos_sdl_hint(hos_sdl_load() == 3 ? "SDL_VIDEO_DRIVER" : "SDL_VIDEODRIVER", driver_order());
#endif
#ifdef _WIN32
    /* (SDL3 declares the process's DPI awareness itself at SDL_Init, before hos_main.c's: named here, so HOS_DPI_UNAWARE
       still works) */
    hos_sdl_hint("SDL_WINDOWS_DPI_AWARENESS", getenv("HOS_DPI_UNAWARE") ? "unaware" : "permonitorv2");
#endif
    if (!hos_sdl_init(HOS_SDL_VIDEO | HOS_SDL_EVENTS) && !fall_back("SDL_Init", 0)) {
        hos_log("display: SDL_Init: %s: no window", hos_sdl_error());
        if (tried_fallback) hos_no_window();
        return 0;
    }
    int w, h;
    if (hos_sdl_desktop_size(&w, &h)) hos_posix_window[1] = w, hos_posix_window[2] = h;
#ifdef _WIN32
    hos_sdl_message_hook(win_message, NULL);
    {   /* (which DPI awareness the process ended up with: per-monitor v2 is -4) */
        typedef void *(WINAPI * GetCtx)(HANDLE);
        typedef BOOL(WINAPI * Equal)(void *, void *);
        HMODULE u = GetModuleHandleA("user32.dll");
        GetCtx get = u ? (GetCtx)(void *)GetProcAddress(u, "GetDpiAwarenessContextForProcess") : NULL;
        Equal eq = u ? (Equal)(void *)GetProcAddress(u, "AreDpiAwarenessContextsEqual") : NULL;
        if (get && eq) {
            void *ctx = get(NULL);
            hos_log("display: DPI awareness %s", eq(ctx, (void *)(intptr_t)-4) ? "per-monitor v2" : eq(ctx, (void *)(intptr_t)-3) ? "per-monitor"
                    : eq(ctx, (void *)(intptr_t)-2) ? "system" : "unaware (or GDI scaled)");
        }
    }
#endif
    sdl_ready = 1;
    hos_sdl_pads_start_early();   /* (IN104: the guest's first npad read is after the Insert menu's atlas) */
    return 1;
}

/* (M4a) The display's modes, read here once and kept: SDL's list is only complete on the thread that set video up, and
   the Insert menu asks from the renderer's thread, where it came back as two modes (f9bb5 run5). */
static int mode_cache[64 * 2], mode_cache_n = -1;
int hos_posix_display_modes(int *wh, int max) {
    if (mode_cache_n < 0) mode_cache_n = hos_sdl_display_modes(mode_cache, 64);
    const int n = max < mode_cache_n ? max : mode_cache_n;
    for (int i = 0; i < n * 2; i++) wh[i] = mode_cache[i];
    return n;
}

/* (M4a) The Insert menu's Window size and Resolution rows: the window follows at once, and its own pixel-size
   change remakes the swapchain through hos_display_loop's HOS_SDL_EV_RESIZED -> rx_resize.
   HOS_LIVE_RESIZE=0 puts both rows back on the restart. */
int hos_posix_window_resize(int width, int height) {
    if (!window || width < 64 || height < 64) return 0;
    hos_sdl_set_window_size(window, width, height);
    hos_log("display: window %dx%d (menu)", width, height);
    return 1;
}

/* the game's thread, when NVN is up (hos_main.c): the window is made on the main thread, which waits for this */
void hos_display_start(void) {
    if (getenv("HOS_HEADLESS") || !sdl_ready) {   /* no window: the renderer still draws, offscreen (screenshots) */
        rx_start(NULL);
        return;
    }
    renderer_up = CreateEventA(NULL, TRUE, FALSE, NULL);
    __atomic_store_n(&start_asked, 1, __ATOMIC_RELEASE);
}

/* the main thread's loop, until the process ends: the window once asked for, then its events */
void hos_display_loop(void) {
    if (!sdl_ready) {
        for (;;) Sleep(1000);
    }
    HosSdlEvent e;
    while (!__atomic_load_n(&start_asked, __ATOMIC_ACQUIRE)) {   /* (nothing to show yet) */
        hos_sdl_pads_pump();   /* (IN104: the controllers' scans tick before the renderer asks for them) */
        hos_sdl_wait_event(&e, 10);
    }
    extern float hos_aspect_ratio;
    static const int win_sizes[][2] = {{1280, 720}, {1920, 1080}, {2560, 1440}, {3840, 2160}};
    int ws_idx = hos_ini_option("window_size", 0);
    int win_w = (ws_idx >= 0 && ws_idx < 4) ? win_sizes[ws_idx][0] : 1280;
    int win_h = (ws_idx >= 0 && ws_idx < 4) ? win_sizes[ws_idx][1] : 720;
    /* (HOS_DISPLAY_MODES: on by default: the display's own modes are listed once, and the ini's display_mode=WxH picks
       the window from them; HOS_DISPLAY_MODES=0 uses the four presets above, as before. Applies after a restart either
       way.) */
    const char *size_src = "window_size";
    {
        const char *e = getenv("HOS_DISPLAY_MODES");
        if (!e || !*e || atoi(e) != 0) {
            int modes[64 * 2];
            const int count = hos_posix_display_modes(modes, 64);   /* (M4a) also fills the cache the menu reads */
            char line[600];
            int k = 0;
            for (int i = 0; i < count && k < (int)sizeof line - 24; i++)
                k += snprintf(line + k, sizeof line - k, "%s%dx%d", i ? " " : "", modes[i * 2], modes[i * 2 + 1]);
            hos_log("display: modes %s", count ? line : "(none: headless or no mode list)");
            char want[64];
            int w = 0, h = 0;
            if (hos_ini_text("display_mode", want, sizeof want) && sscanf(want, "%dx%d", &w, &h) == 2 && w >= 64 && h >= 64) {
                win_w = w, win_h = h;
                size_src = "display_mode";
            }
        }
    }
    if (hos_aspect_ratio > 1.8f) win_w = (int)(win_h * hos_aspect_ratio + 0.5f), size_src = "aspect ratio";
    const char *env_ws = getenv("HOS_WINDOW_SIZE");
    if (env_ws) {
        int w = 0, h = 0;
        if (sscanf(env_ws, "%dx%d", &w, &h) == 2 && w >= 64 && h >= 64) win_w = w, win_h = h, size_src = "HOS_WINDOW_SIZE";
        else if (atoi(env_ws) >= 0 && atoi(env_ws) < 4) win_w = win_sizes[atoi(env_ws)][0], win_h = win_sizes[atoi(env_ws)][1], size_src = "HOS_WINDOW_SIZE";
    }
    hos_log("display: window %dx%d (%s)", win_w, win_h, size_src);   /* (afterglow) which source chose the size */
    window = hos_sdl_window(HOS_GAME_TITLE, win_w, win_h);
    if (!window && fall_back("SDL_CreateWindow", 1)) {
        int dw, dh;   /* (the desktop and its modes as the new driver sees them: the menu reads both) */
        if (hos_sdl_desktop_size(&dw, &dh)) hos_posix_window[1] = dw, hos_posix_window[2] = dh;
        mode_cache_n = hos_sdl_display_modes(mode_cache, 64);
        window = hos_sdl_window(HOS_GAME_TITLE, win_w, win_h);
    }
    if (!window) {
        hos_log("display: SDL_CreateWindow: %s: no window", hos_sdl_error());
        if (tried_fallback) hos_no_window();
        rx_start(NULL);
        SetEvent(renderer_up);
        for (;;) Sleep(1000);
    }
#ifndef _WIN32
    vk_window.window = window;
#endif
    hos_posix_window[0] = 1;
    hos_posix_window[4] = (int)(hos_sdl_display_scale(window) * 96.0f + 0.5f);
    {   /* the window's icon: afterglow.png beside the game if there, else the embedded one (hos_sdl.c), for X11 and the
           compositors that take one from the window; the others find it through the menu entry */
        char png[MAX_PATH];
        DWORD n = GetModuleFileNameA(hos_game_module(), png, MAX_PATH);
        while (n && png[n - 1] != '/' && png[n - 1] != 92) n--;   /* (92: windows' separator) */
        snprintf(png + n, sizeof png - n, "afterglow.png");
        hos_sdl_icon(window, png);
    }
        int win_mode = 0;
    if (getenv("HOS_WINDOW_MODE")) win_mode = atoi(getenv("HOS_WINDOW_MODE"));
    else if (getenv("HOS_FULLSCREEN") && atoi(getenv("HOS_FULLSCREEN"))) win_mode = 1;
    else win_mode = hos_ini_option("window_mode", 0);
    if (win_mode < 0 || win_mode > 2) win_mode = 0;
    if (win_mode) set_fullscreen(win_mode);
    CloseHandle(CreateThread(NULL, 0, renderer_main, NULL, 0, NULL));
    for (;;) {
        hos_sdl_pads_pump();
        if (hos_sdl_wait_event(&e, 4)) {
            do {
                switch (e.type) {
                case HOS_SDL_EV_QUIT:
                case HOS_SDL_EV_CLOSE:
                    if (exit_idle_on())   /* (the GPU is mid-frame: let the renderer go idle first, bounded) */
                        hos_log("display: window closed, renderer %s", rx_idle(2000000000ull) ? "idle" : "still busy, exiting anyway");
                    hos_log("display: window closed, exiting");
                    hos_log_flush();
                    ExitProcess(0);
                case HOS_SDL_EV_RESIZED:
                    if (renderer) {
                        int w = 0, h = 0;
                        hos_sdl_pixel_size(window, &w, &h);
                        rx_resize(w, h);
                    }
                    hos_posix_window[4] = (int)(hos_sdl_display_scale(window) * 96.0f + 0.5f);
                    break;
                case HOS_SDL_EV_FOCUS_GAINED:
                    hos_posix_window[0] = 1;
                    break;
                case HOS_SDL_EV_FOCUS_LOST:
                    hos_posix_window[0] = 0;
                    mouse_capture(0);
                    ptr_in = 0, ptr_held = 0;
                    break;
                case HOS_SDL_EV_MOUSE_LEAVE:
                    mouse_capture(0);
                    ptr_in = 0;
                    break;
                case HOS_SDL_EV_MOUSE_ENTER:
                    ptr_in = 1;
                    break;
                case HOS_SDL_EV_KEY_DOWN: {
                    const int scancode = e.scancode, mod = e.mod;
                    if (e.scancode == 41) mouse_capture(0);   /* Esc */
                    if (!e.repeat && (scancode == 68 || (scancode == 40 && (mod & 0x300)))) set_fullscreen(fullscreen ? 0 : 1);   /* F11, Alt+Enter */
#ifndef _WIN32   /* (on Windows a plugin reads the clipboard itself) */
                    if (text_on && scancode == 25 && (mod & 0xC0)) {   /* Ctrl+V: the clipboard's text as if typed */
                        char paste[sizeof typed];
                        hos_sdl_clipboard(paste, sizeof paste);
                        typed_add(paste);
                    }
#endif
                    break;
                }
                case HOS_SDL_EV_TEXT:
                    typed_add(e.text);
                    break;
                case HOS_SDL_EV_MOUSE_DOWN:
                    ptr_x = (LONG)e.x, ptr_y = (LONG)e.y, ptr_in = 1;
                    InterlockedOr(&ptr_held, (LONG)sdl_button_bit(e.button));
                    if (menu_open) InterlockedOr(&ptr_pressed, (LONG)sdl_button_bit(e.button));   /* (the menu's click) */
                    else if (renderer && !mouse_captured) mouse_capture(1);
                    break;
                case HOS_SDL_EV_MOUSE_UP:
                    ptr_x = (LONG)e.x, ptr_y = (LONG)e.y;
                    InterlockedAnd(&ptr_held, ~(LONG)sdl_button_bit(e.button));
                    break;
                case HOS_SDL_EV_MOUSE_WHEEL:
                    if (menu_open) InterlockedExchangeAdd(&ptr_wheel, (LONG)(e.wheel * 120));
                    break;
                case HOS_SDL_EV_MOUSE_MOTION:
                    if (!mouse_captured) ptr_x = (LONG)e.x, ptr_y = (LONG)e.y, ptr_in = 1;
                    if (mouse_captured) {   /* (SDL3's motion comes in fractions of a pixel: the remainders kept for the next) */
                        static float rx, ry;
                        rx += e.dx, ry += e.dy;
                        const LONG dx = (LONG)rx, dy = (LONG)ry;
                        rx -= (float)dx, ry -= (float)dy;
                        InterlockedExchangeAdd(&mouse_dx, dx);
                        InterlockedExchangeAdd(&mouse_dy, dy);
                    }
                    break;
                }
            } while (hos_sdl_poll_event(&e));
        }
        const int asked = __atomic_exchange_n(&fullscreen_asked, -1, __ATOMIC_ACQ_REL);
        if (asked >= 0) set_fullscreen(asked);
        const int menu = __atomic_exchange_n(&menu_asked, -1, __ATOMIC_ACQ_REL);
        if (menu >= 0) menu_mouse(menu);
        const int text = __atomic_exchange_n(&text_asked, -1, __ATOMIC_ACQ_REL);
        if (text >= 0) hos_sdl_text_input(window, text), text_on = text;
        const int cursor = __atomic_exchange_n(&cursor_asked, -1, __ATOMIC_ACQ_REL);
        if (cursor >= 0) hos_sdl_cursor(cursor);
        keys_update();
    }
}
