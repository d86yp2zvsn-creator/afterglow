// What a loaded plugin shows of its own (vk_plugin_ui.cpp): the pictures it draws over the game's (plugin_overlay.h), and
// its settings pages for the Insert menu (plugin_menu.h). The plugin decides all of it; nothing here is about one plugin.
#pragma once

#include "plugin_menu.h"
#include "vk_internal.h"

namespace agvk {

/// Each frame shown (menu_tick): the keys, typed text and mouse to the plugin, and its pictures back.
/// mine: the game's window has the focus; host_menu: the Insert menu is open, which takes them all
void plugin_overlay_tick(bool mine, bool host_menu);
/// The plugin's overlay has the keys and the mouse (a text box is open): the game gets neither
bool plugin_overlay_takes_input();
/// A plugin that draws may be in use: the images shown need VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT
bool plugin_overlay_possible();
/// The pictures over dst (TRANSFER_DST_OPTIMAL before and after), w x h; as menu_record
void plugin_overlay_record(VkCommandBuffer cmd, VkImage dst, VkFormat format, int slot, uint32_t w, uint32_t h, bool shot);

/// The settings pages: false when no plugin has any. The page's texts are valid until the next call of either
bool plugin_menu_page(uint32_t page, PluginMenuPage& out);
bool plugin_menu_change(uint32_t id, int32_t value, const char* text);
void plugin_menu_open_link(const char* url);   // (https only)

} // namespace agvk
