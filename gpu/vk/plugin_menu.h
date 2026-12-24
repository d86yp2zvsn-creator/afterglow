/* Generic plugin settings pages: optional exports of a Lichii plugin, beside lichii_plugin.h (its ABI is unchanged).
 * The plugin says which settings it has; the host (a game's own menu, a launcher) shows them in its own style, as an
 * entry named after page 0's title, and only while the plugin is installed. Nothing in here is specific to a game. The
 * same file is kept in the plugin and the host. Both calls work without the plugin being initialised. */
#ifndef PLUGIN_MENU_H
#define PLUGIN_MENU_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define PLUGIN_MENU_GET_SYMBOL "plugin_menu_get"
#define PLUGIN_MENU_SET_SYMBOL "plugin_menu_set"
#define PLUGIN_MENU_MAX_ITEMS 32

enum { /* PluginMenuItem::kind */
    PLUGIN_MENU_CHOICE = 1, /* one of choices[0 .. hi - lo]; value lo..hi */
    PLUGIN_MENU_SLIDER = 2, /* a number lo..hi in steps of step; text is how it reads */
    PLUGIN_MENU_TEXT = 3,   /* typed; text is what it holds now */
    PLUGIN_MENU_ACTION = 4, /* set with value 1 does it */
    PLUGIN_MENU_PAGE = 5,   /* opens the page named by value */
    PLUGIN_MENU_LINK = 6,   /* opens url (https) in the browser: the host's work */
    PLUGIN_MENU_INFO = 7,   /* text only */
    PLUGIN_MENU_SIGNIN = 8, /* a launcher that can sign in to the plugin's servers shows that here; others skip it */
};
enum { PLUGIN_MENU_DISABLED = 1u }; /* PluginMenuItem::flags: shown dimmed, cannot be changed now (help says why) */

typedef struct PluginMenuItem {
    uint32_t kind, flags, id;
    int32_t value, lo, hi, step;
    uint32_t reserved;
    const char* name; /* UTF-8, as every text here */
    const char* text; /* the value as it reads, or NULL */
    const char* help;
    const char* const* choices; /* CHOICE only */
    const char* url;            /* LINK only */
} PluginMenuItem;

typedef struct PluginMenuPage {
    uint32_t struct_size; /* set by the host */
    uint32_t item_size;   /* sizeof(PluginMenuItem) as the plugin was built */
    uint32_t parent;      /* the page to go back to (page 0: itself) */
    uint32_t count;
    const char* title;
    const PluginMenuItem* items;
} PluginMenuPage;

/* 1 = out is filled; its texts are valid until the next call of either function. Calls from one thread at a time. */
typedef int32_t (*PluginMenuGetFn)(uint32_t page, PluginMenuPage* out);
/* The player changed an item: value for CHOICE, SLIDER and ACTION, text for TEXT. 1 = done. Get the page again after. */
typedef int32_t (*PluginMenuSetFn)(uint32_t id, int32_t value, const char* text);

#ifdef __cplusplus
}
#endif
#endif
