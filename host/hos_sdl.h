/* SDL3 or SDL2 behind one set of calls (host/hos_sdl.c): the window (host/posix/display_sdl.c), the sound
   (host/posix/win32_posix.c's waveOut) and the controllers (host/pad_sdl.c) call these, whichever SDL loaded. One
   library for the whole process, loaded at run time: SDL3 beside the executable, else the system's, else SDL2 the same
   way (SDL3.dll and SDL2.dll; on Linux libSDL3.so.0 and libSDL2-2.0.so.0). HOS_SDL_VERSION=2 takes SDL2 even with an
   SDL3 there. */
#pragma once
#include <stddef.h>
#include <stdint.h>

int hos_sdl_load(void);   /* 3 or 2, the SDL loaded (the first call loads it); 0 when there is none */

enum { HOS_SDL_AUDIO = 0x10, HOS_SDL_VIDEO = 0x20, HOS_SDL_GAMEPAD = 0x2000, HOS_SDL_EVENTS = 0x4000 };   /* (both's) */
int hos_sdl_init(uint32_t subsystems);   /* 1 when started */
void hos_sdl_hint(const char *name, const char *value);   /* (a hint the loaded SDL does not know is nothing) */
const char *hos_sdl_error(void);
const char *hos_sdl_video_driver(void);   /* the video driver SDL opened, or "?" */
void hos_sdl_quit_video(void);   /* (before the video subsystem starts again, on another driver) */
void hos_sdl_hint_override(const char *name, const char *value);   /* (beats the environment: SDL_HINT_OVERRIDE) */
/* the app's name and id, before the window and the sound start: Wayland's app_id and X11's WM_CLASS (what the desktop
   matches the window to its menu entry by, for its icon and name), the name the sound mixer shows */
void hos_sdl_identity(const char *name, const char *app_id);

/* ---- the window: centred, resizable, at the display's pixel density, for Vulkan ---- */
void *hos_sdl_window(const char *title, int width, int height);
void hos_sdl_fullscreen(void *window, int on);   /* (the desktop's mode, borderless) */
void hos_sdl_relative_mouse(void *window, int on);
int hos_sdl_desktop_size(int *width, int *height);
int hos_sdl_vulkan_surface(void *window, void *instance, void *surface_out);   /* (VkInstance, VkSurfaceKHR *): 1 if made */
void hos_sdl_pixel_size(void *window, int *width, int *height);
void hos_sdl_text_input(void *window, int on);   /* typed text as HOS_SDL_EV_TEXT events */
void hos_sdl_cursor(int shape);   /* 0 arrow, 1 move, 2 to 5 the sizing ones: \ / - | */
void hos_sdl_clipboard(char *out, size_t n);   /* its text, UTF-8, cut to fit */
float hos_sdl_display_scale(void *window);   /* the desktop's scaling, 1 = 96 dpi (SDL2: always 1) */
const uint8_t *hos_sdl_keys(int *count);   /* the keyboard by scancode (USB HID usage), 1 a key down */
uint32_t hos_sdl_mouse_buttons(void);   /* 1 left, 2 middle, 4 right */
void hos_sdl_window_size(void *window, int *width, int *height);   /* (in the units of the mouse's position, not pixels) */
void hos_sdl_set_window_size(void *window, int width, int height);   /* (M4a) the menu's Window size and Resolution rows */
void hos_sdl_icon(void *window, const char *png);   /* png on SDL 3.4+, else the embedded icon (not windows) */
#ifdef _WIN32
void *hos_sdl_hwnd(void *window);   /* (windows) the window's HWND: the renderer draws into it */
void hos_sdl_message_hook(int (*fn)(void *user, void *msg), void *user);   /* (windows) each message, before SDL's */
#endif

/* ---- events, as the window's loop wants them ---- */
enum {
    HOS_SDL_EV_OTHER, HOS_SDL_EV_QUIT, HOS_SDL_EV_CLOSE, HOS_SDL_EV_RESIZED, HOS_SDL_EV_FOCUS_GAINED,
    HOS_SDL_EV_FOCUS_LOST, HOS_SDL_EV_MOUSE_LEAVE, HOS_SDL_EV_KEY_DOWN, HOS_SDL_EV_MOUSE_DOWN, HOS_SDL_EV_MOUSE_MOTION,
    HOS_SDL_EV_MOUSE_UP, HOS_SDL_EV_MOUSE_WHEEL, HOS_SDL_EV_MOUSE_ENTER, HOS_SDL_EV_TEXT
};
typedef struct {
    int type;
    int scancode, repeat;   /* (key down) */
    uint16_t mod;           /* (key down: 0x300 an Alt key) */
    float dx, dy;           /* (mouse motion, relative) */
    float x, y;             /* (mouse motion, down and up: the cursor in the window, hos_sdl_window_size's units) */
    int button;             /* (mouse down and up: 1 left, 2 middle, 3 right, as SDL numbers them) */
    float wheel;            /* (mouse wheel: notches, up or away from the player positive) */
    char text[32];          /* (text: UTF-8, while hos_sdl_text_input is on) */
} HosSdlEvent;
int hos_sdl_wait_event(HosSdlEvent *e, int timeout_ms);   /* 1 when there was one */
int hos_sdl_poll_event(HosSdlEvent *e);

/* ---- sound: the default output, pull() asked for len more bytes as it runs low (s16: 16-bit samples, else float) ---- */
int hos_sdl_audio_open(int freq, int channels, int s16, void (*pull)(void *user, uint8_t *out, int len), void *user);

/* ---- controllers (the button and axis numbers are both's: SDL3's SOUTH, EAST, WEST, NORTH are SDL2's A, B, X, Y) ---- */
int hos_sdl_pads_list(int32_t *ids, int *opens, int max);   /* the ids of those SDL knows, and what opens each */
void *hos_sdl_pad_open(int what);
void hos_sdl_pad_close(void *pad);
int hos_sdl_pad_connected(void *pad);
void hos_sdl_pads_update(void);
int hos_sdl_pad_button(void *pad, int button);
int16_t hos_sdl_pad_axis(void *pad, int axis);
const char *hos_sdl_pad_name(void *pad);
int32_t hos_sdl_pad_id(void *pad);
void hos_sdl_pad_rumble(void *pad, uint16_t low, uint16_t high, uint32_t ms);
/* (U13) what the pad is, as HOS_PAD_FAMILY_* (host/pad_sdl.c draws the Insert menu's prompts for it): SDL3's type and
   SDL2's are different lists, so this one is normalised here and not passed through */
int hos_sdl_pad_family(void *pad);
