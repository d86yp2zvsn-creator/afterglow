/* Is the server of these settings reachable, trusted and one for this game? The launcher asks with --check-online
   (hos_main.c), the Insert menu through AgVkHost (rx_backend.c). The game's own connection is not touched. */
#include "hos.h"
#include "nn_online.h"
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
typedef SOCKET sock_t;
#define NO_SOCK INVALID_SOCKET
#define sock_close closesocket
#define poll WSAPoll
#define CONNECTING() (WSAGetLastError() == WSAEWOULDBLOCK)
#define TIMED_OUT() (WSAGetLastError() == WSAETIMEDOUT)
static int sock_nonblock(sock_t s, int on) { u_long v = (u_long)on; return ioctlsocket(s, FIONBIO, &v) == 0; }
#else
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
typedef int sock_t;
#define NO_SOCK (-1)
#define sock_close close
#define CONNECTING() (errno == EINPROGRESS)
#define TIMED_OUT() 0   /* (a timeout is a retry here: WANT_READ) */
static int sock_nonblock(sock_t s, int on) { return fcntl(s, F_SETFL, on ? O_NONBLOCK : 0) == 0; }
#endif
#include <openssl/err.h>
#include <openssl/ssl.h>
#include <openssl/x509v3.h>

#define CHECK_MS 5000
#define CHECK_REPLY_MAX 16384
#define CHECK_CA_MAX 16384   /* (nn_ssl.c's SSL_CA_MAX) */
#define HOST_REDIRECT "phx-redirect-nt.fromsoftware-game.net"   /* the game's sign-in, answered by the front door */
#define HOST_NPLN "api.lp1.t.npln.srv.nintendo.net"             /* matchmaking, behind the front door */

typedef struct { char *msg; size_t size; } Out;

static int fail(Out o, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static int fail(Out o, const char *fmt, ...) {
    va_list a;
    va_start(a, fmt);
    vsnprintf(o.msg, o.size, fmt, a);
    va_end(a);
    return 0;
}

static sock_t tcp_open(const uint8_t ip[4], uint16_t port, int *refused) {
    struct sockaddr_in to;
    memset(&to, 0, sizeof to);
    to.sin_family = AF_INET, to.sin_port = htons(port);
    memcpy(&to.sin_addr, ip, 4);
    *refused = 0;
    sock_t s = socket(AF_INET, SOCK_STREAM, 0);
    if (s == NO_SOCK) return NO_SOCK;
    int ok = sock_nonblock(s, 1);
    if (ok && connect(s, (struct sockaddr *)&to, sizeof to) != 0) {
        ok = 0;
        if (CONNECTING()) {
            struct pollfd p = {.fd = s, .events = POLLOUT};
            int err = 0;
            socklen_t len = sizeof err;
            if (poll(&p, 1, CHECK_MS) == 1 && getsockopt(s, SOL_SOCKET, SO_ERROR, (char *)&err, &len) == 0) ok = !err, *refused = err != 0;
        } else *refused = 1;
    }
#ifdef _WIN32
    const DWORD t = CHECK_MS;
#else
    const struct timeval t = {.tv_sec = CHECK_MS / 1000};
#endif
    if (ok && sock_nonblock(s, 0) && !setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char *)&t, sizeof t) &&
        !setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, (const char *)&t, sizeof t))
        return s;
    sock_close(s);
    return NO_SOCK;
}

/* One connection as the game makes it: the ticket's line, TLS with the CA, the name checked. NULL: o says why */
static SSL *door_open(SSL_CTX *ctx, const uint8_t ip[4], uint16_t port, const char *ticket, const char *host, int h2, sock_t *sock, Out o) {
    int refused;
    const sock_t s = *sock = tcp_open(ip, port, &refused);
    if (s == NO_SOCK) {
        fail(o, refused ? "Nothing accepts connections at %u.%u.%u.%u:%u." : "No answer from %u.%u.%u.%u:%u.", ip[0], ip[1], ip[2], ip[3], port);
        return NULL;
    }
    char line[48];
    const int n = ticket[0] ? snprintf(line, sizeof line, "DUSKC1 %s\n", ticket) : 0;
    SSL *ssl = SSL_new(ctx);
    if (!ssl || (n && send(s, line, n, 0) != n)) {
        fail(o, "The connection broke before it was set up.");
        SSL_free(ssl);
        return NULL;
    }
    SSL_set_fd(ssl, (int)s);
    SSL_set_tlsext_host_name(ssl, host);
    SSL_set1_host(ssl, host);
    if (h2) SSL_set_alpn_protos(ssl, (const unsigned char *)"\2h2", 3);
    ERR_clear_error();
    const int r = SSL_connect(ssl), late = r != 1 && TIMED_OUT();
    if (r == 1) return ssl;
    const int why = SSL_get_error(ssl, r);
    const long cert = SSL_get_verify_result(ssl);
    const unsigned long e = ERR_peek_error();
    /* (a close shows as SYSCALL, ZERO_RETURN or OpenSSL 3's unexpected EOF) */
    if (cert != X509_V_OK) fail(o, "The server's certificate does not match the CA file (%s).", X509_verify_cert_error_string(cert));
    else if (late || why == SSL_ERROR_WANT_READ || why == SSL_ERROR_WANT_WRITE) fail(o, "Something accepts connections there, but it does not answer.");
    else if (why == SSL_ERROR_SYSCALL || why == SSL_ERROR_ZERO_RETURN || ERR_GET_REASON(e) == SSL_R_UNEXPECTED_EOF_WHILE_READING)
        fail(o, ticket[0] ? "The server closed the connection: the ticket was refused or has expired."
                          : "The server closed the connection: it may need a ticket.");
    else fail(o, "Something answers there, but not as a server for this game%s.", ticket[0] ? " that takes tickets" : "");
    SSL_free(ssl);
    return NULL;
}

static void door_close(SSL *ssl, sock_t s) {
    SSL_free(ssl);
    if (s != NO_SOCK) sock_close(s);
}

static const char *json_key(const char *p, const char *key) {
    p = strstr(p, key);
    if (!p) return NULL;
    p += strlen(key);
    p += strspn(p, " \t\r\n");
    if (*p++ != ':') return NULL;
    return p + strspn(p, " \t\r\n");
}

/* {"response":{"redirect":"<text>"}}: what the game's sign-in reads */
static int is_redirect(const char *body) {
    const char *p = json_key(body, "\"response\"");
    p = p && *p == '{' ? json_key(p, "\"redirect\"") : NULL;
    return p && *p == '"';
}

static int ask_redirect(SSL *ssl, Out o) {
    static const char body[] = "{\"login_version\":1,\"method\":\"standin\",\"platform\":\"standin\",\"ticket\":\"standin\"}";
    char req[512], got[CHECK_REPLY_MAX + 1];
    const int n = snprintf(req, sizeof req, "POST /redirect HTTP/1.1\r\nHost: %s\r\nContent-Type: application/json\r\n"
                           "Content-Length: %zu\r\nConnection: close\r\n\r\n%s", HOST_REDIRECT, sizeof body - 1, body);
    if (SSL_write(ssl, req, n) != n) return fail(o, "The server closed the connection before it answered.");
    size_t len = 0;
    const time_t end = time(NULL) + 2 * CHECK_MS / 1000;   /* (a server that sends a byte at a time ends too) */
    while (len < CHECK_REPLY_MAX && time(NULL) <= end) {
        const int r = SSL_read(ssl, got + len, (int)(CHECK_REPLY_MAX - len));
        if (r <= 0) break;
        got[len += (size_t)r] = 0;
        const char *b = strstr(got, "\r\n\r\n");
        if (b && is_redirect(b)) break;
    }
    got[len] = 0;
    int status = 0;
    if (sscanf(got, "HTTP/1.%*1d %3d", &status) != 1) return fail(o, "The server did not answer the game's sign-in request.");
    if (status == 503) return fail(o, "The server is down for maintenance (HTTP 503).");
    const char *b = strstr(got, "\r\n\r\n");
    if (status != 200 || !b || !is_redirect(b))
        return fail(o, "The server answers, but not as a server for this game (HTTP %d).", status);
    return 1;
}

static int add_ca(SSL_CTX *ctx, const char *path, Out o) {
    const char *knob = getenv("HOS_NPLN_CA");   /* (nn_ssl.c's order) */
    const char *use = knob && *knob ? knob : *path ? path : "pki/ca.der";
    FILE *f = fopen(use, "rb");
    if (!f) return fail(o, *path ? "The CA file cannot be opened." : "No CA file is set.");
    unsigned char der[CHECK_CA_MAX];
    const size_t n = fread(der, 1, sizeof der, f);
    fclose(f);
    const unsigned char *p = der;
    X509 *x = d2i_X509(NULL, &p, (long)n);
    const int ok = x && X509_STORE_add_cert(SSL_CTX_get_cert_store(ctx), x) == 1;
    X509_free(x);
    return ok ? 1 : fail(o, "The CA file is not a certificate in DER form (ca.der).");
}

int hos_online_check(const char *door, const char *ca, const char *console, const char *pass, char *msg, size_t size) {
    const Out o = {msg, size};
    uint8_t ip[4] = {127, 0, 0, 1};
    const char *knob = getenv("HOS_FRONTDOOR_PORT");   /* (not hos_frontdoor_port(): the built-in offline server's, in a running game) */
    const int own = knob ? atoi(knob) : 0;
    uint16_t port = own > 0 && own < 65536 ? (uint16_t)own : 18443;
    char ticket[33] = "";
    const char *plugin = getenv("EDEN_NX2_PLUGIN");
    if (plugin && *plugin) return fail(o, "An online package has the connection: these settings are not used.");
    if (*door && !hos_online_parse_door(door, ip, &port)) return fail(o, "The server must be written as an IPv4 address and a port, like 127.0.0.1:18443.");
    if (!hos_online_door_allowed(ip)) return fail(o, "This server is not on this PC. The game only connects to it with AG_PLUGIN_REAL_NET=1 set.");
    if (*console && !hos_online_ticket(console, ticket)) return fail(o, "The ticket file has no ticket in it (32 digits 0-9, a-f).");
    if (*pass && !hos_online_pass_ok(pass)) return fail(o, "The pass file is missing or empty.");
#ifdef _WIN32
    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa)) return fail(o, "Windows has no network to use.");
#else
    sigset_t pipe_set;   /* (OpenSSL writes without MSG_NOSIGNAL; the callers' thread ends after this, so it stays blocked) */
    sigemptyset(&pipe_set), sigaddset(&pipe_set, SIGPIPE);
    pthread_sigmask(SIG_BLOCK, &pipe_set, NULL);
#endif
    int ok = 0;
    SSL_CTX *ctx = SSL_CTX_new(TLS_client_method());
    if (!ctx) fail(o, "OpenSSL could not start.");
    else if (add_ca(ctx, ca, o)) {
        SSL_CTX_set_min_proto_version(ctx, TLS1_2_VERSION);
        SSL_CTX_set_verify(ctx, SSL_VERIFY_PEER, NULL);
        sock_t s;
        SSL *ssl = door_open(ctx, ip, port, ticket, HOST_REDIRECT, 0, &s, o);
        ok = ssl && ask_redirect(ssl, o);
        door_close(ssl, s);
        if (ok) {
            char why[160];
            ssl = door_open(ctx, ip, port, ticket, HOST_NPLN, 1, &s, (Out){why, sizeof why});
            const unsigned char *alpn = NULL;
            unsigned alpn_len = 0;
            if (ssl) SSL_get0_alpn_selected(ssl, &alpn, &alpn_len);
            ok = alpn_len == 2 && !memcmp(alpn, "h2", 2);
            door_close(ssl, s);
            if (ok) snprintf(msg, size, "Connected: a server for this game%s.", ticket[0] ? ", and it did not refuse the ticket" : " (no ticket sent)");
            else fail(o, "The server signs players in, but its matchmaking does not answer.");
        }
    }
    SSL_CTX_free(ctx);
#ifdef _WIN32
    WSACleanup();
#endif
    return ok;
}
