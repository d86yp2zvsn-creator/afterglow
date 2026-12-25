/* EDEN_NX2_PLUGIN=<dll>: the Lichii plugin ABI 1.0 (lichii_plugin.h) in Afterglow, so one plugin DLL runs in the
   emulator and in the port. Unset: nothing is loaded or logged and every hook costs one test.
     loader          as Lichii's (core/plugin/plugin_host.cpp): the same log lines, refusals, struct-size handshake
     on_module_load  once per lifted module (main, subsdk0, sdk) at boot, with the NSO build id (gen/a64_plugin.c)
     on_instruction  hook_instruction arms a PLUGIN site of the lift (lift.py --hooks, lifter/addr_hooks.py); an address
                     the lift made no site for is refused (-1) with a log line
     on_socket       host/nn_socket.c (connect, bind, send to, receive, names), nn_nifm.c (own address)
   Loopback only unless the owner says otherwise: the guest's sockets get 127.0.0.1 and 443 -> the front door port
   (HOS_FRONTDOOR_PORT, default 18443) after the plugin's
   verdict (AG_PLUGIN_NET=1: the plugin's address, clamped to 127.x), and the plugin's own Winsock calls are kept on
   loopback (hos_plugin_guard.c). AG_PLUGIN_REAL_NET=1 (the owner's knob, off) lifts both clamps.
   AG_PLUGIN_SWITCHES=<file>[;<file>...] (off): a channel's nx2_switches.txt applied as Lichii does (below, before the
   plugin loads), so dusk_plugin registers the hooks the emulator's players have (v4600: 10). */
#include "hos.h"
#include "hos_plugin.h"
#include "hos_version.h"
#include "nn_online.h"
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <wchar.h>
#include <windows.h>
#else
#include <dlfcn.h>
#endif

/* gen/a64_plugin.c (every lift; hos_plugin_gen.c has empty stand-ins for a gen without it) */
#ifndef AFTERGLOW_GAME_LIB   /* (lib mode: hos_game_api.h reads them from the game library's table) */
extern const uint32_t hos_plugin_module_count;
extern const char *const hos_plugin_module_name[];
extern const uint64_t hos_plugin_module_base[], hos_plugin_module_size[];
extern const uint8_t hos_plugin_module_build_id[][32];
extern const uint32_t hos_site_count;
extern const uint64_t hos_site_addr[];
extern const uint32_t hos_site_word[];
extern unsigned char hos_site_armed[];
#endif

static LichiiPlugin s_plugin;   /* the plugin's struct, copied up to the size both sides know (as Lichii) */
static int s_loaded, s_net, s_real;
static char s_process_tag;      /* its address is the one process handle */
static __thread int t_registering;
static uint64_t *s_site_cookie;
static uint32_t *s_site_expected;
static unsigned char *s_site_noted;

static uint64_t process_handle(void) { return (uint64_t)(uintptr_t)&s_process_tag; }

static void host_log(uint32_t level, const char *message) {
    static const char *const names[] = {"Debug", "Info", "Warning", "Error"};
    if (message) hos_log("Plugin <%s> %s", names[level < 4 ? level : 1], message);
}

static int site_index(uint64_t address) {
    uint32_t lo = 0, hi = hos_site_count;
    while (lo < hi) {
        const uint32_t mid = (lo + hi) / 2;
        if (hos_site_addr[mid] < address) lo = mid + 1;
        else hi = mid;
    }
    return lo < hos_site_count && hos_site_addr[lo] == address ? (int)lo : -1;
}

static int32_t host_hook_instruction(uint64_t process, uint64_t address, uint32_t expected_word, uint64_t cookie) {
    if (!t_registering || process != process_handle() || (address & 3)) return -1;
    const int k = site_index(address);
    if (k < 0) {
        hos_log("Plugin: instruction hook at %#llx refused: this build has no call site there (lift with a hook file "
                "that has a PLUGIN line for it, lifter/addr_hooks.py)", (unsigned long long)address);
        return -1;
    }
    const uint32_t guest = G32(address);
    if (guest != expected_word || hos_site_word[k] != expected_word) {
        hos_log("Plugin: instruction hook at %#llx not armed: the guest has %#010x, the plugin expected %#010x",
                (unsigned long long)address, guest, expected_word);
        return 0;   /* (Lichii too: registered, served only while the word matches) */
    }
    s_site_cookie[k] = cookie;
    s_site_expected[k] = expected_word;
    return 0;
}

static const LichiiHost s_host = {
    .struct_size = sizeof(LichiiHost),
    .abi_major = LICHII_PLUGIN_ABI_MAJOR,
    .abi_minor = LICHII_PLUGIN_ABI_MINOR,
    .emulator_version = "Afterglow " AFTERGLOW_VERSION,   /* (as Lichii's g_build_fullname: which build) */
    .log = host_log,
    .hook_instruction = host_hook_instruction,
};

/* ---- LichiiCpu over the guest context ---- */
static Ctx *ctx_of(void *o) { return (Ctx *)o; }
static uint64_t cpu_get_x(void *o, uint32_t i) { return i < 31 ? ctx_of(o)->x[i] : 0; }
static void cpu_set_x(void *o, uint32_t i, uint64_t v) { if (i < 31) ctx_of(o)->x[i] = v; }
static uint64_t cpu_get_sp(void *o) { return ctx_of(o)->x[31]; }
static void cpu_set_sp(void *o, uint64_t v) { ctx_of(o)->x[31] = v; }
static uint64_t cpu_get_pc(void *o) { return ctx_of(o)->pc; }
static void cpu_set_pc(void *o, uint64_t v) { ctx_of(o)->pc = v; }
static void cpu_get_v(void *o, uint32_t i, uint64_t out[2]) {
    out[0] = i < 32 ? ctx_of(o)->vreg[i][0] : 0;
    out[1] = i < 32 ? ctx_of(o)->vreg[i][1] : 0;
}
static void cpu_set_v(void *o, uint32_t i, const uint64_t v[2]) {
    if (i < 32) { ctx_of(o)->vreg[i][0] = v[0]; ctx_of(o)->vreg[i][1] = v[1]; }
}

/* guest memory the game has: system region, image, heap, address regions */
static int guest_range(uint64_t a, uint64_t n) {
    if (!n) return 1;
    if (a + n < a) return 0;
    if (a >= HOS_SYSTEM_BASE && a + n <= HOS_SYSTEM_END) return 1;
    if (a >= hos_image_base && a + n <= hos_image_end) return 1;
    if (a >= HOS_HEAP_BASE && a + n <= HOS_HEAP_BASE + hos_heap_size) return 1;
    uint64_t base, size;
    return hos_query_region(a, &base, &size) && a + n <= base + size;
}
static int32_t cpu_read(void *o, uint64_t a, void *out, uint64_t n) {
    (void)o;
    if (!guest_range(a, n)) return -1;
    memcpy(out, GP(a), n);
    return 0;
}
static int32_t cpu_write(void *o, uint64_t a, const void *data, uint64_t n) {
    (void)o;
    if (!guest_range(a, n)) return -1;
    memcpy(GP(a), data, n);
    HOS_WRITTEN(GP(a), n);
    return 0;
}
static uint64_t cpu_ticks(void *o) { (void)o; return hos_ticks(); }

/* The lifted PLUGIN site k (lifter/addr_hooks.py splice): 0 runs its instruction, 1 skips it, 2 returns from the
   function, 3 goes to c->pc (an entry). The plugin sees PC = address + 4, as in the emulator. */
int hos_site_call(Ctx *c, unsigned int k) {
    const uint64_t address = hos_site_addr[k];
    if (G32(address) != s_site_expected[k]) return 0;   /* (the guest rewrote the word: Lichii serves it no more) */
    const uint64_t saved_pc = c->pc;
    c->pc = address + 4;
    const LichiiCpu cpu = {
        .struct_size = sizeof(LichiiCpu), .opaque = c,
        .get_x = cpu_get_x, .set_x = cpu_set_x, .get_sp = cpu_get_sp, .set_sp = cpu_set_sp,
        .get_pc = cpu_get_pc, .set_pc = cpu_set_pc, .get_v = cpu_get_v, .set_v = cpu_set_v,
        .read = cpu_read, .write = cpu_write, .ticks = cpu_ticks,
    };
    const int32_t r = s_plugin.on_instruction(&cpu, process_handle(), address, s_site_cookie[k]);
    const uint64_t pc = c->pc;
    if (r != LICHII_INSTRUCTION_HANDLED) {
        c->pc = saved_pc;
        if (!__atomic_exchange_n(&s_site_noted[k], 1, __ATOMIC_RELAXED))
            hos_log("Plugin: hook at %#llx not handled by the plugin: its instruction runs (the emulator would stop at a "
                    "guest breakpoint; logged once per site)", (unsigned long long)address);
        return 0;
    }
    if (pc == address + 4) return 1;
    if (pc == address) return 0;
    if (pc == c->x[30]) return 2;
    return 3;
}

/* ---- on_socket ---- */
int hos_plugin_socket_on(void) { return s_loaded && s_plugin.on_socket; }
int hos_plugin_net_mode(void) { return hos_plugin_socket_on() ? s_net : HOS_NET_FORCE; }

int hos_plugin_socket(uint32_t op, uint64_t socket, int stream, uint8_t *ip, uint16_t *port, uint8_t *prologue,
                      uint32_t *prologue_size) {
    if (prologue_size) *prologue_size = 0;
    if (!hos_plugin_socket_on()) return LICHII_SOCKET_CONTINUE;
    LichiiSocketEvent e;
    memset(&e, 0, sizeof e);
    e.struct_size = sizeof e;
    e.op = op;
    e.socket = socket;
    e.is_stream = stream ? 1 : 0;
    if (ip) memcpy(e.ip, ip, 4);
    if (port) e.port = *port;
    const int r = s_plugin.on_socket(&e);
    if (ip) memcpy(ip, e.ip, 4);
    if (port) *port = e.port;
    if (prologue && prologue_size) {
        const uint32_t n = e.prologue_size < LICHII_SOCKET_PROLOGUE_MAX ? e.prologue_size : LICHII_SOCKET_PROLOGUE_MAX;
        memcpy(prologue, e.prologue, n);
        *prologue_size = n;
    }
    return r;
}

/* ---- the loader ---- */
static void *open_library(const char *path, char *err, size_t errn) {
#ifdef _WIN32
    const wchar_t *wide = _wgetenv(L"EDEN_NX2_PLUGIN");
    HMODULE m = LoadLibraryExW(wide, NULL, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!m) snprintf(err, errn, "LoadLibrary failed, error %lu", (unsigned long)GetLastError());
    (void)path;
    return (void *)m;
#else
    void *h = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    if (!h) { const char *why = dlerror(); snprintf(err, errn, "%s", why ? why : "dlopen failed"); }
    return h;
#endif
}

static void *find_symbol(void *lib, const char *name) {
#ifdef _WIN32
    return (void *)GetProcAddress((HMODULE)lib, name);
#else
    return dlsym(lib, name);
#endif
}

static void close_library(void *lib) {
#ifdef _WIN32
    FreeLibrary((HMODULE)lib);
#else
    dlclose(lib);
#endif
}

static void guard(void *lib, const char *when) {
    char where[256];
    const int n = hos_plugin_guard(lib, where, sizeof where);
    if (n < 0) { if (lib) hos_log("Plugin: the plugin's own sockets are NOT kept on loopback: no import guard on this platform"); }
    else if (n > 0 || lib) hos_log("Plugin: the plugin's own sockets are kept on loopback %s: %d import(s) wrapped (%s)", when, n,
                                   n ? where : "it imports no socket call");
}

static int load(const char *path) {
    char err[160] = "";
    if (!s_real) hos_plugin_guard_snapshot();
    void *lib = open_library(path, err, sizeof err);
    if (!lib) { hos_log("Plugin: refused %s: %s", path, err); return 0; }
    if (!s_real) guard(lib, "before its init");   /* (its init may start network threads: dusk_plugin links its relay) */
    LichiiPluginInitFn init;
    void *sym = find_symbol(lib, LICHII_PLUGIN_INIT_SYMBOL);
    memcpy(&init, &sym, sizeof init);
    if (!init) {
        hos_log("Plugin: refused %s: no %s export", path, LICHII_PLUGIN_INIT_SYMBOL);
        close_library(lib);
        return 0;
    }
    const LichiiPlugin *p = init(&s_host);
    if (!s_real) guard(NULL, "after its init");   /* (DLLs the init loaded) */
    if (!p) {
        hos_log("Plugin: refused %s: the plugin declined to load", path);
        close_library(lib);
        return 0;
    }
    if (p->struct_size < offsetof(LichiiPlugin, shutdown) || p->abi_major != LICHII_PLUGIN_ABI_MAJOR) {
        hos_log("Plugin: refused %s: built for ABI %u.%u, this emulator has ABI %u.%u", path, p->abi_major, p->abi_minor,
                LICHII_PLUGIN_ABI_MAJOR, LICHII_PLUGIN_ABI_MINOR);
        close_library(lib);
        return 0;
    }
    memcpy(&s_plugin, p, p->struct_size < sizeof s_plugin ? p->struct_size : sizeof s_plugin);
    s_plugin.struct_size = sizeof s_plugin;
    char hooks[64] = "";
    if (s_plugin.on_module_load) strcat(hooks, "module");
    if (s_plugin.on_instruction) strcat(hooks, hooks[0] ? ", instruction" : "instruction");
    if (s_plugin.on_socket) strcat(hooks, hooks[0] ? ", socket" : "socket");
    hos_log("Plugin: loaded %s %s from %s (ABI %u.%u, emulator ABI %u.%u; hooks: %s)", s_plugin.name ? s_plugin.name : "?",
            s_plugin.version ? s_plugin.version : "?", path, p->abi_major, p->abi_minor, LICHII_PLUGIN_ABI_MAJOR,
            LICHII_PLUGIN_ABI_MINOR, hooks[0] ? hooks : "none");
    if (s_plugin.shutdown) atexit(s_plugin.shutdown);
    return 1;   /* (the library stays mapped, as in Lichii) */
}

/* ---- AG_PLUGIN_SWITCHES=<file>[;<file>...] (off by default): Lichii's nx2_switches.txt for the port ----
   The emulator reads NAME=VALUE lines from nx2_switches.txt beside its exe (then %APPDATA%\lichii\) into the environment
   at start (src/lichii/nx2_switches.h LoadNx2Switches), so a channel's switches (v4600: REPLICA_DELAY_MS=auto,
   REPLICA_REALTIME=3) reach dusk_plugin's getenv and decide which hooks it registers. The port reads no such file;
   with this knob it applies the same lines the same way, before the plugin loads and before anything here reads an
   EDEN_NX2_ name: '#' comments and blank lines skipped, blanks trimmed, one pair of "" around a value stripped, a later
   line or file wins over an earlier one, a variable already in the environment always wins, an empty value sets nothing
   (as _putenv_s). Only EDEN_NX2_* names are taken (the emulator's other names are its renderer's) and never
   EDEN_NX2_PLUGIN. The log names switches, never values (a share line holds a server address). Windows: set in this
   exe's CRT and the process environment, and in the plugin's CRT (ucrtbase) if a DLL has loaded it already; a CRT
   loaded later builds its environment from the process environment. Only with EDEN_NX2_PLUGIN set. */
enum { SWITCH_MAX = 256 };
typedef struct { char *name, *value; } SwEntry;

static int sw_blank(char ch) { return ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n'; }
static char *sw_dup(const char *s) {
    const size_t n = strlen(s) + 1;
    char *d = malloc(n);
    if (d) memcpy(d, s, n);
    return d;
}

static int sw_parse(FILE *f, SwEntry *e, int n) {
    char line[4096];
    while (fgets(line, sizeof line, f)) {
        size_t len = strlen(line);
        if (len && line[len - 1] != '\n' && !feof(f)) {   /* (a line longer than the buffer: skipped whole) */
            int ch;
            while ((ch = fgetc(f)) != EOF && ch != '\n') {}
            continue;
        }
        char *s = line, *t = line + len;
        while (*s && sw_blank(*s)) s++;
        while (t > s && sw_blank(t[-1])) *--t = 0;
        if (!*s || *s == '#') continue;
        char *eq = strchr(s, '=');
        if (!eq) continue;
        char *ne = eq;
        while (ne > s && sw_blank(ne[-1])) ne--;
        *ne = 0;
        char *v = eq + 1;
        while (*v && sw_blank(*v)) v++;
        const size_t vl = strlen(v);
        if (vl >= 2 && v[0] == '"' && v[vl - 1] == '"') { v[vl - 1] = 0; v++; }
        if (!*s) continue;
        int k = 0;
        while (k < n && strcmp(e[k].name, s)) k++;
        if (k == n) {
            if (n == SWITCH_MAX) continue;
            e[n].name = sw_dup(s);
            e[n].value = NULL;
            n++;
        }
        free(e[k].value);
        e[k].value = sw_dup(v);
    }
    return n;
}

static void sw_set(const char *name, const char *value) {
#ifdef _WIN32
    _putenv_s(name, value);   /* (this exe's CRT; it also sets the process environment) */
    SetEnvironmentVariableA(name, value);
    HMODULE u = GetModuleHandleW(L"ucrtbase.dll");   /* (dusk_plugin's CRT, if a DLL loaded it before the plugin) */
    if (u) {
        int(__cdecl * put)(const char *, const char *) = NULL;
        FARPROC p = GetProcAddress(u, "_putenv_s");
        memcpy(&put, &p, sizeof put);
        if (put) put(name, value);
    }
#else
    setenv(name, value, 1);
#endif
}

/* names of entries e[i] with what[i] == want, joined into out (cut at outn) */
static void sw_names(const SwEntry *e, const char *what, int n, char want, char *out, size_t outn) {
    size_t at = 0;
    out[0] = 0;
    for (int i = 0; i < n; i++) {
        if (what[i] != want) continue;
        const int w = snprintf(out + at, outn - at, "%s%s", at ? " " : "", e[i].name);
        if (w < 0 || (size_t)w >= outn - at) { if (outn > 4) strcpy(out + outn - 4, "..."); return; }
        at += (size_t)w;
    }
}

static void apply_switch_files(const char *list) {
    SwEntry e[SWITCH_MAX];
    int n = 0, files = 0, bad = 0;
    char shown[256] = "", missing[256] = "";
#ifdef _WIN32
    const wchar_t *wl = _wgetenv(L"AG_PLUGIN_SWITCHES");   /* (opened wide, as the plugin path) */
    (void)list;
    for (const wchar_t *p = wl; p && *p;) {
        const wchar_t *q = wcschr(p, L';');
        size_t len = q ? (size_t)(q - p) : wcslen(p);
        wchar_t seg[1024];
        if (len >= sizeof seg / sizeof seg[0]) len = sizeof seg / sizeof seg[0] - 1;
        wmemcpy(seg, p, len);
        seg[len] = 0;
        p = q ? q + 1 : p + wcslen(p);
        if (!seg[0]) continue;
        const wchar_t *base = seg;
        for (const wchar_t *c = seg; *c; c++) if (*c == L'\\' || *c == L'/') base = c + 1;
        char bn[128];
        if (!WideCharToMultiByte(CP_UTF8, 0, base, -1, bn, sizeof bn, NULL, NULL)) strcpy(bn, "?");
        FILE *f = _wfopen(seg, L"rb");
#else
    for (const char *p = list; p && *p;) {
        const char *q = strchr(p, ';');
        size_t len = q ? (size_t)(q - p) : strlen(p);
        char seg[1024];
        if (len >= sizeof seg) len = sizeof seg - 1;
        memcpy(seg, p, len);
        seg[len] = 0;
        p = q ? q + 1 : p + strlen(p);
        if (!seg[0]) continue;
        const char *bn = strrchr(seg, '/');
        bn = bn ? bn + 1 : seg;
        FILE *f = fopen(seg, "rb");
#endif
        char *dst = f ? shown : missing;   /* (base names only: no folder, which may hold a user name) */
        const size_t used = strlen(dst);
        snprintf(dst + used, 256 - used, "%s%s", used ? ", " : "", bn);
        if (!f) { bad++; continue; }
        files++;
        n = sw_parse(f, e, n);
        fclose(f);
    }
    char what[SWITCH_MAX];   /* s = set from a file, e = kept from the environment, i = ignored */
    for (int i = 0; i < n; i++) {
        if (strncmp(e[i].name, "EDEN_NX2_", 9) || !strcmp(e[i].name, "EDEN_NX2_PLUGIN") || !e[i].value[0])
            what[i] = 'i';
        else if (getenv(e[i].name))
            what[i] = 'e';
        else
            what[i] = 's';
    }
    int ns = 0, ne = 0, ni = 0;
    for (int i = 0; i < n; i++) {
        if (what[i] == 's') { sw_set(e[i].name, e[i].value); ns++; }
        else if (what[i] == 'e') ne++;
        else ni++;
    }
    hos_log("Plugin: AG_PLUGIN_SWITCHES: %d file(s) read (%s)%s%s; %d switch(es) set, %d kept from the environment, %d "
            "line(s) ignored", files, files ? shown : "none", bad ? ", NOT READ: " : "", bad ? missing : "", ns, ne, ni);
    char names[900];
    if (ns) { sw_names(e, what, n, 's', names, sizeof names); hos_log("Plugin: switches set from the file(s): %s", names); }
    if (ne) {
        sw_names(e, what, n, 'e', names, sizeof names);
        hos_log("Plugin: switches kept from the environment (it wins over the files): %s", names);
    }
    if (ni) {
        sw_names(e, what, n, 'i', names, sizeof names);
        hos_log("Plugin: switch lines ignored (not EDEN_NX2_*, EDEN_NX2_PLUGIN, or an empty value): %s", names);
    }
    for (int i = 0; i < n; i++) { free(e[i].name); free(e[i].value); }
}

void hos_plugin_boot(void) {
    const char *sw = getenv("AG_PLUGIN_SWITCHES");
    if (sw && *sw) {
        const char *pl = getenv("EDEN_NX2_PLUGIN");
        if (pl && *pl) apply_switch_files(sw);   /* (first: hos_loopback_ip below reads EDEN_NX2_BIND_IP) */
        else hos_log("Plugin: AG_PLUGIN_SWITCHES has no effect: no plugin (EDEN_NX2_PLUGIN unset)");
    }
    hos_frontdoor_port();   /* (its line at boot when HOS_FRONTDOOR_PORT is set, plugin or not) */
    hos_loopback_ip();      /* (the same for HOS_LOOPBACK_IP) */
    const char *path = getenv("EDEN_NX2_PLUGIN");
    const char *net = getenv("AG_PLUGIN_NET"), *real = getenv("AG_PLUGIN_REAL_NET");
    const int net1 = net && *net == '1';
    s_real = real && *real == '1';
    if (!path || !*path) {
        if (net1 || (s_real && !hos_online_real()))
            hos_log("Plugin: AG_PLUGIN_NET / AG_PLUGIN_REAL_NET have no effect: no plugin (EDEN_NX2_PLUGIN unset)");
        return;
    }
    s_net = !net1 ? HOS_NET_FORCE : s_real ? HOS_NET_REAL : HOS_NET_CLAMP;
    static const char *const modes[] = {
        "LOOPBACK (default): the plugin sees the guest's address, then 127.0.0.1 and 443 -> %d apply to its result",
        "PLUGIN, LOOPBACK CLAMP (AG_PLUGIN_NET=1): the plugin's addresses; 127.x kept, any other address -> 127.0.0.1, "
        "443 -> %d except on bind",
        "REAL (AG_PLUGIN_NET=1, AG_PLUGIN_REAL_NET=1): the plugin's addresses as returned, no loopback clamp"};
    char mode[256];
    snprintf(mode, sizeof mode, modes[s_net], hos_frontdoor_port());
    hos_log("Plugin: network mode %s", mode);
    if (s_real) hos_log("Plugin: AG_PLUGIN_REAL_NET=1: the plugin's own sockets are NOT kept on loopback (the owner's knob)");
    if (!load(path)) return;
    s_loaded = 1;
    const uint32_t n = hos_site_count;
    s_site_cookie = calloc(n ? n : 1, sizeof *s_site_cookie);
    s_site_expected = calloc(n ? n : 1, sizeof *s_site_expected);
    s_site_noted = calloc(n ? n : 1, 1);
    if (!hos_plugin_module_count)
        hos_log("Plugin: this build's lift wrote no module list (gen/a64_plugin.c): no on_module_load, no hooks");
    if (s_plugin.on_module_load) {
        for (uint32_t i = 0; i < hos_plugin_module_count; i++) {
            LichiiModule m;
            memset(&m, 0, sizeof m);
            m.struct_size = sizeof m;
            m.process = process_handle();
            m.program_id = hos_program_id;
            m.name = hos_plugin_module_name[i];
            memcpy(m.build_id, hos_plugin_module_build_id[i], 32);
            m.base = hos_plugin_module_base[i];
            m.size = hos_plugin_module_size[i];
            m.is_64bit = 1;
            t_registering = 1;
            s_plugin.on_module_load(&m);
            t_registering = 0;
        }
    }
    int armed = 0;
    for (uint32_t k = 0; k < n; k++) {
        if (s_site_expected[k] && s_plugin.on_instruction) {
            __atomic_store_n(&hos_site_armed[k], 1, __ATOMIC_RELEASE);
            armed++;
        }
    }
    hos_log("Plugin: %d of %u instruction hook site(s) of this build armed", armed, n);
}

/* ---- test hooks for the hook file scripts/hooks/h8_test.txt (lifter/addr_hooks.py BEFORE / AFTER / AT) ---- */
static int probe_first(int *seen, const char *what, Ctx *c) {
    const int n = __atomic_add_fetch(seen, 1, __ATOMIC_RELAXED);
    if (n == 1) hos_log("hook test: %s, first call (x0 %#llx, lr %#llx)", what, (unsigned long long)c->x[0],
                        (unsigned long long)c->x[30]);
    return n;
}
static int s_probe_before, s_probe_after, s_probe_at;
int hos_hook_probe_before(Ctx *c) { probe_first(&s_probe_before, "BEFORE main _init", c); return 0; }
void hos_hook_probe_after(Ctx *c) { probe_first(&s_probe_after, "AFTER main _init", c); }
int hos_hook_probe_at(Ctx *c) { probe_first(&s_probe_at, "AT main _init + 4", c); return 0; }
