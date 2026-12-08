/* Console A of a peer test without the game: the real host/hos_plugin.c (loader, guard), nn_socket.c and nn_nifm.c, driven
   through the same nn::socket / nifm entries the game calls, with a plugin (dusk_plugin) and a local stand-in relay.
   Built as a DLL and run inside a python that has a firewall rule (tests/plugin_test/peer_harness.py), so a bind the
   guard missed cannot raise a Windows Security Alert. Loopback only: the relay, the front door and the partner (console
   B: H3's plugin_probe.py partner, or ag_peer_echo below for two port games, each on its own 127.x) are local.
   Guest memory = a small committed piece of the guest window (A64_HOST_BASE). */
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <windows.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "hos.h"
#include "hos_plugin.h"

/* ---- what the host files need from the rest of the host ---- */
int hos_trace = 0;
const uint64_t hos_image_base = 0x80000000ULL, hos_image_end = 0x80000000ULL;
const uint64_t hos_program_id = 0x0400D1D02399A000ULL;
uint64_t hos_heap_size = 0;
static FILE *s_log;
static CRITICAL_SECTION s_log_lock;
static char s_who = 'A';   /* (the console this DLL plays: A, or B in ag_peer_echo) */

void hos_log(const char *fmt, ...) {
    char line[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    EnterCriticalSection(&s_log_lock);
    fprintf(stdout, "[%c %8.3f] %s\n", s_who, GetTickCount64() / 1000.0, line);
    fflush(stdout);
    if (s_log) { fprintf(s_log, "%s\n", line); fflush(s_log); }
    LeaveCriticalSection(&s_log_lock);
}
HosThread *hos_self(void) { return NULL; }
const char *hos_thread_name(HosThread *t) { (void)t; return "harness"; }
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
E(_ZN2nn6socket8RecvFromEiPvmiP8sockaddrPj);
E(_ZN2nn6socket4SendEiPKvmi);
E(_ZN2nn6socket4RecvEiPvmi);
E(_ZN2nn6socket11GetSockNameEiP8sockaddrPj);
E(_ZN2nn6socket11GetPeerNameEiP8sockaddrPj);
E(_ZN2nn6socket5CloseEi);
E(_ZN2nn6socket12GetLastErrnoEv);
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

/* guest scratch: two sockaddrs, a length word, a buffer */
#define G_SA1 (GBASE + 0x000)
#define G_SA2 (GBASE + 0x040)
#define G_LEN (GBASE + 0x080)
#define G_IP (GBASE + 0x0c0)
#define G_BUF (GBASE + 0x1000)
#define BUFN 2048

static void put_sa(uint64_t g, const uint8_t ip[4], uint16_t port) {
    uint8_t *p = GP(g);
    memset(p, 0, 16);
    p[0] = 16, p[1] = 2, p[2] = (uint8_t)(port >> 8), p[3] = (uint8_t)port;
    memcpy(p + 4, ip, 4);
}
static void get_sa(uint64_t g, uint8_t ip[4], uint16_t *port) {
    const uint8_t *p = GP(g);
    memcpy(ip, p + 4, 4);
    *port = (uint16_t)(p[2] << 8 | p[3]);
}
static int udp(void) { return (int)call(imp__ZN2nn6socket6SocketEiii, 2, 2, 0, 0, 0, 0); }
static int bind_to(int fd, const uint8_t ip[4], uint16_t port) {
    put_sa(G_SA1, ip, port);
    return (int)call(imp__ZN2nn6socket4BindEiPK8sockaddrj, fd, G_SA1, 16, 0, 0, 0);
}
static int send_to(int fd, const void *d, size_t n, const uint8_t ip[4], uint16_t port) {
    memcpy(GP(G_BUF), d, n);
    put_sa(G_SA1, ip, port);
    return (int)call(imp__ZN2nn6socket6SendToEiPKvmiPK8sockaddrj, fd, G_BUF, n, 0, G_SA1, 16);
}
/* a datagram within ms (non-blocking receives, guest flag 0x80); its size, -1 none */
static int recv_from(int fd, uint8_t *out, uint8_t ip[4], uint16_t *port, int ms) {
    const ULONGLONG end = GetTickCount64() + ms;
    for (;;) {
        G32(G_LEN) = 16;
        const int n = (int)call(imp__ZN2nn6socket8RecvFromEiPvmiP8sockaddrPj, fd, G_BUF, BUFN, 0x80, G_SA2, G_LEN);
        if (n >= 0) {
            memcpy(out, GP(G_BUF), n);
            get_sa(G_SA2, ip, port);
            return n;
        }
        if (GetTickCount64() >= end) return -1;
        Sleep(5);
    }
}
static int recv_on(int fd, uint8_t *out, int ms) {
    const ULONGLONG end = GetTickCount64() + ms;
    for (;;) {
        const int n = (int)call(imp__ZN2nn6socket4RecvEiPvmi, fd, G_BUF, BUFN, 0x80, 0, 0);
        if (n >= 0) { memcpy(out, GP(G_BUF), n); return n; }
        if (GetTickCount64() >= end) return -1;
        Sleep(5);
    }
}
static void name_of(void (*f)(Ctx *), int fd, uint8_t ip[4], uint16_t *port) {
    G32(G_LEN) = 16;
    memset(GP(G_SA2), 0, 16);
    call(f, fd, G_SA2, G_LEN, 0, 0, 0);
    get_sa(G_SA2, ip, port);
}

static int in_vnet(const uint8_t ip[4]) { return ip[0] == 198 && (ip[1] & 0xfe) == 18; }
static char *ipt(const uint8_t ip[4], uint16_t port, char *b) {
    sprintf(b, "%u.%u.%u.%u:%u", ip[0], ip[1], ip[2], ip[3], port);
    return b;
}

static char s_res[8192];
static int s_ok = 1;
static void check(const char *what, int ok, const char *detail) {
    hos_log("check %-4s %s%s%s", ok ? "ok" : "FAIL", what, detail && *detail ? ": " : "", detail ? detail : "");
    size_t u = strlen(s_res);
    snprintf(s_res + u, sizeof s_res - u, "%s{\"check\": \"%s\", \"ok\": %s}", u > 1 ? ", " : "", what, ok ? "true" : "false");
    if (!ok) s_ok = 0;
}

static int read_file(const char *path, char *out, size_t n, int ms) {
    const ULONGLONG end = GetTickCount64() + ms;
    for (;;) {
        FILE *f = fopen(path, "rb");
        if (f) {
            const size_t k = fread(out, 1, n - 1, f);
            fclose(f);
            out[k] = 0;
            while (k && (out[strlen(out) - 1] == '\n' || out[strlen(out) - 1] == '\r')) out[strlen(out) - 1] = 0;
            if (out[0]) return 1;
        }
        if (GetTickCount64() >= end) return 0;
        Sleep(100);
    }
}

/* STUN Binding request (RFC 5389) and the XOR-MAPPED-ADDRESS of the answer */
static size_t stun_request(uint8_t *b) {
    memset(b, 0, 20);
    b[1] = 1;
    b[4] = 0x21, b[5] = 0x12, b[6] = 0xA4, b[7] = 0x42;
    for (int i = 8; i < 20; i++) b[i] = (uint8_t)(0x40 + i);
    return 20;
}
static int stun_mapped(const uint8_t *b, int n, uint8_t ip[4], uint16_t *port) {
    for (int o = 20; o + 4 <= n;) {
        const int t = b[o] << 8 | b[o + 1], l = b[o + 2] << 8 | b[o + 3];
        if (t == 0x0020 && l >= 8 && o + 12 <= n && b[o + 5] == 1) {
            *port = (uint16_t)(((b[o + 6] << 8) | b[o + 7]) ^ 0x2112);
            const uint8_t k[4] = {0x21, 0x12, 0xA4, 0x42};
            for (int i = 0; i < 4; i++) ip[i] = b[o + 8 + i] ^ k[i];
            return 1;
        }
        o += 4 + ((l + 3) & ~3);
    }
    return 0;
}

/* own address (nifm, under HOS_FORCE_ONLINE) until it is the relay's virtual address; written to <workdir>\<who>.vaddr */
static void own_vaddr(const char *workdir, uint8_t self[4], int timeout_s) {
    char t[32], path[MAX_PATH];
    const ULONGLONG end = GetTickCount64() + timeout_s * 1000ULL;
    do {
        G32(G_IP) = 0;
        call(imp__ZN2nn4nifm26GetCurrentPrimaryIpAddressEPNS_6socket6InAddrE, G_IP, 0, 0, 0, 0, 0);
        memcpy(self, GP(G_IP), 4);
        if (!in_vnet(self)) Sleep(200);
    } while (!in_vnet(self) && GetTickCount64() < end);
    check("own address (nifm) is the relay's virtual address", in_vnet(self), ipt(self, 0, t));
    snprintf(path, sizeof path, "%s\\%c.vaddr", workdir, s_who);
    FILE *f = fopen(path, "w");
    if (f) { fprintf(f, "%u.%u.%u.%u", self[0], self[1], self[2], self[3]); fclose(f); }
}

__declspec(dllexport) const char *ag_peer_run(const char *workdir, const char *logpath, int count, int timeout_s) {
    InitializeCriticalSection(&s_log_lock);
    s_log = fopen(logpath, "w");
    strcpy(s_res, "[");
    if (!VirtualAlloc(A64_PTR(GBASE), GSIZE, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE)) {
        hos_log("guest window at %p not available (error %lu)", (void *)A64_PTR(GBASE), GetLastError());
        return "{\"ok\": false}";
    }
    hos_plugin_boot();
    check("plugin loaded with a socket hook", hos_plugin_socket_on(), "");
    char t1[32], t2[32], d[160];
    const uint8_t any[4] = {0, 0, 0, 0}, loop[4] = {127, 0, 0, 1};

    /* own address (nifm, under HOS_FORCE_ONLINE): the relay's virtual address once the link is up */
    uint8_t self[4] = {0};
    own_vaddr(workdir, self, timeout_s);
    char path[MAX_PATH];

    /* the game's socket on 15500 (wildcard bind) and one bound to the own virtual address */
    const int s1 = udp();
    const int b1 = bind_to(s1, any, 15500);
    check("bind 0.0.0.0:15500", s1 >= 0 && b1 == 0, b1 ? "bind failed" : "");
    const int s2 = udp();
    const int b2 = bind_to(s2, self, 0);
    uint8_t nip[4];
    uint16_t nport;
    name_of(imp__ZN2nn6socket11GetSockNameEiP8sockaddrPj, s2, nip, &nport);
    snprintf(d, sizeof d, "bind %d, getsockname %s", b2, ipt(nip, nport, t1));
    check("getsockname of a socket bound to the own address reports it", b2 == 0 && !memcmp(nip, self, 4) && nport, d);

    /* STUN to 127.0.0.1:3478: the plugin's answerer names the own virtual address and 15500 */
    uint8_t req[20], got[BUFN], sip[4], mip[4] = {0};
    uint16_t sport, mport = 0;
    int stun_ok = 0;
    for (int i = 0; i < 5 && !stun_ok; i++) {
        send_to(s1, req, stun_request(req), loop, 3478);
        const int n = recv_from(s1, got, sip, &sport, 1000);
        if (n > 0 && stun_mapped(got, n, mip, &mport)) stun_ok = 1;
    }
    snprintf(d, sizeof d, "mapped %s from %s", ipt(mip, mport, t1), ipt(sip, sport, t2));
    check("STUN answer names the own virtual address:15500", stun_ok && !memcmp(mip, self, 4) && mport == 15500, d);

    /* TLS connect to 127.0.0.1:443 = the stand-in front door on HOS_FRONTDOOR_PORT (from its game_env.cmd; default 18443),
       with the plugin's console preface first */
    const int s3 = (int)call(imp__ZN2nn6socket6SocketEiii, 2, 1, 0, 0, 0, 0);
    put_sa(G_SA1, loop, 443);
    const int cr = (int)call(imp__ZN2nn6socket7ConnectEiPK8sockaddrj, s3, G_SA1, 16, 0, 0, 0);
    const int pr = cr == 0 ? nn_socket_prologue(s3) : -1;
    snprintf(d, sizeof d, "connect %d (errno %d), prologue %d, front door port %d", cr, cr ? guest_errno() : 0, pr,
             hos_frontdoor_port());
    check("connect 127.0.0.1:443 reaches the front door port and sends the prologue", cr == 0 && pr == 0, d);
    call(imp__ZN2nn6socket5CloseEi, s3, 0, 0, 0, 0, 0);

    /* the partner (console B): its virtual address from B.vaddr */
    char bv[64] = "";
    uint8_t peer[4] = {0};
    snprintf(path, sizeof path, "%s\\B.vaddr", workdir);
    const int have_b = read_file(path, bv, sizeof bv, timeout_s * 1000);
    unsigned p0, p1, p2, p3;
    const int parsed = have_b && sscanf(bv, "%u.%u.%u.%u", &p0, &p1, &p2, &p3) == 4;
    if (parsed) peer[0] = (uint8_t)p0, peer[1] = (uint8_t)p1, peer[2] = (uint8_t)p2, peer[3] = (uint8_t)p3;
    check("partner's virtual address (B.vaddr)", parsed && in_vnet(peer), bv);

    /* a connected UDP socket: Connect / Send / Recv / GetPeerName to the partner's virtual address */
    const int s4 = udp();
    bind_to(s4, any, 0);
    put_sa(G_SA1, peer, 15500);
    int c4 = -1;
    for (int i = 0; i < 25 && c4 != 0; i++) {   /* (refused while the tunnel has no link to it yet) */
        c4 = (int)call(imp__ZN2nn6socket7ConnectEiPK8sockaddrj, s4, G_SA1, 16, 0, 0, 0);
        if (c4) Sleep(200);
    }
    int echoes4 = 0;
    for (int i = 0; i < 5 && c4 == 0; i++) {
        char m[32];
        const int n = sprintf(m, "A connected %d", i);
        memcpy(GP(G_BUF), m, n);
        call(imp__ZN2nn6socket4SendEiPKvmi, s4, G_BUF, n, 0, 0, 0);
        const int k = recv_on(s4, got, 2000);
        if (k > 5 && !memcmp(got, "echo A connected", 16)) echoes4++;
    }
    name_of(imp__ZN2nn6socket11GetPeerNameEiP8sockaddrPj, s4, nip, &nport);
    snprintf(d, sizeof d, "connect %d, %d of 5 echoed, getpeername %s", c4, echoes4, ipt(nip, nport, t1));
    check("connected UDP to the partner: echoes, getpeername = its virtual address:15500",
          c4 == 0 && echoes4 == 5 && !memcmp(nip, peer, 4) && nport == 15500, d);

    /* sendto / recvfrom on the game's socket: count datagrams, each echoed from the partner's virtual address:15500 */
    int sent = 0, drops = 0, echoes = 0, bad_src = 0;
    const ULONGLONG stop = GetTickCount64() + timeout_s * 1000ULL;
    while (sent < count && GetTickCount64() < stop) {
        char m[48];
        const int n = sprintf(m, "A %d%s", sent, sent == count - 1 ? " last" : "");
        if (send_to(s1, m, n, peer, 15500) == n) sent++;
        else drops++, Sleep(100);
        int k;
        while ((k = recv_from(s1, got, sip, &sport, sent == count ? 3000 : 5)) >= 0) {
            echoes++;
            if (memcmp(sip, peer, 4) || sport != 15500) bad_src++;
            if (sent == count && echoes >= sent) break;
        }
    }
    snprintf(d, sizeof d, "sent %d (not sent %d), echoes %d, from elsewhere %d", sent, drops, echoes, bad_src);
    check("every datagram echoed from the partner's virtual address:15500", sent == count && echoes == sent && !bad_src, d);

    call(imp__ZN2nn6socket5CloseEi, s1, 0, 0, 0, 0, 0);
    call(imp__ZN2nn6socket5CloseEi, s2, 0, 0, 0, 0, 0);
    call(imp__ZN2nn6socket5CloseEi, s4, 0, 0, 0, 0, 0);
    static char out[9000];
    snprintf(out, sizeof out, "{\"ok\": %s, \"vaddr\": \"%u.%u.%u.%u\", \"peer\": \"%s\", \"checks\": %s]}", s_ok ? "true" : "false",
             self[0], self[1], self[2], self[3], bv, s_res);
    hos_log("done: %s", s_ok ? "all checks ok" : "some checks FAILED");
    return out;
}

/* console B of the two-port test (peer_harness.py twoport): the port's code too, on its own HOS_LOOPBACK_IP. It binds the
   game socket 0.0.0.0:15500, waits for <workdir>\<peer>.vaddr and echoes every datagram ("echo " + data) to its source
   until 2 s after one ending " last", or timeout_s of quiet. */
__declspec(dllexport) const char *ag_peer_echo(const char *workdir, const char *logpath, const char *peer_name, int timeout_s) {
    s_who = 'B';
    InitializeCriticalSection(&s_log_lock);
    s_log = fopen(logpath, "w");
    strcpy(s_res, "[");
    if (!VirtualAlloc(A64_PTR(GBASE), GSIZE, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE)) {
        hos_log("guest window at %p not available (error %lu)", (void *)A64_PTR(GBASE), GetLastError());
        return "{\"ok\": false}";
    }
    hos_plugin_boot();
    check("plugin loaded with a socket hook", hos_plugin_socket_on(), "");
    uint8_t self[4] = {0};
    own_vaddr(workdir, self, timeout_s);
    const uint8_t any[4] = {0, 0, 0, 0};
    const int s1 = udp();
    const int b1 = bind_to(s1, any, 15500);
    check("bind 0.0.0.0:15500", s1 >= 0 && b1 == 0, b1 ? "bind failed" : "");
    char path[MAX_PATH], pv[64] = "", t[32];
    snprintf(path, sizeof path, "%s\\%s.vaddr", workdir, peer_name);
    const int have = read_file(path, pv, sizeof pv, timeout_s * 1000);
    check("partner's virtual address", have, pv);
    static char srcs[16][32];
    int nsrc = 0, got = 0, echoed = 0, foreign = 0;
    static uint8_t buf[BUFN + 8];
    uint8_t sip[4];
    uint16_t sport;
    const size_t plen = strlen(pv);
    ULONGLONG quiet = GetTickCount64() + timeout_s * 1000ULL;
    while (have && GetTickCount64() < quiet) {
        const int n = recv_from(s1, buf + 5, sip, &sport, 500);
        if (n < 0) continue;
        got++;
        ipt(sip, sport, t);
        if (strncmp(t, pv, plen) || t[plen] != ':') foreign++;
        int k = 0;
        while (k < nsrc && strcmp(srcs[k], t)) k++;
        if (k == nsrc && nsrc < 16) strcpy(srcs[nsrc++], t);
        memcpy(buf, "echo ", 5);
        if (send_to(s1, buf, (size_t)n + 5, sip, sport) == n + 5) echoed++;
        if (n >= 5 && !memcmp(buf + n, " last", 5) && quiet > GetTickCount64() + 2000) quiet = GetTickCount64() + 2000;
    }
    char d[96];
    snprintf(d, sizeof d, "%d received, %d echoed, %d from elsewhere", got, echoed, foreign);
    check("datagrams arrive only from the partner's virtual address, all echoed", got > 0 && !foreign && echoed == got, d);
    call(imp__ZN2nn6socket5CloseEi, s1, 0, 0, 0, 0, 0);
    static char out[10000];
    int u = snprintf(out, sizeof out, "{\"ok\": %s, \"vaddr\": \"%u.%u.%u.%u\", \"peer\": \"%s\", \"received\": %d, "
                     "\"echoed\": %d, \"sources\": [", s_ok ? "true" : "false", self[0], self[1], self[2], self[3], pv, got,
                     echoed);
    for (int i = 0; i < nsrc; i++) u += snprintf(out + u, sizeof out - u, "%s\"%s\"", i ? ", " : "", srcs[i]);
    snprintf(out + u, sizeof out - u, "], \"checks\": %s]}", s_res);
    hos_log("done: %s", s_ok ? "all checks ok" : "some checks FAILED");
    return out;
}

/* the guard alone: load a plugin (ag_test_plugin with AG_TEST_PLUGIN_NET=1 tries its own binds / connects at init) */
__declspec(dllexport) const char *ag_guard_run(const char *logpath) {
    InitializeCriticalSection(&s_log_lock);
    s_log = fopen(logpath, "w");
    hos_plugin_boot();
    return hos_plugin_socket_on() ? "{\"ok\": true}" : "{\"ok\": false}";
}
