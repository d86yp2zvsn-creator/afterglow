/* Which renderer the rx_* calls go to (gpu/vk/vk_api.h): the WebGPU one in the executable (gpu/render, its
   functions renamed wgr_* by rx_wgpu_names.h) or, with RX_BACKEND=vulkan, the Vulkan one in afterglow_vk.dll beside the
   executable. Decided at rx_start, before any other rx_* call; a DLL that is missing or finds no usable Vulkan
   device leaves the WebGPU renderer in place (logged). */
#include "hos.h"
#include <stdlib.h>
#include <string.h>
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include "../gpu/vk/vk_api.h"
#include "nn_online.h"
#include "hos_paths.h"
#include "rx_slow.h"   /* HOS_RX_SLOW_CALL_MS: a game thread's long calls into the renderer, logged */

/* the WebGPU renderer (gpu/render, renamed) */
int wgr_start(void *hwnd);
void wgr_resize(int width, int height);
const char *wgr_describe(void);
void wgr_stats(int64_t *draws, int64_t *skipped, int64_t *pipelines);
void wgr_nvn_submit(const uint64_t *handles, int n);
uint64_t wgr_nvn_fence(void);
uint64_t wgr_nvn_pushed(void);
uint64_t wgr_nvn_replayed(void);
int wgr_nvn_wait(uint64_t fence, uint64_t timeout_ns);
void wgr_wait_writebacks_reading(const void *p, uint64_t n);
void wgr_nvn_finish(void);
void wgr_nvn_present(const nvn_tex *t, const int crop[4]);
void wgr_nvn_register_texture(int id, const nvn_tex *t, const nvn_view *v);
void wgr_nvn_register_sampler(int id, const nvn_samp_par *p);
void wgr_nvn_set_texture_pool_size(int n);
void wgr_nvn_texture_released(const nvn_tex *t);
void wgr_nvn_program_released(const nvn_prog *p);
void wgr_nvn_read_texels(const nvn_tex *t, unsigned level, unsigned layer0, const NVNcopyRegion *r, uint8_t *dst,
                         uint64_t row, uint64_t img);
void wgr_nvn_write_texels(const nvn_tex *t, unsigned level, unsigned layer0, const NVNcopyRegion *r,
                          const uint8_t *src, uint64_t row, uint64_t img);
void wgr_nvn_invalidate(uint64_t gpu, uint64_t size);
void wgr_nvn_invalidate_texels(uint64_t gpu, uint64_t size);

/* what the Vulkan back end is given */
uint8_t *hos_guest_base(void);
uint64_t hos_guest_size(void);
uint8_t *hos_gpu_ptr(uint64_t va, uint64_t *avail);
uint64_t nvn_gpu_guest(uint64_t gpu);
int nvn_gpu_read(uint64_t gpu, void *dst, uint64_t n);
int nvn_gpu_write(uint64_t gpu, const void *src, uint64_t n);
uint32_t *rx_collect_written(int64_t *count);   /* gpu/render/rx_core.cpp: the soft write watch's pages */
void nvn_tex_layout(const nvn_texdesc *d, nvn_texlayout *o);
uint64_t nvn_tex_level_offset(const nvn_texdesc *d, unsigned level);
int nvn_fmt_bpb(int format, int *bw, int *bh);
int nvn_depth_minus_w(void);
int hos_gpu_pools(uint64_t (*out)[2], int max);
uint32_t hos_gpu_maps_generation(void);
uint32_t nvn_vmap_generation(void);
int nvn_gpu_vmaps(AgVkVmap *out, int max);
uint64_t hos_reserved_cpus(void);   /* hos_thread.c */
extern float hos_aspect_ratio;      /* hos_main.c: the guest camera aspect applied at startup, or 0 */
uint32_t hos_pad_raw(void);         /* nn_hid.c: the gamepads and the controls, for the Insert menu */
int hos_pad_family(void);           /* (U13) pad_sdl.c: what the first open controller is (HOS_PAD_FAMILY_*) */
/* (afterglow) the Insert menu's FPS limit in Hz, read by nn_vi.c's vsync thread: 0 uncapped */
volatile int hos_fps_limit = 60;
int hos_sdl_display_modes(int *wh, int max);   /* (afterglow) the display's modes, largest first */
int hos_posix_display_modes(int *wh, int max);   /* (M4a) the same list, cached on the thread that set SDL up */
int hos_posix_window_resize(int width, int height);   /* (M4a) the Insert menu's size rows (HOS_LIVE_RESIZE) */
/* (afterglow) the Insert menu's Reverb row, read by nn_audio.c every frame: 1 dry */
volatile int hos_no_reverb = 0;
/* (T86) both setters are on by default, like the menu's feature rows: HOS_FPS_LIMIT_OPT=0 and HOS_REVERB_OPT=0
   turn them off, so a build follows the ini's pacing and reverb unless asked not to. */
static int opt_knob(void) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("HOS_FPS_LIMIT_OPT"); on = !e || !*e || atoi(e) != 0; }
    return on;
}
/* (M7) the same decision for nn_vi.c's pacing, so the limit's writer and its reader agree: (T86) off only when
   HOS_FPS_LIMIT_OPT is 0, the same value the menu row reads */
int hos_fps_limit_opt_on(void) { return opt_knob(); }
static int reverb_knob(void) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("HOS_REVERB_OPT"); on = !e || !*e || atoi(e) != 0; }
    return on;
}
static void hos_set_no_reverb(int on) { if (!reverb_knob()) return; hos_no_reverb = on ? 1 : 0; }
static void hos_set_fps_limit(int hz) { if (!opt_knob()) return; hos_fps_limit = hz <= 0 ? 0 : (hz < 10 ? 10 : (hz > 500 ? 500 : hz)); }
int hos_binding(int set, int button, int slot);
void hos_bind(int set, int button, int slot, int code);
#if defined(A64_WRITE_TRACK) && !defined(__EMSCRIPTEN__)
void hos_mark_written(const void *p, size_t n);
#endif

static void host_log(const char *line) { hos_log("%s", line); }
#if defined(A64_WRITE_TRACK) && !defined(__EMSCRIPTEN__)
int hos_gpu_guest_ranges(uint64_t (*out)[2], int max);
static int64_t collect_in_recycled(const uint64_t (*ranges)[2], int nranges, uint32_t **pages);
/* The soft write watch's marks (rt/a64.h A64_MARK, hos_mark_written) over the GPU-visible ranges, read and cleared:
   the Vulkan back end's own collection (gpu/render's rx_collect_written works only with the WebGPU renderer started).
   One consumer: with Vulkan the WebGPU renderer never runs. */
static void take_pages(uint64_t p, uint64_t p1, uint32_t **out, size_t *n, size_t *cap) {
    for (; p < p1;) {
        if (!(p & 31) && p + 32 <= p1) {   /* (32 pages at a time while none is marked) */
            uint64_t w[4];
            memcpy(w, &a64_dirty[p], 32);
            if (!(w[0] | w[1] | w[2] | w[3])) {
                p += 32;
                continue;
            }
        }
        if (!(p & 7) && p + 8 <= p1) {   /* (eight pages a load while none is marked) */
            uint64_t w;
            memcpy(&w, &a64_dirty[p], 8);
            if (!w) {
                p += 8;
                continue;
            }
        }
        if (__atomic_load_n(&a64_dirty[p], __ATOMIC_RELAXED) && __atomic_exchange_n(&a64_dirty[p], 0, __ATOMIC_ACQUIRE)) {
            if (*n == *cap) {
                *cap *= 2;
                uint32_t *next = realloc(*out, *cap * sizeof **out);
                if (!next) abort();
                *out = next;
            }
            (*out)[(*n)++] = (uint32_t)p;
        }
        p++;
    }
}
#ifdef A64_DIRTY_SUM
/* one group of 64 pages of a scan of [p0, p1), by its summary mark */
static void take_group(uint64_t g, uint64_t p0, uint64_t p1, uint32_t **out, size_t *n, size_t *cap) {
    const uint64_t a = g << 6 > p0 ? g << 6 : p0, b = (g + 1) << 6 < p1 ? (g + 1) << 6 : p1;
    if (!__atomic_load_n(&a64_dirty_sum[g], __ATOMIC_RELAXED)) return;
    if (a == g << 6 && a > p0 && b == (g + 1) << 6) __atomic_exchange_n(&a64_dirty_sum[g], 0, __ATOMIC_ACQUIRE);
    else __atomic_thread_fence(__ATOMIC_ACQUIRE);
    take_pages(a > p0 ? a - 1 : a, b, out, n, cap);
}
#endif
static int64_t collect_in_buf(const uint64_t (*ranges)[2], int nranges, uint32_t **outp, size_t *capp) {
    size_t n = 0, cap = *capp;
    uint32_t *out = *outp;
    for (int r = 0; r < nranges; r++) {
        const uint64_t lo = ranges[r][0], hi = ranges[r][1] < hos_guest_size() ? ranges[r][1] : hos_guest_size();
        uint64_t p1 = (hi + 4095) >> 12;
        if (p1 > A64_DIRTY_PAGES) p1 = A64_DIRTY_PAGES;
#ifdef A64_DIRTY_SUM
        /* (lift knob AG_LIFT_DIRTYSUM: a group of 64 pages without its summary mark has no page marked, but a store's
           first page may end the group before the one marked. A mark is cleared only by a scan of all 65 pages it may
           stand for; otherwise it stays for the range that covers the rest) */
        const uint64_t p0 = lo >> 12, g1 = (p1 + 63) >> 6;
        for (uint64_t g = p0 >> 6; g < g1;) {
            if (g + 32 <= g1) {   /* (32 groups at a time while none is marked: 8 MB) */
                uint64_t w[4];
                memcpy(w, &a64_dirty_sum[g], 32);
                if (!(w[0] | w[1] | w[2] | w[3])) {
                    g += 32;
                    continue;
                }
            }
            if (g + 8 <= g1) {   /* (then eight; take_group reads each marked byte again, with its ordering) */
                uint64_t w;
                memcpy(&w, &a64_dirty_sum[g], 8);
                for (; w; w &= ~(0xFFull << (__builtin_ctzll(w) & ~7)))
                    take_group(g + (__builtin_ctzll(w) >> 3), p0, p1, &out, &n, &cap);
                g += 8;
                continue;
            }
            take_group(g++, p0, p1, &out, &n, &cap);
        }
        if (!(p1 & 63) && p1 > p0 && p1 < A64_DIRTY_PAGES && __atomic_load_n(&a64_dirty_sum[p1 >> 6], __ATOMIC_ACQUIRE))
            take_pages(p1 - 1, p1, &out, &n, &cap);   /* (the range's last page, when it ends a group) */
#else
        take_pages(lo >> 12, p1, &out, &n, &cap);
#endif
    }
    *outp = out;
    *capp = cap;
    return (int64_t)n;
}
#if defined(__GNUC__) || defined(__clang__)
__attribute__((unused))
#endif
static int64_t collect_in(const uint64_t (*ranges)[2], int nranges, uint32_t **pages) {
    size_t cap = 4096;
    uint32_t *out = malloc(cap * sizeof *out);
    if (!out) abort();
    const int64_t n = collect_in_buf(ranges, nranges, &out, &cap);
    *pages = out;
    return n;
}
/* (build.py AFTERGLOW_MARKS=count|audit, hos_marks.c: told of every scan before it runs; nothing in other builds) */
#if (defined(A64_MARK_COUNT) || defined(A64_MARK_AUDIT)) && defined(A64_DIRTY_AT) && defined(_WIN32)
void hos_marks_scan(const uint64_t (*ranges)[2], int n, int full);
#else
#define hos_marks_scan(ranges, n, full) ((void)0)
#endif
static int64_t host_collect(uint32_t **pages) {
    static uint64_t (*ranges)[2];
    if (!ranges) ranges = malloc(sizeof *ranges * 4096);
    const int n = hos_gpu_guest_ranges(ranges, 4096);
    hos_marks_scan(ranges, n, 1);
    return collect_in_recycled(ranges, n, pages);
}
/* (only within the given guest ranges: the submit-time capture of the mirrored pools, a small part of the 20 ms the
   whole collection takes) */
static int64_t host_collect_in(const uint64_t (*ranges)[2], int n, uint32_t **pages) {
    hos_marks_scan(ranges, n, 0);
    return collect_in_recycled(ranges, n, pages);
}
/* One freed page list kept per thread for its next scan (~92 malloc / free pairs a frame). Buffers remain plain
   malloc/realloc pointers so callers and standalone tests can always free() them directly; nested scans or lists
   freed on another thread fall back cleanly to free(). If a page list is freed on another thread, free(p) is safe
   and recycling on the scanning thread stops until out is reused (no stale capacity). */
#define PAGE_LIST_KEEP 65536u   /* (entries: a longer list goes back to the heap) */
static _Thread_local uint32_t *tl_recycled;
static _Thread_local size_t tl_recycled_cap;
static _Thread_local uint32_t *tl_active;
static _Thread_local size_t tl_active_cap;
static int64_t collect_in_recycled(const uint64_t (*ranges)[2], int nranges, uint32_t **pages) {
    size_t cap;
    uint32_t *out;
    const int track = !tl_active;
    if (tl_recycled) {
        out = tl_recycled, cap = tl_recycled_cap;
        tl_recycled = NULL, tl_recycled_cap = 0;
    } else {
        cap = 4096;
        out = malloc(cap * sizeof *out);
        if (!out) hos_fatal(NULL, "write watch: no memory for %zu written pages", cap);
    }
    const int64_t n = collect_in_buf(ranges, nranges, &out, &cap);
    if (track || out == tl_active) tl_active = out, tl_active_cap = cap;
    *pages = out;
    return n;
}
static void page_list_give(uint32_t *p) {
    if (!p) return;
    if (p == tl_active) {
        const size_t cap = tl_active_cap;
        tl_active = NULL, tl_active_cap = 0;
        if (cap <= PAGE_LIST_KEEP && !tl_recycled) { tl_recycled = p, tl_recycled_cap = cap; return; }
    }
    free(p);
}
static void host_free_pages(uint32_t *pages) { page_list_give(pages); }
#else
static int64_t host_collect(uint32_t **pages) {
    int64_t n = -1;
    *pages = rx_collect_written(&n);
    return n;
}
static int64_t host_collect_in(const uint64_t (*ranges)[2], int n, uint32_t **pages) { (void)ranges, (void)n; *pages = 0; return 0; }
static void host_free_pages(uint32_t *pages) { free(pages); }
#endif
static void host_mark_written(const void *p, uint64_t n) {
#if defined(A64_WRITE_TRACK) && !defined(__EMSCRIPTEN__)
    hos_mark_written(p, (size_t)n);
#else
    (void)p, (void)n;
#endif
}

/* (the renderer's own guest memory: the address space above the heap, as the game's own regions, committed and
   zeroed; the region allocator never hands it to the game) */
static uint64_t host_guest_alloc(uint64_t size) {
    const uint64_t a = hos_region_alloc(size, 0x10000);
    if (a) memset(hos_guest_base() + a, 0, size);
    return a;
}

void hos_watch_guest_writes(const uint8_t *data, uint64_t size);   /* nvn_native.c */
static void host_watch_guest_writes(uint64_t guest, uint64_t size) { hos_watch_guest_writes(hos_guest_base() + guest, size); }
static float host_aspect_ratio(void) { return hos_aspect_ratio; }
int hos_mouse_pointer(AgVkPointer *out);   /* display.c, posix/display_sdl.c */
int hos_typed_char(void);                  /* posix/display_sdl.c */
int hos_swkbd_pending(void);               /* nn_swkbd.c */
int hos_swkbd_request(char *initial, size_t initial_cap, char *header, size_t header_cap,
                      char *sub, size_t sub_cap, char *guide, size_t guide_cap, int *len_max, int *len_min, int *keyboard);
void hos_swkbd_finish(int seq, int result, const char *text);
void hos_swkbd_style(int seq, int keyboard);

#ifdef _WIN32
static unsigned char menu_key_press[256];
void hos_vk_note_key_press(unsigned key) {
    if (key < sizeof menu_key_press) __atomic_store_n(&menu_key_press[key], 1, __ATOMIC_RELAXED);
}
int hos_vk_take_key_press(int key) {
    return (unsigned)key < sizeof menu_key_press &&
           __atomic_exchange_n(&menu_key_press[key], 0, __ATOMIC_RELAXED);
}
#define host_take_key_press hos_vk_take_key_press
#else
#define host_take_key_press NULL
#endif

/* (U7) a movie is playing: a romfs movie file was read within the last 750 ms (nn_fs.c) */
int hos_movie_file_active(void);
static int host_movie_active(void) { return hos_movie_file_active(); }

static uint32_t host_game_path(char *buf, uint32_t size) { return hos_game_path_a(buf, size); }

static const AgVkHost vk_host = {
    AGVK_API_VERSION, host_log, hos_guest_base, hos_guest_size, hos_gpu_ptr, nvn_gpu_guest, nvn_gpu_read,
    nvn_gpu_write, host_collect, host_free_pages, host_mark_written, hos_ticks, hos_now_ns, nvn_tex_layout,
    nvn_tex_level_offset, nvn_fmt_bpb, nvn_tex_level_tiles, nvn_tex_linear_stride, nvn_depth_minus_w, hos_gpu_pools,
    hos_gpu_maps_generation, nvn_vmap_generation, hos_reserved_cpus, host_collect_in, host_guest_alloc,
    host_watch_guest_writes, hos_pad_raw, hos_binding, hos_bind, host_aspect_ratio, host_take_key_press,
    hos_mouse_pointer, nvn_gpu_vmaps, hos_set_fps_limit,
    hos_posix_display_modes,   /* (M4a) the modes cached on the thread that set video up (display_sdl.c, both platforms) */
    hos_set_no_reverb,
    hos_posix_window_resize,   /* (M4a) the menu's Window size and Resolution rows (display_sdl.c, both platforms) */
    host_movie_active,   /* (U7) a movie is playing: see hos_movie_file_active (nn_fs.c) */
    hos_pad_family,      /* (U13) the Insert menu's prompts: which pad the player holds (pad_sdl.c) */
    hos_typed_char, hos_online_check, host_game_path,
    hos_swkbd_pending, hos_swkbd_request, hos_swkbd_finish, hos_swkbd_style,
};

static const AgVkRenderer *vk;   /* the Vulkan back end, when it was chosen and started */
static void (*vk_nvn_recorded)(uint64_t);   /* optional agvk_nvn_recorded export (RX_VK_UNITS=1) */

/* The game registers its first textures and samplers before the window's thread starts the renderer (NVN is up
   first): those calls are kept here and given to the renderer rx_start chose, in order. Without that the Vulkan back
   end never knew the first ~0x60 texture slots, and lit geometry sampled them as its black dummy.
   The texels the game writes then (WriteTexels) are kept too, with a copy of their data: without a renderer they went
   nowhere (Linux has no WebGPU renderer to take them), and a texture filled so at boot kept zeros in its storage. OoT's
   4x4 white placeholder is one: bound in place of the ground fog's depth, it read 0 and hid the ground fog at some camera
   angles. That happened when the window's thread started the renderer after the game had begun (windowed, not headless). */
typedef struct {
    int kind;   /* 0 texture registration, 1 sampler registration, 2 texture pool size, 3 texture finalized, 4 texture
                   made, 5 texels written */
    int id;
    nvn_tex t;
    nvn_view v;
    int has_view;
    nvn_samp_par p;
    /* (5: WriteTexels) */
    unsigned level, layer0;
    NVNcopyRegion r;
    uint64_t row, img;
    uint8_t *data;
} early_call;
static early_call *early;
static size_t n_early, cap_early;
static volatile LONG started;   /* rx_start chose (the calls go straight to the renderer from then on) */
static SRWLOCK early_lock = SRWLOCK_INIT;

static void forward(const early_call *c);
/* Keeps a call made before rx_start; 0 when the renderer is chosen already (the caller forwards it) */
static int keep_early(const early_call *c) {
    if (started) return 0;
    AcquireSRWLockExclusive(&early_lock);
    if (started) {
        ReleaseSRWLockExclusive(&early_lock);
        return 0;
    }
    if (n_early == cap_early) {
        cap_early = cap_early ? cap_early * 2 : 1024;
        early = (early_call *)realloc(early, cap_early * sizeof *early);
    }
    early[n_early++] = *c;
    ReleaseSRWLockExclusive(&early_lock);
    return 1;
}
/* rx_start: the kept calls given to the renderer chosen, then the gate opened */
static void flush_early(void) {
    AcquireSRWLockExclusive(&early_lock);
    size_t texels = 0;
    for (size_t i = 0; i < n_early; i++) {
        forward(&early[i]);
        if (early[i].kind == 5) texels++, free(early[i].data);
    }
    if (n_early)
        hos_log("rx: %zu texture and sampler calls made before the renderer started (%zu texel writes), given to it", n_early,
                texels);
    free(early);
    early = NULL, n_early = cap_early = 0;
    InterlockedExchange(&started, 1);
    ReleaseSRWLockExclusive(&early_lock);
}

#ifdef AFTERGLOW_GAME_LIB
const AgVkRenderer *agvk_init(const AgVkHost *host);
void agvk_nvn_recorded(uint64_t handle);
/* (library build) the Vulkan back end is archived in statically; call its entry directly instead of LoadLibrary */
static const AgVkRenderer *load_vulkan(const char *dll, HMODULE *out_mod) {
    (void)dll;
    if (out_mod) *out_mod = NULL;
    const AgVkRenderer *r = agvk_init(&vk_host);
    if (!r || r->version != AGVK_API_VERSION) {
        hos_log("rx: the statically linked Vulkan back end did not start");
        return NULL;
    }
    return r;
}
#else
/* dll: afterglow_vk.dll (our Vulkan back end) or afterglow_eden.dll (Eden's renderer driven natively, gpu/eden): one export */
static const AgVkRenderer *load_vulkan(const char *dll, HMODULE *out_mod) {
    if (out_mod) *out_mod = NULL;
    char path[MAX_PATH];
    const DWORD n = GetModuleFileNameA(NULL, path, MAX_PATH);
    char *slash = n ? (strrchr(path, '\\') ? strrchr(path, '\\') : strrchr(path, '/')) : NULL;   /* (linux: '/') */
    if (!slash) return NULL;
    strcpy(slash + 1, dll);
    HMODULE m = LoadLibraryA(path);
    if (!m) {
        hos_log("rx: RX_BACKEND=vulkan, but %s did not load (%lu): WebGPU", path, GetLastError());
        return NULL;
    }
    agvk_init_fn init = (agvk_init_fn)(void *)GetProcAddress(m, "agvk_init");
    const AgVkRenderer *r = init ? init(&vk_host) : NULL;
    if (!r || r->version != AGVK_API_VERSION) {
        hos_log("rx: the Vulkan back end did not start: WebGPU");
        return NULL;
    }
    if (out_mod) *out_mod = m;
    return r;
}
#endif

int rx_start(void *hwnd) {
    const char *b = getenv("RX_BACKEND");
    const int eden = b && !_stricmp(b, "eden");
    if (!b || !_stricmp(b, "vulkan") || eden) {   /* (afterglow: Vulkan unless told otherwise; a started game has no RX_BACKEND) */
        const char *dll = eden ? "afterglow_eden.dll" : "afterglow_vk.dll";
        HMODULE m = NULL;
        const AgVkRenderer *r = load_vulkan(dll, &m);
        if (r && r->start(hwnd)) {
            vk = r;
#ifdef AFTERGLOW_GAME_LIB
            (void)m;
            void (*rec)(uint64_t) = agvk_nvn_recorded;
#else
            void (*rec)(uint64_t) = m ? (void (*)(uint64_t))(void *)GetProcAddress(m, "agvk_nvn_recorded") : NULL;
#endif
            __atomic_store_n(&vk_nvn_recorded, rec, __ATOMIC_RELEASE);
            const char *ue = getenv("RX_VK_UNITS");
            if (ue && atoi(ue) != 0)
                hos_log("rx: RX_VK_UNITS: recordings are handed to the renderer at EndRecording%s",
                        rec ? "" : " (NOT: the DLL has no agvk_nvn_recorded)");
            hos_log("rx: renderer: %s (%s)", eden ? "Eden's" : "Vulkan", dll);
            flush_early();
            return 1;
        }
        if (r) hos_log("rx: the Vulkan back end could not start on the window: WebGPU");
    }
    const int ok = wgr_start(hwnd);
    flush_early();
    return ok;
}
/* (afterglow) afterglow --prepare-shaders: the Vulkan back end started with no window and no game, which prepares
   every shader of romfs (NULL: those of the last time) in its start (gpu/vk/vk_main.cpp started_up). 0: no usable Vulkan,
   2: no shaders to prepare, said on stdout */
int rx_prepare_shaders(const char *romfs) {
#ifdef _WIN32
    _putenv_s("AFTERGLOW_PREPARE_ONLY", "1");
    _putenv_s("AFTERGLOW_PREPARE_ROMFS", romfs ? romfs : "");
#else
    setenv("AFTERGLOW_PREPARE_ONLY", "1", 1);
    setenv("AFTERGLOW_PREPARE_ROMFS", romfs ? romfs : "", 1);
#endif
    const AgVkRenderer *r = load_vulkan("afterglow_vk.dll", NULL);
    return r ? r->start(NULL) : 0;
}
void rx_resize(int width, int height) { vk ? vk->resize(width, height) : wgr_resize(width, height); }
/* (RX_VK_EXIT_IDLE: the window closed mid-frame; the Vulkan back end stops taking work and waits, bounded) */
int rx_idle(uint64_t timeout_ns) { return vk && vk->idle ? vk->idle(timeout_ns) : 1; }
const char *rx_describe(void) { return vk ? vk->describe() : wgr_describe(); }
void rx_stats(int64_t *draws, int64_t *skipped, int64_t *pipelines) {
    vk ? vk->stats(draws, skipped, pipelines) : wgr_stats(draws, skipped, pipelines);
}
/* (HOS_RX_SLOW_CALL_MS, rx_slow.h: each call below that a game thread makes is timed when it is set) */
void rx_nvn_submit(const uint64_t *handles, int n) {
    const int64_t t0 = rx_slow_begin();
    vk ? vk->nvn_submit(handles, n) : wgr_nvn_submit(handles, n);
    rx_slow_end("a submit (replayed on this thread unless RX_VK_ASYNC)", t0);
}
void rx_nvn_submit_q(const uint64_t *handles, int n, uint64_t queue) {
    const int64_t t0 = rx_slow_begin();
    if (vk && vk->nvn_submit_q) vk->nvn_submit_q(handles, n, queue);
    else vk ? vk->nvn_submit(handles, n) : wgr_nvn_submit(handles, n);
    rx_slow_end("a submit (replayed on this thread unless RX_VK_ASYNC)", t0);
}
uint64_t rx_nvn_fence(void) { return vk ? vk->nvn_fence() : wgr_nvn_fence(); }
uint64_t rx_nvn_fence_q(uint64_t queue) {
    const int64_t t0 = rx_slow_begin();
    const uint64_t f = vk && vk->nvn_fence_q ? vk->nvn_fence_q(queue) : rx_nvn_fence();
    rx_slow_end("FenceSync (a queue's fence value)", t0);
    return f;
}
uint64_t rx_nvn_pushed(void) { return vk ? vk->nvn_pushed() : wgr_nvn_pushed(); }
uint64_t rx_nvn_replayed(void) { return vk ? vk->nvn_replayed() : wgr_nvn_replayed(); }
int rx_nvn_wait(uint64_t fence, uint64_t timeout_ns) {
    const int64_t t0 = rx_slow_begin();
    const int r = vk ? vk->nvn_wait(fence, timeout_ns) : wgr_nvn_wait(fence, timeout_ns);
    rx_slow_end(timeout_ns ? "a fence wait (SyncWait: GPU work)" : "a fence poll (SyncWait, no timeout)", t0);
    return r;
}
void rx_wait_writebacks_reading(const void *p, uint64_t n) {
    const int64_t t0 = rx_slow_begin();
    vk ? vk->wait_writebacks_reading(p, n) : wgr_wait_writebacks_reading(p, n);
    rx_slow_end("a CPU read waiting for the GPU's writes", t0);
}
void rx_nvn_finish(void) {
    const int64_t t0 = rx_slow_begin();
    vk ? vk->nvn_finish() : wgr_nvn_finish();
    rx_slow_end("QueueFinish (GPU work)", t0);
}
void rx_nvn_present(const nvn_tex *t, const int crop[4]) {
    const int64_t t0 = rx_slow_begin();
    vk ? vk->nvn_present(t, crop) : wgr_nvn_present(t, crop);
    rx_slow_end("a present", t0);
}
static void forward(const early_call *c) {
    switch (c->kind) {
    case 0: {
        const nvn_view *v = c->has_view ? &c->v : NULL;
        vk ? vk->nvn_register_texture(c->id, &c->t, v) : wgr_nvn_register_texture(c->id, &c->t, v);
        break;
    }
    case 1: vk ? vk->nvn_register_sampler(c->id, &c->p) : wgr_nvn_register_sampler(c->id, &c->p); break;
    case 2: vk ? vk->nvn_set_texture_pool_size(c->id) : wgr_nvn_set_texture_pool_size(c->id); break;
    case 3: vk ? vk->nvn_texture_released(&c->t) : wgr_nvn_texture_released(&c->t); break;
    case 4: if (vk && vk->nvn_texture_created) vk->nvn_texture_created(&c->t); break;
    case 5:
        vk ? vk->nvn_write_texels(&c->t, c->level, c->layer0, &c->r, c->data, c->row, c->img)
           : wgr_nvn_write_texels(&c->t, c->level, c->layer0, &c->r, c->data, c->row, c->img);
        break;
    }
}
void rx_nvn_register_texture(int id, const nvn_tex *t, const nvn_view *v) {
    if (!started && t) {
        early_call c = {0, id};
        c.t = *t;
        if (v) c.v = *v, c.has_view = 1;
        if (keep_early(&c)) return;
    }
    const int64_t t0 = rx_slow_begin();
    vk ? vk->nvn_register_texture(id, t, v) : wgr_nvn_register_texture(id, t, v);
    rx_slow_end("a texture registration (TexturePool RegisterTexture)", t0);
}
void rx_nvn_register_sampler(int id, const nvn_samp_par *p) {
    if (!started && p) {
        early_call c = {1, id};
        c.p = *p;
        if (keep_early(&c)) return;
    }
    const int64_t t0 = rx_slow_begin();
    vk ? vk->nvn_register_sampler(id, p) : wgr_nvn_register_sampler(id, p);
    rx_slow_end("a sampler registration (SamplerPool RegisterSampler)", t0);
}
void rx_nvn_set_texture_pool_size(int n) {
    if (!started) {
        early_call c = {2, n};
        if (keep_early(&c)) return;
    }
    const int64_t t0 = rx_slow_begin();
    vk ? vk->nvn_set_texture_pool_size(n) : wgr_nvn_set_texture_pool_size(n);
    rx_slow_end("a texture pool size", t0);
}
void rx_nvn_texture_released(const nvn_tex *t) {
    if (!started && t) {
        early_call c = {3, 0};
        c.t = *t;
        if (keep_early(&c)) return;
    }
    const int64_t t0 = rx_slow_begin();
    vk ? vk->nvn_texture_released(t) : wgr_nvn_texture_released(t);
    rx_slow_end("a texture release (TextureFinalize, or Initialize again)", t0);
}
void rx_nvn_texture_created(const nvn_tex *t) {
    if (!started && t) {
        early_call c = {4, 0};
        c.t = *t;
        if (keep_early(&c)) return;
    }
    const int64_t t0 = rx_slow_begin();
    if (vk && vk->nvn_texture_created) vk->nvn_texture_created(t);
    rx_slow_end("a texture creation (TextureInitialize)", t0);
}
void rx_nvn_program_released(const nvn_prog *p) {
    const int64_t t0 = rx_slow_begin();
    vk ? vk->nvn_program_released(p) : wgr_nvn_program_released(p);
    rx_slow_end("a program release (ProgramFinalize, or SetShaders again)", t0);
}
void rx_nvn_program_set(const nvn_prog *p) {
    const int64_t t0 = rx_slow_begin();
    if (vk && vk->nvn_program_set) vk->nvn_program_set(p);
    rx_slow_end("a program's shaders set (ProgramSetShaders)", t0);
}
void rx_nvn_read_texels(const nvn_tex *t, unsigned level, unsigned layer0, const NVNcopyRegion *r, uint8_t *dst,
                        size_t row, size_t img) {
    const int64_t t0 = rx_slow_begin();
    vk ? vk->nvn_read_texels(t, level, layer0, r, dst, row, img) : wgr_nvn_read_texels(t, level, layer0, r, dst, row, img);
    rx_slow_end("ReadTexels", t0);
}
void rx_nvn_write_texels(const nvn_tex *t, unsigned level, unsigned layer0, const NVNcopyRegion *r, const uint8_t *src,
                         size_t row, size_t img) {
    if (!started && t && r && src) {   /* (kept with a copy of the data: the caller's buffer is its own again on return) */
        int bw = 1, bh = 1;
        const int bpb = nvn_fmt_bpb(t->d.format, &bw, &bh);
        if (bpb > 0 && bw > 0 && bh > 0 && r->width > 0 && r->height > 0) {
            const uint64_t wb = (uint64_t)((r->width + bw - 1) / bw) * (uint64_t)bpb, hb = (uint64_t)((r->height + bh - 1) / bh);
            const uint64_t depth = r->depth > 0 ? (uint64_t)r->depth : 1;
            /* (the bytes the copy reads: the last row of the last slice ends the data, whatever the strides) */
            const uint64_t n = (depth - 1) * img + (hb - 1) * row + wb;
            early_call c = {5, 0};
            c.t = *t, c.level = level, c.layer0 = layer0, c.r = *r, c.row = row, c.img = img;
            c.data = (uint8_t *)malloc(n);
            if (c.data) {
                memcpy(c.data, src, n);
                if (keep_early(&c)) return;
                free(c.data);
            }
        }
    }
    const int64_t t0 = rx_slow_begin();
    vk ? vk->nvn_write_texels(t, level, layer0, r, src, row, img)
       : wgr_nvn_write_texels(t, level, layer0, r, src, row, img);
    rx_slow_end("WriteTexels", t0);
}
void rx_nvn_invalidate(uint64_t gpu, uint64_t size) {
    /* The callback can wait for replay or GPU write-back: let another guest thread use this core meanwhile. */
    const int away = hos_vcore_away();
    const int64_t t0 = rx_slow_begin();
    vk ? vk->nvn_invalidate(gpu, size) : wgr_nvn_invalidate(gpu, size);
    rx_slow_end("a flush / invalidate of mapped memory", t0);
    if (away) hos_vcore_back();
}
void rx_nvn_invalidate_texels(uint64_t gpu, uint64_t size) {
    const int away = hos_vcore_away();
    const int64_t t0 = rx_slow_begin();
    vk ? vk->nvn_invalidate_texels(gpu, size) : wgr_nvn_invalidate_texels(gpu, size);
    rx_slow_end("a flush / invalidate of texture memory", t0);
    if (away) hos_vcore_back();
}
int rx_guest_imported(uint64_t lo, uint64_t hi) {
    /* (afterglow: it takes the back end's pool lock, which the replay holds at times: no virtual core held) */
    const int away = hos_vcore_away();
    const int64_t t0 = rx_slow_begin();
    const int r = vk && vk->guest_imported ? vk->guest_imported(lo, hi) : 0;
    rx_slow_end("a pool import lookup", t0);
    if (away) hos_vcore_back();
    return r;
}
/* (nvn_native.c: the CPU set an event's value) in order with the submits, for the GPU's waits on it */
int rx_option(int id, int otherwise) { return vk && vk->option ? vk->option(id) : otherwise; }
void rx_option_set(int id, int value) { if (vk && vk->option_set) vk->option_set(id, value); }
void rx_nvn_event_signal(uint64_t gpu, uint32_t value) {
    const int64_t t0 = rx_slow_begin();
    if (vk && vk->nvn_event_signal) vk->nvn_event_signal(gpu, value);
    rx_slow_end("an event signal from the CPU (EventSignal)", t0);
}
/* (nvn_native.c: virtual pages about to be unmapped or remapped) the Vulkan back end writes what the GPU drew there into
   their memory first */
void rx_nvn_vmap_changing(uint64_t gpu, uint64_t size) {
    /* (afterglow: it may wait for the replay and the GPU's texels: no virtual core held meanwhile) */
    const int away = hos_vcore_away();
    const int64_t t0 = rx_slow_begin();
    if (vk && vk->nvn_vmap_changing) vk->nvn_vmap_changing(gpu, size);
    rx_slow_end("a pool's pages remapped or unmapped", t0);
    if (away) hos_vcore_back();
}
void rx_nvn_pool_created(uint64_t gpu, uint64_t size) {
    const int64_t t0 = rx_slow_begin();
    if (vk && vk->nvn_pool_created) vk->nvn_pool_created(gpu, size);
    rx_slow_end("a memory pool creation", t0);
}
void rx_nvn_recorded(uint64_t handle) {
    void (*fn)(uint64_t) = __atomic_load_n(&vk_nvn_recorded, __ATOMIC_ACQUIRE);
    if (fn) fn(handle);
}
