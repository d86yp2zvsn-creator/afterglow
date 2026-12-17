/* (afterglow) host/hid_map.h and host/hos_sdl.c + host/pad_sdl.c built into the launcher for "Test my controller"
   (src/padcheck.rs): the game's own controls reading, without the game. build.rs gives those two -DHOS_H and
   -include tools/launcher/pad_shim.h; this file is the launcher's side of them: the few symbols they take from the game's
   host (pad_shim.h: hos_log, hos_now_ns) and pad_sdl.c's (rx_option, hos_host_thread_register_self,
   hos_display_owns_sdl), all answered by src/padcheck.rs, plus hid_map.h's inline rules as plain C for Rust. */
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>

#include "../../host/hid_map.h"

/* src/padcheck.rs */
void ag_pad_log(const char *line);
int64_t ag_pad_now_ns(void);
int ag_pad_option(int id, int otherwise);
int ag_pad_key_down(int vk);

/* (pad_shim.h) the check's log: "pad check: " and the line, as the game's hos_log has it */
void hos_log(const char *fmt, ...) {
    char line[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    ag_pad_log(line);
}
int64_t hos_now_ns(void) { return ag_pad_now_ns(); }

/* (host/pad_sdl.c) the Insert menu's rows and the thread name */
int rx_option(int id, int otherwise) { return ag_pad_option(id, otherwise); }
void hos_host_thread_register_self(const char *what) { (void)what; }
int hos_display_owns_sdl(void) { return 0; } /* (no game window: pad_sdl.c polls on a thread of its own) */

/* SDL from the game's folder (the game loads it from beside itself, else from the system: hos_sdl.c load_one) */
void ag_pad_start_sdl(const char *game_dir) {
#ifdef _WIN32
    if (game_dir && *game_dir) {
        char path[1024];
        static const char *const names[] = {"SDL3.dll", "SDL2.dll"};
        for (unsigned i = 0; i < sizeof names / sizeof *names; i++) {
            snprintf(path, sizeof path, "%s\\%s", game_dir, names[i]);
            if (GetFileAttributesA(path) != INVALID_FILE_ATTRIBUTES) LoadLibraryExA(path, NULL, LOAD_WITH_ALTERED_SEARCH_PATH);
        }
    }
#else
    (void)game_dir; /* (host/posix/win32_posix.c loads the system SDL for hos_sdl.c) */
#endif
}

/* hid_map.h: the defaults, afterglow_options.ini's overrides, XInput, the buttons, the keys */
void ag_hid_binds_default(int32_t *pad, int32_t (*key)[2]) {
    hid_binds_default((volatile LONG *)pad, (volatile LONG(*)[2])key);
}
int ag_hid_binds_read(const char *path, int32_t *pad, int32_t (*key)[2]) {
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    const int n = hid_binds_read(f, (volatile LONG *)pad, (volatile LONG(*)[2])key);
    fclose(f);
    return n;
}
void ag_hid_xinput_read(const XINPUT_GAMEPAD *g, int inv_x, int inv_y, uint64_t *raw, int32_t v[4]) {
    hid_xinput_read(g, inv_x, inv_y, raw, v);
}
uint64_t ag_hid_pad_buttons(uint64_t raw, const int32_t *pad) {
    return hid_pad_buttons(raw, (const volatile LONG *)pad);
}
int ag_hid_key_at_position(int vk) { return hid_key_at_position(vk); }
int ag_hid_kmap_down(int vk, int (*down)(int)) { return hid_kmap_down(vk, down); }

/* the counts and names hid_map.h owns, so src/padcheck.rs cannot drift from it */
int ag_hid_sw_n(void) { return HOS_SW_N; }
int ag_hid_pad_n(void) { return HOS_PAD_N; }
int ag_hid_key_n(void) { return HOS_KEY_N; }
const char *ag_hid_bind_name(int i) { return i >= 0 && i < HOS_KEY_N ? hid_bind_names[i] : ""; }
