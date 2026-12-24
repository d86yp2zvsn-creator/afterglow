/* Generic plugin overlay: optional exports of a Lichii plugin, beside lichii_plugin.h (its ABI is unchanged).
 * The plugin decides what is shown and draws it; the host passes keys, text and the mouse, and blends the returned
 * pictures over the game's. Nothing in here is specific to a game. The same file is kept in the plugin and the host. */
#ifndef PLUGIN_OVERLAY_H
#define PLUGIN_OVERLAY_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define PLUGIN_OVERLAY_FRAME_SYMBOL "plugin_overlay_frame"
#define PLUGIN_OVERLAY_MAX_KEYS 16
#define PLUGIN_OVERLAY_MAX_IMAGES 4
#define PLUGIN_OVERLAY_MAX_LAYERS 16

enum { /* PluginOverlayInput::flags */
    PLUGIN_OVERLAY_FOCUSED = 1u,   /* the game window has the focus */
    PLUGIN_OVERLAY_HOST_MENU = 2u, /* the host's own menu is open: it takes the keys and the mouse */
    PLUGIN_OVERLAY_POINTER = 4u,   /* pointer_x / pointer_y are valid (the mouse is free and over the picture) */
    PLUGIN_OVERLAY_HELD_KEYS = 8u, /* held is filled in (hosts on systems where a plugin cannot ask for the keys itself) */
};
enum { PLUGIN_OVERLAY_SHIFT = 1u, PLUGIN_OVERLAY_CTRL = 2u, PLUGIN_OVERLAY_ALT = 4u }; /* mods */
#define PLUGIN_OVERLAY_KEY_REPEAT 0x80000000u /* in keys[]: held down, not a new press */

typedef struct PluginOverlayInput {
    uint32_t struct_size;
    uint32_t width, height; /* the picture, in pixels */
    float ui_scale;         /* the display's scaling: 1 = 96 dpi */
    uint32_t flags;
    uint32_t mods;
    uint32_t key_count;
    uint32_t keys[PLUGIN_OVERLAY_MAX_KEYS]; /* Windows virtual keys pressed since the last call */
    const char* text;                       /* UTF-8 typed since the last call, or NULL (only while taking keys) */
    int32_t pointer_x, pointer_y;           /* in the picture's pixels */
    uint32_t buttons_held;                  /* bit 0 = left */
    uint32_t buttons_pressed;               /* since the last call */
    int32_t wheel;                          /* notches since the last call, + = away from the player */
    uint32_t held[8];                       /* one bit for each Windows virtual key that is down now, none without the focus */
} PluginOverlayInput;
#define PLUGIN_OVERLAY_INPUT_MIN_SIZE offsetof(PluginOverlayInput, held) /* what the first hosts fill in */

typedef struct PluginOverlayImage {
    uint32_t width, height;
    const uint32_t* pixels; /* B,G,R,A bytes, premultiplied, no row padding; valid until the next call */
    uint64_t version;       /* changes with the pixels */
} PluginOverlayImage;

typedef struct PluginOverlayLayer {
    uint32_t image; /* index into images */
    int32_t x, y;   /* its top left in the picture */
} PluginOverlayLayer;

enum { PLUGIN_OVERLAY_TAKES_INPUT = 1u }; /* PluginOverlayOutput::flags: keys and mouse are the overlay's, not the game's */
enum { /* PluginOverlayOutput::cursor */
    PLUGIN_OVERLAY_CURSOR_ARROW = 0,
    PLUGIN_OVERLAY_CURSOR_MOVE,
    PLUGIN_OVERLAY_CURSOR_NWSE,
    PLUGIN_OVERLAY_CURSOR_NESW,
    PLUGIN_OVERLAY_CURSOR_EW,
    PLUGIN_OVERLAY_CURSOR_NS,
};

typedef struct PluginOverlayOutput {
    uint32_t struct_size;
    uint32_t flags;
    uint32_t cursor;
    uint32_t open_key; /* the virtual key to pass on while the overlay does not take the keys */
    uint32_t image_count;
    uint32_t layer_count;
    PluginOverlayImage images[PLUGIN_OVERLAY_MAX_IMAGES];
    PluginOverlayLayer layers[PLUGIN_OVERLAY_MAX_LAYERS]; /* drawn in this order */
} PluginOverlayOutput;

/* Called once for each picture shown, from one thread at a time. 0 = nothing to do (out is unset), 1 = out is set. */
typedef int32_t (*PluginOverlayFrameFn)(const PluginOverlayInput* in, PluginOverlayOutput* out);

#ifdef __cplusplus
}
#endif
#endif
