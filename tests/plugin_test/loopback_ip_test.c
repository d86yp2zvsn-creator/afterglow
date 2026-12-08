/* HOS_LOOPBACK_IP without the game: the port's real host/nn_socket.c (with hos_plugin*.c and nn_nifm.c) driven through
   the nn::socket / nifm entries the game calls, as a DLL run inside python (tests/plugin_test/loopback_ip_test.py).
   The python side holds a TCP listener (the front door port, HOS_FRONTDOOR_PORT) and a UDP socket, both on 127.0.0.1,
   and reads the source address of what arrives; netstat of the process shows the guest's sockets. Loopback only.
   ag_lb_open(log, udp_port, unbound): the guest's steps; the sockets stay open (for netstat) until ag_lb_close().
   unbound = 0: the two UDP senders bind 127.0.0.1:0 first; 1: they send unbound and the port's rule K (nn_socket.c
   bind_source) must bind them to 127.0.0.1 / HOS_LOOPBACK_IP first - unbound, Windows would bind them to 0.0.0.0.
   Build (Windows, after scripts/win_env.cmd; <work> = a lifted build's work dir, for sa/gen/a64_suyu.h):
   clang --target=x86_64-pc-windows-msvc -fms-extensions -D_CRT_SECURE_NO_WARNINGS -mcx16 -O2 -g0 -I<work>/sa/gen -Ihost
     -Ithird_party/a64-kit/rt -Ithird_party/stb -D_GNU_SOURCE -shared tests/plugin_test/loopback_ip_test.c host/hos_plugin.c
     host/hos_plugin_gen.c host/hos_plugin_guard.c host/nn_socket.c host/nn_nifm.c -lws2_32 -lpsapi -luser32
     -o ag_loopback_test.dll */
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <windows.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "hos.h"
#include "hos_plugin.h"

/* ---- what the host files need from the rest of the host (as tests/plugin_test/peer_harness.c) ---- */
int hos_trace = 0;
const uint64_t hos_image_base = 0x80000000ULL, hos_image_end = 0x80000000ULL;
const uint64_t hos_program_id = 0x0400D1D02399A000ULL;
uint64_t hos_heap_size = 0;
static FILE *s_log;
static CRITICAL_SECTION s_log_lock;

void hos_log(const char *fmt, ...) {
    char line[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    EnterCriticalSection(&s_log_lock);
    if (s_log) { fprintf(s_log, "%s\n", line); fflush(s_log); }
    LeaveCriticalSection(&s_log_lock);
}
HosThread *hos_self(void) { return NULL; }
const char *hos_thread_name(HosThread *t) { (void)t; return "loopback_test"; }
void hos_commit(uint64_t addr, uint64_t size) { (void)addr, (void)size; }
A64Fn a64_lookup(uint64_t addr) { (void)addr; return NULL; }
int nn_ssl_pending(int fd) { (void)fd; return 0; }
int hos_query_region(uint64_t addr, uint64_t *base, uint64_t *size) { (void)addr, (void)base, (void)size; return 0; }
uint64_t hos_ticks(void) { return GetTickCount64() * 19200ULL; }

#define GBASE 0x01000000ULL   /* (guest system region) */
#define GSIZE 0x00100000ULL
static uint64_t s_sys_next = GBASE + 0x80000;
uint64_t hos_sys_alloc(uint64_t size, uint64_t align) {
    uint64_t a = (s_sys_next + align - 1) & ~(align - 1);
    s_sys_next = a + size;
    return a;
}

/* ---- the game's entries ---- */
#define E(sym) void imp_##sym(Ctx *c)
E(_ZN2nn6socket6SocketEiii);
E(_ZN2nn6socket4BindEiPK8sockaddrj);
E(_ZN2nn6socket7ConnectEiPK8sockaddrj);
E(_ZN2nn6socket6SendToEiPKvmiPK8sockaddrj);
E(_ZN2nn6socket4SendEiPKvmi);
E(_ZN2nn6socket11GetSockNameEiP8sockaddrPj);
E(_ZN2nn6socket5CloseEi);
E(_ZN2nn6socket12GetLastErrnoEv);
E(nnsocketSendMsg);
E(_ZN2nn4nifm26GetCurrentPrimaryIpAddressEPNS_6socket6InAddrE);

static Ctx s_c;
static int64_t call(void (*f)(Ctx *), uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5) {
    memset(&s_c, 0, sizeof s_c);
    s_c.x[0] = a0, s_c.x[1] = a1, s_c.x[2] = a2, s_c.x[3] = a3, s_c.x[4] = a4, s_c.x[5] = a5;
    s_c.x[30] = 0x80000000ULL;
    f(&s_c);
    return (int64_t)s_c.x[0];
}
static int guest_errno(void) { return (int)call(imp__ZN2nn6socket12GetLastErrnoEv, 0, 0, 0, 0, 0, 0); }

#define G_SA1 (GBASE + 0x000)
#define G_SA2 (GBASE + 0x040)
#define G_LEN (GBASE + 0x080)
#define G_IP (GBASE + 0x0c0)
#define G_MSG (GBASE + 0x100)
#define G_IOV (GBASE + 0x140)
#define G_BUF (GBASE + 0x1000)

static void put_sa(uint64_t g, const uint8_t ip[4], uint16_t port) {
    uint8_t *p = GP(g);
    memset(p, 0, 16);
    p[0] = 16, p[1] = 2, p[2] = (uint8_t)(port >> 8), p[3] = (uint8_t)port;
    memcpy(p + 4, ip, 4);
}
static int sock(int type) { return (int)call(imp__ZN2nn6socket6SocketEiii, 2, type, 0, 0, 0, 0); }
static int bind_to(int fd, const uint8_t ip[4], uint16_t port) {
    put_sa(G_SA1, ip, port);
    return (int)call(imp__ZN2nn6socket4BindEiPK8sockaddrj, fd, G_SA1, 16, 0, 0, 0);
}
static void name_of(int fd, char *out) {
    G32(G_LEN) = 16;
    memset(GP(G_SA2), 0, 16);
    call(imp__ZN2nn6socket11GetSockNameEiP8sockaddrPj, fd, G_SA2, G_LEN, 0, 0, 0);
    const uint8_t *p = GP(G_SA2);
    sprintf(out, "%u.%u.%u.%u:%u", p[4], p[5], p[6], p[7], p[2] << 8 | p[3]);
}

static char s_out[4096];
static int s_fd[8], s_nfd;
static void add(const char *key, const char *val) {
    const size_t u = strlen(s_out);
    snprintf(s_out + u, sizeof s_out - u, "%s\"%s\": \"%s\"", u > 1 ? ", " : "", key, val);
}

__declspec(dllexport) const char *ag_lb_open(const char *logpath, int udp_port, int unbound) {
    InitializeCriticalSection(&s_log_lock);
    s_log = fopen(logpath, "w");
    strcpy(s_out, "{");
    if (!VirtualAlloc(A64_PTR(GBASE), GSIZE, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE)) {
        hos_log("guest window at %p not available (error %lu)", (void *)A64_PTR(GBASE), GetLastError());
        return "{\"error\": \"guest window\"}";
    }
    hos_plugin_boot();
    char b[64];
    const uint8_t any[4] = {0, 0, 0, 0}, loop[4] = {127, 0, 0, 1};

    /* a: wildcard bind; b: a bind to 127.0.0.1 */
    int s = sock(2);
    snprintf(b, sizeof b, "%d", bind_to(s, any, 0));
    add("bind_any_ret", b);
    name_of(s, b);
    add("bind_any", b);
    s_fd[s_nfd++] = s;
    s = sock(2);
    snprintf(b, sizeof b, "%d", bind_to(s, loop, 0));
    add("bind_loop_ret", b);
    name_of(s, b);
    add("bind_loop", b);
    s_fd[s_nfd++] = s;

    /* c: an unbound UDP socket sends to 127.0.0.1:udp_port */
    s = sock(2);
    if (!unbound) bind_to(s, loop, 0);
    memcpy(GP(G_BUF), "sendto", 6);
    put_sa(G_SA1, loop, (uint16_t)udp_port);
    snprintf(b, sizeof b, "%lld", (long long)call(imp__ZN2nn6socket6SendToEiPKvmiPK8sockaddrj, s, G_BUF, 6, 0, G_SA1, 16));
    add("sendto_ret", b);
    name_of(s, b);
    add("sendto_src", b);
    s_fd[s_nfd++] = s;

    /* d: an unbound UDP socket, sendmsg with a name */
    s = sock(2);
    if (!unbound) bind_to(s, loop, 0);
    memcpy(GP(G_BUF + 0x100), "sendmsg", 7);
    put_sa(G_SA1, loop, (uint16_t)udp_port);
    G64(G_IOV) = G_BUF + 0x100, G64(G_IOV + 8) = 7;
    memset(GP(G_MSG), 0, 0x38);
    G64(G_MSG) = G_SA1, G32(G_MSG + 8) = 16, G64(G_MSG + 16) = G_IOV, G32(G_MSG + 24) = 1;
    snprintf(b, sizeof b, "%lld", (long long)call(imp_nnsocketSendMsg, s, G_MSG, 0, 0, 0, 0));
    add("sendmsg_ret", b);
    name_of(s, b);
    add("sendmsg_src", b);
    s_fd[s_nfd++] = s;

    /* e: an unbound TCP socket connects to 127.0.0.1:443 (= the front door port) and says hello */
    s = sock(1);
    put_sa(G_SA1, loop, 443);
    const int cr = (int)call(imp__ZN2nn6socket7ConnectEiPK8sockaddrj, s, G_SA1, 16, 0, 0, 0);
    snprintf(b, sizeof b, "%d errno %d", cr, cr ? guest_errno() : 0);
    add("connect_ret", b);
    name_of(s, b);
    add("connect_src", b);
    if (cr == 0) {
        memcpy(GP(G_BUF), "connect", 7);
        call(imp__ZN2nn6socket4SendEiPKvmi, s, G_BUF, 7, 0, 0, 0);
    }
    s_fd[s_nfd++] = s;

    /* f: the console's own address (nifm, under HOS_FORCE_ONLINE) */
    G32(G_IP) = 0;
    call(imp__ZN2nn4nifm26GetCurrentPrimaryIpAddressEPNS_6socket6InAddrE, G_IP, 0, 0, 0, 0, 0);
    const uint8_t *ip = GP(G_IP);
    snprintf(b, sizeof b, "%u.%u.%u.%u", ip[0], ip[1], ip[2], ip[3]);
    add("nifm", b);
    snprintf(b, sizeof b, "%d", hos_frontdoor_port());
    add("frontdoor_port", b);
    snprintf(b, sizeof b, "%d", hos_plugin_net_mode());
    add("net_mode", b);
    strcat(s_out, "}");
    return s_out;
}

__declspec(dllexport) void ag_lb_close(void) {
    for (int i = 0; i < s_nfd; i++) call(imp__ZN2nn6socket5CloseEi, s_fd[i], 0, 0, 0, 0, 0);
    s_nfd = 0;
    if (s_log) fclose(s_log), s_log = NULL;
}
