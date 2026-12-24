/* nn::socket: loopback-only BSD socket layer. */
#include "hos.h"
#include "hos_plugin.h"
#include "nn_online.h"
#ifdef _WIN32
#include "nn_socket_win.h"
#else
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef __APPLE__
#include "posix/eventfd_mac.h"
#ifndef MSG_NOSIGNAL   /* (macOS: SIGPIPE is ignored process-wide instead, hos_main.c) */
#define MSG_NOSIGNAL 0
#endif
#else
#include <sys/eventfd.h>
#endif
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

uint64_t hos_sys_alloc(uint64_t size, uint64_t align);



static __thread int last_errno = 0;
static __thread int last_host_errno = 0;

/* HOS_NET_TRACE=1: one line per socket call, args preformatted by the caller, no payload bytes. */
static int net_trace_on(void) {
    static int v = -1;
    if (v < 0) { const char *e = getenv("HOS_NET_TRACE"); v = e && *e == '1'; }
    return v;
}

static void net_tracef(const char *call, const char *args, long long ret) {
    if (net_trace_on()) hos_log("net: trace %s(%s) -> %lld errno %d", call, args, ret, last_errno);
}

static void net_tracep(const char *call, unsigned long long arg, long long ret) {
    if (net_trace_on()) hos_log("net: trace %s(%#llx) -> %lld errno %d", call, arg, ret, last_errno);
}

/* The guest's errno numbers are Linux's. macOS (BSD) numbers its networking ones from 35 differently; 1-34 agree. */
static int guest_errno(int err) {
#ifdef __APPLE__
    switch (err) {
    case EAGAIN: return 11;          case EINPROGRESS: return 115;   case EALREADY: return 114;
    case ENOTSOCK: return 88;        case EDESTADDRREQ: return 89;   case EMSGSIZE: return 90;
    case EPROTOTYPE: return 91;      case ENOPROTOOPT: return 92;    case EPROTONOSUPPORT: return 93;
    case ESOCKTNOSUPPORT: return 94; case EOPNOTSUPP: return 95;     case EPFNOSUPPORT: return 96;
    case EAFNOSUPPORT: return 97;    case EADDRINUSE: return 98;     case EADDRNOTAVAIL: return 99;
    case ENETDOWN: return 100;       case ENETUNREACH: return 101;   case ENETRESET: return 102;
    case ECONNABORTED: return 103;   case ECONNRESET: return 104;    case ENOBUFS: return 105;
    case EISCONN: return 106;        case ENOTCONN: return 107;      case ESHUTDOWN: return 108;
    case ETOOMANYREFS: return 109;   case ETIMEDOUT: return 110;     case ECONNREFUSED: return 111;
    case ELOOP: return 40;           case ENAMETOOLONG: return 36;   case EHOSTDOWN: return 112;
    case EHOSTUNREACH: return 113;   case ENOSYS: return 38;         case ENOTSUP: return 95;
    case ECANCELED: return 125;      case EOVERFLOW: return 75;      case EPROTO: return 71;
    case ETIME: return 62;           case ENODATA: return 61;        case EBADMSG: return 74;
    default: return err;
    }
#else
    return err;
#endif
}
static void set_err(int err) {
    last_host_errno = err;
    last_errno = guest_errno(err);
}

static int map_msg_flags(int gflags) {
    int flags = 0;
    if (gflags & 0x02) flags |= MSG_PEEK;
    if (gflags & 0x80) flags |= MSG_DONTWAIT;
    return flags;
}

static void write_guest_sockaddr(uint64_t gaddr, uint64_t glen_addr, const struct sockaddr_in *sin) {
    if (gaddr) {
        uint8_t *p = (uint8_t *)GP(gaddr);
        p[0] = 16;
        p[1] = 2;
        memcpy(p + 2, &sin->sin_port, 2);
        memcpy(p + 4, &sin->sin_addr.s_addr, 4);
        memset(p + 8, 0, 8);
    }
    if (glen_addr) {
        G32(glen_addr) = 16;
    }
}

/* HOS_FRONTDOOR_PORT (1..65535; unset, empty or invalid = 18443): the port a connect / send to port 443 goes to on
   127.0.0.1 (the local front door or bridge); never applied to bind. One log line when it is set. */
int hos_frontdoor_port(void) {
    static int v = -1, said;
    if (v < 0) {
        const char *e = getenv("HOS_FRONTDOOR_PORT");
        char *end = NULL;
        const long n = e && *e ? strtol(e, &end, 10) : 0;
        const int ok = end && end != e && !*end && n >= 1 && n <= 65535;
        const int lp = (!e || !*e) ? hos_local_frontdoor_port() : 0;
        v = ok ? (int)n : (lp > 0 ? lp : 18443);
        if (e && *e && !__atomic_exchange_n(&said, 1, __ATOMIC_RELAXED)) {
            if (ok) hos_log("net: 443 -> 127.0.0.1:%d (HOS_FRONTDOOR_PORT)", v);
            else hos_log("net: HOS_FRONTDOOR_PORT=%s is not a port 1..65535: 443 -> 127.0.0.1:18443", e);
        }
    }
    return v;
}

/* HOS_LOOPBACK_IP=127.x.y.z: this game's own loopback address, for two games on one PC (unset: off, 127.0.0.1).
   A bind to a wildcard or non-loopback address goes there instead of 127.0.0.1 (in the default forcing every bind does),
   and a socket that connects or sends before it is bound is first bound to it (port 0; rule K, bind_source below), so
   the local servers on 127.0.0.1 see this game by its own address (as Lichii's BindToInstanceIp does for
   EDEN_NX2_BIND_IP). Destinations are unchanged: 127.0.0.1, 443 -> the front door port. Not a 127.x address: ignored,
   one log line. Never applied in REAL mode. Returns the address in network order. */
static uint32_t s_loopback_ip;   /* (network order; 0 = not read yet) */
static int s_loopback_on;
uint32_t hos_loopback_ip(void) {
    static int said;
    if (!__atomic_load_n(&s_loopback_ip, __ATOMIC_ACQUIRE)) {
        const char *e = getenv("HOS_LOOPBACK_IP");
        unsigned a = 0, b = 0, c = 0, d = 0;
        char extra = 0;
        const int ok = e && *e && sscanf(e, "%u.%u.%u.%u%c", &a, &b, &c, &d, &extra) == 4 && a == 127 && b < 256 &&
                       c < 256 && d < 256 && !(b == 0 && c == 0 && d == 0) && !(b == 255 && c == 255 && d == 255);
        const uint32_t v = ok ? htonl(a << 24 | b << 16 | c << 8 | d) : htonl(INADDR_LOOPBACK);
        __atomic_store_n(&s_loopback_on, ok, __ATOMIC_RELAXED);
        __atomic_store_n(&s_loopback_ip, v, __ATOMIC_RELEASE);
        if (e && *e && !__atomic_exchange_n(&said, 1, __ATOMIC_RELAXED)) {
            if (ok) hos_log("net: this game's loopback address 127.%u.%u.%u (HOS_LOOPBACK_IP): binds and unbound sources "
                            "go there; destinations unchanged", b, c, d);
            else hos_log("net: HOS_LOOPBACK_IP=%s is not a 127.x host address: ignored (127.0.0.1)", e);
        }
        /* (dusk_plugin puts its peer proxies and STUN answerer on a loopback EDEN_NX2_BIND_IP and takes datagrams only from
           there: the game's sockets must be on the same address) */
        const char *bip = getenv("EDEN_NX2_BIND_IP");
        unsigned p = 0, q = 0, r = 0, s = 0;
        static int mismatch;
        if (bip && sscanf(bip, "%u.%u.%u.%u", &p, &q, &r, &s) == 4 && p == 127 && q < 256 && r < 256 && s < 256 &&
            htonl(p << 24 | q << 16 | r << 8 | s) != v && !__atomic_exchange_n(&mismatch, 1, __ATOMIC_RELAXED))
            hos_log("net: EDEN_NX2_BIND_IP=%s but this game's loopback address is %s: the plugin's proxies and STUN "
                    "answerer are on the one, the game's sockets on the other; give HOS_LOOPBACK_IP the same address", bip,
                    ok ? e : "127.0.0.1");
    }
    return __atomic_load_n(&s_loopback_ip, __ATOMIC_ACQUIRE);
}
int hos_loopback_ip_on(void) {
    hos_loopback_ip();
    return __atomic_load_n(&s_loopback_on, __ATOMIC_RELAXED);
}

/* ---- EDEN_NX2_PLUGIN on_socket (host/hos_plugin.c): the plugin sees the guest's address first; then the loopback
   forcing (127.0.0.1; 443 -> the front door port except for bind) applies to its result, or with AG_PLUGIN_NET=1 the
   clamp (127.x kept, any other address 127.0.0.1, 443 -> the front door port); only AG_PLUGIN_REAL_NET=1 too (the
   owner's knob) leaves it as returned ---- */
#define NET_UNREACH ENETUNREACH
static const char *const plugin_op_name[] = {"?", "connect", "bind", "sendto", "received", "localname", "ownaddr", "close"};

static int sock_stream(int fd) {
#ifdef _WIN32
    return !wfd_flag(fd, 2);
#else
    int t = 0;
    socklen_t n = sizeof t;
    return getsockopt(fd, SOL_SOCKET, SO_TYPE, &t, &n) == 0 && t == SOCK_STREAM;
#endif
}

/* the CONNECT prologue a stream socket still owes (sent before the guest's first byte) */
typedef struct { uint32_t len, off; uint8_t data[LICHII_SOCKET_PROLOGUE_MAX]; } Prologue;
#define PROLOGUE_FDS 1024
static Prologue *s_prologue[PROLOGUE_FDS];

static void prologue_drop(int fd) {
    if (fd >= 0 && fd < PROLOGUE_FDS) free(__atomic_exchange_n(&s_prologue[fd], NULL, __ATOMIC_ACQ_REL));
}

static void prologue_set(int fd, const uint8_t *d, uint32_t n) {
    if (fd < 0 || fd >= PROLOGUE_FDS) { hos_log("net: plugin prologue for fd=%d dropped: fd out of range", fd); return; }
    Prologue *p = malloc(sizeof *p);
    if (!p) return;
    p->len = n, p->off = 0;
    memcpy(p->data, d, n);
    free(__atomic_exchange_n(&s_prologue[fd], p, __ATOMIC_ACQ_REL));
}

/* 0 when nothing is owed (any more), -1 with errno when the send failed or would block (the guest's send fails the same) */
static int prologue_flush(int fd, int flags) {
    if ((!hos_plugin_socket_on() && !hos_online_real()) || fd < 0 || fd >= PROLOGUE_FDS) return 0;
    Prologue *p = __atomic_exchange_n(&s_prologue[fd], NULL, __ATOMIC_ACQ_REL);
    if (!p) return 0;
    while (p->off < p->len) {
        ssize_t n = send(fd, p->data + p->off, p->len - p->off, flags | MSG_NOSIGNAL);
        if (n <= 0) {
            const int e = n < 0 ? errno : EAGAIN;
            Prologue *none = NULL;
            if (!__atomic_compare_exchange_n(&s_prologue[fd], &none, p, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) free(p);
            errno = e;
            return -1;
        }
        p->off += (uint32_t)n;
    }
    hos_log("net: %s prologue sent on fd=%d (%u bytes)", hos_plugin_socket_on() ? "plugin" : "online", fd, p->len);
    free(p);
    return 0;
}

int nn_socket_prologue(int fd) {
    for (int waits = 0;; waits++) {
        if (prologue_flush(fd, 0) == 0) return 0;
        if (errno != EAGAIN || waits >= 50) return -1;
        struct pollfd w = {fd, POLLOUT, 0};
        poll(&w, 1, 100);
    }
}

/* a change the plugin made is logged once per (op, socket, from, to, verdict): peer traffic repeats the same few */
static int plugin_change_new(uint32_t op, int fd, const uint8_t ip0[4], uint16_t port0, const uint8_t ip[4],
                             uint16_t port, int r) {
    static uint64_t seen[512];
    const uint8_t k[16] = {(uint8_t)op, (uint8_t)r, (uint8_t)fd, (uint8_t)(fd >> 8), ip0[0], ip0[1], ip0[2], ip0[3],
                           (uint8_t)port0, (uint8_t)(port0 >> 8), ip[0], ip[1], ip[2], ip[3], (uint8_t)port, (uint8_t)(port >> 8)};
    uint64_t h = 1469598103934665603ULL;
    for (int i = 0; i < 16; i++) h = (h ^ k[i]) * 1099511628211ULL;
    h |= 1;
    return __atomic_exchange_n(&seen[h % 512], h, __ATOMIC_RELAXED) != h;
}

/* the plugin's verdict on a guest address (ip in network order, port in host order, both rewritten in place) */
static int plugin_addr(uint32_t op, int fd, uint8_t ip[4], uint16_t *port) {
    if (!hos_plugin_socket_on()) return LICHII_SOCKET_CONTINUE;
    const uint8_t ip0[4] = {ip[0], ip[1], ip[2], ip[3]};
    const uint16_t port0 = *port;
    const int stream = sock_stream(fd);
    uint8_t pro[LICHII_SOCKET_PROLOGUE_MAX];
    uint32_t npro = 0;
    const int want_pro = op == LICHII_SOCKET_CONNECT && stream;
    const int r = hos_plugin_socket(op, (uint64_t)fd, stream, ip, port, want_pro ? pro : NULL, want_pro ? &npro : NULL);
    if ((r != LICHII_SOCKET_CONTINUE || memcmp(ip, ip0, 4) || *port != port0 || npro) &&
        plugin_change_new(op, fd, ip0, port0, ip, *port, r))
        hos_log("net: plugin %s fd=%d %u.%u.%u.%u:%u -> %s %u.%u.%u.%u:%u%s", plugin_op_name[op < 8 ? op : 0], fd, ip0[0],
                ip0[1], ip0[2], ip0[3], port0, r == LICHII_SOCKET_DROP ? "drop" : r == LICHII_SOCKET_REFUSE ? "refuse" : "go",
                ip[0], ip[1], ip[2], ip[3], *port, npro ? " + prologue" : "");
    if (want_pro && r == LICHII_SOCKET_CONTINUE) {
        if (npro) prologue_set(fd, pro, npro);
        else prologue_drop(fd);
    }
    return r;
}

/* where a guest address goes on the host: the plugin's verdict (CONNECT / BIND / SEND_TO), then the forcing or clamp */
static int route_addr(uint32_t op, int fd, const uint8_t *gsa, struct sockaddr_in *dst) {
    uint8_t ip[4] = {gsa[4], gsa[5], gsa[6], gsa[7]};
    uint16_t port_be;
    memcpy(&port_be, gsa + 2, 2);
    uint16_t port = ntohs(port_be);
    const int r = plugin_addr(op, fd, ip, &port);
    const int mode = hos_plugin_net_mode();
    if (op == LICHII_SOCKET_BIND && mode != HOS_NET_REAL && hos_loopback_ip_on() &&
        (mode == HOS_NET_FORCE || ip[0] != 127)) {   /* (HOS_LOOPBACK_IP: this game's own address) */
        const uint32_t me = hos_loopback_ip();
        memcpy(ip, &me, 4);
    } else if (mode == HOS_NET_FORCE || (mode == HOS_NET_CLAMP && ip[0] != 127)) {
        ip[0] = 127, ip[1] = 0, ip[2] = 0, ip[3] = 1;
    }
    if (op == LICHII_SOCKET_CONNECT && port == 443 && hos_online_real() && sock_stream(fd)) {
        char pre[64];
        const size_t n = hos_online_preface(pre, sizeof pre);
        hos_online_door(ip, &port);
        if (n) prologue_set(fd, (const uint8_t *)pre, (uint32_t)n);
        else prologue_drop(fd);
    } else if (mode != HOS_NET_REAL && op != LICHII_SOCKET_BIND && port == 443) {
        port = (uint16_t)hos_frontdoor_port();
    }
    memset(dst, 0, sizeof *dst);
    dst->sin_family = AF_INET;
    memcpy(&dst->sin_addr.s_addr, ip, 4);
    dst->sin_port = htons(port);
    return r;
}

/* Rule K: no wildcard socket in the game. Outside REAL mode a socket about to connect or send while still unbound is
   bound first to this game's loopback address (127.0.0.1, or HOS_LOOPBACK_IP), port 0: unbound, Windows (and Linux)
   would bind it to 0.0.0.0, which receives from every interface and can raise a firewall prompt. TCP to a loopback
   destination got 127.0.0.1 anyway; UDP moves from 0.0.0.0 to 127.0.0.1. The first one of each kind is logged. */
static void bind_source(int fd, const struct sockaddr_in *dst) {
    if (hos_plugin_net_mode() == HOS_NET_REAL) return;
    if (*(const uint8_t *)&dst->sin_addr.s_addr != 127) return;   /* (a front door off this PC, nn_online.c) */
    struct sockaddr_in me;
    socklen_t n = sizeof me;
    memset(&me, 0, sizeof me);
    if (getsockname(fd, (struct sockaddr *)&me, &n) == 0 && me.sin_port != 0) return;   /* (bound already) */
    struct sockaddr_in src;
    memset(&src, 0, sizeof src);
    src.sin_family = AF_INET;
    src.sin_addr.s_addr = hos_loopback_ip();
    const int r = bind(fd, (struct sockaddr *)&src, sizeof src);
    const int tcp = sock_stream(fd);
    static int said[2], failed;
    const uint8_t *a = (const uint8_t *)&src.sin_addr.s_addr;
    if (r < 0) {
        if (!__atomic_exchange_n(&failed, 1, __ATOMIC_RELAXED))
            hos_log("net: fd=%d (%s) had no address before its first send and could not be bound to %u.%u.%u.%u "
                    "(errno %d)", fd, tcp ? "tcp" : "udp", a[0], a[1], a[2], a[3], errno);
        return;
    }
    memset(&me, 0, sizeof me);
    n = sizeof me;
    getsockname(fd, (struct sockaddr *)&me, &n);
    if (!__atomic_exchange_n(&said[tcp], 1, __ATOMIC_RELAXED) || net_trace_on())
        hos_log("net: fd=%d (%s) had no address before its first connect / send: bound to %u.%u.%u.%u:%u, not the "
                "wildcard (rule K; the first %s socket, more with HOS_NET_TRACE=1)", fd, tcp ? "tcp" : "udp", a[0], a[1],
                a[2], a[3], ntohs(me.sin_port), tcp ? "tcp" : "udp");
}

/* RECEIVED / LOCAL_NAME: what the guest is told, as the plugin rewrites it (with or without AG_PLUGIN_NET) */
static void plugin_name(uint32_t op, int fd, struct sockaddr_in *sin) {
    if (!hos_plugin_socket_on() || sin->sin_family != AF_INET) return;
    uint8_t ip[4];
    memcpy(ip, &sin->sin_addr.s_addr, 4);
    uint16_t port = ntohs(sin->sin_port);
    plugin_addr(op, fd, ip, &port);
    memcpy(&sin->sin_addr.s_addr, ip, 4);
    sin->sin_port = htons(port);
}

static int map_sockopt(int glevel, int gopt, int *hlevel, int *hopt) {
    if (glevel == 0xffff) {
        *hlevel = SOL_SOCKET;
        switch (gopt) {
        case 0x0004: *hopt = SO_REUSEADDR; return 0;
        case 0x0008: *hopt = SO_KEEPALIVE; return 0;
        case 0x0020: *hopt = SO_BROADCAST; return 0;
        case 0x0080: *hopt = SO_LINGER; return 0;
        case 0x1001: *hopt = SO_SNDBUF; return 0;
        case 0x1002: *hopt = SO_RCVBUF; return 0;
        case 0x1005: *hopt = SO_SNDTIMEO; return 0;
        case 0x1006: *hopt = SO_RCVTIMEO; return 0;
        case 0x1007: *hopt = SO_ERROR; return 0;
        case 0x1008: *hopt = SO_TYPE; return 0;
        default: return -1;
        }
    } else if (glevel == 6) {
        *hlevel = IPPROTO_TCP;
        if (gopt == 1) { *hopt = TCP_NODELAY; return 0; }
        return -1;
    }
    return -1;
}

static void hle_socket_impl(Ctx *c) {
    int family = (int)ARG(0);
    int raw_type = (int)ARG(1);
    int proto = (int)ARG(2);
    long long r;
    if (!hos_force_online()) {
        set_err(ENETDOWN);
        r = -1;
    } else {
        int type = raw_type & 0xf;
        if (raw_type & ~0xf) hos_log("net: socket type high flags %#x", raw_type & ~0xf);
        if (family != 2) {
            /* EAFNOSUPPORT for INET6 (28) and the rest, as Eglantine-v31 bsd.cpp SocketImpl and lichii-v4 on a v4-only host */
            set_err(EAFNOSUPPORT);
            r = -1;
        } else if (type != 1 && type != 2) {
            set_err(EINVAL);
            r = -1;
        } else {
            int fd = socket(AF_INET, (type == 1) ? SOCK_STREAM : SOCK_DGRAM, proto);
            if (fd < 0) { set_err(errno); r = -1; }
            else r = fd;
        }
    }
    char ta[128];
    HosThread *self = hos_self();
    snprintf(ta, sizeof ta, "family=%d type=%d proto=%d lr=%#llx thread=%s", family, raw_type, proto,
             (unsigned long long)c->x[30], self ? hos_thread_name(self) : "?");
    net_tracef("socket", ta, r);
    HLE_RETURN((uint64_t)r);
}

HLE(_ZN2nn6socket6SocketENS0_6FamilyENS0_4TypeENS0_8ProtocolE) { hle_socket_impl(c); }
HLE(_ZN2nn6socket6SocketEiii) { hle_socket_impl(c); }

static void hle_connect_impl(Ctx *c) {
    int fd = (int)ARG(0);
    uint64_t gaddr = ARG(1);
    uint32_t glen = (uint32_t)ARG(2);
    char ta[96];
    long long r;
    if (!gaddr || glen < 8) {
        set_err(EINVAL);
        r = -1;
        snprintf(ta, sizeof ta, "fd=%d addr=?", fd);
    } else {
        uint8_t *p = (uint8_t *)GP(gaddr);
        uint16_t orig_port_be;
        memcpy(&orig_port_be, p + 2, 2);
        uint16_t orig_port = ntohs(orig_port_be);
        hos_log("net: connect fd=%d to %u.%u.%u.%u:%u", fd, p[4], p[5], p[6], p[7], orig_port);
        struct sockaddr_in dst;
        if (route_addr(LICHII_SOCKET_CONNECT, fd, p, &dst) == LICHII_SOCKET_REFUSE) {
            set_err(NET_UNREACH);
            r = -1;
        } else {
            bind_source(fd, &dst);
            int ret = connect(fd, (struct sockaddr *)&dst, sizeof(dst));
            if (ret < 0) { set_err(errno); r = -1; }
            else r = 0;
        }
        snprintf(ta, sizeof ta, "fd=%d addr=%u.%u.%u.%u:%u", fd, p[4], p[5], p[6], p[7], orig_port);
    }
    net_tracef("connect", ta, r);
    HLE_RETURN((uint64_t)r);
}

HLE(_ZN2nn6socket7ConnectEiPK8sockaddrj) { hle_connect_impl(c); }
HLE(_ZN2nn6socket7ConnectEiPKNS0_8SockAddrEj) { hle_connect_impl(c); }

static void hle_bind_impl(Ctx *c) {
    int fd = (int)ARG(0);
    uint64_t gaddr = ARG(1);
    uint32_t glen = (uint32_t)ARG(2);
    uint16_t port_be = 0;
    if (gaddr && glen >= 4) memcpy(&port_be, (uint8_t *)GP(gaddr) + 2, 2);
    struct sockaddr_in dst;
    uint8_t gsa[8] = {16, 2, 0, 0, 0, 0, 0, 0};
    if (gaddr && glen >= 8) memcpy(gsa, GP(gaddr), 8);
    memcpy(gsa + 2, &port_be, 2);
    route_addr(LICHII_SOCKET_BIND, fd, gsa, &dst);
    const uint8_t *bi = (const uint8_t *)&dst.sin_addr.s_addr;
    hos_log("net: bind fd=%d to %u.%u.%u.%u:%u", fd, bi[0], bi[1], bi[2], bi[3], ntohs(dst.sin_port));
    int ret = bind(fd, (struct sockaddr *)&dst, sizeof(dst));
    long long r;
    if (ret < 0) { set_err(errno); r = -1; } else r = 0;
    char ta[64];
    snprintf(ta, sizeof ta, "fd=%d port=%u", fd, ntohs(port_be));
    net_tracef("bind", ta, r);
    HLE_RETURN((uint64_t)r);
}

HLE(_ZN2nn6socket4BindEiPK8sockaddrj) { hle_bind_impl(c); }
HLE(_ZN2nn6socket4BindEiPKNS0_8SockAddrEj) { hle_bind_impl(c); }

static void hle_sendto_impl(Ctx *c) {
    int fd = (int)ARG(0);
    void *buf = GP(ARG(1));
    size_t len = (size_t)ARG(2);
    hos_commit(ARG(1), len);   /* (the kernel copies it: a page only reserved fails, nn_fs.c read_at) */
    int flags = map_msg_flags((int)ARG(3)) | MSG_NOSIGNAL;
    uint64_t gaddr = ARG(4);
    uint32_t glen = (uint32_t)ARG(5);
    ssize_t ret;
    char ta[96];
    if (gaddr && glen >= 8) {
        uint8_t *p = (uint8_t *)GP(gaddr);
        uint16_t orig_port_be;
        memcpy(&orig_port_be, p + 2, 2);
        uint16_t orig_port = ntohs(orig_port_be);
        if (net_trace_on())   /* (HOS_NET_TRACE=1 only: a match sends one datagram after another) */
            hos_log("net: sendto fd=%d to %u.%u.%u.%u:%u len=%zu", fd, p[4], p[5], p[6], p[7], orig_port, len);
        struct sockaddr_in dst;
        const int verdict = route_addr(LICHII_SOCKET_SEND_TO, fd, p, &dst);
        if (verdict == LICHII_SOCKET_DROP) ret = (ssize_t)len;
        else if (verdict == LICHII_SOCKET_REFUSE) { errno = NET_UNREACH; ret = -1; }
        else { bind_source(fd, &dst); ret = sendto(fd, buf, len, flags, (struct sockaddr *)&dst, sizeof(dst)); }
        snprintf(ta, sizeof ta, "fd=%d len=%zu flags=%d addr=%u.%u.%u.%u:%u", fd, len, flags, p[4], p[5], p[6], p[7], orig_port);
    } else {
        ret = prologue_flush(fd, flags) < 0 ? -1 : send(fd, buf, len, flags);
        snprintf(ta, sizeof ta, "fd=%d len=%zu flags=%d", fd, len, flags);
    }
    long long r;
    if (ret < 0) { set_err(errno); r = -1; } else r = (long long)ret;
    net_tracef("sendto", ta, r);
    HLE_RETURN((uint64_t)r);
}

HLE(_ZN2nn6socket6SendToEiPKvmNS0_7MsgFlagEPKNS0_8SockAddrEj) { hle_sendto_impl(c); }
HLE(_ZN2nn6socket6SendToEiPKvmiPK8sockaddrj) { hle_sendto_impl(c); }

static void hle_send_impl(Ctx *c) {
    int fd = (int)ARG(0);
    void *buf = GP(ARG(1));
    size_t len = (size_t)ARG(2);
    hos_commit(ARG(1), len);   /* (the kernel copies it: a page only reserved fails, nn_fs.c read_at) */
    int flags = map_msg_flags((int)ARG(3)) | MSG_NOSIGNAL;
    ssize_t ret = prologue_flush(fd, flags) < 0 ? -1 : send(fd, buf, len, flags);
    long long r;
    if (ret < 0) { set_err(errno); r = -1; } else r = (long long)ret;
    char ta[64];
    snprintf(ta, sizeof ta, "fd=%d len=%zu flags=%d", fd, len, flags);
    net_tracef("send", ta, r);
    HLE_RETURN((uint64_t)r);
}

HLE(_ZN2nn6socket4SendEiPKvmNS0_7MsgFlagE) { hle_send_impl(c); }
HLE(_ZN2nn6socket4SendEiPKvmi) { hle_send_impl(c); }

static void hle_write_impl(Ctx *c) {
    int fd = (int)ARG(0);
    void *buf = GP(ARG(1));
    size_t len = (size_t)ARG(2);
    hos_commit(ARG(1), len);   /* (the kernel copies it: a page only reserved fails, nn_fs.c read_at) */
    ssize_t ret;
#ifdef __APPLE__
    /* (an EventFd is a pipe here: an 8-byte write() is EventFdWrite, which a plain write() to its read end refuses) */
    if (mac_efd_is(fd)) {
        eventfd_t v;
        if (len < 8) { errno = EINVAL; ret = -1; }
        else { memcpy(&v, buf, 8); ret = eventfd_write(fd, v) < 0 ? -1 : 8; }
    } else
#endif
    ret = prologue_flush(fd, 0) < 0 ? -1 : write(fd, buf, len);
    long long r;
    if (ret < 0) { set_err(errno); r = -1; } else r = (long long)ret;
    char ta[64];
    snprintf(ta, sizeof ta, "fd=%d len=%zu", fd, len);
    net_tracef("write", ta, r);
    HLE_RETURN((uint64_t)r);
}

HLE(_ZN2nn6socket5WriteEiPKvm) { hle_write_impl(c); }

static void hle_recv_impl(Ctx *c) {
    int fd = (int)ARG(0);
    void *buf = GP(ARG(1));
    size_t len = (size_t)ARG(2);
    hos_commit(ARG(1), len);   /* (the kernel copies it: a page only reserved fails, nn_fs.c read_at) */
    int flags = map_msg_flags((int)ARG(3));
    ssize_t ret = recv(fd, buf, len, flags);
    long long r;
    if (ret < 0) { set_err(errno); r = -1; } else r = (long long)ret;
    char ta[64];
    snprintf(ta, sizeof ta, "fd=%d len=%zu flags=%d", fd, len, flags);
    net_tracef("recv", ta, r);
    HLE_RETURN((uint64_t)r);
}

HLE(_ZN2nn6socket4RecvEiPvmNS0_7MsgFlagE) { hle_recv_impl(c); }
HLE(_ZN2nn6socket4RecvEiPvmi) { hle_recv_impl(c); }

static void hle_read_impl(Ctx *c) {
    int fd = (int)ARG(0);
    void *buf = GP(ARG(1));
    size_t len = (size_t)ARG(2);
    hos_commit(ARG(1), len);   /* (the kernel copies it: a page only reserved fails, nn_fs.c read_at) */
    ssize_t ret;
#ifdef __APPLE__
    if (mac_efd_is(fd)) {
        eventfd_t v;
        if (len < 8) { errno = EINVAL; ret = -1; }
        else if (eventfd_read(fd, &v) < 0) ret = -1;
        else { memcpy(buf, &v, 8); ret = 8; }
    } else
#endif
    ret = read(fd, buf, len);
    long long r;
    if (ret < 0) { set_err(errno); r = -1; } else r = (long long)ret;
    char ta[64];
    snprintf(ta, sizeof ta, "fd=%d len=%zu", fd, len);
    net_tracef("read", ta, r);
    HLE_RETURN((uint64_t)r);
}

HLE(_ZN2nn6socket4ReadEiPvm) { hle_read_impl(c); }

static void hle_recvfrom_impl(Ctx *c) {
    int fd = (int)ARG(0);
    void *buf = GP(ARG(1));
    size_t len = (size_t)ARG(2);
    hos_commit(ARG(1), len);   /* (the kernel copies it: a page only reserved fails, nn_fs.c read_at) */
    int flags = map_msg_flags((int)ARG(3));
    uint64_t gaddr = ARG(4);
    uint64_t glen = ARG(5);
    struct sockaddr_in src;
    socklen_t slen = sizeof(src);
    ssize_t ret;
    if (gaddr) {
        ret = recvfrom(fd, buf, len, flags, (struct sockaddr *)&src, &slen);
        if (ret >= 0) {
            plugin_name(LICHII_SOCKET_RECEIVED, fd, &src);
            write_guest_sockaddr(gaddr, glen, &src);
        }
    } else {
        ret = recv(fd, buf, len, flags);
    }
    long long r;
    if (ret < 0) { set_err(errno); r = -1; } else r = (long long)ret;
    char ta[64];
    snprintf(ta, sizeof ta, "fd=%d len=%zu flags=%d", fd, len, flags);
    net_tracef("recvfrom", ta, r);
    HLE_RETURN((uint64_t)r);
}

HLE(_ZN2nn6socket8RecvFromEiPvmNS0_7MsgFlagEPNS0_8SockAddrEPj) { hle_recvfrom_impl(c); }
HLE(_ZN2nn6socket8RecvFromEiPvmiP8sockaddrPj) { hle_recvfrom_impl(c); }

static __thread struct iovec h_iovecs[1024];

static void hle_sendmsg_impl(Ctx *c) {
    int fd = (int)ARG(0);
    uint64_t gmsg = ARG(1);
    int raw_flags = (int)ARG(2);
    long long r;
    if (!gmsg) {
        set_err(EINVAL);
        r = -1;
        net_tracef("sendmsg", "msg=NULL", r);
        HLE_RETURN((uint64_t)r);
    }
    uint64_t gname = G64(gmsg + 0);
    uint32_t gnamelen = G32(gmsg + 8);
    uint64_t giov = G64(gmsg + 16);
    uint32_t giovlen = G32(gmsg + 24);
    if (giovlen > 1024) {
        set_err(EMSGSIZE);
        r = -1;
        char ta[64];
        snprintf(ta, sizeof ta, "fd=%d iov=%u > 1024", fd, giovlen);
        net_tracef("sendmsg", ta, r);
        HLE_RETURN((uint64_t)r);
    }
    size_t total_len = 0;
    for (uint32_t i = 0; i < giovlen; i++) {
        uint64_t iov_base = G64(giov + i * 16 + 0);
        uint64_t iov_len = G64(giov + i * 16 + 8);
        h_iovecs[i].iov_base = iov_base ? GP(iov_base) : NULL;
        h_iovecs[i].iov_len = (size_t)iov_len;
        total_len += (size_t)iov_len;
    }
    struct msghdr hmsg;
    memset(&hmsg, 0, sizeof(hmsg));
    hmsg.msg_iov = h_iovecs;
    hmsg.msg_iovlen = giovlen;
    struct sockaddr_in dst;
    int verdict = LICHII_SOCKET_CONTINUE;
    if (gname && gnamelen >= 8) {
        verdict = route_addr(LICHII_SOCKET_SEND_TO, fd, (const uint8_t *)GP(gname), &dst);
        hmsg.msg_name = &dst;
        hmsg.msg_namelen = sizeof(dst);
        if (verdict == LICHII_SOCKET_CONTINUE) bind_source(fd, &dst);
    }
    int flags = map_msg_flags(raw_flags) | MSG_NOSIGNAL;
    ssize_t ret;
    if (verdict == LICHII_SOCKET_DROP) ret = (ssize_t)total_len;
    else if (verdict == LICHII_SOCKET_REFUSE) { errno = NET_UNREACH; ret = -1; }
    else ret = (!hmsg.msg_name && prologue_flush(fd, flags) < 0) ? -1 : sendmsg(fd, &hmsg, flags);
    if (ret < 0) { set_err(errno); r = -1; } else r = (long long)ret;
    char ta[80];
    snprintf(ta, sizeof ta, "fd=%d iov=%u len=%zu flags=%#x", fd, giovlen, total_len, raw_flags);
    net_tracef("sendmsg", ta, r);
    HLE_RETURN((uint64_t)r);
}

static void hle_recvmsg_impl(Ctx *c) {
    int fd = (int)ARG(0);
    uint64_t gmsg = ARG(1);
    int raw_flags = (int)ARG(2);
    long long r;
    if (!gmsg) {
        set_err(EINVAL);
        r = -1;
        net_tracef("recvmsg", "msg=NULL", r);
        HLE_RETURN((uint64_t)r);
    }
    uint64_t gname = G64(gmsg + 0);
    uint32_t gnamelen = G32(gmsg + 8);
    uint64_t giov = G64(gmsg + 16);
    uint32_t giovlen = G32(gmsg + 24);
    if (giovlen > 1024) {
        set_err(EMSGSIZE);
        r = -1;
        char ta[64];
        snprintf(ta, sizeof ta, "fd=%d iov=%u > 1024", fd, giovlen);
        net_tracef("recvmsg", ta, r);
        HLE_RETURN((uint64_t)r);
    }
    size_t total_len = 0;
    for (uint32_t i = 0; i < giovlen; i++) {
        uint64_t iov_base = G64(giov + i * 16 + 0);
        uint64_t iov_len = G64(giov + i * 16 + 8);
        h_iovecs[i].iov_base = iov_base ? GP(iov_base) : NULL;
        h_iovecs[i].iov_len = (size_t)iov_len;
        total_len += (size_t)iov_len;
    }
    struct msghdr hmsg;
    memset(&hmsg, 0, sizeof(hmsg));
    hmsg.msg_iov = h_iovecs;
    hmsg.msg_iovlen = giovlen;
    struct sockaddr_in src;
    memset(&src, 0, sizeof(src));
    if (gname) {
        hmsg.msg_name = &src;
        hmsg.msg_namelen = sizeof(src);
    }
    int flags = map_msg_flags(raw_flags);
    ssize_t ret = recvmsg(fd, &hmsg, flags);
    if (ret < 0) {
        set_err(errno);
        r = -1;
    } else {
        r = (long long)ret;
        G32(gmsg + 40) = 0;
        if (gname) {
            plugin_name(LICHII_SOCKET_RECEIVED, fd, &src);
            write_guest_sockaddr(gname, gmsg + 8, &src);
        }
        else G32(gmsg + 8) = 0;
        int out_flags = 0;
        if (hmsg.msg_flags & MSG_TRUNC) out_flags |= 0x20;
        if (hmsg.msg_flags & MSG_CTRUNC) out_flags |= 0x40;
        G32(gmsg + 44) = (uint32_t)out_flags;
    }
    char ta[80];
    snprintf(ta, sizeof ta, "fd=%d iov=%u len=%zu flags=%#x", fd, giovlen, total_len, raw_flags);
    net_tracef("recvmsg", ta, r);
    HLE_RETURN((uint64_t)r);
}

static void hle_listen_impl(Ctx *c) {
    int fd = (int)ARG(0);
    int backlog = (int)ARG(1);
    int ret = listen(fd, backlog);
    long long r;
    if (ret < 0) { set_err(errno); r = -1; } else r = 0;
    char ta[64];
    snprintf(ta, sizeof ta, "fd=%d backlog=%d", fd, backlog);
    net_tracef("listen", ta, r);
    HLE_RETURN((uint64_t)r);
}

HLE(_ZN2nn6socket6ListenEii) { hle_listen_impl(c); }

static void hle_accept_impl(Ctx *c) {
    int fd = (int)ARG(0);
    uint64_t gaddr = ARG(1);
    uint64_t glen = ARG(2);
    struct sockaddr_in cli;
    socklen_t clen = sizeof(cli);
    int cfd = accept(fd, gaddr ? (struct sockaddr *)&cli : NULL, gaddr ? &clen : NULL);
    long long r;
    if (cfd < 0) { set_err(errno); r = -1; }
    else { if (gaddr) write_guest_sockaddr(gaddr, glen, &cli); r = cfd; }
    char ta[32];
    snprintf(ta, sizeof ta, "fd=%d", fd);
    net_tracef("accept", ta, r);
    HLE_RETURN((uint64_t)r);
}

HLE(_ZN2nn6socket6AcceptEiP8sockaddrPj) { hle_accept_impl(c); }
HLE(_ZN2nn6socket6AcceptEiPNS0_8SockAddrEPj) { hle_accept_impl(c); }

static void hle_shutdown_impl(Ctx *c) {
    int fd = (int)ARG(0);
    int how = (int)ARG(1);
    int ret = shutdown(fd, how);
    long long r;
    if (ret < 0) { set_err(errno); r = -1; } else r = 0;
    char ta[64];
    snprintf(ta, sizeof ta, "fd=%d how=%d", fd, how);
    net_tracef("shutdown", ta, r);
    HLE_RETURN((uint64_t)r);
}

HLE(_ZN2nn6socket8ShutdownEiNS0_14ShutdownMethodE) { hle_shutdown_impl(c); }
HLE(_ZN2nn6socket8ShutdownEii) { hle_shutdown_impl(c); }

static void hle_close_impl(Ctx *c) {
    int fd = (int)ARG(0);
    if (hos_plugin_socket_on()) {
        hos_plugin_socket(LICHII_SOCKET_CLOSE, (uint64_t)fd, sock_stream(fd), NULL, NULL, NULL, NULL);
    }
    prologue_drop(fd);
#ifdef __APPLE__
    mac_efd_close(fd);
#endif
    int ret = close(fd);
    long long r;
    if (ret < 0) { set_err(errno); r = -1; } else r = 0;
    char ta[32];
    snprintf(ta, sizeof ta, "fd=%d", fd);
    net_tracef("close", ta, r);
    HLE_RETURN((uint64_t)r);
}

HLE(_ZN2nn6socket5CloseEi) { hle_close_impl(c); }

/* host/nn_ssl.c: bytes of a TLS connection already decrypted and buffered in the host, so a poll/select on
   its socket reports the connection readable even though the kernel socket has nothing left */
int nn_ssl_pending(int fd);

static void hle_poll_impl(Ctx *c) {
    uint64_t gfds = ARG(0);
    nfds_t nfds = (nfds_t)ARG(1);
    int timeout = (int)ARG(2);
    if (nfds > 256) nfds = 256;
    struct pollfd pfds[256];
    if (gfds && nfds > 0) memcpy(pfds, GP(gfds), nfds * sizeof(struct pollfd));
    int ret = poll(pfds, nfds, timeout);
    long long r;
    if (ret >= 0 && gfds && nfds > 0) {
        /* a TLS connection whose plaintext the host already holds is readable for the guest */
        for (nfds_t i = 0; i < nfds; i++)
            if ((pfds[i].events & POLLIN) && !(pfds[i].revents & (POLLIN | POLLHUP | POLLERR | POLLNVAL)) &&
                nn_ssl_pending(pfds[i].fd) > 0) {
                pfds[i].revents |= POLLIN;
                ret++;
            }
    }
    if (ret < 0) { set_err(errno); r = -1; } else r = ret;
    if (net_trace_on()) {
        static uint32_t poll_calls = 0;
        uint32_t n = __atomic_add_fetch(&poll_calls, 1, __ATOMIC_RELAXED);
        if (n <= 40 || r != 0) {
            char ta[64];
            snprintf(ta, sizeof ta, "nfds=%zu timeout=%d", (size_t)nfds, timeout);
            net_tracef("poll", ta, r);
        }
    }
    if (ret < 0) HLE_RETURN((uint64_t)-1);
    if (gfds && nfds > 0) {
        struct pollfd *gp = (struct pollfd *)GP(gfds);
        for (nfds_t i = 0; i < nfds; i++) gp[i].revents = pfds[i].revents;
    }
    HLE_RETURN((uint64_t)r);
}

HLE(_ZN2nn6socket4PollEP6pollfdmi) { hle_poll_impl(c); }
HLE(_ZN2nn6socket4PollEPNS0_6PollFdEmi) { hle_poll_impl(c); }

static void hle_select_impl(Ctx *c) {
    int nfds = (int)ARG(0);
    uint64_t r_addr = ARG(1);
    uint64_t w_addr = ARG(2);
    uint64_t e_addr = ARG(3);
    uint64_t tv_addr = ARG(4);
    fd_set rfds, wfds, efds;
    if (r_addr) memcpy(&rfds, GP(r_addr), 128);
    if (w_addr) memcpy(&wfds, GP(w_addr), 128);
    if (e_addr) memcpy(&efds, GP(e_addr), 128);
    struct timeval tv, *ptv = NULL;
    if (tv_addr) {
        tv.tv_sec = (time_t)G64(tv_addr);
        tv.tv_usec = (suseconds_t)G64(tv_addr + 8);
        ptv = &tv;
    }
    int ret = select(nfds, r_addr ? &rfds : NULL, w_addr ? &wfds : NULL, e_addr ? &efds : NULL, ptv);
    long long r;
    if (ret >= 0 && r_addr) {
        /* same as poll: plaintext buffered by the host makes the fd readable */
        const int lim = nfds < 1024 ? nfds : 1024;
        for (int i = 0; i < lim; i++)
            if (!FD_ISSET(i, &rfds) && nn_ssl_pending(i) > 0) {
                FD_SET(i, &rfds);
                ret++;
            }
    }
    if (ret < 0) { set_err(errno); r = -1; }
    else {
        if (r_addr) memcpy(GP(r_addr), &rfds, 128);
        if (w_addr) memcpy(GP(w_addr), &wfds, 128);
        if (e_addr) memcpy(GP(e_addr), &efds, 128);
        r = ret;
    }
    char ta[64];
    snprintf(ta, sizeof ta, "nfds=%d timeout=%s", nfds, tv_addr ? "set" : "null");
    net_tracef("select", ta, r);
    HLE_RETURN((uint64_t)r);
}

HLE(_ZN2nn6socket6SelectEiPNS0_5FdSetES2_S2_PNS0_7TimeValE) { hle_select_impl(c); }

static void hle_getsockopt_impl(Ctx *c) {
    int fd = (int)ARG(0);
    int level = (int)ARG(1);
    int opt = (int)ARG(2);
    uint64_t val = ARG(3);
    uint64_t optlen = ARG(4);
    long long r;
    if (level == 0xffff && opt == 0x1007) {
        int err = 0;
        socklen_t slen = sizeof(err);
        if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &slen) < 0) {
            set_err(errno);
            r = -1;
        } else {
            if (val && optlen && G32(optlen) >= sizeof(int)) {
                G32(val) = guest_errno(err);
                G32(optlen) = sizeof(int);
            }
            r = 0;
        }
    } else {
        int hlevel, hopt;
        if (map_sockopt(level, opt, &hlevel, &hopt) < 0) {
            hos_log("net: unknown getsockopt level=%#x opt=%#x", level, opt);
            r = 0;
        } else {
            socklen_t slen = optlen ? G32(optlen) : 0;
            int ret = getsockopt(fd, hlevel, hopt, GP(val), &slen);
            if (ret < 0) { set_err(errno); r = -1; }
            else { if (optlen) G32(optlen) = slen; r = 0; }
        }
    }
    char ta[64];
    snprintf(ta, sizeof ta, "fd=%d level=%d opt=%d", fd, level, opt);
    net_tracef("getsockopt", ta, r);
    HLE_RETURN((uint64_t)r);
}

HLE(_ZN2nn6socket10GetSockOptEiiiPvPj) { hle_getsockopt_impl(c); }

static void hle_setsockopt_impl(Ctx *c) {
    int fd = (int)ARG(0);
    int level = (int)ARG(1);
    int opt = (int)ARG(2);
    uint64_t val = ARG(3);
    uint32_t optlen = (uint32_t)ARG(4);
    int hlevel, hopt;
    long long r;
    if (map_sockopt(level, opt, &hlevel, &hopt) < 0) {
        hos_log("net: unknown setsockopt level=%#x opt=%#x", level, opt);
        r = 0;
    } else {
        int ret = setsockopt(fd, hlevel, hopt, GP(val), (socklen_t)optlen);
        if (ret < 0) { set_err(errno); r = -1; } else r = 0;
    }
    char ta[80];
    snprintf(ta, sizeof ta, "fd=%d level=%d opt=%d len=%u", fd, level, opt, optlen);
    net_tracef("setsockopt", ta, r);
    HLE_RETURN((uint64_t)r);
}

HLE(_ZN2nn6socket10SetSockOptEiNS0_5LevelENS0_6OptionEPKvj) { hle_setsockopt_impl(c); }
HLE(_ZN2nn6socket10SetSockOptEiiiPKvj) { hle_setsockopt_impl(c); }

static void hle_getsockname_impl(Ctx *c) {
    int fd = (int)ARG(0);
    uint64_t gaddr = ARG(1);
    uint64_t glen = ARG(2);
    struct sockaddr_in sin;
    socklen_t slen = sizeof(sin);
    int ret = getsockname(fd, (struct sockaddr *)&sin, &slen);
    long long r;
    if (ret < 0) { set_err(errno); r = -1; }
    else { plugin_name(LICHII_SOCKET_LOCAL_NAME, fd, &sin); write_guest_sockaddr(gaddr, glen, &sin); r = 0; }
    char ta[32];
    snprintf(ta, sizeof ta, "fd=%d", fd);
    net_tracef("getsockname", ta, r);
    HLE_RETURN((uint64_t)r);
}

HLE(_ZN2nn6socket11GetSockNameEiP8sockaddrPj) { hle_getsockname_impl(c); }
HLE(_ZN2nn6socket11GetSockNameEiPNS0_8SockAddrEPj) { hle_getsockname_impl(c); }

static void hle_getpeername_impl(Ctx *c) {
    int fd = (int)ARG(0);
    uint64_t gaddr = ARG(1);
    uint64_t glen = ARG(2);
    struct sockaddr_in sin;
    socklen_t slen = sizeof(sin);
    int ret = getpeername(fd, (struct sockaddr *)&sin, &slen);
    long long r;
    if (ret < 0) { set_err(errno); r = -1; }
    else { plugin_name(LICHII_SOCKET_RECEIVED, fd, &sin); write_guest_sockaddr(gaddr, glen, &sin); r = 0; }
    char ta[32];
    snprintf(ta, sizeof ta, "fd=%d", fd);
    net_tracef("getpeername", ta, r);
    HLE_RETURN((uint64_t)r);
}

HLE(_ZN2nn6socket11GetPeerNameEiP8sockaddrPj) { hle_getpeername_impl(c); }

static void hle_fcntl_impl(Ctx *c) {
    int fd = (int)ARG(0);
    int cmd = (int)ARG(1);
    long long r;
    if (cmd == 3) {
        int flags = fcntl(fd, F_GETFL);
        if (flags < 0) { set_err(errno); r = -1; }
        else {
            int gflags = 0;
            if (flags & O_NONBLOCK) gflags |= 0x800;
            r = gflags;
        }
    } else if (cmd == 4) {
        int gflags = (int)ARG(2);
        int flags = 0;
        /* Guest libc uses 0x800 for O_NONBLOCK; nn::socket enum uses 0x4. */
        if ((gflags & 0x4) || (gflags & 0x800)) flags |= O_NONBLOCK;
        int ret = fcntl(fd, F_SETFL, flags);
        if (ret < 0) { set_err(errno); r = -1; } else r = 0;
    } else {
        hos_log("net: fcntl unknown cmd %d", cmd);
        r = 0;
    }
    char ta[80];
    snprintf(ta, sizeof ta, "fd=%d cmd=%d arg=%lld", fd, cmd, (long long)ARG(2));
    net_tracef("fcntl", ta, r);
    HLE_RETURN((uint64_t)r);
}

HLE(_ZN2nn6socket5FcntlEiNS0_12FcntlCommandEz) { hle_fcntl_impl(c); }

static void hle_getaddrinfo_impl(Ctx *c, const char *tag) {
    uint64_t node_ptr = ARG(0);
    uint64_t serv_ptr = ARG(1);
    uint64_t hints_ptr = ARG(2);
    uint64_t res_ptr = ARG(3);
    const char *node = node_ptr ? (const char *)GP(node_ptr) : NULL;
    const char *serv = serv_ptr ? (const char *)GP(serv_ptr) : NULL;
    hos_log("net: %s \"%s\" port \"%s\"", tag, node ? node : "(null)", serv ? serv : "(null)");
    int socktype = 1;
    if (hints_ptr) {
        int st = (int)G32(hints_ptr + 8);
        if (st) socktype = st;
    }
    uint16_t port = 0;
    if (serv) {
        int p = atoi(serv);
        if (p > 0) port = (uint16_t)p;
        else if (!strcmp(serv, "https")) port = 443;
        else if (!strcmp(serv, "http")) port = 80;
    }
    uint64_t ai = hos_sys_alloc(64, 16);
    uint64_t sa = ai + 48;
    G32(ai + 0) = 0;
    G32(ai + 4) = 2;
    G32(ai + 8) = socktype;
    G32(ai + 12) = 0;
    G32(ai + 16) = 16;
    G64(ai + 24) = 0;
    G64(ai + 32) = sa;
    G64(ai + 40) = 0;
    uint8_t *p = (uint8_t *)GP(sa);
    p[0] = 16;
    p[1] = 2;
    uint16_t port_be = htons(port);
    memcpy(p + 2, &port_be, 2);
    uint32_t addr_be = htonl(INADDR_LOOPBACK);
    memcpy(p + 4, &addr_be, 4);
    memset(p + 8, 0, 8);
    if (res_ptr) G64(res_ptr) = ai;
    char ta[256];
    snprintf(ta, sizeof ta, "node=%s serv=%s", node ? node : "(null)", serv ? serv : "(null)");
    net_tracef(tag, ta, 0);
    HLE_RETURN(0);
}

HLE(_ZN2nn6socket11GetAddrInfoEPKcS2_PK8addrinfoPPS3_) { hle_getaddrinfo_impl(c, "resolve"); }
HLE(_ZN2nn6socket11GetAddrInfoEPKcS2_PKNS0_8AddrInfoEPPS3_) { hle_getaddrinfo_impl(c, "resolve"); }

HLE(_ZN2nn6socket12FreeAddrInfoEP8addrinfo) { net_tracep("FreeAddrInfo", (unsigned long long)ARG(0), 0); HLE_RETURN(0); }
HLE(_ZN2nn6socket12FreeAddrInfoEPNS0_8AddrInfoE) { net_tracep("FreeAddrInfo", (unsigned long long)ARG(0), 0); HLE_RETURN(0); }
/* C-ABI wrappers the game also imports; same addrinfo layout as the C++ overloads above */
HLE(nnsocketGetAddrInfo) { hle_getaddrinfo_impl(c, "resolve"); }
/* (afterglow step 60) the Options variant the resolver worker uses: same (node, serv, hints, res) in x0-x3, options/count in x4/x5 ignored */
HLE(nnsocketGetAddrInfoWithOptions) { hle_getaddrinfo_impl(c, "resolve(opts)"); }
HLE(nnsocketFreeAddrInfo) { net_tracep("nnsocketFreeAddrInfo", (unsigned long long)ARG(0), 0); HLE_RETURN(0); }

/* (afterglow diag, step 59) the errno word the guest reads back, and from which thread */
static void log_lasterrno(const char *who, int v) {
    static int n;
    if (n++ < 40) hos_log("diag: %s -> %d thread %s", who, v, hos_thread_name(hos_self()));
}

HLE(_ZN2nn6socket12GetLastErrnoEv) { log_lasterrno("GetLastErrno", last_errno); HLE_RETURN((uint64_t)last_errno); }
HLE(_ZN2nn6socket12GetLastErrorEv) { log_lasterrno("GetLastError", last_errno); HLE_RETURN((uint64_t)last_errno); }

HLE(_ZN2nn6socket9InetHtonlEj) { HLE_RETURN((uint64_t)htonl((uint32_t)ARG(0))); }
HLE(_ZN2nn6socket9InetHtonsEt) { HLE_RETURN((uint64_t)htons((uint16_t)ARG(0))); }
HLE(_ZN2nn6socket9InetNtohlEj) { HLE_RETURN((uint64_t)ntohl((uint32_t)ARG(0))); }
HLE(_ZN2nn6socket9InetNtohsEt) { HLE_RETURN((uint64_t)ntohs((uint16_t)ARG(0))); }

HLE(_ZN2nn6socket8InetAtonEPKcPNS0_6InAddrE) {
    const char *cp = (const char *)GP(ARG(0));
    uint64_t pin = ARG(1);
    struct in_addr addr;
    int ret = inet_aton(cp, &addr);
    if (ret && pin) memcpy(GP(pin), &addr.s_addr, 4);
    HLE_RETURN((uint64_t)ret);
}

HLE(_ZN2nn6socket8InetNtoaENS0_6InAddrE) {
    static uint64_t sbuf = 0;
    if (!sbuf) sbuf = hos_sys_alloc(32, 8);
    struct in_addr addr;
    addr.s_addr = (uint32_t)ARG(0);
    const char *str = inet_ntoa(addr);
    strncpy((char *)GP(sbuf), str ? str : "", 32);
    HLE_RETURN(sbuf);
}

static void hle_inetntop_impl(Ctx *c) {
    int af = (int)ARG(0);
    uint64_t src = ARG(1);
    uint64_t dst = ARG(2);
    socklen_t size = (socklen_t)ARG(3);
    if (af == 2) {
        const char *ret = inet_ntop(AF_INET, GP(src), (char *)GP(dst), size);
        HLE_RETURN(ret ? dst : 0);
    }
    HLE_RETURN(0);
}

HLE(_ZN2nn6socket8InetNtopENS0_6FamilyEPKvPcj) { hle_inetntop_impl(c); }
HLE(_ZN2nn6socket8InetNtopEiPKvPcj) { hle_inetntop_impl(c); }

HLE(_ZN2nn6socket8InetPtonEiPKcPv) {
    int af = (int)ARG(0);
    const char *src = (const char *)GP(ARG(1));
    uint64_t dst = ARG(2);
    if (af == 2) {
        int ret = inet_pton(AF_INET, src, GP(dst));
        HLE_RETURN((uint64_t)ret);
    }
    HLE_RETURN(0);
}

static void hle_eventfd_impl(Ctx *c) {
    unsigned int initval = (unsigned int)ARG(0);
    int gflags = (int)ARG(1);
    int flags = 0;
    if (gflags & 0x01) flags |= EFD_SEMAPHORE;
    if (gflags & 0x04) flags |= EFD_NONBLOCK;
    int fd = eventfd(initval, flags);
    long long r;
    if (fd < 0) { set_err(errno); r = -1; } else r = fd;
    char ta[64];
    snprintf(ta, sizeof ta, "initval=%u flags=%d", initval, gflags);
    net_tracef("EventFd", ta, r);
    HLE_RETURN((uint64_t)r);
}

HLE(_ZN2nn6socket7EventFdEmNS0_12EventFdFlagsE) { hle_eventfd_impl(c); }

static void hle_eventfdread_impl(Ctx *c) {
    int fd = (int)ARG(0);
    uint64_t pval = ARG(1);
    uint64_t val = 0;
    ssize_t ret = eventfd_read(fd, &val);
    long long r;
    if (ret < 0) { set_err(errno); r = -1; }
    else { if (pval) G64(pval) = val; r = 0; }
    char ta[32];
    snprintf(ta, sizeof ta, "fd=%d", fd);
    net_tracef("EventFdRead", ta, r);
    HLE_RETURN((uint64_t)r);
}

HLE(_ZN2nn6socket11EventFdReadEiPm) { hle_eventfdread_impl(c); }

static void hle_eventfdwrite_impl(Ctx *c) {
    int fd = (int)ARG(0);
    uint64_t val = ARG(1);
    int ret = eventfd_write(fd, val);
    long long r;
    if (ret < 0) { set_err(errno); r = -1; } else r = 0;
    char ta[64];
    snprintf(ta, sizeof ta, "fd=%d val=%llu", fd, (unsigned long long)val);
    net_tracef("EventFdWrite", ta, r);
    HLE_RETURN((uint64_t)r);
}

HLE(_ZN2nn6socket12EventFdWriteEim) { hle_eventfdwrite_impl(c); }

/* Guest __errno_location at 0x8a79f220 from image.json / PLT import. */
static void set_guest_errno(Ctx *c, int err) {
    A64Fn fn = a64_lookup(0x8a79f220);
    if (!fn) return;
    uint64_t saved_x[32];
    memcpy(saved_x, c->x, sizeof(saved_x));
    uint8_t n = c->n, z = c->z, cv = c->c, v = c->v;
    fn(c);
    uint64_t ptr = c->x[0];
    if (ptr) G32(ptr) = (uint32_t)err;
    memcpy(c->x, saved_x, sizeof(saved_x));
    c->n = n; c->z = z; c->c = cv; c->v = v;
}

static void check_guest_errno(Ctx *c) {
    if ((int64_t)c->x[0] == -1 || (int32_t)c->x[0] == -1) {
        /* the guest libc is newlib: its errno numbers are the Linux ones (guest_errno: macOS's differ) */
        set_guest_errno(c, guest_errno(last_host_errno));
        if (net_trace_on()) hos_log("net: trace gerrno=%d", guest_errno(last_host_errno));
    }
}

/* C-ABI wrappers: the nnsocket* imports take the same arguments as the int overloads above */
HLE(nnsocketSocket) { hle_socket_impl(c); check_guest_errno(c); }
HLE(nnsocketConnect) { hle_connect_impl(c); check_guest_errno(c); }
HLE(nnsocketBind) { hle_bind_impl(c); check_guest_errno(c); }
HLE(nnsocketListen) { hle_listen_impl(c); check_guest_errno(c); }
HLE(nnsocketAccept) { hle_accept_impl(c); check_guest_errno(c); }
HLE(nnsocketSend) { hle_send_impl(c); check_guest_errno(c); }
HLE(nnsocketSendTo) { hle_sendto_impl(c); check_guest_errno(c); }
HLE(nnsocketSendMsg) { hle_sendmsg_impl(c); check_guest_errno(c); }
HLE(nnsocketRecv) { hle_recv_impl(c); check_guest_errno(c); }
HLE(nnsocketRecvFrom) { hle_recvfrom_impl(c); check_guest_errno(c); }
HLE(nnsocketRecvMsg) { hle_recvmsg_impl(c); check_guest_errno(c); }
HLE(nnsocketRead) { hle_read_impl(c); check_guest_errno(c); }
HLE(nnsocketWrite) { hle_write_impl(c); check_guest_errno(c); }
HLE(nnsocketClose) { hle_close_impl(c); check_guest_errno(c); }
HLE(nnsocketShutdown) { hle_shutdown_impl(c); check_guest_errno(c); }
HLE(nnsocketPoll) { hle_poll_impl(c); check_guest_errno(c); }
HLE(nnsocketSelect) { hle_select_impl(c); check_guest_errno(c); }
HLE(nnsocketGetSockOpt) { hle_getsockopt_impl(c); check_guest_errno(c); }
HLE(nnsocketSetSockOpt) { hle_setsockopt_impl(c); check_guest_errno(c); }
HLE(nnsocketGetSockName) { hle_getsockname_impl(c); check_guest_errno(c); }
HLE(nnsocketGetPeerName) { hle_getpeername_impl(c); check_guest_errno(c); }
HLE(nnsocketFcntl) { hle_fcntl_impl(c); check_guest_errno(c); }
HLE(nnsocketEventFd) { hle_eventfd_impl(c); check_guest_errno(c); }
HLE(nnsocketEventFdRead) { hle_eventfdread_impl(c); check_guest_errno(c); }
HLE(nnsocketEventFdWrite) { hle_eventfdwrite_impl(c); check_guest_errno(c); }
HLE(nnsocketGetLastErrno) { log_lasterrno("nnsocketGetLastErrno", last_errno); HLE_RETURN((uint64_t)last_errno); }
HLE(nnsocketSetLastErrno) { last_errno = (int)ARG(0); HLE_RETURN(0); }
/* FreeBSD routing-socket interface list for sysctl {CTL_NET(4), PF_ROUTE(17), 0, 0, NET_RT_IFLIST(3)/IFLISTL(5), 0}:
   libwebrtc (nn.npln.Socket) enumerates interfaces every 2 s via nn::socket::detail::Sysctl and drops ICE/QUIC if
   the console's own interface is missing. */
static size_t build_sysctl_iflist(uint8_t *out, size_t cap) {
    uint32_t ip_be = htonl(INADDR_LOOPBACK);
    if (hos_plugin_socket_on()) {
        uint8_t ip4[4] = {127, 0, 0, 1};
        uint16_t port = 0;
        hos_plugin_socket(LICHII_SOCKET_OWN_ADDRESS, 0, 0, ip4, &port, NULL, NULL);
        memcpy(&ip_be, ip4, 4);
    }
    const uint32_t ip = ntohl(ip_be);
    const uint32_t mask = 0xFFFFFF00u;
    const size_t HEADER = 24, IF_DATA = 152, HDR_LEN = HEADER + IF_DATA;
    const size_t len1 = HDR_LEN + 56, len2 = HDR_LEN + 48, total = len1 + len2;
    if (!out || cap < total) return total;
    memset(out, 0, total);
    /* helper to fill if_msghdrl / ifa_msghdrl header */
    for (int k = 0; k < 2; k++) {
        uint8_t *h = out + (k == 0 ? 0 : len1);
        const uint16_t msglen = (uint16_t)(k == 0 ? len1 : len2);
        const uint8_t type = k == 0 ? 0x0e : 0x0c; /* RTM_IFINFO / RTM_NEWADDR */
        const uint32_t addrs = k == 0 ? 0x10u : (0x4u | 0x20u | 0x80u); /* RTA_IFP / RTA_NETMASK|RTA_IFA|RTA_BRD */
        const uint32_t flags = k == 0 ? (0x1u | 0x2u | 0x40u | 0x8000u) : 0u; /* IFF_UP|BROADCAST|RUNNING|MULTICAST */
        const uint16_t idx = 1, hlen = (uint16_t)HDR_LEN, doff = (uint16_t)HEADER, dlen = (uint16_t)IF_DATA;
        const uint32_t mtu = 1500;
        memcpy(h + 0, &msglen, 2);
        h[2] = 5; /* RTM_VERSION */
        h[3] = type;
        memcpy(h + 4, &addrs, 4);
        memcpy(h + 8, &flags, 4);
        memcpy(h + 12, &idx, 2);
        memcpy(h + 16, &hlen, 2);
        memcpy(h + 18, &doff, 2);
        uint8_t *d = h + HEADER;
        d[0] = 6;  /* IFT_ETHER */
        d[2] = 6;  /* ifi_addrlen */
        d[3] = 14; /* ifi_hdrlen */
        d[4] = 2;  /* LINK_STATE_UP */
        memcpy(d + 6, &dlen, 2);
        memcpy(d + 8, &mtu, 4);
    }
    /* RTM_IFINFO + sockaddr_dl "eth0" */
    uint8_t *p1 = out + HDR_LEN;
    p1[0] = 54; p1[1] = 18; /* sdl_len, AF_LINK */
    uint16_t idx1 = 1; memcpy(p1 + 2, &idx1, 2);
    p1[4] = 6; p1[5] = 4; p1[6] = 6;
    memcpy(p1 + 8, "eth0", 4);
    p1[12] = 0x02; p1[13] = 0x00;
    p1[14] = (uint8_t)(ip >> 24); p1[15] = (uint8_t)(ip >> 16);
    p1[16] = (uint8_t)(ip >> 8);  p1[17] = (uint8_t)ip;
    /* RTM_NEWADDR + sockaddr_in netmask, address, broadcast */
    uint8_t *p2 = out + len1 + HDR_LEN;
    const uint32_t vals[3] = {mask, ip, (ip & mask) | ~mask};
    for (int i = 0; i < 3; i++) {
        uint8_t *sa = p2 + 16 * i;
        sa[0] = 16; sa[1] = 2; /* sin_len, AF_INET */
        uint32_t be = htonl(vals[i]);
        memcpy(sa + 4, &be, 4);
    }
    return total;
}

static void hle_sysctl_impl(Ctx *c) {
    uint64_t name_p = ARG(0), namelen = ARG(1), oldp = ARG(2), oldlenp = ARG(3);
    uint32_t mib[8] = {0};
    size_t n = namelen < 8 ? (size_t)namelen : 8;
    if (name_p) {
        for (size_t i = 0; i < n; i++) mib[i] = G32(name_p + i * 4);
    }
    size_t old_size = (oldp && oldlenp) ? (size_t)G64(oldlenp) : 0;
    int ret = 0;
    if (n >= 6 && mib[0] == 4 && mib[1] == 17 && (mib[4] == 3 || mib[4] == 5)) {
        uint8_t buf[512];
        size_t need = build_sysctl_iflist(buf, sizeof buf);
        if (oldlenp) G64(oldlenp) = (uint64_t)need;
        if (oldp) {
            if (old_size < need) { set_err(ENOMEM); ret = -1; }
            else memcpy(GP(oldp), buf, need);
        }
        static int logged;
        if (logged++ < 4) hos_log("net: Sysctl interface list: %zu bytes (buffer %zu)", need, old_size);
    } else {
        if (oldlenp) G64(oldlenp) = 0;
    }
    HLE_RETURN((uint64_t)ret);
}

HLE(_ZN2nn6socket6detail6SysctlEPimPvPmS3_m) { hle_sysctl_impl(c); }
HLE(nnsocketSysctl) { hle_sysctl_impl(c); check_guest_errno(c); }

/* nn::socket::Fcntl(int, int, long long): the same command set as the enum overload */
HLE(_ZN2nn6socket5FcntlEiiz) { hle_fcntl_impl(c); }
