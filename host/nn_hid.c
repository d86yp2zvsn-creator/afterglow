/* nn::hid: one Pro Controller (FullKey style) on Npad No.1, from every XInput gamepad and the keyboard and mouse at
   once. Buttons map by position (the Xbox bottom face button is the Switch's bottom one, B).

   (afterglow) What presses each button, on a gamepad and on the keyboard, is the player's: the Insert menu's Controls
   page (gpu/vk/vk_menu.cpp) changes it, kept in afterglow_options.ini (binds_load). The defaults:
   Keyboard (totk-pc-recomp's layout): WASD left stick, arrows or IJKL right stick (camera), Space X (jump), E A
   (action), Shift B (run/cancel), Q L (abilities), R R, Z ZL, X or F ZR (bow), Ctrl left-stick click (crouch), C
   right-stick click (first person), Tab or Enter Plus, M Minus (map), 1 2 3 4 d-pad left, up, right, down. Only
   while the game's window is in front (the key state is global).
   Mouse (after a click in the window, display.c; Esc releases): its motion is the right stick (mouse panning,
   mouse_stick), or with the Insert menu's "Mouse camera" set to Native (HOS_MOUSE_NATIVE=1 or 0 overrides it) turns
   the camera itself (mouse_native.c); left button Y (attack), right button ZL (shield, lock on). - and = change its sensitivity (x0.8 /
   x1.25, shown in the title bar, kept by the Insert menu's Mouse sensitivity row); HOS_MOUSE_SENS=<x> sets it,
   HOS_MOUSE_INVERT_Y=1 (or the menu's Invert mouse vertical) flips up/down.

   Controllers count only while the game's window is in front, like the keyboard, unless the Insert menu's "Controller in
   background" is on (or HOS_INPUT_BACKGROUND=1; =0 keeps them to the window in front whatever the menu says): then a
   game streamed from a screen of its own, or left running behind another window, still follows the pad. The keyboard
   and mouse stay with the window in front either way.

   HOS_INPUT_SCRIPT (test runs): timed presses added to the input, "<seconds>:<button>[+<button>...][/<ms held>],..."
   with buttons A B X Y L R ZL ZR PLUS MINUS LS RS LEFT UP RIGHT DOWN and the stick directions LUP LDOWN LLEFT
   LRIGHT RUP RDOWN RLEFT RRIGHT; held 200 ms unless given. Example: "50:A,52:A,80:LUP/4000".

   Npad states share one layout (NpadCommonState): { s64 sampling; u64 buttons; s32 lx, ly; s32 rx, ry; u32 attributes;
   pad } = 0x28 bytes. */
#include "hos.h"
#include "hos_paths.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <xinput.h>
#include "../gpu/vk/vk_api.h"   /* (the controls' names: HOS_SW_*, HOS_PAD_*) */
#include "pad_ctx.h"   /* (HOS_PAD_SPLIT: the face buttons by the context; before hid_map.h, which uses it) */
#include "hid_map.h"   /* (the controls' tables and readings, shared with the launcher's "Test my controller") */
#include "pad_lastdev.h"

enum { B_A = 0, B_B, B_X, B_Y, B_LS, B_RS, B_L, B_R, B_ZL, B_ZR, B_PLUS, B_MINUS, B_LEFT, B_UP, B_RIGHT, B_DOWN };
#define STATE_SIZE 0x28
#define NPAD_NO1 0
#define STYLE_FULLKEY 1u
#define ATTR_CONNECTED 1u

typedef DWORD(WINAPI *XInputGetStateFn)(DWORD, XINPUT_STATE *);
static XInputGetStateFn xinput_get;
static int64_t sampling;

int rx_option(int id, int otherwise);
/* (the Insert menu takes the keyboard while it is open; HOS_KEYS_BY_POSITION: hid_key_at_position) */
static volatile uint8_t script_vk[256];   /* HOS_INPUT_KEYS=1: the keys input.live's VK<n> tokens hold down */
static __thread int real_keys_off;   /* (HOS_INPUT_KEYS=1 where the script alone counts: only script_vk) */
/* (afterglow) HOS_KEYS_ONCE=1: Windows is asked for a key once a frame (keys_frame, at the start of a read), however often
   the frame's reads look at it; without frames (a loading screen) again after 8 ms */
static volatile LONG keys_once = -1, keys_epoch = 1;
static volatile LONG key_seen[256];   /* (the epoch it was asked in) * 2 + down */
static int key_down(int vk) {
    const LONG e = __atomic_load_n(&keys_epoch, __ATOMIC_ACQUIRE);
    if (__atomic_load_n(&keys_once, __ATOMIC_RELAXED) <= 0 || vk < 0 || vk > 255) return (GetAsyncKeyState(vk) & 0x8000) != 0;
    const LONG s = __atomic_load_n(&key_seen[vk], __ATOMIC_ACQUIRE);
    if ((s >> 1) == e) return s & 1;
    const int down = (GetAsyncKeyState(vk) & 0x8000) != 0;
    __atomic_store_n(&key_seen[vk], e * 2 + down, __ATOMIC_RELEASE);
    return down;
}
static int key(int vk) {
    if (script_vk[vk & 255]) return 1;
    return !real_keys_off && !rx_option(1, 0) && key_down(hid_key_at_position(vk));
}
static int input_keys_on(void) {
    static int v = -1;
    if (v < 0) v = getenv("HOS_INPUT_KEYS") && atoi(getenv("HOS_INPUT_KEYS")) != 0;
    return v;
}

/* ---- pad_lastdev.h: the device the player used last (on by default; HOS_PAD_KBM=0 or kbm_prompts=0 turns it off), set on edges only ---- */
static volatile LONG lastdev_v, lastdev_g;
int hos_swkbd_on(void);   /* nn_swkbd.c */
int pad_kbm_prompts(void) {
    static int v = -1;
    if (v < 0) v = getenv("HOS_PAD_KBM") ? atoi(getenv("HOS_PAD_KBM")) != 0 : hos_ini_option("kbm_prompts", 1) != 0;
    return v;
}
extern volatile LONG64 hos_present_count;
static void lastdev_set(int v) {
    if (InterlockedExchange(&lastdev_v, v) == v) return;
    const uint32_t g = (uint32_t)InterlockedIncrement(&lastdev_g);
    if (g > 64) return;   /* the generation counts on; the log stops */
    if (v == PAD_LASTDEV_KBM)
        hos_log("pad_lastdev: kbm (gen %u) at present %lld", g, (long long)hos_present_count);
    else
        hos_log("pad_lastdev: pad family %d (gen %u) at present %lld", v - PAD_LASTDEV_PAD0, g, (long long)hos_present_count);
}
/* shortcut: the first open SDL pad's family, not the pressed pad's (pad_sdl.c merges them); per-pad when 2 pads matter */
static void lastdev_pad(void) {
    int hos_pad_family(void);
    const int f = hos_pad_family();
    lastdev_set(PAD_LASTDEV_PAD0 + (f ? f : HOS_PAD_FAMILY_XBOX));
}
/* new buttons, or a stick crossing half way, since the last call with the same *prev */
static int pad_edge(uint64_t b, const int32_t s[4], uint64_t *prev) {
    for (int k = 0; k < 4; k++)
        if (s[k] > 16000 || s[k] < -16000) b |= 1ULL << (60 + k);
    const int e = (b & ~*prev) != 0;
    *prev = b;
    return e;
}
int pad_lastdev(void) {
    static int forced = -1;
    if (forced < 0) {
        const char *e = getenv("HOS_PAD_LASTDEV");
        forced = !e ? 0 : !strcmp(e, "kbm") ? PAD_LASTDEV_KBM : !strcmp(e, "pad") ? PAD_LASTDEV_PAD0 + HOS_PAD_FAMILY_XBOX : 0;
    }
    return forced ? forced : (int)lastdev_v;
}
uint32_t pad_lastdev_gen(void) { return (uint32_t)lastdev_g; }

static volatile LONG xinput_pads;   /* connected XInput pads at the last pads_read */
/* SDL and XInput can both count one pad; callers only test > 0 */
int hos_pads_present(void) {
    int hos_sdl_pad_count(void);
    return hos_sdl_pad_count() + (int)xinput_pads;
}

/* Whether a controller is attached and is the player's last device: nn::swkbd's host overlay uses the
   controller grid only then, and otherwise the text box. */
int hos_pad_attached(void) {
    if (hos_pads_present() <= 0) return 0;
    if (pad_kbm_prompts() && pad_lastdev() == PAD_LASTDEV_KBM) return 0;
    return 1;
}

int hos_mouse_take(int32_t *dx, int32_t *dy);   /* display.c */

/* The captured mouse's sensitivity (mouse_stick below): - and = change it, kept in <user>/mouse_sens.txt */
double hos_mouse_sens = 0;   /* (display.c shows it in the title) */
extern const char *hos_user_dir;

static void mouse_sens_save(void) {
    char path[512];
    snprintf(path, sizeof path, "%s/mouse_sens.txt", hos_user_dir ? hos_user_dir : "user");
    FILE *f = fopen(path, "w");
    if (f) { fprintf(f, "%.3f\n", hos_mouse_sens); fclose(f); }
}

/* The Insert menu keeps the sensitivity (its Mouse sensitivity row, option 7, in percent), read with each read; - and =
   change it there. HOS_MOUSE_SENS still wins, and then - and = keep it in <user>/mouse_sens.txt as before. A value in
   mouse_sens.txt from before is moved into the menu once, while the menu's is still its default; the file is renamed
   mouse_sens.txt.moved then, so the menu's value is not replaced by it again at a later start */
void rx_option_set(int id, int value);
static int sens_from_file;   /* (mouse_setup: <user>/mouse_sens.txt was there) */
static void mouse_sens_keys(void) {
    static int prev_minus, prev_plus, from_env = -1;
    if (from_env < 0) {
        from_env = getenv("HOS_MOUSE_SENS") && atof(getenv("HOS_MOUSE_SENS")) > 0;
        if (!from_env && sens_from_file && rx_option(7, -1) >= 0) {   /* (the menu is there to take it) */
            if (hos_mouse_sens > 0 && fabs(hos_mouse_sens - 1.0) > 0.01 && rx_option(7, 100) == 100)
                rx_option_set(7, (int)lround(hos_mouse_sens * 100));
            char from[512], to[520];
            snprintf(from, sizeof from, "%s/mouse_sens.txt", hos_user_dir ? hos_user_dir : "user");
            snprintf(to, sizeof to, "%s.moved", from);
            remove(to);
            if (rename(from, to)) hos_log("hid: %s could not be renamed after its move into the menu", from);
        }
    }
    if (!from_env) hos_mouse_sens = rx_option(7, 100) / 100.0;
    const int minus = key(VK_OEM_MINUS) || key(VK_SUBTRACT), plus = key(VK_OEM_PLUS) || key(VK_ADD);
    if ((minus && !prev_minus) || (plus && !prev_plus)) {
        hos_mouse_sens *= minus && !prev_minus ? 0.8 : 1.25;
        if (hos_mouse_sens < 0.1) hos_mouse_sens = 0.1;
        if (hos_mouse_sens > 5) hos_mouse_sens = 5;
        if (from_env) mouse_sens_save();
        else rx_option_set(7, (int)lround(hos_mouse_sens * 100));
    }
    prev_minus = minus;
    prev_plus = plus;
}

/* The mouse as the right stick, "mouse panning" as MacNativeGames does it (games/totk/runtime/mouse_look.h,
   github.com/ly05010419/MacNativeGames, MIT; the idea is yuzu's): every movement adds to a held deflection, and a
   tick every 10 ms shows it to the game and then lets it decay. The camera keeps turning while the mouse moves and
   settles smoothly when it stops, whatever the mouse's report rate, the game's frame rate or how often it reads the
   pad (the old speed-per-8-ms stick jumped between reads). The decay grows with the deflection (1 - length^2 *
   decay), at least min_decay a tick; the held length is cut to 1.5 (past the stick's edge, so a steady turn is easy
   to hold) and shown at most 1. A movement that leaves less than 20% is lifted to 20%, past the game's dead zone.
   MacNativeGames' decay (18%, at least 6%) suits a trackpad: with a mouse the camera drifted on for 0.4 s after it
   stopped. Here 30%, at least 20% (HOS_MOUSE_DECAY / HOS_MOUSE_MIN_DECAY, percent): it stops within ~0.1 s, and one
   raw count moves the stick by sensitivity * 0.03, so at 1 the deflection follows 100-700 counts/s (0.2 to ~0.9)
   and is full from ~1000. */
enum { MOUSE_TICK_NS = 10000000 };
static double look_x, look_y;   /* (the held deflection, stick units, y up) */

static double mouse_percent(const char *name, double fallback) {
    const char *e = getenv(name);
    return e && atof(e) >= 0 && atof(e) <= 100 ? atof(e) / 100 : fallback;
}

static void mouse_look_move(double dx, double dy) {
    const double k = hos_mouse_sens * 0.03;
    look_x += dx * k;
    look_y += dy * k;
    const double length = sqrt(look_x * look_x + look_y * look_y), least = 0.2;
    if (length > 0 && length < least) look_x *= least / length, look_y *= least / length;
}

static void mouse_look_tick(void) {
    static double decay_rate = -1, min_decay;
    if (decay_rate < 0) {
        decay_rate = mouse_percent("HOS_MOUSE_DECAY", 0.30);
        min_decay = mouse_percent("HOS_MOUSE_MIN_DECAY", 0.20);
    }
    double length = sqrt(look_x * look_x + look_y * look_y);
    if (length > 1.5) look_x *= 1.5 / length, look_y *= 1.5 / length, length = 1.5;
    const double c = length < 1 ? length : 1, decay = 1 - c * c * decay_rate, most = 1 - min_decay;
    const double keep = decay < most ? (decay > 0 ? decay : 0) : most;
    look_x *= keep;
    look_y *= keep;
    if (fabs(look_x) < 1e-6 && fabs(look_y) < 1e-6) look_x = look_y = 0;
}

/* While the ability wheel is open (L held, Q on the keyboard), the mouse points instead of panning (MacNativeGames
   2d0f0f0, MIT): the wheel picks the ability the right stick points at, and with panning the stick settled back to
   the centre as soon as the mouse stopped, taking the pick with it. The stick starts at the centre, stays where the
   mouse puts it (cut to length 1) and is centred again when L is let go, so the camera does not turn by itself after
   the wheel closes. */
static int invert = -1;
static void mouse_setup(void) {   /* (once: the sensitivity kept in <user>/mouse_sens.txt, HOS_MOUSE_SENS, the inversion) */
    if (invert < 0) {
        invert = getenv("HOS_MOUSE_INVERT_Y") != NULL;
        hos_mouse_sens = 1.0;
        char path[512];
        snprintf(path, sizeof path, "%s/mouse_sens.txt", hos_user_dir ? hos_user_dir : "user");
        FILE *f = fopen(path, "r");
        if (f) {
            double v;
            if (fscanf(f, "%lf", &v) == 1 && v > 0) hos_mouse_sens = v;
            fclose(f);
            sens_from_file = 1;
        }
        const char *e = getenv("HOS_MOUSE_SENS");
        if (e && atof(e) > 0) hos_mouse_sens = atof(e);
    }
}

static int mouse_stick(int32_t *rx, int32_t *ry, int pointing) {
    static int64_t next_tick;
    static int32_t shown[2];
    static int captured, was_pointing;
    mouse_setup();
    mouse_sens_keys();
    static int env_invert = -1;   /* (HOS_MOUSE_INVERT_Y, or the menu's Invert mouse vertical, option 8) */
    if (env_invert < 0) env_invert = invert;
    invert = env_invert || rx_option(8, 0);
    const int64_t now = hos_now_ns();
    if (now >= next_tick) {
        int32_t dx, dy;
        captured = hos_mouse_take(&dx, &dy);
        if (pointing != was_pointing) look_x = look_y = 0, was_pointing = pointing;
        if (!captured) look_x = look_y = 0;
        else if (pointing) {
            const double k = hos_mouse_sens * 0.03;
            look_x += dx * k;
            look_y += (invert ? dy : -dy) * k;
            const double length = sqrt(look_x * look_x + look_y * look_y);
            if (length > 1) look_x /= length, look_y /= length;
        } else if (dx || dy) mouse_look_move(dx, invert ? dy : -dy);
        /* (the ticks since the last read: the first shows the deflection, the rest only decay it; at most 10, a
           read after a pause starts afresh) */
        const int64_t ticks = next_tick ? (now - next_tick) / MOUSE_TICK_NS + 1 : 1;
        double ox = look_x, oy = look_y;
        const double shown_length = sqrt(ox * ox + oy * oy);
        if (shown_length > 1) ox /= shown_length, oy /= shown_length;
        shown[0] = (int32_t)lround(ox * 32767);
        shown[1] = (int32_t)lround(oy * 32767);
        if (!pointing)
            for (int64_t i = 0; i < (ticks < 10 ? ticks : 10); i++) mouse_look_tick();
        next_tick = (next_tick && ticks <= 10 ? next_tick + ticks * MOUSE_TICK_NS : now + MOUSE_TICK_NS);
    }
    if (!captured) return 0;
    *rx = shown[0];
    *ry = shown[1];
    return 1;
}

static int game_in_front(void) {
    DWORD pid = 0;
    HWND w = GetForegroundWindow();
    if (w) GetWindowThreadProcessId(w, &pid);
    int front = pid == GetCurrentProcessId();
#ifndef __EMSCRIPTEN__
    static int last_normal_was_us = 1, was_front = 1;
    if (w && !front) {
        const LONG_PTR ex = GetWindowLongPtrA(w, GWL_EXSTYLE);
        const int overlay = (ex & (WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE)) != 0;
        if (overlay && last_normal_was_us) front = 1;
        else last_normal_was_us = 0;
    } else if (front) {
        last_normal_was_us = 1;
    }
    if (front != was_front) {
        char cls[64] = "";
        if (w) GetClassNameA(w, cls, sizeof cls);
        hos_log("hid: game window %s (foreground window: process %lu, class \"%s\")", front ? "in front" : "not in front",
                (unsigned long)pid, cls);
        was_front = front;
    }
#endif
    return front;
}

/* HOS_INPUT_SCRIPT, and HOS_INPUT_LIVE=<file>: lines appended to that file while the game runs are presses in the
   script's syntax, their times counted from when the line is read ("0:LUP/2000,2:A"): a test can steer the game
   by looking at its screenshots. */
typedef struct { int64_t start_ms, end_ms; uint64_t buttons; int32_t stick[4]; uint64_t vk[4]; } Press;
#define MAX_PRESSES 1024
static Press presses[MAX_PRESSES];
static int npresses = -1;
static int64_t script_t0, script_end_ms;
static int script_frame_clock;
static int64_t script_frame0;
extern volatile LONG64 hos_present_count;   /* native game presents, not generated frames or HID polls */
/* HOS_INPUT_FRAME_CLOCK=1: the existing script seconds/millisecond holds advance at 60 native frames per second.
   Live-file polling and HID diagnostics keep their wall clocks. Default/0/empty retains wall-clock scripts. */
static int64_t script_elapsed_ms(int64_t now) {
    if (!script_frame_clock) return (now - script_t0) / 1000000;
    const int64_t frames = InterlockedCompareExchange64(&hos_present_count, 0, 0) - script_frame0;
    return frames * 1000 / 60;
}

static int parse_presses(const char *s, int64_t base_ms, int live);

static void parse_script(void) {
    {   /* start SDL's controller thread now: pads are open by the time the game window comes to the front */
        int hos_sdl_pads(uint64_t *buttons, int32_t stick[4]);
        uint64_t b = 0;
        int32_t st[4] = {0};
        hos_sdl_pads(&b, st);
    }
    npresses = 0;
    script_t0 = hos_now_ns();
    {
        const char *e = getenv("HOS_INPUT_FRAME_CLOCK");
        script_frame_clock = e && atoi(e) != 0;
        if (script_frame_clock) script_frame0 = InterlockedCompareExchange64(&hos_present_count, 0, 0);
    }
    parse_presses(getenv("HOS_INPUT_SCRIPT"), 0, 0);
    if (npresses)
        hos_log("hid: input script of %d presses (last at %.0f s; the player's devices count too)", npresses,
                script_end_ms / 1000.0);
}

static void live_input(void) {
    static const char *path;
    static int64_t next_check, offset;
    static int looked;
    if (!looked) { looked = 1; path = getenv("HOS_INPUT_LIVE"); }
    if (!path) return;
    const int64_t now = hos_now_ns();
    if (now < next_check) return;
    next_check = now + 30000000;
    FILE *f = fopen(path, "rb");
    if (!f) return;
    if (fseek(f, (long)offset, SEEK_SET) == 0) {
        char line[4096];
        while (fgets(line, sizeof line, f)) {
            const size_t n = strlen(line);
            if (!n || line[n - 1] != '\n') break;   /* a line still being written: read it next time */
            offset += (int64_t)n;
            const int64_t at = script_elapsed_ms(now);
            if (line[0] == '!') {   /* commands: !dump = a frame dump of the next frame (as RX_DUMP_AT) */
                void rx_request_frame_dump(void);   /* gpu/render/rx_debug.cpp */
                if (!strncmp(line, "!dump", 5)) rx_request_frame_dump();
                extern volatile int hos_nvn_sync_log_on;   /* nvn_native.c: "!synclog" */
                if (!strncmp(line, "!synclog", 8)) hos_nvn_sync_log_on = 1;
                void rx_set_screenshot_ms(int64_t ms);   /* gpu/render/rx_core.cpp: "!shots <ms>" */
                if (!strncmp(line, "!shots ", 7)) rx_set_screenshot_ms(atoll(line + 7));
                void rx_request_rdoc_capture(int frames);   /* gpu/render/rx_debug.cpp: "!rdoc [frames]" */
                if (!strncmp(line, "!rdoc", 5)) rx_request_rdoc_capture(atoi(line + 5));
                void rx_flash_dark_arm(void);   /* gpu/render/rx_core.cpp: arms RX_FLASH_DARK_DUMP (RX_FLASH_DARK_AFTER=-1) */
                if (!strncmp(line, "!flasharm", 9)) rx_flash_dark_arm();
                hos_log("hid: live command at %.1f s: %.*s", at / 1000.0, (int)(n > 1 ? n - 1 : 0), line);
                continue;
            }
            const int got = parse_presses(line, at, 1);
            hos_log("hid: live input at %.1f s: %d presses (%.*s)", at / 1000.0, got, (int)(n > 1 ? n - 1 : 0), line);
        }
    }
    fclose(f);
}

static int parse_presses(const char *s, int64_t base_ms, int live) {
    static const struct { const char *name; int b; int axis; int dir; } names[] = {
        {"A", B_A}, {"B", B_B}, {"X", B_X}, {"Y", B_Y}, {"LS", B_LS}, {"RS", B_RS}, {"L", B_L}, {"R", B_R},
        {"ZL", B_ZL}, {"ZR", B_ZR}, {"PLUS", B_PLUS}, {"MINUS", B_MINUS}, {"LEFT", B_LEFT}, {"UP", B_UP},
        {"RIGHT", B_RIGHT}, {"DOWN", B_DOWN}, {"LUP", -1, 1, 1}, {"LDOWN", -1, 1, -1}, {"LLEFT", -1, 0, -1},
        {"LRIGHT", -1, 0, 1}, {"RUP", -1, 3, 1}, {"RDOWN", -1, 3, -1}, {"RLEFT", -1, 2, -1}, {"RRIGHT", -1, 2, 1}};
    int got = 0;
    const int64_t now_ms = script_elapsed_ms(hos_now_ns());
    while (s && *s) {
        while (*s == ' ' || *s == '\t') s++;
        Press p;
        memset(&p, 0, sizeof p);
        char *end;
        double t = strtod(s, &end);
        if (end == s || *end != ':') break;
        s = end + 1;
        int64_t hold = 200;
        for (;;) {
            size_t n = strcspn(s, "+/,\r\n");
            for (unsigned i = 0; i < sizeof names / sizeof *names; i++)
                if (strlen(names[i].name) == n && !strncmp(s, names[i].name, n)) {
                    if (names[i].b >= 0) p.buttons |= 1ULL << names[i].b;
                    else p.stick[names[i].axis] = names[i].dir * 32767;
                }
            if (input_keys_on() && n > 2 && n < 6 && s[0] == 'V' && s[1] == 'K') {   /* VK<decimal>: a key */
                const int vk = atoi(s + 2);
                if (vk > 0 && vk < 256) p.vk[vk >> 6] |= 1ULL << (vk & 63);
            }
            s += n;
            if (*s != '+') break;
            s++;
        }
        if (*s == '/') hold = strtol(s + 1, (char **)&s, 10);
        p.start_ms = base_ms + (int64_t)(t * 1000);
        p.end_ms = p.start_ms + hold;
        int slot = npresses < MAX_PRESSES ? npresses : -1;
        if (slot < 0)   /* full: reuse a press that is over */
            for (int i = 0; i < MAX_PRESSES && slot < 0; i++)
                if (presses[i].end_ms < now_ms) slot = i;
        if (slot < 0) break;
        if (!live && p.end_ms > script_end_ms) script_end_ms = p.end_ms;
        presses[slot] = p;
        if (slot == npresses) npresses++;
        got++;
        if (*s == ',') s++;
    }
    return got;
}

/* returns the script's new key presses (HOS_INPUT_KEYS=1), which it also puts in script_vk */
static int scripted_input(uint64_t *buttons, int32_t stick[4]) {
    if (npresses < 0) parse_script();
    live_input();
    const int64_t ms = script_elapsed_ms(hos_now_ns());
    uint64_t vk[4] = {0};
    for (int i = 0; i < npresses; i++)
        if (ms >= presses[i].start_ms && ms < presses[i].end_ms) {
            *buttons |= presses[i].buttons;
            for (int k = 0; k < 4; k++)
                if (presses[i].stick[k]) stick[k] = presses[i].stick[k];
            for (int k = 0; k < 4; k++) vk[k] |= presses[i].vk[k];
        }
    if (!input_keys_on()) return 0;
    int fresh = 0;
    for (int v = 0; v < 256; v++) {
        const uint8_t d = (vk[v >> 6] >> (v & 63)) & 1;
        fresh |= d && !script_vk[v];
        script_vk[v] = d;
    }
    return fresh;
}

static void stick_max(int32_t stick[4], const int32_t v[4]) {
    for (int i = 0; i < 4; i++)
        if ((v[i] < 0 ? -v[i] : v[i]) > (stick[i] < 0 ? -stick[i] : stick[i])) stick[i] = v[i];
}

/* ---- (afterglow) the controls: the gamepad input (by position) and the keys that press each Switch button, from
   afterglow_options.ini beside the executable when it has them: pad_<button>=<HOS_PAD_* position, -1 none> and
   key_<button>=<key code>,<key code> (Windows key codes, 0 none), <button> one of hid_bind_names (hid_map.h). Read
   once, at the first use; what the file leaves out keeps its default. Keys only, after the Switch's buttons
   (HOS_KEY_*): the left stick's and the camera's directions. A key can be a mouse button (1 2 4 5 6: left, right,
   middle, 4, 5), which counts only while the mouse is captured ---- */
/* (the tables, the defaults and the file's reading: hid_map.h) */
static volatile LONG pad_bind[HOS_SW_N], key_bind[HOS_KEY_N][2];   /* (the menu changes them as the game reads them) */

static void binds_default(void) { hid_binds_default(pad_bind, key_bind); }

static void binds_load(void) {
    static volatile LONG state;   /* 0 not read, 1 being read, 2 read */
    if (state == 2) return;
    if (InterlockedCompareExchange(&state, 1, 0) != 0) {
        while (state != 2) Sleep(0);
        return;
    }
    binds_default();
    char path[MAX_PATH + 32];
    FILE *f = hos_ini_read_path_a(path, sizeof path) ? fopen(path, "r") : NULL;
    int changed = 0;
    if (f) {
        changed = hid_binds_read(f, pad_bind, key_bind);
        fclose(f);
    }
    if (changed) hos_log("hid: %d controls from afterglow_options.ini", changed);
    pad_ctx_ini_done();   /* (A/B swap in menus: decides on/off here, once the ini's pad_* lines are known) */
    InterlockedExchange(&state, 2);
}
int hos_binding(int set, int button, int slot) {
    binds_load();
    if (button < 0 || button >= (set == HOS_BIND_PAD ? HOS_SW_N : HOS_KEY_N) || slot < 0 || slot > 1)
        return set == HOS_BIND_PAD ? -1 : 0;
    return set == HOS_BIND_PAD ? (slot ? -1 : (int)pad_bind[button]) : (int)key_bind[button][slot];
}
/* A gamepad input moved to another button gives that one this button's old input (one button an input, none left
   without); a key moved to it is taken from the others */
void pad_kbm_rebind(void) __attribute__((weak));   /* host/pad_kbm.c: the KBM cells follow the key binds */
void hos_bind(int set, int button, int slot, int code) {
    binds_load();
    if (button < 0) {
        binds_default();
        if (pad_kbm_rebind) pad_kbm_rebind();
        return;
    }
    if (button >= (set == HOS_BIND_PAD ? HOS_SW_N : HOS_KEY_N) || slot < 0 || slot > 1) return;
    if (set == HOS_BIND_PAD) {
        if (slot || code < -1 || code >= HOS_PAD_N) return;
        /* A/B swap in menus owns the face buttons and their positions: neither is bindable */
        if (button <= HOS_SW_Y || (code >= HOS_PAD_SOUTH && code <= HOS_PAD_NORTH)) return;
        const LONG old = pad_bind[button];
        for (int i = 0; i < HOS_SW_N; i++)
            if (i != button && code >= 0 && pad_bind[i] == code) InterlockedExchange(&pad_bind[i], old);
        InterlockedExchange(&pad_bind[button], code);
    } else {
        if (code < 0 || code > 255) return;
        for (int i = 0; i < HOS_KEY_N; i++)
            for (int k = 0; k < 2; k++)
                if (code && key_bind[i][k] == code) InterlockedExchange(&key_bind[i][k], 0);
        InterlockedExchange(&key_bind[button][slot], code);
        if (pad_kbm_rebind) pad_kbm_rebind();
    }
}


/* (M2) Left-stick menu direction bits in the unused high nibble of pad_raw_now (HOS_PAD_N=17). */
#define PAD_LS_UP    (1u << 24)
#define PAD_LS_DOWN  (1u << 25)
#define PAD_LS_LEFT  (1u << 26)
#define PAD_LS_RIGHT (1u << 27)

static uint32_t stick_menu_bits(const int32_t s[4]) {
    uint32_t m = 0;
    if (s[1] > 16000) m |= PAD_LS_UP;
    if (s[1] < -16000) m |= PAD_LS_DOWN;
    if (s[0] < -16000) m |= PAD_LS_LEFT;
    if (s[0] > 16000) m |= PAD_LS_RIGHT;
    return m;
}

/* Suppress BACK+START from reaching the guest when held together (50 ms skew window + release lock). */
static void chord_filter(uint64_t *raw_io, int64_t now, int64_t *solo_since, int *suppressed) {
    const uint64_t chord = 1ULL << HOS_PAD_BACK | 1ULL << HOS_PAD_START;
    const uint64_t c = *raw_io & chord;
    if (c == chord) {
        *suppressed = 1;
        *solo_since = 0;
        *raw_io &= ~chord;
    } else if (c == 0) {
        *suppressed = 0;
        *solo_since = 0;
    } else if (*suppressed) {
        *raw_io &= ~chord;
    } else {
        if (!*solo_since) *solo_since = now;
        if (now - *solo_since < 50000000LL) *raw_io &= ~chord;
    }
}

static uint32_t script_to_pad_raw(uint64_t sb, const int32_t ss[4]) {
    static const struct { int sw, pad; } map[] = {
        {B_A, HOS_PAD_SOUTH}, {B_B, HOS_PAD_EAST}, {B_X, HOS_PAD_NORTH}, {B_Y, HOS_PAD_WEST},
        {B_L, HOS_PAD_LSHOULDER}, {B_R, HOS_PAD_RSHOULDER}, {B_ZL, HOS_PAD_LTRIGGER}, {B_ZR, HOS_PAD_RTRIGGER},
        {B_PLUS, HOS_PAD_START}, {B_MINUS, HOS_PAD_BACK},
        {B_LEFT, HOS_PAD_LEFT}, {B_UP, HOS_PAD_UP}, {B_RIGHT, HOS_PAD_RIGHT}, {B_DOWN, HOS_PAD_DOWN},
    };
    uint32_t r = stick_menu_bits(ss);
    for (unsigned i = 0; i < sizeof map / sizeof *map; i++)
        if ((sb >> map[i].sw) & 1ULL) r |= 1u << map[i].pad;
    return r;
}

static volatile LONG pad_raw_now;   /* the gamepads' inputs at the last read, 1 << HOS_PAD_* */
static volatile LONG scripted_pad_raw;   /* the scripted press last read; pads_read keeps it in pad_raw_now */
static volatile LONG64 scripted_pad_until_ns;   /* how long the scripted press stays in pad_raw_now while the game reads no input */
uint32_t hos_pad_raw(void) { return (uint32_t)pad_raw_now; }
/* While ShowKeyboard waits, the game calls no read_input(), so its wait loop runs this read for menu_tick.
   pads_read's statics and SDL state take one reader at a time. */
static SRWLOCK pads_lk = SRWLOCK_INIT;

/* nn::swkbd sets this after its overlay closes: the button that closed it (DONE/CANCEL) must not reach the
   game on the first read_input() after WaitThread returns. read_input() folds it into after_menu. */
static volatile LONG pad_eat_until_release, keys_eat_until_release;
void hos_pad_eat_until_release(void) {
    InterlockedExchange(&pad_eat_until_release, 1);
    InterlockedExchange(&keys_eat_until_release, 1);
}

static void pads_read(uint64_t *buttons, int32_t stick[4]) {
    static int64_t next_read, retry[XUSER_MAX_COUNT];
    static int was_connected[XUSER_MAX_COUNT];
    static uint64_t cached_buttons;
    static int32_t cached_stick[4];
    AcquireSRWLockExclusive(&pads_lk);
    const int64_t now = hos_now_ns();
    if (now < next_read) {
        *buttons |= cached_buttons;
        stick_max(stick, cached_stick);
        ReleaseSRWLockExclusive(&pads_lk);
        return;
    }
    next_read = now + 2000000;
    uint64_t raw = 0;   /* (by position: 1 << HOS_PAD_*) */
    int32_t s[4] = {0};
    {   /* every controller SDL knows (DualSense, DualShock 4, Switch Pro, ...: hos/pad_sdl.c) */
        int hos_sdl_pads(uint64_t *buttons, int32_t stick[4]);
        static int was;
        const int n = hos_sdl_pads(&raw, s);
        if (n != was) hos_log("hid: %d controller%s through SDL", n, n == 1 ? "" : "s");
        was = n;
    }
#ifdef __EMSCRIPTEN__
    xinput_get = XInputGetState;
#endif
    if (!xinput_get) {
        static int64_t load_retry;
        if (now >= load_retry) {
            load_retry = now + 5000000000LL;
            HMODULE x = LoadLibraryA("xinput1_4.dll");
            if (!x) x = LoadLibraryA("xinput9_1_0.dll");
            if (x) xinput_get = (XInputGetStateFn)GetProcAddress(x, "XInputGetState");
        }
    }
    for (int p = 0; p < XUSER_MAX_COUNT && xinput_get; p++) {
        if (now < retry[p]) continue;
        XINPUT_STATE xs;
        if (xinput_get((DWORD)p, &xs) != ERROR_SUCCESS) {
            if (was_connected[p]) hos_log("hid: controller %d disconnected", p);
            was_connected[p] = 0;
            retry[p] = now + 1000000000LL;
            continue;
        }
        if (!was_connected[p]) hos_log("hid: controller %d connected", p);
        was_connected[p] = 1;
        int32_t v[4];   /* (buttons by position, sticks with the dead zone and the menu's Invert camera: hid_map.h) */
        hid_xinput_read(&xs.Gamepad, rx_option(16, 0), rx_option(17, 0), &raw, v);
        stick_max(s, v);
    }
    {
        LONG n = 0;
        for (int p = 0; p < XUSER_MAX_COUNT; p++) n += was_connected[p] != 0;
        InterlockedExchange(&xinput_pads, n);
    }
    const uint32_t sr = now < (int64_t)InterlockedCompareExchange64(&scripted_pad_until_ns, 0, 0)
                        ? (uint32_t)scripted_pad_raw : 0;
    InterlockedExchange(&pad_raw_now, (LONG)((uint32_t)raw | stick_menu_bits(s) | sr));
    if (pad_kbm_prompts()) {
        static uint64_t pprev;
        if (pad_edge(raw, s, &pprev)) lastdev_pad();
    }
    static int64_t pad_solo_since;
    static int pad_chord_sup;
    chord_filter(&raw, now, &pad_solo_since, &pad_chord_sup);
    binds_load();
    const uint64_t b = hid_pad_buttons(raw, pad_bind);   /* (Back and Start together are the Insert menu's: hid_map.h) */
    cached_buttons = b;
    memcpy(cached_stick, s, sizeof s);
    *buttons |= b;
    stick_max(stick, s);
    ReleaseSRWLockExclusive(&pads_lk);
}

/* Whether the controllers count while another window is in front: HOS_INPUT_BACKGROUND=1 or 0 decides when it is set,
   otherwise the Insert menu's "Controller in background" row */
static int pads_in_background(const char *env, int menu) {
    return env ? atoi(env) != 0 : menu != 0;
}
/* (HOS_INPUT_SCRIPT_BACKGROUND set: scripted input counts while the game is in the background; logged once) */
static int scripted_bg_on(void) {
    static volatile LONG v = -1;
    LONG prev = InterlockedCompareExchange(&v, 0, 0);
    if (prev < 0) {
        const LONG on = getenv("HOS_INPUT_SCRIPT_BACKGROUND") != NULL;
        prev = InterlockedCompareExchange(&v, on, -1);
        if (prev == -1) {
            if (on) hos_log("hid: scripted input runs with the game in the background (HOS_INPUT_SCRIPT_BACKGROUND)");
            return on;
        }
    }
    return prev != 0;
}
/* 0: HOS_INPUT_BACKGROUND unset, 1: =0, 2: !=0; read once, atomically published */
static int bg_pads_on(void) {
    static volatile LONG v = -1;
    LONG val = InterlockedCompareExchange(&v, 0, 0);
    if (val < 0) {
        const char *env = getenv("HOS_INPUT_BACKGROUND");
        const LONG nv = env == NULL ? 0 : (atoi(env) != 0 ? 2 : 1);
        const LONG prev = InterlockedCompareExchange(&v, nv, -1);
        val = prev == -1 ? nv : prev;
    }
    return pads_in_background(val == 0 ? NULL : val == 2 ? "1" : "0", rx_option(4, 0));
}

/* poll the pads from a thread that is not the game's: nn::swkbd's WaitThread. pads_read updates pad_raw_now
   (and lastdev_pad) and throttles itself to one read per 2 ms. */
void hos_pad_poll_raw(void) {
    if (!game_in_front() && !scripted_bg_on() && !bg_pads_on()) {
        const uint32_t sr = hos_now_ns() < (int64_t)InterlockedCompareExchange64(&scripted_pad_until_ns, 0, 0)
                            ? (uint32_t)InterlockedCompareExchange(&scripted_pad_raw, 0, 0) : 0;
        InterlockedExchange(&pad_raw_now, (LONG)sr);
        return;
    }
    uint64_t b = 0;
    int32_t st[4] = {0};
    pads_read(&b, st);
}

#ifndef VK_XBUTTON1
#define VK_XBUTTON1 0x05
#define VK_XBUTTON2 0x06
#endif
/* A mouse button counts only while the mouse is captured, and one held when the capture began only after it was let go
   (the click that captures never reaches the game) */
static int mouse_vk_slot(int vk) {
    return vk == VK_LBUTTON ? 0 : vk == VK_RBUTTON ? 1 : vk == VK_MBUTTON ? 2 : vk == VK_XBUTTON1 ? 3 : vk == VK_XBUTTON2 ? 4 : -1;
}
static int mouse_armed[5];
static void mouse_buttons_arm(int captured) {   /* (once a read) */
    static const int vks[5] = {VK_LBUTTON, VK_RBUTTON, VK_MBUTTON, VK_XBUTTON1, VK_XBUTTON2};
    for (int i = 0; i < 5; i++) mouse_armed[i] = captured && (mouse_armed[i] || !key(vks[i]));
}
/* whether a control's key is down: a key always (hid_kmap_down: not Enter with Alt), a mouse button only with mouse
   (captured and armed) */
static int bound_down(int i, int mouse) {
    for (int k = 0; k < 2; k++) {
        const int vk = (int)key_bind[i][k];
        if (vk <= 0) continue;
        const int m = mouse_vk_slot(vk);
        if (m >= 0 ? script_vk[vk & 255] || (mouse && mouse_armed[m] && key(vk)) : hid_kmap_down(key_bind[i][k], key)) return 1;
    }
    return 0;
}
/* the left stick's and the camera's keys: WASD and the arrows or IJKL by default */
static void move_keys(int32_t keys[4], int captured) {
    const int cx = bound_down(HOS_KEY_CAM_RIGHT, captured) - bound_down(HOS_KEY_CAM_LEFT, captured),
              cy = bound_down(HOS_KEY_CAM_UP, captured) - bound_down(HOS_KEY_CAM_DOWN, captured);
    keys[0] = (bound_down(HOS_KEY_MOVE_RIGHT, captured) - bound_down(HOS_KEY_MOVE_LEFT, captured)) * 32767;
    keys[1] = (bound_down(HOS_KEY_MOVE_UP, captured) - bound_down(HOS_KEY_MOVE_DOWN, captured)) * 32767;
    keys[2] = cx * 32767;
    keys[3] = cy * 32767;
}
/* HOS_INPUT_KEYS=1 where the player's devices do not count: the script's keys alone */
static void script_keys(uint64_t *buttons, int32_t stick[4]) {
    real_keys_off = 1;
    binds_load();
    for (int i = 0; i < HOS_SW_N; i++)
        if (bound_down(i, 0)) *buttons |= 1ULL << i;
    int32_t keys[4];
    move_keys(keys, 0);
    stick_max(stick, keys);
    real_keys_off = 0;
}

static void keys_frame(void) {
    static volatile LONG64 frame = -1, at;
    LONG once = __atomic_load_n(&keys_once, __ATOMIC_RELAXED);
    if (once < 0) {
        const char *e = getenv("HOS_KEYS_ONCE");
        once = e && atoi(e) != 0;
        if (once) hos_log("hid: key states once a frame (HOS_KEYS_ONCE)");
        __atomic_store_n(&keys_once, once, __ATOMIC_RELAXED);
    }
    if (!once) return;
    const LONG64 f = __atomic_load_n(&hos_present_count, __ATOMIC_ACQUIRE), now = hos_now_ns();
    if (f == __atomic_load_n(&frame, __ATOMIC_RELAXED) && now - __atomic_load_n(&at, __ATOMIC_RELAXED) < 8000000) return;
    __atomic_store_n(&frame, f, __ATOMIC_RELAXED);
    __atomic_store_n(&at, now, __ATOMIC_RELAXED);
    const LONG next = (__atomic_load_n(&keys_epoch, __ATOMIC_RELAXED) + 1) & 0x3fffffff;
    __atomic_store_n(&keys_epoch, next ? next : 1, __ATOMIC_RELEASE);   /* (never 0: a key never asked reads as epoch 0) */
}
static void read_pads_gated(uint64_t *buttons, int32_t stick[4], uint64_t s_raw, int *after_menu) {
    uint64_t pb = 0;
    int32_t ps[4] = {0};
    pads_read(&pb, ps);
    if (s_raw) InterlockedOr(&pad_raw_now, (LONG)s_raw);
    if (rx_option(1, 0)) *after_menu = 1;
    else if (*after_menu && !pad_raw_now) *after_menu = 0;
    if (!*after_menu) { *buttons |= pb; stick_max(stick, ps); }
}
static void read_input(uint64_t *buttons, int32_t stick[4]) {
    keys_frame();
    *buttons = 0;
    memset(stick, 0, 4 * sizeof *stick);
    uint64_t sb = 0;
    int32_t ss[4] = {0};
    const int vk_fresh = scripted_input(&sb, ss);
    if (pad_kbm_prompts()) {
        static uint64_t sprev;
        if (pad_edge(sb, ss, &sprev)) lastdev_pad();
        if (vk_fresh) lastdev_set(PAD_LASTDEV_KBM);
    }
    const uint32_t s_raw = script_to_pad_raw(sb, ss);
    if (s_raw && hos_swkbd_on()) {   /* (HOS_SWKBD: the OSK reads the script through pad_raw_now) */
        InterlockedExchange(&scripted_pad_raw, (LONG)s_raw);
        InterlockedExchange64(&scripted_pad_until_ns, (LONG64)(hos_now_ns() + 50000000LL));
    } else {
        InterlockedExchange(&scripted_pad_raw, 0);
    }
    static int64_t scr_solo_since;
    static int scr_chord_sup;
    uint64_t s_filt = s_raw;
    chord_filter(&s_filt, hos_now_ns(), &scr_solo_since, &scr_chord_sup);
    if (!(s_filt & (1ULL << HOS_PAD_BACK))) sb &= ~(1ULL << B_MINUS);
    if (!(s_filt & (1ULL << HOS_PAD_START))) sb &= ~(1ULL << B_PLUS);
    static int scr_after_menu, after_menu;
    const int eat_pad = InterlockedExchange(&pad_eat_until_release, 0) != 0;
    if (rx_option(1, 0) || eat_pad) scr_after_menu = after_menu = 1;
    else if (scr_after_menu && !s_raw) scr_after_menu = 0;
    if (!scr_after_menu) { *buttons |= sb; stick_max(stick, ss); }
    /* A scripted run (a test) takes no input from the player's devices until 5 s after its last press (a variable
       left set in a shell no longer leaves the game without controls), and otherwise the pads count only
       while the game's window is in front, like the keyboard: XInput is global, so a test run in the background
       used to follow the player's pad (and pressed things in its own menus). */
    /* (afterglow) The player's devices count during a script too (the user plays along in test runs, 2026-11-05):
       the presses add to theirs. HOS_INPUT_EXCLUSIVE=1: the script alone until 5 s after its last press, as before */
    static int exclusive = -1;
    if (exclusive < 0) exclusive = getenv("HOS_INPUT_EXCLUSIVE") != NULL;
    if (exclusive && npresses > 0 && script_elapsed_ms(hos_now_ns()) < script_end_ms + 5000) {
        if (input_keys_on()) script_keys(buttons, stick);
        return;
    }
    /* The pads alone run behind another window when asked for (HOS_INPUT_BACKGROUND or the menu's row);
       the keyboard and mouse stay with the front window. */
    if (!game_in_front() && !scripted_bg_on()) {
        if (bg_pads_on()) read_pads_gated(buttons, stick, s_raw, &after_menu);
        else InterlockedExchange(&pad_raw_now, (LONG)s_raw);
        if (input_keys_on()) script_keys(buttons, stick);
        return;
    }
    /* (afterglow) while the Insert menu is open the pads are its own, as the keyboard is (key()), and after it
       closed until they are let go (the press that closed it never reaches the game) */
    read_pads_gated(buttons, stick, s_raw, &after_menu);
    binds_load();   /* (the keys: hid_key_default's, or afterglow_options.ini's; the mouse's buttons once its capture is known) */
    /* the keys too stay out of the game after a menu or the OSK closed until they are let go (Enter is PLUS) */
    static int keys_after_menu;
    const int menu_now = rx_option(1, 0);
    if ((menu_now && hos_swkbd_on()) || InterlockedExchange(&keys_eat_until_release, 0)) keys_after_menu = 1;
    uint64_t kb = 0;   /* (the keys' and the mouse's buttons, for pad_lastdev) */
    for (int i = 0; i < HOS_SW_N; i++)
        if (bound_down(i, 0)) kb |= 1ULL << i;
    if (!keys_after_menu) *buttons |= kb;
    int32_t mouse[4] = {0};
    /* the mouse's motion: the camera itself (mouse_native.c) with the menu's Mouse camera on Native, else the right
       stick; also the stick while no camera has been found (mouse_native.c gives the motion back) */
    static const char *native_env;
    static int native_looked;
    if (!native_looked) native_looked = 1, native_env = getenv("HOS_MOUSE_NATIVE");
    const int native = native_env ? atoi(native_env) != 0 : rx_option(6, 0);
    int hos_mouse_native(void);
    int captured = 0, as_stick = !native;
    if (native) {
        mouse_setup();
        mouse_sens_keys();
        captured = hos_mouse_native();
        if (captured < 0) captured = 0, as_stick = 1;
    }
    if (as_stick) {
        captured = mouse_stick(&mouse[2], &mouse[3], (int)(*buttons >> B_L & 1));
        if (captured) stick_max(stick, mouse);
    }
    mouse_buttons_arm(captured);
    if (captured)
        for (int i = 0; i < HOS_SW_N; i++)
            if (bound_down(i, 1)) kb |= 1ULL << i;
    int32_t keys[4];
    move_keys(keys, captured);
    if (keys_after_menu && !menu_now) {
        static int held_logged, lines;
        if (!kb && !keys[0] && !keys[1] && !keys[2] && !keys[3]) {
            keys_after_menu = 0;
            if (held_logged && lines++ < 16) hos_log("hid: held-over keys released");
            held_logged = 0;
        } else if (!held_logged && lines < 16) {
            lines++, held_logged = 1;
            hos_log("hid: keys held over from a menu or the on-screen keyboard (0x%llx) kept from the game until released",
                    (unsigned long long)kb);
        }
    }
    if (!keys_after_menu) {
        *buttons |= kb;
        stick_max(stick, keys);
    }
    if (pad_kbm_prompts()) {   /* shortcut: the native mouse camera's motion is not counted, only the stick path's */
        static uint64_t kprev;
        for (int k = 0; k < 4; k++)
            if (keys[k]) kb |= 1ULL << (56 + k);
        if (captured && (mouse[2] || mouse[3])) kb |= 1ULL << 60;
        if (kb & ~kprev) lastdev_set(PAD_LASTDEV_KBM);
        kprev = kb;
    }
}

static void vibration_send(uint64_t handle, uint64_t value);
volatile int64_t hos_hid_last_read;

/* GetNpadStates(State* out, int count, unsigned int const& npadId): the latest state first */
static void npad_states(Ctx *c) {
    uint64_t out = ARG(0);
    int count = (int)ARG(1);
    uint32_t id = G32(ARG(2));
    uint64_t buttons = 0;
    int32_t stick[4] = {0};
    int connected = id == NPAD_NO1;
    {
        static int64_t last_read;
        static uint32_t seen_ids[16];
        static int nseen;
        const int64_t now = hos_now_ns();
        if (connected && last_read && now - last_read > 2000000000LL)
            hos_log("hid: the game read no controller for %.1f s (lr %#llx)", (now - last_read) / 1e9,
                    (unsigned long long)c->x[30]);
        if (connected) last_read = hos_hid_last_read = now;
        int known = 0;
        for (int i = 0; i < nseen; i++) known |= seen_ids[i] == id;
        if (!known && nseen < 16) {
            seen_ids[nseen++] = id;
            hos_log("hid: the game reads npad %#x (%s, lr %#llx)", id, connected ? "No.1" : "not connected",
                    (unsigned long long)c->x[30]);
        }
    }
    if (connected) read_input(&buttons, stick);
    uint64_t hos_title_input(uint64_t buttons);   /* totk_title.c: the title menu's credits entries */
    if (connected) buttons = hos_title_input(buttons);
    uint64_t hos_frame_step_buttons(uint64_t buttons);   /* nn_vi.c: the frame step of the wheel and quick menus */
    if (connected) buttons = hos_frame_step_buttons(buttons);
    int64_t s = ++sampling;
    for (int i = 0; i < count; i++) {
        uint64_t e = out + (uint64_t)i * STATE_SIZE;
        memset(GP(e), 0, STATE_SIZE);
        G64(e) = (uint64_t)(s - i);
        G64(e + 8) = buttons;
        memcpy(GP(e + 16), stick, 16);
        G32(e + 32) = connected ? ATTR_CONNECTED : 0;
    }
    RET(count);
}
HLE(_ZN2nn3hid13GetNpadStatesEPNS0_16NpadFullKeyStateEiRKj) { npad_states(c); }
HLE(_ZN2nn3hid13GetNpadStatesEPNS0_17NpadHandheldStateEiRKj) { npad_states(c); }
HLE(_ZN2nn3hid13GetNpadStatesEPNS0_16NpadJoyDualStateEiRKj) { npad_states(c); }
HLE(_ZN2nn3hid13GetNpadStatesEPNS0_16NpadJoyLeftStateEiRKj) { npad_states(c); }
HLE(_ZN2nn3hid13GetNpadStatesEPNS0_17NpadJoyRightStateEiRKj) { npad_states(c); }
/* GetNpadStyleSet(unsigned int const&) -> BitFlagSet<32, NpadStyleTag> */
HLE(_ZN2nn3hid15GetNpadStyleSetERKj) { RET(G32(ARG(0)) == NPAD_NO1 ? STYLE_FULLKEY : 0); }

HLE(_ZN2nn3hid14InitializeNpadEv) {}
HLE(_ZN2nn3hid18InitializeKeyboardEv) {}
HLE(_ZN2nn3hid15InitializeMouseEv) {}
HLE(_ZN2nn3hid14DisconnectNpadERKj) {}
HLE(_ZN2nn3hid18SetNpadJoyHoldTypeENS0_15NpadJoyHoldTypeE) {}
HLE(_ZN2nn3hid22SetSupportedNpadIdTypeEPKjm) {}
HLE(_ZN2nn3hid24SetSupportedNpadStyleSetENS_4util10BitFlagSetILi32ENS0_12NpadStyleTagEEE) {}
HLE(_ZN2nn3hid18StartSixAxisSensorERKNS0_19SixAxisSensorHandleE) {}

/* ShowControllerSupport(ControllerSupportResultInfo*, ControllerSupportArg const&) -> Result: one player, No.1 */
HLE(_ZN2nn3hid21ShowControllerSupportEPNS0_27ControllerSupportResultInfoERKNS0_20ControllerSupportArgE) {
    memset(GP(ARG(0)), 0, 8);
    *(uint8_t *)GP(ARG(0)) = 1;
    G32(ARG(0) + 4) = NPAD_NO1;
    RET(0);
}

/* Handles: six-axis ones are opaque u32s; a vibration handle is {u8 style type (3 = full key), u8 npad id, u8 device
   index (0 left, 1 right), u8 reserved}, which the SDK's vibration classes read. Vibration goes nowhere yet. */
HLE(_ZN2nn3hid23GetSixAxisSensorHandlesEPNS0_19SixAxisSensorHandleEiRKjNS_4util10BitFlagSetILi32ENS0_12NpadStyleTagEEE) {
    for (int i = 0; i < (int)ARG(1); i++) G32(ARG(0) + 4 * (uint64_t)i) = 0x100u + (uint32_t)i;
    RET((int)ARG(1));
}
HLE(_ZN2nn3hid22GetSixAxisSensorStatesEPNS0_18SixAxisSensorStateEiRKNS0_19SixAxisSensorHandleE) {
    static int64_t six_sampling;
    const uint64_t out = ARG(0);
    const int count = (int)ARG(1) < 1 ? 0 : (int)ARG(1) > 32 ? 32 : (int)ARG(1);
    const int64_t s = ++six_sampling;
    static const float at_rest[18] = {0, 0, -1, 0, 0, 0, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0, 1};
    for (int i = 0; i < count; i++) {
        const uint64_t e = out + (uint64_t)i * 0x60;
        memset(GP(e), 0, 0x60);
        G64(e) = 5000000;
        G64(e + 8) = (uint64_t)(s - i);
        memcpy(GP(e + 0x10), at_rest, sizeof at_rest);
        G32(e + 0x58) = 1;
    }
    RET(count);
}
HLE(_ZN2nn3hid25GetVibrationDeviceHandlesEPNS0_21VibrationDeviceHandleEiRKjNS_4util10BitFlagSetILi32ENS0_12NpadStyleTagEEE) {
    int n = (int)ARG(1) < 2 ? (int)ARG(1) : 2;
    for (int i = 0; i < n; i++) G32(ARG(0) + 4 * (uint64_t)i) = 3u | (G32(ARG(2)) & 0xFF) << 8 | (uint32_t)i << 16;
    RET(n);
}
HLE(_ZN2nn3hid25InitializeVibrationDeviceERKNS0_21VibrationDeviceHandleE) {}
HLE(_ZN2nn3hid18SendVibrationValueERKNS0_21VibrationDeviceHandleERKNS0_14VibrationValueE) { vibration_send(ARG(0), ARG(1)); }

/* nn::hid::detail vibration: what the SDK's own classes (VibrationNode, VibrationTarget, VibrationPlayer) call; on
   hardware each is an IPC to hid. A device is an LRA on its side of the controller, always mounted and permitted. */
/* A vibration value for one of the two motors of the pad (handle +2 = device index): the pads that rumble (SDL) get
   the stronger of the two sides' low and high band amplitudes. */
/* (issue 263) An HD rumble amplitude is not a motor's: OoT asks for 0.02-0.06 for most effects, a few percent of a DualSense's or an
   Xbox pad's motor, nothing you feel. Eden's SDL driver's mapping (Eglantine src/input_common/drivers/sdl_driver.cpp, GPL-3.0):
   (a + a^0.35) / 2, then less for higher frequencies, to give some feel of them */
static float rumble_motor(float amp, float freq, float start, float width) {
    if (amp <= 0.0f) return 0.0f;
    float scale = 1.0f;
    if (freq > start) {
        scale = 1.0f - (freq - start) / width;
        if (scale < 0.3f) scale = 0.3f;
    }
    const float boosted = (amp + powf(amp, 0.35f)) * 0.5f;
    return boosted * scale > 1.0f ? 1.0f : boosted * scale;
}
static void vibration_send(uint64_t handle, uint64_t value) {
    static float amp[2][2];
    float v[4];
    memcpy(v, GP(value), sizeof v);
    const int dev = (G32(handle) >> 16) & 1;
    amp[dev][0] = rumble_motor(v[0], v[1], 140.0f, 400.0f);
    amp[dev][1] = rumble_motor(v[2], v[3], 200.0f, 700.0f);
    {   /* (afterglow, issue 263) what the game asks for: the first values, then a count now and then */
        static long long n, strong;
        static float peak;
        if (v[0] > peak) peak = v[0];
        if (v[2] > peak) peak = v[2];
        if ((v[0] > 0.01f || v[2] > 0.01f) && strong++ < 6)
            hos_log("hid: vibration #%lld: handle %08x, low %.2f @ %.0f Hz, high %.2f @ %.0f Hz", n, G32(handle), v[0], v[1], v[2], v[3]);
        if ((++n & 4095) == 0) hos_log("hid: %lld vibration values, strongest %.2f since the last count", n, peak), peak = 0;
    }
    void hos_sdl_rumble(float low, float high);   /* pad_sdl.c */
    hos_sdl_rumble(amp[0][0] > amp[1][0] ? amp[0][0] : amp[1][0], amp[0][1] > amp[1][1] ? amp[0][1] : amp[1][1]);
}
static void vibration_value_idle(uint64_t v) {   /* VibrationValue {f32 amp_low, freq_low, amp_high, freq_high} */
    float idle[4] = {0.0f, 160.0f, 0.0f, 320.0f};
    memcpy(GP(v), idle, sizeof idle);
}
HLE(_ZN2nn3hid6detail15PermitVibrationEb) { RET(0); }
HLE(_ZN2nn3hid6detail20IsVibrationPermittedEPb) { *(uint8_t *)GP(ARG(0)) = 1; RET(0); }
HLE(_ZN2nn3hid6detail27BeginPermitVibrationSessionEv) { RET(0); }
HLE(_ZN2nn3hid6detail25EndPermitVibrationSessionEv) { RET(0); }
HLE(_ZN2nn3hid6detail25InitializeVibrationDeviceERKNS0_21VibrationDeviceHandleE) { RET(0); }
/* GetVibrationDeviceInfo(VibrationDeviceInfo* {u32 type; u32 position}, handle const&): LRA (1), left 1 / right 2 */
HLE(_ZN2nn3hid6detail22GetVibrationDeviceInfoEPNS0_19VibrationDeviceInfoERKNS0_21VibrationDeviceHandleE) {
    G32(ARG(0)) = 1;
    G32(ARG(0) + 4) = ((G32(ARG(1)) >> 16) & 1) + 1;
    RET(0);
}
HLE(_ZN2nn3hid6detail18SendVibrationValueERKNS0_21VibrationDeviceHandleERKNS0_14VibrationValueE) {
    vibration_send(ARG(0), ARG(1));
    RET(0);
}
HLE(_ZN2nn3hid6detail19SendVibrationValuesEPKNS0_21VibrationDeviceHandleEPKNS0_14VibrationValueEi) {
    for (int i = 0; i < (int)ARG(2) && i < 8; i++) vibration_send(ARG(0) + 4 * (uint64_t)i, ARG(1) + 16 * (uint64_t)i);
    RET(0);
}
HLE(_ZN2nn3hid6detail23GetActualVibrationValueEPNS0_14VibrationValueERKNS0_21VibrationDeviceHandleE) {
    vibration_value_idle(ARG(0));
    RET(0);
}
HLE(_ZN2nn3hid6detail25SendVibrationGcErmCommandERKNS0_21VibrationDeviceHandleERKNS0_21VibrationGcErmCommandE) { RET(0); }
HLE(_ZN2nn3hid6detail30GetActualVibrationGcErmCommandEPNS0_21VibrationGcErmCommandERKNS0_21VibrationDeviceHandleE) {
    G32(ARG(0)) = 0;   /* Stop */
    RET(0);
}
HLE(_ZN2nn3hid6detail24IsVibrationDeviceMountedEPbRKNS0_21VibrationDeviceHandleE) { *(uint8_t *)GP(ARG(0)) = 1; RET(0); }
HLE(_ZN2nn3hid6detail21EnqueueVibrationValueERKNS0_21VibrationDeviceHandleERKNS0_14VibrationValueE) {
    vibration_send(ARG(0), ARG(1));
    RET(0);
}
HLE(_ZN2nn3hid6detail28FlushEnqueuedVibrationValuesEv) { RET(0); }

/* ---- (afterglow) the touch screen: none touched. GetTouchScreenStates<16>(TouchScreenState<16>*, int count) ->
   states written: one, with no touches (the lifted SDK version read the touch screen's shared memory, which this
   runtime does not have). TouchScreenState<16>: {s64 sampling number, s32 count, s32 reserved, TouchState[16]}. */
HLE(_ZN2nn3hid21InitializeTouchScreenEv) {}
HLE(_ZN2nn3hid20GetTouchScreenStatesILm16EEEiPNS0_16TouchScreenStateIXT_EEEi) {
    static volatile LONG64 sampling;
    if ((int)ARG(1) < 1) { RET(0); return; }
    memset(GP(ARG(0)), 0, 16 + 16 * 0x28);
    G64(ARG(0)) = (uint64_t)InterlockedIncrement64(&sampling);
    RET(1);
}
HLE(_ZN2nn3hid20GetTouchScreenStatesILm1EEEiPNS0_16TouchScreenStateIXT_EEEi) {
    static volatile LONG64 sampling;
    if ((int)ARG(1) < 1) { RET(0); return; }
    memset(GP(ARG(0)), 0, 16 + 1 * 0x28);
    G64(ARG(0)) = (uint64_t)InterlockedIncrement64(&sampling);
    RET(1);
}

/* single-state forms: GetNpadState(State*, const NpadId&) is GetNpadStates with a count of 1 */
static void npad_state(Ctx *c) { ARG(2) = ARG(1); ARG(1) = 1; npad_states(c); }
HLE(_ZN2nn3hid12GetNpadStateEPNS0_16NpadFullKeyStateERKj) { npad_state(c); }
HLE(_ZN2nn3hid12GetNpadStateEPNS0_17NpadHandheldStateERKj) { npad_state(c); }
HLE(_ZN2nn3hid12GetNpadStateEPNS0_16NpadJoyDualStateERKj) { npad_state(c); }
HLE(_ZN2nn3hid21GetSixAxisSensorStateEPNS0_18SixAxisSensorStateERKNS0_19SixAxisSensorHandleE) {
    ARG(2) = ARG(1); ARG(1) = 1;
    _hle_impl__ZN2nn3hid22GetSixAxisSensorStatesEPNS0_18SixAxisSensorStateEiRKNS0_19SixAxisSensorHandleE(c);
}
HLE(_ZN2nn3hid21IsSixAxisSensorAtRestERKNS0_19SixAxisSensorHandleE) { RET(1); }
HLE(_ZN2nn3hid17StopSixAxisSensorERKNS0_19SixAxisSensorHandleE) {}
HLE(_ZN2nn3hid25EnableSixAxisSensorFusionERKNS0_19SixAxisSensorHandleEb) {}
HLE(_ZN2nn3hid22GetVibrationDeviceInfoEPNS0_19VibrationDeviceInfoERKNS0_21VibrationDeviceHandleE) {
    _hle_impl__ZN2nn3hid6detail22GetVibrationDeviceInfoEPNS0_19VibrationDeviceInfoERKNS0_21VibrationDeviceHandleE(c);
}
