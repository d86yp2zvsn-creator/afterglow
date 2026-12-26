/* (afterglow) How the controls are read, one copy for the game (host/nn_hid.c) and the launcher's "Test my controller"
   (tools/launcher/src/padcheck.rs): what the check shows is what the game reads. C and C++.
   The controls: pad_<button>=<HOS_PAD_* position, -1 none> and key_<button>=<key code>,<key code> in
   afterglow_options.ini beside the game (Windows key codes, 0 none; <button> one of hid_bind_names). */
#pragma once
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <xinput.h>
#include "../gpu/vk/vk_api.h"   /* (the controls' names: HOS_SW_*, HOS_PAD_*, HOS_KEY_*) */

static const char *const hid_bind_names[HOS_KEY_N] = {"a", "b", "x", "y", "ls", "rs", "l", "r", "zl", "zr", "plus",
                                                      "minus", "left", "up", "right", "down", "move_up", "move_down",
                                                      "move_left", "move_right", "cam_up", "cam_down", "cam_left",
                                                      "cam_right"};
static const signed char hid_pad_default[HOS_SW_N] = {
    HOS_PAD_EAST, HOS_PAD_SOUTH, HOS_PAD_NORTH, HOS_PAD_WEST, HOS_PAD_LSTICK, HOS_PAD_RSTICK, HOS_PAD_LSHOULDER,
    HOS_PAD_RSHOULDER, HOS_PAD_LTRIGGER, HOS_PAD_RTRIGGER, HOS_PAD_START, HOS_PAD_BACK, HOS_PAD_LEFT, HOS_PAD_UP,
    HOS_PAD_RIGHT, HOS_PAD_DOWN};
/* (the keys of totk-pc-recomp's docs/controls.md, github.com/valentderah/totk-pc-recomp, MIT; plus Enter for Plus; the
   mouse's left button Y, attack, and right button ZL, shield and lock-on, as before; WASD the left stick, the arrows or
   IJKL the camera) */
static const unsigned char hid_key_default[HOS_KEY_N][2] = {
    {'E'}, {VK_SHIFT}, {VK_SPACE}, {VK_LBUTTON}, {VK_CONTROL}, {'C'}, {'Q'}, {'R'}, {'Z', VK_RBUTTON}, {'X', 'F'},
    {VK_TAB, VK_RETURN}, {'M'}, {'1'}, {'2'}, {'3'}, {'4'}, {'W'}, {'S'}, {'A'}, {'D'}, {VK_UP, 'I'}, {VK_DOWN, 'K'},
    {VK_LEFT, 'J'}, {VK_RIGHT, 'L'}};

static inline void hid_binds_default(volatile LONG *pad, volatile LONG (*key)[2]) {
    for (int i = 0; i < HOS_KEY_N; i++) {
        if (i < HOS_SW_N) InterlockedExchange(&pad[i], hid_pad_default[i]);
        for (int k = 0; k < 2; k++) InterlockedExchange(&key[i][k], hid_key_default[i][k]);
    }
}

/* afterglow_options.ini's controls over what pad / key hold (the defaults); what the file leaves out stays. How many it
   set. */
static inline int hid_binds_read(FILE *f, volatile LONG *pad, volatile LONG (*key)[2]) {
    char line[80];
    int changed = 0, version = 0, had_keys = 0;   /* (options_version: 3 since the mouse's buttons are bindings) */
    while (fgets(line, sizeof line, f)) {
        char *eq = strchr(line, '=');
        if (!eq) continue;
        *eq = 0;
        if (!strcmp(line, "options_version")) version = atoi(eq + 1);
        const int is_pad = !strncmp(line, "pad_", 4), is_key = !strncmp(line, "key_", 4);
        had_keys |= is_key;
        for (int i = 0; (is_pad || is_key) && i < HOS_KEY_N; i++) {
            if (strcmp(line + 4, hid_bind_names[i]) || (is_pad && i >= HOS_SW_N)) continue;
#ifdef PAD_CTX_H   /* (HOS_PAD_SPLIT owns the four face buttons: only these lines conflict, so pad_ls=, pad_zl=
                      and the rest stay usable beside the knob; the Rust padcheck has no pad_ctx.h) */
            if (is_pad && i <= HOS_SW_Y) pad_ctx_ini_pad();
#endif
            changed++;
            if (is_pad) {
                const int v = atoi(eq + 1);
                pad[i] = v >= 0 && v < HOS_PAD_N ? v : -1;
            } else {
                const char *comma = strchr(eq + 1, ',');
                const int a = atoi(eq + 1), b = comma ? atoi(comma + 1) : 0;
                key[i][0] = a > 0 && a < 256 ? a : 0;
                key[i][1] = b > 0 && b < 256 ? b : 0;
            }
        }
    }
    /* An options file from before version 3 wrote key_y and key_zl without the mouse's buttons, which pressed Y and ZL
       by themselves then: they go into the second slot when it is empty and no other control has them */
    if (version < 3 && had_keys) {
        static const int mouse_to[2][2] = {{HOS_SW_Y, VK_LBUTTON}, {HOS_SW_ZL, VK_RBUTTON}};
        for (int m = 0; m < 2; m++) {
            int taken = 0;
            for (int i = 0; i < HOS_KEY_N; i++)
                for (int k = 0; k < 2; k++) taken |= key[i][k] == mouse_to[m][1];
            if (!taken && !key[mouse_to[m][0]][1]) key[mouse_to[m][0]][1] = mouse_to[m][1];
        }
    }
    /* A/B swap in menus owns the face buttons: face rows go back to defaults, and a face position on another
       row goes to -1, or its default only when no other row holds that position */
    {   unsigned reset = 0;
        for (int i = 0; i < HOS_SW_N; i++) {
            if (i <= HOS_SW_Y) { InterlockedExchange(&pad[i], hid_pad_default[i]); continue; }
            if (pad[i] >= HOS_PAD_SOUTH && pad[i] <= HOS_PAD_NORTH) {
                InterlockedExchange(&pad[i], -1);
                reset |= 1u << i;
            }
        }
        for (int i = HOS_SW_Y + 1; i < HOS_SW_N; i++) {
            int free_pos = 1;
            if (!(reset & (1u << i))) continue;
            for (int j = 0; j < HOS_SW_N; j++)
                if (j != i && pad[j] == hid_pad_default[i]) free_pos = 0;
            if (free_pos) InterlockedExchange(&pad[i], hid_pad_default[i]);
        }
    }
    return changed;
}

/* One XInput pad: its inputs by position (1 << HOS_PAD_*) ORed into *raw, its sticks (lx, ly, rx, ry) with XInput's dead
   zone; the camera's flipped by inv_x / inv_y (the Insert menu's Invert camera X / Y). */
static inline void hid_xinput_read(const XINPUT_GAMEPAD *g, int inv_x, int inv_y, uint64_t *raw, int32_t v[4]) {
    static const struct { WORD x; int b; } map[] = {
        {XINPUT_GAMEPAD_A, HOS_PAD_SOUTH}, {XINPUT_GAMEPAD_B, HOS_PAD_EAST}, {XINPUT_GAMEPAD_X, HOS_PAD_WEST},
        {XINPUT_GAMEPAD_Y, HOS_PAD_NORTH}, {XINPUT_GAMEPAD_LEFT_THUMB, HOS_PAD_LSTICK},
        {XINPUT_GAMEPAD_RIGHT_THUMB, HOS_PAD_RSTICK}, {XINPUT_GAMEPAD_LEFT_SHOULDER, HOS_PAD_LSHOULDER},
        {XINPUT_GAMEPAD_RIGHT_SHOULDER, HOS_PAD_RSHOULDER}, {XINPUT_GAMEPAD_START, HOS_PAD_START},
        {XINPUT_GAMEPAD_BACK, HOS_PAD_BACK}, {XINPUT_GAMEPAD_DPAD_LEFT, HOS_PAD_LEFT},
        {XINPUT_GAMEPAD_DPAD_UP, HOS_PAD_UP}, {XINPUT_GAMEPAD_DPAD_RIGHT, HOS_PAD_RIGHT},
        {XINPUT_GAMEPAD_DPAD_DOWN, HOS_PAD_DOWN}};
    const WORD w = g->wButtons;
    for (unsigned i = 0; i < sizeof map / sizeof *map; i++)
        if (w & map[i].x) *raw |= 1ULL << map[i].b;
    if (g->bLeftTrigger > 64) *raw |= 1ULL << HOS_PAD_LTRIGGER;
    if (g->bRightTrigger > 64) *raw |= 1ULL << HOS_PAD_RTRIGGER;
    const int16_t thumb[4] = {g->sThumbLX, g->sThumbLY, g->sThumbRX, g->sThumbRY};
    for (int i = 0; i < 4; i++) {
        const int a = thumb[i] < -32767 ? -32767 : thumb[i];
        v[i] = (a > 7849 || a < -7849) ? a : 0;
    }
    if (inv_x) v[2] = -v[2];
    if (inv_y) v[3] = -v[3];
}

/* The gamepads' inputs by position (raw, 1 << HOS_PAD_*) as the Switch's buttons (1 << HOS_SW_*) through pad. Back and
   Start together open the Insert menu (gpu/vk/vk_menu.cpp, for pads whose Home button the system keeps): they reach the
   game only one at a time. */
static inline uint64_t hid_pad_buttons(uint64_t raw, const volatile LONG *pad) {
    const uint64_t chord = 1ULL << HOS_PAD_BACK | 1ULL << HOS_PAD_START;
    if ((raw & chord) == chord) raw &= ~chord;
    uint64_t b = 0;
    for (int i = 0; i < HOS_SW_N; i++) {
#ifdef PAD_CTX_H
        const int pb = pad_ctx_bind(i, (int)pad[i]);   /* (HOS_PAD_SPLIT: menu or gameplay map, else the ini's) */
#else
        const int pb = (int)pad[i];
#endif
        if (pb >= 0 && (raw >> pb & 1)) b |= 1ULL << i;
    }
    return b;
}

#ifdef _WIN32
/* HOS_KEYS_BY_POSITION=1 (windows): a bound letter / digit key is the key at its place on a US keyboard, whatever the
   layout (AZERTY: WASD is ZQSD), as on Linux, where keys are read by position */
static inline int hid_key_at_position(int vk) {
    static int on = -1;
    if (on < 0) on = getenv("HOS_KEYS_BY_POSITION") && atoi(getenv("HOS_KEYS_BY_POSITION")) != 0;
    static const unsigned char letters[26] = {0x1E, 0x30, 0x2E, 0x20, 0x12, 0x21, 0x22, 0x23, 0x17, 0x24, 0x25, 0x26, 0x32,
                                              0x31, 0x18, 0x19, 0x10, 0x13, 0x1F, 0x14, 0x16, 0x2F, 0x11, 0x2D, 0x15, 0x2C};
    const UINT sc = !on ? 0 : vk >= 'A' && vk <= 'Z' ? letters[vk - 'A'] : vk >= '1' && vk <= '9' ? (UINT)(vk - '1' + 2)
                    : vk == '0' ? 0x0B : vk == VK_OEM_MINUS ? 0x0C : vk == VK_OEM_PLUS ? 0x0D : 0;
    const UINT here = sc ? MapVirtualKeyA(sc, MAPVK_VSC_TO_VK) : 0;
    return here ? (int)here : vk;
}
#else
static inline int hid_key_at_position(int vk) { return vk; }
#endif

/* A bound key is down: Enter held with Alt is no button (Alt+Enter is fullscreen, host/display.c and
   host/posix/display_sdl.c). */
static inline int hid_kmap_down(int vk, int (*down)(int)) { return down(vk) && !(vk == VK_RETURN && down(VK_MENU)); }
