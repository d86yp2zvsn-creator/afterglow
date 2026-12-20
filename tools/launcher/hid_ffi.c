/* (afterglow) launcher side of host/hid_map.h and host/pad_sdl.c for "Test my controller":
   hid_map.h's inline rules as plain C for Rust, plus loading SDL from the game folder. The host library owns
   pad_sdl.c/hos_sdl.c and the log/option/time functions they take. */
#include <stdint.h>
#include <stdio.h>

#include "../../host/hid_map.h"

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
