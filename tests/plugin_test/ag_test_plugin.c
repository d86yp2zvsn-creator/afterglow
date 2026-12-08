/* A test plugin for the Lichii plugin ABI (host/lichii_plugin.h) in Afterglow (host/hos_plugin.c) and in the emulator:
   logs its init, each module, the first instruction hook call and the first socket events; changes nothing.
   AG_TEST_PLUGIN_HOOK=main+<hex offset>:<hex word>: registers that hook (an entry's PACIBSP: carrying on skips it) and
   one at offset + 4, which a port build without a site there refuses.
   AG_TEST_PLUGIN_NET=1 (Windows): at init, its own Winsock calls that the port's guard (host/hos_plugin_guard.c) must
   keep on loopback: a bind to 0.0.0.0:0, a UDP connect to 192.0.2.1:9 (a UDP connect sends nothing even unguarded) and a
   sendto 0.0.0.0:9 (refused by Windows too, with another error); each result is logged.
   Build (Windows): clang --target=x86_64-pc-windows-msvc -shared -O2 ag_test_plugin.c -lws2_32 -o ag_test_plugin.dll */
#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#endif
#include "../../host/lichii_plugin.h"
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const LichiiHost *host;
static int instruction_calls, socket_events;

static void say(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void say(const char *fmt, ...) {
    char line[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    host->log(LICHII_LOG_INFO, line);
}

static void on_module_load(const LichiiModule *m) {
    say("ag_test_plugin: module %s base %#llx size %#llx build id %02x%02x%02x%02x... program %016llx", m->name,
        (unsigned long long)m->base, (unsigned long long)m->size, m->build_id[0], m->build_id[1], m->build_id[2],
        m->build_id[3], (unsigned long long)m->program_id);
    const char *spec = getenv("AG_TEST_PLUGIN_HOOK");
    unsigned long long off = 0;
    unsigned word = 0;
    if (!spec || strcmp(m->name, "main") || sscanf(spec, "main+%llx:%x", &off, &word) != 2) return;
    const int a = host->hook_instruction(m->process, m->base + off, word, off);
    const int b = host->hook_instruction(m->process, m->base + off + 4, word, off + 4);
    say("ag_test_plugin: hook_instruction main+%#llx -> %d, main+%#llx -> %d", off, a, off + 4, b);
}

static int32_t on_instruction(const LichiiCpu *cpu, uint64_t process, uint64_t address, uint64_t cookie) {
    (void)process;
    if (__atomic_add_fetch(&instruction_calls, 1, __ATOMIC_RELAXED) == 1) {
        uint32_t word = 0;
        const int r = cpu->read(cpu->opaque, address, &word, 4);
        say("ag_test_plugin: on_instruction at %#llx (cookie %#llx), first call: pc %#llx x0 %#llx x30 %#llx sp %#llx, "
            "word %08x (read %d), ticks %llu", (unsigned long long)address, (unsigned long long)cookie,
            (unsigned long long)cpu->get_pc(cpu->opaque), (unsigned long long)cpu->get_x(cpu->opaque, 0),
            (unsigned long long)cpu->get_x(cpu->opaque, 30), (unsigned long long)cpu->get_sp(cpu->opaque), word, r,
            (unsigned long long)cpu->ticks(cpu->opaque));
    }
    return LICHII_INSTRUCTION_HANDLED;   /* PC stays at address + 4: the hooked word (PACIBSP) is skipped */
}

static int32_t on_socket(LichiiSocketEvent *e) {
    if (__atomic_add_fetch(&socket_events, 1, __ATOMIC_RELAXED) <= 20)
        say("ag_test_plugin: socket op %u socket %llu %s %u.%u.%u.%u:%u", e->op, (unsigned long long)e->socket,
            e->is_stream ? "tcp" : "udp", e->ip[0], e->ip[1], e->ip[2], e->ip[3], e->port);
    return LICHII_SOCKET_CONTINUE;
}

#ifdef _WIN32
static void net_self_test(void) {
    WSADATA d;
    WSAStartup(MAKEWORD(2, 2), &d);
    SOCKET s = socket(AF_INET, SOCK_DGRAM, 0), s2 = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in any = {.sin_family = AF_INET}, got = {0}, dst = {.sin_family = AF_INET, .sin_port = htons(9)};
    const int b = bind(s, (struct sockaddr *)&any, sizeof any);
    int n = sizeof got;
    getsockname(s, (struct sockaddr *)&got, &n);
    char ip[32] = "?";
    inet_ntop(AF_INET, &got.sin_addr, ip, sizeof ip);
    say("ag_test_plugin: net: bind 0.0.0.0:0 -> %d, bound to %s:%u", b, ip, ntohs(got.sin_port));
    inet_pton(AF_INET, "192.0.2.1", &dst.sin_addr);
    const int c = connect(s, (struct sockaddr *)&dst, sizeof dst);
    say("ag_test_plugin: net: udp connect 192.0.2.1:9 -> %d (error %d)", c, c ? WSAGetLastError() : 0);
    any.sin_port = htons(9);
    const int t = sendto(s2, "x", 1, 0, (struct sockaddr *)&any, sizeof any);
    say("ag_test_plugin: net: sendto 0.0.0.0:9 -> %d (error %d)", t, t < 0 ? WSAGetLastError() : 0);
    closesocket(s);
    closesocket(s2);
}
#endif

static void shutdown_plugin(void) {}

static const LichiiPlugin plugin = {
    .struct_size = sizeof(LichiiPlugin),
    .abi_major = LICHII_PLUGIN_ABI_MAJOR,
    .abi_minor = LICHII_PLUGIN_ABI_MINOR,
    .name = "ag_test_plugin",
    .version = "1",
    .shutdown = shutdown_plugin,
    .on_module_load = on_module_load,
    .on_instruction = on_instruction,
    .on_socket = on_socket,
};

LICHII_PLUGIN_EXPORT const LichiiPlugin *lichii_plugin_init(const LichiiHost *h) {
    if (!h || h->struct_size < sizeof(LichiiHost) || h->abi_major != LICHII_PLUGIN_ABI_MAJOR || !h->log) return NULL;
    host = h;
    say("ag_test_plugin: init (host %s, ABI %u.%u)", h->emulator_version ? h->emulator_version : "?", h->abi_major,
        h->abi_minor);
#ifdef _WIN32
    const char *net = getenv("AG_TEST_PLUGIN_NET");
    if (net && *net == '1') net_self_test();
#endif
    return &plugin;
}
