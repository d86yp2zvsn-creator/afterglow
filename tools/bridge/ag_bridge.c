/* ag_bridge: the loopback end of Afterglow's online path. duskbloods_game connects to 127.0.0.1:18443 (its forcing maps
 * 443 there); this forwards each such TCP connection, byte for byte, to our front door. TLS stays end to end (the game's
 * nn::ssl against the front door / NPLN stub), so the bridge never sees plain text.
 *
 *   ag_bridge --frontdoor HOST:PORT [--listen 127.0.0.1:18443] [--preface] [--log FILE] [--max-conns N] [--once]
 *             [--relay HOST:PORT [--relay-listen 127.0.0.1:0]] [--stdio] [--hide-address]
 *
 * --frontdoor (or AG_BRIDGE_FRONTDOOR): where the front door listens. --preface: put the console ticket line
 * "DUSKC1 <ticket>\n" (EDEN_NX2_DUSK_CONSOLE) in front of each connection; leave it off when dusk_plugin is loaded (its
 * CONNECT prologue already sends it). Listens on loopback addresses only. Logs one line per connection, never payload.
 *
 * --relay (or AG_BRIDGE_RELAY): also forward UDP: each loopback source that sends to --relay-listen gets its own socket
 * connected to the relay (dusk_plugin's GNS link with EDEN_NX2_DUSK_SHARE=net://127.0.0.1:<that port>/<room>), so the
 * game process itself never leaves loopback (H8's plugin guard stays as it is). A loopback relay is reached from
 * 127.0.0.1, never from the wildcard. Port 0 in --listen / --relay-listen = a free port, reported by --stdio.
 * --stdio (the port's launcher, tools/launcher/online_package.cpp): once listening, print one line on stdout
 * "ag_bridge ready tcp=<port> udp=<port>", then read "pid <n>" on stdin and stop when that process ends (stdin closed
 * without a pid: stop at once). --hide-address: the log names "the front door" / "the relay", never their addresses
 * (the launcher's log stays free of server addresses).
 */
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <process.h>
typedef SOCKET sock_t;
#define BAD_SOCK INVALID_SOCKET
#define close_sock closesocket
#define SHUT_WR SD_SEND
#else
#include <arpa/inet.h>
#include <errno.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <signal.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>
typedef int sock_t;
#define BAD_SOCK (-1)
#define close_sock close
#endif
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static char g_fd_host[256], g_fd_port[16], g_fd_label[300];
static char g_rl_host[256], g_rl_port[16], g_rl_label[300];
static int g_hide;
static char g_preface[48];
static size_t g_preface_len;
static FILE *g_log;
static int g_max_conns = 64;
static volatile long g_conns, g_next_id;

#ifdef _WIN32
static CRITICAL_SECTION g_log_mu;
static long atomic_add(volatile long *p, long v) { return InterlockedExchangeAdd(p, v) + v; }
#else
static pthread_mutex_t g_log_mu = PTHREAD_MUTEX_INITIALIZER;
static long atomic_add(volatile long *p, long v) { return __sync_add_and_fetch(p, v); }
#endif

static void logf_(const char *fmt, ...) {
    char line[512], stamp[32];
    time_t now = time(NULL);
    struct tm tmv;
#ifdef _WIN32
    gmtime_s(&tmv, &now);
    EnterCriticalSection(&g_log_mu);
#else
    gmtime_r(&now, &tmv);
    pthread_mutex_lock(&g_log_mu);
#endif
    strftime(stamp, sizeof stamp, "%Y-%m-%d %H:%M:%S", &tmv);
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    fprintf(stderr, "%s ag_bridge: %s\n", stamp, line);
    if (g_log) {
        fprintf(g_log, "%s ag_bridge: %s\n", stamp, line);
        fflush(g_log);
    }
#ifdef _WIN32
    LeaveCriticalSection(&g_log_mu);
#else
    pthread_mutex_unlock(&g_log_mu);
#endif
}

static int sock_err(void) {
#ifdef _WIN32
    return WSAGetLastError();
#else
    return errno;
#endif
}

/* "host:port" (host may be [v6]) -> parts; 0 on a bad value (port 0 only with allow0: a listener's free port) */
static int split_hostport_(const char *s, char *host, size_t hn, char *port, size_t pn, int allow0) {
    const char *colon;
    if (!s || !*s) return 0;
    if (*s == '[') {
        const char *end = strchr(s, ']');
        if (!end || end[1] != ':') return 0;
        snprintf(host, hn, "%.*s", (int)(end - s - 1), s + 1);
        colon = end + 1;
    } else {
        colon = strrchr(s, ':');
        if (!colon) return 0;
        snprintf(host, hn, "%.*s", (int)(colon - s), s);
    }
    snprintf(port, pn, "%s", colon + 1);
    for (const char *d = port; *d; d++)
        if (*d < '0' || *d > '9') return 0;
    return *host && *port && (atoi(port) > 0 || (allow0 && atoi(port) == 0)) && atoi(port) < 65536;
}
static int split_hostport(const char *s, char *host, size_t hn, char *port, size_t pn) {
    return split_hostport_(s, host, hn, port, pn, 0);
}

static sock_t connect_frontdoor(char *why, size_t wn) {
    struct addrinfo hints, *res = NULL, *ai;
    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    int rc = getaddrinfo(g_fd_host, g_fd_port, &hints, &res);
    if (rc != 0) {
        snprintf(why, wn, "name lookup failed (%d)", rc);
        return BAD_SOCK;
    }
    sock_t s = BAD_SOCK;
    int err = 0;
    for (ai = res; ai; ai = ai->ai_next) {
        s = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (s == BAD_SOCK) continue;
        if (connect(s, ai->ai_addr, (int)ai->ai_addrlen) == 0) break;
        err = sock_err();
        close_sock(s);
        s = BAD_SOCK;
    }
    freeaddrinfo(res);
    if (s == BAD_SOCK) snprintf(why, wn, "connect failed (error %d)", err);
    return s;
}

static int send_all(sock_t s, const char *p, size_t n) {
    while (n) {
        int k = send(s, p, (int)(n > 65536 ? 65536 : n), 0);
        if (k <= 0) return 0;
        p += k;
        n -= (size_t)k;
    }
    return 1;
}

struct conn {
    sock_t game;
    long id;
};

#ifdef _WIN32
static unsigned __stdcall conn_main(void *arg)
#else
static void *conn_main(void *arg)
#endif
{
    struct conn *c = (struct conn *)arg;
    sock_t g = c->game, f;
    long id = c->id;
    free(c);
    char why[96] = "";
    uint64_t up = 0, down = 0;
    time_t t0 = time(NULL);
    int one = 1;
    setsockopt(g, IPPROTO_TCP, TCP_NODELAY, (const char *)&one, sizeof one);
    f = connect_frontdoor(why, sizeof why);
    if (f == BAD_SOCK) {
        logf_("conn %ld: front door %s: %s; closing the game's connection", id, g_fd_label, why);
        close_sock(g);
        atomic_add(&g_conns, -1);
        return 0;
    }
    setsockopt(f, IPPROTO_TCP, TCP_NODELAY, (const char *)&one, sizeof one);
    if (g_preface_len && !send_all(f, g_preface, g_preface_len)) {
        logf_("conn %ld: preface not sent (error %d)", id, sock_err());
        goto done;
    }
    logf_("conn %ld: open to %s%s (%ld open)", id, g_fd_label, g_preface_len ? " with the console preface" : "", g_conns);
    int g_open = 1, f_open = 1;  /* still reading from the game / from the front door */
    char *buf = (char *)malloc(65536);
    if (!buf) goto done;
    while (g_open || f_open) {
        fd_set rd;
        FD_ZERO(&rd);
        if (g_open) FD_SET(g, &rd);
        if (f_open) FD_SET(f, &rd);
        int nfds = (int)((g > f ? g : f) + 1);
        struct timeval tv = {60, 0};
        int r = select(nfds, &rd, NULL, NULL, &tv);
        if (r < 0) break;
        if (r == 0) continue;
        if (g_open && FD_ISSET(g, &rd)) {
            int k = recv(g, buf, 65536, 0);
            if (k <= 0) {  /* the game closed its side: pass the half-close on */
                g_open = 0;
                shutdown(f, SHUT_WR);
            } else if (!send_all(f, buf, (size_t)k)) break;
            else up += (uint64_t)k;
        }
        if (f_open && FD_ISSET(f, &rd)) {
            int k = recv(f, buf, 65536, 0);
            if (k <= 0) {
                f_open = 0;
                shutdown(g, SHUT_WR);
            } else if (!send_all(g, buf, (size_t)k)) break;
            else down += (uint64_t)k;
        }
    }
    free(buf);
done:
    close_sock(f);
    close_sock(g);
    atomic_add(&g_conns, -1);
    logf_("conn %ld: closed after %ld s, game to front door %llu B, front door to game %llu B", id,
          (long)(time(NULL) - t0), (unsigned long long)up, (unsigned long long)down);
    return 0;
}

static int is_loopback(const struct sockaddr_storage *ss) {
    if (ss->ss_family == AF_INET) return (ntohl(((const struct sockaddr_in *)ss)->sin_addr.s_addr) >> 24) == 127;
    if (ss->ss_family == AF_INET6) return IN6_IS_ADDR_LOOPBACK(&((const struct sockaddr_in6 *)ss)->sin6_addr);
    return 0;
}

/* ---- UDP: the relay link (dusk_plugin's GNS) through loopback ---- */
#define MAX_UDP 16
#define UDP_IDLE_S 120
struct uclient {
    int used;
    long id;
    struct sockaddr_storage src;
    socklen_t srclen;
    sock_t out;
    time_t last, said;
    uint64_t up_n, up_b, down_n, down_b, said_up, said_down;
};
static struct uclient g_uc[MAX_UDP];
static sock_t g_us = BAD_SOCK;
static struct sockaddr_storage g_relay;
static socklen_t g_relay_len;
static long g_next_udp;

#ifdef _WIN32
#ifndef SIO_UDP_CONNRESET
#define SIO_UDP_CONNRESET _WSAIOW(IOC_VENDOR, 12)
#endif
#endif
static void no_connreset(sock_t s) {   /* (Windows: an ICMP "port unreachable" would fail the next recv) */
#ifdef _WIN32
    BOOL off = FALSE;
    DWORD got = 0;
    WSAIoctl(s, SIO_UDP_CONNRESET, &off, sizeof off, NULL, 0, &got, NULL, NULL);
#else
    (void)s;
#endif
}

static int same_addr(const struct sockaddr_storage *a, const struct sockaddr_storage *b) {
    if (a->ss_family != b->ss_family) return 0;
    if (a->ss_family == AF_INET) {
        const struct sockaddr_in *x = (const struct sockaddr_in *)a, *y = (const struct sockaddr_in *)b;
        return x->sin_port == y->sin_port && x->sin_addr.s_addr == y->sin_addr.s_addr;
    }
    const struct sockaddr_in6 *x = (const struct sockaddr_in6 *)a, *y = (const struct sockaddr_in6 *)b;
    return x->sin6_port == y->sin6_port && !memcmp(&x->sin6_addr, &y->sin6_addr, sizeof x->sin6_addr);
}

/* a socket connected to the relay: from 127.0.0.1 (::1) when the relay is on loopback, else from the address Windows
   routes to it (a connected probe socket names it), never the wildcard when that can be avoided */
static sock_t open_out(char *why, size_t wn) {
    sock_t o = socket(g_relay.ss_family, SOCK_DGRAM, IPPROTO_UDP);
    if (o == BAD_SOCK) {
        snprintf(why, wn, "no socket (error %d)", sock_err());
        return BAD_SOCK;
    }
    struct sockaddr_storage me;
    memset(&me, 0, sizeof me);
    socklen_t ml = g_relay.ss_family == AF_INET ? (socklen_t)sizeof(struct sockaddr_in) : (socklen_t)sizeof(struct sockaddr_in6);
    me.ss_family = g_relay.ss_family;
    if (is_loopback(&g_relay)) {
        if (me.ss_family == AF_INET) ((struct sockaddr_in *)&me)->sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        else ((struct sockaddr_in6 *)&me)->sin6_addr = in6addr_loopback;
    } else {
        sock_t probe = socket(g_relay.ss_family, SOCK_DGRAM, IPPROTO_UDP);
        socklen_t pl = sizeof me;
        if (probe == BAD_SOCK || connect(probe, (const struct sockaddr *)&g_relay, (int)g_relay_len) != 0 ||
            getsockname(probe, (struct sockaddr *)&me, &pl) != 0) {
            memset(&me, 0, sizeof me);
            me.ss_family = g_relay.ss_family;
        }
        if (probe != BAD_SOCK) close_sock(probe);
        if (me.ss_family == AF_INET) ((struct sockaddr_in *)&me)->sin_port = 0;
        else ((struct sockaddr_in6 *)&me)->sin6_port = 0;
    }
    if (bind(o, (const struct sockaddr *)&me, (int)ml) != 0 ||
        connect(o, (const struct sockaddr *)&g_relay, (int)g_relay_len) != 0) {
        snprintf(why, wn, "cannot reach it (error %d)", sock_err());
        close_sock(o);
        return BAD_SOCK;
    }
    no_connreset(o);
    return o;
}

static void udp_counts(struct uclient *c, const char *why) {
    logf_("udp %ld: %sgame to %s %llu datagrams / %llu B, %s to game %llu datagrams / %llu B", c->id, why, g_rl_label,
          (unsigned long long)c->up_n, (unsigned long long)c->up_b, g_rl_label, (unsigned long long)c->down_n,
          (unsigned long long)c->down_b);
    c->said_up = c->up_n, c->said_down = c->down_n;
}

static void udp_summary(void) {
    for (int i = 0; i < MAX_UDP; i++)
        if (g_uc[i].used) udp_counts(&g_uc[i], "at the end: ");
}

#ifdef _WIN32
static unsigned __stdcall udp_main(void *arg)
#else
static void *udp_main(void *arg)
#endif
{
    (void)arg;
    char *buf = (char *)malloc(65536);
    if (!buf) return 0;
    int full_said = 0;
    for (;;) {
        fd_set rd;
        FD_ZERO(&rd);
        FD_SET(g_us, &rd);
        sock_t top = g_us;
        for (int i = 0; i < MAX_UDP; i++)
            if (g_uc[i].used) {
                FD_SET(g_uc[i].out, &rd);
                if (g_uc[i].out > top) top = g_uc[i].out;
            }
        struct timeval tv = {5, 0};
        int r = select((int)(top + 1), &rd, NULL, NULL, &tv);
        time_t now = time(NULL);
        if (r > 0 && FD_ISSET(g_us, &rd)) {
            struct sockaddr_storage src;
            socklen_t sl = sizeof src;
            int k = recvfrom(g_us, buf, 65536, 0, (struct sockaddr *)&src, &sl);
            if (k >= 0 && is_loopback(&src)) {
                struct uclient *c = NULL, *free_slot = NULL;
                for (int i = 0; i < MAX_UDP && !c; i++) {
                    if (g_uc[i].used && same_addr(&g_uc[i].src, &src)) c = &g_uc[i];
                    else if (!g_uc[i].used && !free_slot) free_slot = &g_uc[i];
                }
                if (!c && !free_slot) {
                    if (!full_said++) logf_("udp: %d sources already; a new one is dropped", MAX_UDP);
                } else if (!c) {
                    char why[96] = "";
                    sock_t o = open_out(why, sizeof why);
                    if (o == BAD_SOCK) logf_("udp: %s %s; the datagram is dropped", g_rl_label, why);
                    else {
                        c = free_slot;
                        memset(c, 0, sizeof *c);
                        c->used = 1, c->id = atomic_add(&g_next_udp, 1), c->src = src, c->srclen = sl, c->out = o;
                        c->last = c->said = now;
                        char sport[8];
                        snprintf(sport, sizeof sport, "%u", ntohs(src.ss_family == AF_INET ? ((struct sockaddr_in *)&src)->sin_port
                                                                                          : ((struct sockaddr_in6 *)&src)->sin6_port));
                        logf_("udp %ld: a game socket (loopback port %s) to %s", c->id, sport, g_rl_label);
                    }
                }
                if (c && send(c->out, buf, k, 0) >= 0) c->up_n++, c->up_b += (uint64_t)k, c->last = now;
            }
        }
        for (int i = 0; i < MAX_UDP; i++) {
            struct uclient *c = &g_uc[i];
            if (!c->used) continue;
            if (r > 0 && FD_ISSET(c->out, &rd)) {
                int k = recv(c->out, buf, 65536, 0);
                if (k >= 0 && sendto(g_us, buf, k, 0, (const struct sockaddr *)&c->src, (int)c->srclen) >= 0)
                    c->down_n++, c->down_b += (uint64_t)k, c->last = now;
            }
            if (now - c->last > UDP_IDLE_S) {
                udp_counts(c, "idle, closed: ");
                close_sock(c->out);
                c->used = 0;
            } else if (now - c->said >= 10 && (c->up_n != c->said_up || c->down_n != c->said_down)) {
                c->said = now;
                udp_counts(c, "");
            }
        }
    }
}

static int start_thread(
#ifdef _WIN32
    unsigned(__stdcall *fn)(void *),
#else
    void *(*fn)(void *),
#endif
    void *arg) {
#ifdef _WIN32
    uintptr_t th = _beginthreadex(NULL, 0, fn, arg, 0, NULL);
    if (!th) return 0;
    CloseHandle((HANDLE)th);
    return 1;
#else
    pthread_t th;
    if (pthread_create(&th, NULL, fn, arg) != 0) return 0;
    pthread_detach(th);
    return 1;
#endif
}

/* --stdio: the launcher hands over the game's process id; the bridge lives as long as the game */
#ifdef _WIN32
static unsigned __stdcall watch_main(void *arg)
#else
static void *watch_main(void *arg)
#endif
{
    (void)arg;
    char line[64];
    unsigned long pid = 0;
    if (!fgets(line, sizeof line, stdin) || sscanf(line, "pid %lu", &pid) != 1 || !pid) {
        logf_("no game was handed over (stdin closed): stopping");
        udp_summary();
        exit(0);
    }
#ifdef _WIN32
    HANDLE h = OpenProcess(SYNCHRONIZE, FALSE, (DWORD)pid);
    if (!h) {
        logf_("the game (process %lu) cannot be watched (error %lu): stopping", pid, GetLastError());
        exit(1);
    }
    logf_("watching the game (process %lu): ag_bridge stops when it ends", pid);
    WaitForSingleObject(h, INFINITE);
#else
    logf_("watching the game (process %lu): ag_bridge stops when it ends", pid);
    while (kill((pid_t)pid, 0) == 0 || errno == EPERM) sleep(1);
#endif
    logf_("the game ended: stopping");
    udp_summary();
    exit(0);
}

static unsigned port_of(sock_t s) {
    struct sockaddr_storage a;
    socklen_t l = sizeof a;
    if (getsockname(s, (struct sockaddr *)&a, &l) != 0) return 0;
    return ntohs(a.ss_family == AF_INET ? ((struct sockaddr_in *)&a)->sin_port : ((struct sockaddr_in6 *)&a)->sin6_port);
}

static void usage(void) {
    fprintf(stderr, "usage: ag_bridge --frontdoor HOST:PORT [--listen 127.0.0.1:18443] [--preface] [--log FILE] "
                    "[--max-conns N] [--once] [--relay HOST:PORT [--relay-listen 127.0.0.1:0]] [--stdio] "
                    "[--hide-address]\n");
    exit(2);
}

int main(int argc, char **argv) {
    const char *listen_at = "127.0.0.1:18443", *frontdoor = getenv("AG_BRIDGE_FRONTDOOR"), *log_path = NULL;
    const char *relay = getenv("AG_BRIDGE_RELAY"), *relay_listen = "127.0.0.1:0";
    int want_preface = 0, once = 0, stdio_mode = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--frontdoor") && i + 1 < argc) frontdoor = argv[++i];
        else if (!strcmp(argv[i], "--relay") && i + 1 < argc) relay = argv[++i];
        else if (!strcmp(argv[i], "--relay-listen") && i + 1 < argc) relay_listen = argv[++i];
        else if (!strcmp(argv[i], "--stdio")) stdio_mode = 1;
        else if (!strcmp(argv[i], "--hide-address")) g_hide = 1;
        else if (!strcmp(argv[i], "--listen") && i + 1 < argc) listen_at = argv[++i];
        else if (!strcmp(argv[i], "--log") && i + 1 < argc) log_path = argv[++i];
        else if (!strcmp(argv[i], "--max-conns") && i + 1 < argc) g_max_conns = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--preface")) want_preface = 1;
        else if (!strcmp(argv[i], "--once")) once = 1;  /* tests: serve one connection, then exit */
        else usage();
    }
#ifdef _WIN32
    InitializeCriticalSection(&g_log_mu);
    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) return 1;
#else
    signal(SIGPIPE, SIG_IGN);
#endif
    if (log_path && !(g_log = fopen(log_path, "a"))) fprintf(stderr, "ag_bridge: cannot open %s\n", log_path);
    if (!split_hostport(frontdoor, g_fd_host, sizeof g_fd_host, g_fd_port, sizeof g_fd_port)) {
        fprintf(stderr, "ag_bridge: --frontdoor HOST:PORT (or AG_BRIDGE_FRONTDOOR) is missing or not HOST:PORT\n");
        return 2;
    }
    if (g_hide) snprintf(g_fd_label, sizeof g_fd_label, "the front door");
    else snprintf(g_fd_label, sizeof g_fd_label, strchr(g_fd_host, ':') ? "[%s]:%s" : "%s:%s", g_fd_host, g_fd_port);
    if (relay && *relay) {
        if (!split_hostport(relay, g_rl_host, sizeof g_rl_host, g_rl_port, sizeof g_rl_port)) {
            fprintf(stderr, "ag_bridge: --relay HOST:PORT (or AG_BRIDGE_RELAY) is not HOST:PORT\n");
            return 2;
        }
        struct addrinfo rh, *rr = NULL;
        memset(&rh, 0, sizeof rh);
        rh.ai_socktype = SOCK_DGRAM;
        if (getaddrinfo(g_rl_host, g_rl_port, &rh, &rr) != 0 || !rr) {
            fprintf(stderr, "ag_bridge: the relay's address does not resolve\n");
            return 1;
        }
        memcpy(&g_relay, rr->ai_addr, rr->ai_addrlen);
        g_relay_len = (socklen_t)rr->ai_addrlen;
        freeaddrinfo(rr);
        if (g_hide) snprintf(g_rl_label, sizeof g_rl_label, "the relay");
        else snprintf(g_rl_label, sizeof g_rl_label, strchr(g_rl_host, ':') ? "[%s]:%s" : "%s:%s", g_rl_host, g_rl_port);
    }
    if (want_preface) {
        const char *t = getenv("EDEN_NX2_DUSK_CONSOLE");
        size_t n = t ? strlen(t) : 0;
        while (n && (t[n - 1] == '\r' || t[n - 1] == '\n' || t[n - 1] == ' ')) n--;
        int ok = n == 32;
        for (size_t i = 0; ok && i < n; i++) ok = (t[i] >= '0' && t[i] <= '9') || (t[i] >= 'a' && t[i] <= 'f');
        if (!ok) {
            fprintf(stderr, "ag_bridge: --preface needs EDEN_NX2_DUSK_CONSOLE = 32 lower-case hex characters\n");
            return 2;
        }
        g_preface_len = (size_t)snprintf(g_preface, sizeof g_preface, "DUSKC1 %.32s\n", t);
    }
    char lhost[64], lport[16];
    if (!split_hostport_(listen_at, lhost, sizeof lhost, lport, sizeof lport, 1)) usage();
    struct addrinfo hints, *res = NULL;
    memset(&hints, 0, sizeof hints);
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags = AI_NUMERICHOST | AI_PASSIVE;
    if (getaddrinfo(lhost, lport, &hints, &res) != 0 || !res) {
        fprintf(stderr, "ag_bridge: --listen %s is not a numeric address:port\n", listen_at);
        return 2;
    }
    struct sockaddr_storage la;
    memset(&la, 0, sizeof la);
    memcpy(&la, res->ai_addr, res->ai_addrlen);
    if (!is_loopback(&la)) {
        fprintf(stderr, "ag_bridge: --listen must be a loopback address (127.x or ::1)\n");
        return 2;
    }
    sock_t ls = socket(res->ai_family, SOCK_STREAM, IPPROTO_TCP);
    int one = 1;
#ifdef _WIN32
    setsockopt(ls, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, (const char *)&one, sizeof one);
#else
    setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
#endif
    if (ls == BAD_SOCK || bind(ls, res->ai_addr, (int)res->ai_addrlen) != 0 || listen(ls, 32) != 0) {
        fprintf(stderr, "ag_bridge: cannot listen on %s (error %d; in use?)\n", listen_at, sock_err());
        return 1;
    }
    freeaddrinfo(res);
    const unsigned tcp_port = port_of(ls);
    logf_("listening on %s (port %u), forwarding to %s%s", listen_at, tcp_port, g_fd_label,
          g_preface_len ? ", console preface on" : "");
    unsigned udp_port = 0;
    if (g_rl_label[0]) {
        char uhost[64], uport[16];
        struct addrinfo uh, *ur = NULL;
        memset(&uh, 0, sizeof uh);
        uh.ai_socktype = SOCK_DGRAM;
        uh.ai_flags = AI_NUMERICHOST | AI_PASSIVE;
        if (!split_hostport_(relay_listen, uhost, sizeof uhost, uport, sizeof uport, 1) ||
            getaddrinfo(uhost, uport, &uh, &ur) != 0 || !ur) {
            fprintf(stderr, "ag_bridge: --relay-listen %s is not a numeric address:port\n", relay_listen);
            return 2;
        }
        struct sockaddr_storage ua;
        memset(&ua, 0, sizeof ua);
        memcpy(&ua, ur->ai_addr, ur->ai_addrlen);
        if (!is_loopback(&ua)) {
            fprintf(stderr, "ag_bridge: --relay-listen must be a loopback address (127.x or ::1)\n");
            return 2;
        }
        g_us = socket(ur->ai_family, SOCK_DGRAM, IPPROTO_UDP);
        if (g_us == BAD_SOCK || bind(g_us, ur->ai_addr, (int)ur->ai_addrlen) != 0) {
            fprintf(stderr, "ag_bridge: cannot listen on udp %s (error %d; in use?)\n", relay_listen, sock_err());
            return 1;
        }
        freeaddrinfo(ur);
        no_connreset(g_us);
        udp_port = port_of(g_us);
        logf_("udp on %s (port %u), forwarding to %s", relay_listen, udp_port, g_rl_label);
        if (!start_thread(udp_main, NULL)) {
            fprintf(stderr, "ag_bridge: no udp thread\n");
            return 1;
        }
    }
    if (stdio_mode) {
        printf("ag_bridge ready tcp=%u udp=%u\n", tcp_port, udp_port);
        fflush(stdout);
        if (!start_thread(watch_main, NULL)) {
            fprintf(stderr, "ag_bridge: no watch thread\n");
            return 1;
        }
    }
    for (;;) {
        struct sockaddr_storage pa;
        socklen_t pl = sizeof pa;
        sock_t g = accept(ls, (struct sockaddr *)&pa, &pl);
        if (g == BAD_SOCK) continue;
        if (!is_loopback(&pa)) {  /* a loopback listener only hears loopback; checked anyway */
            close_sock(g);
            continue;
        }
        long id = atomic_add(&g_next_id, 1);
        if (atomic_add(&g_conns, 1) > g_max_conns) {
            logf_("conn %ld: refused, %d connections open", id, g_max_conns);
            atomic_add(&g_conns, -1);
            close_sock(g);
            continue;
        }
        struct conn *c = (struct conn *)malloc(sizeof *c);
        if (!c) {
            close_sock(g);
            atomic_add(&g_conns, -1);
            continue;
        }
        c->game = g;
        c->id = id;
        if (once) {
            conn_main(c);
            break;
        }
#ifdef _WIN32
        uintptr_t th = _beginthreadex(NULL, 0, conn_main, c, 0, NULL);
        if (th) CloseHandle((HANDLE)th);
        else {
            close_sock(g);
            free(c);
            atomic_add(&g_conns, -1);
        }
#else
        pthread_t th;
        if (pthread_create(&th, NULL, conn_main, c) == 0) pthread_detach(th);
        else {
            close_sock(g);
            free(c);
            atomic_add(&g_conns, -1);
        }
#endif
    }
    close_sock(ls);
    return 0;
}
