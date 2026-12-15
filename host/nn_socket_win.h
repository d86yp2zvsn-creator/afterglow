/* (windows) nn_socket.c's POSIX calls on Winsock: guest descriptors index a table of SOCKETs, and errors, flags, poll and
   select keep their Linux values and layouts, which the guest's libc uses. Included by nn_socket.c only. */
#define FD_SETSIZE 1024
#define _WINSOCK_DEPRECATED_NO_WARNINGS
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#include <mstcpip.h>
#include <windows.h>
#ifndef SIO_UDP_CONNRESET
#define SIO_UDP_CONNRESET _WSAIOW(IOC_VENDOR, 12)
#endif
#ifndef MSG_TRUNC   /* llvm-mingw lacks these; Linux values */
#define MSG_TRUNC 0x20
#endif
#ifndef MSG_CTRUNC
#define MSG_CTRUNC 0x08
#endif
#include <errno.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef intptr_t ssize_t;
typedef unsigned long nfds_t;
typedef long suseconds_t;
typedef uint64_t eventfd_t;

/* the Linux numbers the guest gets (Windows' errno.h has other values for most of these) */
#undef EINTR
#undef EBADF
#undef EAGAIN
#undef EINVAL
#undef EMSGSIZE
#define EINTR 4
#define EBADF 9
#define EAGAIN 11
#define EINVAL 22
#define EMSGSIZE 90
#define L_EIO 5
#define L_EMFILE 24
#define L_EINPROGRESS 115
#define F_GETFL 3
#define F_SETFL 4
#define O_NONBLOCK 0x800
#define EFD_SEMAPHORE 1
#define EFD_NONBLOCK 0x800
#define MSG_NOSIGNAL 0
#define MSG_DONTWAIT 0x40000000   /* (ours: Winsock has none, the call runs non-blocking once) */

/* Linux's struct pollfd and poll bits (Winsock's WSAPOLLFD holds a SOCKET and other bits) */
enum { W_RDNORM = POLLRDNORM, W_RDBAND = POLLRDBAND, W_WRNORM = POLLWRNORM, W_ERR = POLLERR, W_HUP = POLLHUP, W_NVAL = POLLNVAL };
#undef POLLIN
#undef POLLPRI
#undef POLLOUT
#undef POLLERR
#undef POLLHUP
#undef POLLNVAL
#define POLLIN 0x001
#define POLLPRI 0x002
#define POLLOUT 0x004
#define POLLERR 0x008
#define POLLHUP 0x010
#define POLLNVAL 0x020
struct lin_pollfd { int fd; short events, revents; };
#define pollfd lin_pollfd

/* Linux's fd_set: a 1024-bit map of descriptors */
typedef fd_set win_fd_set;
typedef struct { uint64_t bits[16]; } lin_fd_set;
#define fd_set lin_fd_set
#undef FD_SET
#undef FD_ISSET
#define FD_SET(i, s) ((s)->bits[(unsigned)(i) >> 6] |= 1ULL << ((unsigned)(i) & 63))
#define FD_ISSET(i, s) (((s)->bits[(unsigned)(i) >> 6] >> ((unsigned)(i) & 63)) & 1)

struct iovec { void *iov_base; size_t iov_len; };
struct msghdr { void *msg_name; int msg_namelen; struct iovec *msg_iov; size_t msg_iovlen; void *msg_control;
                size_t msg_controllen; int msg_flags; };

/* ---- the descriptor table: guest fd -> SOCKET; eventfds are a UDP socket sent to itself ---- */
#define WFD_MAX 1024
typedef struct {
    SOCKET s;
    int used, nonblock, event, sem, dgram;
    uint64_t count;   /* (eventfd) its counter; one datagram waits in the socket while it is not zero */
} WinFd;
static WinFd wfd[WFD_MAX];
static SRWLOCK wfd_lock = SRWLOCK_INIT;

static int lin_err(int wsa) {
    switch (wsa) {
    case WSAEINTR: return 4;
    case WSAEBADF: case WSAENOTSOCK: return 9;
    case WSAEACCES: return 13;
    case WSAEFAULT: return 14;
    case WSAEINVAL: return 22;
    case WSAEMFILE: return 24;
    case WSAEWOULDBLOCK: return 11;
    case WSAEINPROGRESS: return 115;
    case WSAEALREADY: return 114;
    case WSAEDESTADDRREQ: return 89;
    case WSAEMSGSIZE: return 90;
    case WSAEPROTOTYPE: return 91;
    case WSAENOPROTOOPT: return 92;
    case WSAEPROTONOSUPPORT: return 93;
    case WSAESOCKTNOSUPPORT: return 94;
    case WSAEOPNOTSUPP: return 95;
    case WSAEPFNOSUPPORT: return 96;
    case WSAEAFNOSUPPORT: return 97;
    case WSAEADDRINUSE: return 98;
    case WSAEADDRNOTAVAIL: return 99;
    case WSAENETDOWN: return 100;
    case WSAENETUNREACH: return 101;
    case WSAENETRESET: return 102;
    case WSAECONNABORTED: return 103;
    case WSAECONNRESET: return 104;
    case WSAENOBUFS: return 105;
    case WSAEISCONN: return 106;
    case WSAENOTCONN: return 107;
    case WSAESHUTDOWN: return 108;
    case WSAETOOMANYREFS: return 109;
    case WSAETIMEDOUT: return 110;
    case WSAECONNREFUSED: return 111;
    case WSAEHOSTDOWN: return 112;
    case WSAEHOSTUNREACH: return 113;
    case WSAELOOP: return 40;
    case WSAENAMETOOLONG: return 36;
    default: return L_EIO;
    }
}
static int fail_wsa(void) { errno = lin_err(WSAGetLastError()); return -1; }
static int fail(int e) { errno = e; return -1; }

static BOOL CALLBACK wsa_start_once(PINIT_ONCE o, PVOID p, PVOID *ctx) {
    (void)o, (void)p, (void)ctx;
    WSADATA d;
    return WSAStartup(MAKEWORD(2, 2), &d) == 0;
}
static int wsa_ready(void) {
    static INIT_ONCE once = INIT_ONCE_STATIC_INIT;
    return InitOnceExecuteOnce(&once, wsa_start_once, NULL, NULL) != 0;
}

static int wfd_add(SOCKET s, int dgram) {
    AcquireSRWLockExclusive(&wfd_lock);
    for (int fd = 3; fd < WFD_MAX; fd++)
        if (!wfd[fd].used) {
            memset(&wfd[fd], 0, sizeof wfd[fd]);
            wfd[fd].used = 1, wfd[fd].s = s, wfd[fd].dgram = dgram;
            ReleaseSRWLockExclusive(&wfd_lock);
            return fd;
        }
    ReleaseSRWLockExclusive(&wfd_lock);
    closesocket(s);
    return fail(L_EMFILE);
}
/* the SOCKET of a guest fd, INVALID_SOCKET (errno EBADF) when there is none */
static SOCKET wfd_sock(int fd) {
    SOCKET s = INVALID_SOCKET;
    AcquireSRWLockShared(&wfd_lock);
    if (fd >= 0 && fd < WFD_MAX && wfd[fd].used) s = wfd[fd].s;
    ReleaseSRWLockShared(&wfd_lock);
    if (s == INVALID_SOCKET) errno = EBADF;
    return s;
}
static int wfd_flag(int fd, int which) {   /* 0 nonblock, 1 event, 2 dgram */
    int v = 0;
    AcquireSRWLockShared(&wfd_lock);
    if (fd >= 0 && fd < WFD_MAX && wfd[fd].used) v = which == 0 ? wfd[fd].nonblock : which == 1 ? wfd[fd].event : wfd[fd].dgram;
    ReleaseSRWLockShared(&wfd_lock);
    return v;
}
#define BADFD(s, fd) (((s) = wfd_sock(fd)) == INVALID_SOCKET)

static int w_socket(int af, int type, int proto) {
    if (!wsa_ready()) return fail(100);
    SOCKET s = socket(af, type, proto);
    if (s == INVALID_SOCKET) return fail_wsa();
    if (type == SOCK_DGRAM) {   /* (as Linux: an ICMP "port unreachable" fails no later recvfrom) */
        BOOL off = FALSE;
        DWORD n = 0;
        WSAIoctl(s, SIO_UDP_CONNRESET, &off, sizeof off, NULL, 0, &n, NULL, NULL);
    }
    return wfd_add(s, type == SOCK_DGRAM);
}

static int w_close(int fd) {
    AcquireSRWLockExclusive(&wfd_lock);
    if (fd < 0 || fd >= WFD_MAX || !wfd[fd].used) {
        ReleaseSRWLockExclusive(&wfd_lock);
        return fail(EBADF);
    }
    SOCKET s = wfd[fd].s;
    wfd[fd].used = 0;
    ReleaseSRWLockExclusive(&wfd_lock);
    return closesocket(s) == 0 ? 0 : fail_wsa();
}

static int w_connect(int fd, const struct sockaddr *a, int n) {
    SOCKET s;
    if (BADFD(s, fd)) return -1;
    if (connect(s, a, n) == 0) return 0;
    const int e = WSAGetLastError();   /* (Linux: a non-blocking connect is "in progress") */
    return fail(e == WSAEWOULDBLOCK ? L_EINPROGRESS : lin_err(e));
}
static int w_bind(int fd, const struct sockaddr *a, int n) {
    SOCKET s;
    if (BADFD(s, fd)) return -1;
    return bind(s, a, n) == 0 ? 0 : fail_wsa();
}
static int w_listen(int fd, int backlog) {
    SOCKET s;
    if (BADFD(s, fd)) return -1;
    return listen(s, backlog) == 0 ? 0 : fail_wsa();
}
static int w_accept(int fd, struct sockaddr *a, socklen_t *n) {
    SOCKET s;
    if (BADFD(s, fd)) return -1;
    SOCKET c = accept(s, a, n);
    if (c == INVALID_SOCKET) return fail_wsa();
    u_long off = 0;   /* (Linux: the new socket blocks, whatever the listener does; Windows copies the listener's mode) */
    ioctlsocket(c, FIONBIO, &off);
    return wfd_add(c, 0);
}
static int w_shutdown(int fd, int how) {
    SOCKET s;
    if (BADFD(s, fd)) return -1;
    return shutdown(s, how) == 0 ? 0 : fail_wsa();
}

/* MSG_DONTWAIT on a blocking socket: the one call non-blocking */
static int dontwait_begin(SOCKET s, int fd, int *flags) {
    if (!(*flags & MSG_DONTWAIT)) return 0;
    *flags &= ~MSG_DONTWAIT;
    if (wfd_flag(fd, 0)) return 0;
    u_long on = 1;
    ioctlsocket(s, FIONBIO, &on);
    return 1;
}
static void dontwait_end(SOCKET s, int was) {
    if (!was) return;
    const int e = WSAGetLastError();
    u_long off = 0;
    ioctlsocket(s, FIONBIO, &off);
    WSASetLastError(e);
}

static ssize_t w_sendto(int fd, const void *buf, size_t len, int flags, const struct sockaddr *a, int n) {
    SOCKET s;
    if (BADFD(s, fd)) return -1;
    const int dw = dontwait_begin(s, fd, &flags);
    const int r = a ? sendto(s, (const char *)buf, (int)len, flags, a, n) : send(s, (const char *)buf, (int)len, flags);
    dontwait_end(s, dw);
    return r == SOCKET_ERROR ? fail_wsa() : r;
}
static ssize_t w_send(int fd, const void *buf, size_t len, int flags) { return w_sendto(fd, buf, len, flags, NULL, 0); }

static ssize_t w_recvfrom(int fd, void *buf, size_t len, int flags, struct sockaddr *a, socklen_t *n) {
    SOCKET s;
    if (BADFD(s, fd)) return -1;
    const int dw = dontwait_begin(s, fd, &flags);
    const int r = a ? recvfrom(s, (char *)buf, (int)len, flags, a, n) : recv(s, (char *)buf, (int)len, flags);
    dontwait_end(s, dw);
    if (r == SOCKET_ERROR && WSAGetLastError() == WSAEMSGSIZE) return (ssize_t)len;   /* (Linux: the datagram cut short) */
    return r == SOCKET_ERROR ? fail_wsa() : r;
}
static ssize_t w_recv(int fd, void *buf, size_t len, int flags) { return w_recvfrom(fd, buf, len, flags, NULL, NULL); }

static ssize_t w_sendmsg(int fd, const struct msghdr *m, int flags) {
    SOCKET s;
    if (BADFD(s, fd)) return -1;
    WSABUF b[1024];
    for (size_t i = 0; i < m->msg_iovlen && i < 1024; i++)
        b[i].buf = (CHAR *)m->msg_iov[i].iov_base, b[i].len = (ULONG)m->msg_iov[i].iov_len;
    const int dw = dontwait_begin(s, fd, &flags);
    DWORD sent = 0;
    const int r = WSASendTo(s, b, (DWORD)m->msg_iovlen, &sent, (DWORD)flags, (const struct sockaddr *)m->msg_name,
                            m->msg_name ? m->msg_namelen : 0, NULL, NULL);
    dontwait_end(s, dw);
    return r == SOCKET_ERROR ? fail_wsa() : (ssize_t)sent;
}
static ssize_t w_recvmsg(int fd, struct msghdr *m, int flags) {
    SOCKET s;
    if (BADFD(s, fd)) return -1;
    WSABUF b[1024];
    size_t total = 0;
    for (size_t i = 0; i < m->msg_iovlen && i < 1024; i++)
        b[i].buf = (CHAR *)m->msg_iov[i].iov_base, b[i].len = (ULONG)m->msg_iov[i].iov_len, total += m->msg_iov[i].iov_len;
    const int dw = dontwait_begin(s, fd, &flags);
    DWORD got = 0, fl = (DWORD)flags;
    INT namelen = m->msg_namelen;
    const int r = WSARecvFrom(s, b, (DWORD)m->msg_iovlen, &got, &fl, (struct sockaddr *)m->msg_name,
                              m->msg_name ? &namelen : NULL, NULL, NULL);
    dontwait_end(s, dw);
    m->msg_flags = 0;
    if (r == SOCKET_ERROR && WSAGetLastError() == WSAEMSGSIZE) {   /* (Linux: the datagram cut short, MSG_TRUNC) */
        m->msg_flags = MSG_TRUNC;
        m->msg_namelen = namelen;
        return (ssize_t)total;
    }
    if (r == SOCKET_ERROR) return fail_wsa();
    m->msg_namelen = namelen;
    return (ssize_t)got;
}

/* ---- eventfd ---- */
static int w_eventfd(unsigned int initval, int flags) {
    if (!wsa_ready()) return fail(100);
    SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == INVALID_SOCKET) return fail_wsa();
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET, a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    int alen = sizeof a;
    u_long on = 1;
    if (bind(s, (struct sockaddr *)&a, sizeof a) || getsockname(s, (struct sockaddr *)&a, &alen) ||
        connect(s, (struct sockaddr *)&a, sizeof a) || ioctlsocket(s, FIONBIO, &on)) {
        const int e = lin_err(WSAGetLastError());
        closesocket(s);
        return fail(e);
    }
    const int fd = wfd_add(s, 1);
    if (fd < 0) return -1;
    AcquireSRWLockExclusive(&wfd_lock);
    wfd[fd].event = 1, wfd[fd].sem = (flags & EFD_SEMAPHORE) != 0, wfd[fd].nonblock = (flags & EFD_NONBLOCK) != 0;
    wfd[fd].count = initval;
    if (initval) send(s, "", 1, 0);
    ReleaseSRWLockExclusive(&wfd_lock);
    return fd;
}
static int w_eventfd_write(int fd, eventfd_t v) {
    if (!wfd_flag(fd, 1)) return fail(EINVAL);
    if (v == ~0ULL) return fail(EINVAL);
    AcquireSRWLockExclusive(&wfd_lock);
    const uint64_t before = wfd[fd].count;
    wfd[fd].count += v;
    if (!before && v) send(wfd[fd].s, "", 1, 0);
    ReleaseSRWLockExclusive(&wfd_lock);
    return 0;
}
static int w_eventfd_read(int fd, eventfd_t *v) {
    if (!wfd_flag(fd, 1)) return fail(EINVAL);
    for (;;) {
        char drop[8];
        AcquireSRWLockExclusive(&wfd_lock);
        const SOCKET s = wfd[fd].s;
        if (wfd[fd].count) {
            *v = wfd[fd].sem ? 1 : wfd[fd].count;
            wfd[fd].count -= *v;
            if (!wfd[fd].count)
                while (recv(s, drop, sizeof drop, 0) >= 0) {}
            ReleaseSRWLockExclusive(&wfd_lock);
            return 0;
        }
        while (recv(s, drop, sizeof drop, 0) >= 0) {}   /* (a datagram that came after its count was read) */
        const int nonblock = wfd[fd].nonblock;
        ReleaseSRWLockExclusive(&wfd_lock);
        if (nonblock) return fail(EAGAIN);
        WSAPOLLFD p = {s, W_RDNORM, 0};
        if (WSAPoll(&p, 1, -1) == SOCKET_ERROR) return fail_wsa();
    }
}

static ssize_t w_read(int fd, void *buf, size_t len) {
    if (!wfd_flag(fd, 1)) return w_recv(fd, buf, len, 0);
    if (len < 8) return fail(EINVAL);
    eventfd_t v;
    if (w_eventfd_read(fd, &v) < 0) return -1;
    memcpy(buf, &v, 8);
    return 8;
}
static ssize_t w_write(int fd, const void *buf, size_t len) {
    if (!wfd_flag(fd, 1)) return w_send(fd, buf, len, 0);
    if (len < 8) return fail(EINVAL);
    eventfd_t v;
    memcpy(&v, buf, 8);
    return w_eventfd_write(fd, v) < 0 ? -1 : 8;
}

/* ---- fcntl: only O_NONBLOCK, as nn_socket.c uses it ---- */
static int w_fcntl(int fd, int cmd, ...) {
    va_list ap;
    va_start(ap, cmd);
    const int arg = cmd == F_SETFL ? va_arg(ap, int) : 0;
    va_end(ap);
    SOCKET s;
    if (BADFD(s, fd)) return -1;
    if (cmd == F_GETFL) return wfd_flag(fd, 0) ? O_NONBLOCK : 0;
    if (cmd != F_SETFL) return fail(EINVAL);
    const int on = (arg & O_NONBLOCK) != 0;
    if (!wfd_flag(fd, 1)) {   /* (an eventfd's socket stays non-blocking: its flag is only kept) */
        u_long v = (u_long)on;
        if (ioctlsocket(s, FIONBIO, &v)) return fail_wsa();
    }
    AcquireSRWLockExclusive(&wfd_lock);
    wfd[fd].nonblock = on;
    ReleaseSRWLockExclusive(&wfd_lock);
    return 0;
}

/* ---- socket options: Linux's timeval and linger layouts, and SO_ERROR as a Linux errno ---- */
static int w_setsockopt(int fd, int level, int opt, const void *val, socklen_t len) {
    SOCKET s;
    if (BADFD(s, fd)) return -1;
    if (level == SOL_SOCKET && (opt == SO_RCVTIMEO || opt == SO_SNDTIMEO) && len >= 16) {
        int64_t tv[2];
        memcpy(tv, val, 16);
        DWORD ms = (DWORD)(tv[0] * 1000 + tv[1] / 1000);
        if (!ms && (tv[0] || tv[1])) ms = 1;
        return setsockopt(s, level, opt, (const char *)&ms, sizeof ms) == 0 ? 0 : fail_wsa();
    }
    if (level == SOL_SOCKET && opt == SO_LINGER && len >= 8) {
        int32_t l[2];
        memcpy(l, val, 8);
        struct linger w = {(u_short)(l[0] != 0), (u_short)l[1]};
        return setsockopt(s, level, opt, (const char *)&w, sizeof w) == 0 ? 0 : fail_wsa();
    }
    return setsockopt(s, level, opt, (const char *)val, len) == 0 ? 0 : fail_wsa();
}
static int w_getsockopt(int fd, int level, int opt, void *val, socklen_t *len) {
    SOCKET s;
    if (BADFD(s, fd)) return -1;
    if (level == SOL_SOCKET && (opt == SO_RCVTIMEO || opt == SO_SNDTIMEO) && *len >= 16) {
        DWORD ms = 0;
        int n = sizeof ms;
        if (getsockopt(s, level, opt, (char *)&ms, &n)) return fail_wsa();
        const int64_t tv[2] = {ms / 1000, (int64_t)(ms % 1000) * 1000};
        memcpy(val, tv, 16);
        *len = 16;
        return 0;
    }
    if (level == SOL_SOCKET && opt == SO_LINGER && *len >= 8) {
        struct linger w;
        int n = sizeof w;
        if (getsockopt(s, level, opt, (char *)&w, &n)) return fail_wsa();
        const int32_t l[2] = {w.l_onoff, w.l_linger};
        memcpy(val, l, 8);
        *len = 8;
        return 0;
    }
    if (getsockopt(s, level, opt, (char *)val, len)) return fail_wsa();
    if (level == SOL_SOCKET && opt == SO_ERROR && *len >= 4) {
        int e;
        memcpy(&e, val, 4);
        if (e) e = lin_err(e);
        memcpy(val, &e, 4);
    }
    return 0;
}
static int w_getsockname(int fd, struct sockaddr *a, socklen_t *n) {
    SOCKET s;
    if (BADFD(s, fd)) return -1;
    return getsockname(s, a, n) == 0 ? 0 : fail_wsa();
}
static int w_getpeername(int fd, struct sockaddr *a, socklen_t *n) {
    SOCKET s;
    if (BADFD(s, fd)) return -1;
    return getpeername(s, a, n) == 0 ? 0 : fail_wsa();
}

/* ---- poll and select on guest descriptors ---- */
static int w_poll(struct lin_pollfd *fds, nfds_t n, int timeout) {
    WSAPOLLFD w[256];
    int map[256], m = 0, ready = 0;
    for (nfds_t i = 0; i < n && i < 256; i++) {
        fds[i].revents = 0;
        if (fds[i].fd < 0) continue;
        const SOCKET s = wfd_sock(fds[i].fd);
        if (s == INVALID_SOCKET) {
            fds[i].revents = POLLNVAL;
            ready++;
            continue;
        }
        short ev = (fds[i].events & (POLLIN | POLLPRI) ? W_RDNORM : 0) | (fds[i].events & POLLOUT ? W_WRNORM : 0);
        w[m].fd = s, w[m].events = ev ? ev : W_RDNORM, w[m].revents = 0;
        map[m++] = (int)i;
    }
    if (ready) timeout = 0;
    if (!m) {   /* (WSAPoll wants a socket: nothing to wait on is a plain sleep) */
        if (timeout > 0) Sleep((DWORD)timeout);
        else if (timeout < 0 && !ready) Sleep(INFINITE);
        return ready;
    }
    if (WSAPoll(w, (ULONG)m, timeout) == SOCKET_ERROR) return fail_wsa();
    for (int k = 0; k < m; k++) {
        struct lin_pollfd *p = &fds[map[k]];
        const short r = w[k].revents;
        short out = 0;
        if (r & (W_RDNORM | W_RDBAND)) out |= POLLIN;
        if (r & W_WRNORM) out |= POLLOUT;
        if (r & W_ERR) out |= POLLERR;
        if (r & W_HUP) out |= POLLHUP | POLLIN;   /* (Linux: readable at the peer's end) */
        if (r & W_NVAL) out |= POLLNVAL;
        p->revents = out & (p->events | POLLERR | POLLHUP | POLLNVAL);
        if (p->revents) ready++;
    }
    return ready;
}

static int w_select(int nfds, lin_fd_set *r, lin_fd_set *wr, lin_fd_set *e, struct timeval *tv) {
    win_fd_set wsr, wsw, wse;
    wsr.fd_count = wsw.fd_count = wse.fd_count = 0;
    if (nfds > WFD_MAX) nfds = WFD_MAX;
    SOCKET socks[WFD_MAX];
    for (int i = 0; i < nfds; i++) {
        const int want = (r && FD_ISSET(i, r)) || (wr && FD_ISSET(i, wr)) || (e && FD_ISSET(i, e));
        if (!want) continue;
        if ((socks[i] = wfd_sock(i)) == INVALID_SOCKET) return fail(EBADF);
        if (r && FD_ISSET(i, r)) wsr.fd_array[wsr.fd_count++] = socks[i];
        if (wr && FD_ISSET(i, wr)) wsw.fd_array[wsw.fd_count++] = socks[i];
        /* (a failed connect is an "exception" on Windows and writable on Linux: asked for writing, watched for both) */
        if ((e && FD_ISSET(i, e)) || (wr && FD_ISSET(i, wr))) wse.fd_array[wse.fd_count++] = socks[i];
    }
    int ret;
    if (!wsr.fd_count && !wsw.fd_count && !wse.fd_count) {
        if (tv) Sleep((DWORD)(tv->tv_sec * 1000 + tv->tv_usec / 1000));
        else Sleep(INFINITE);
        ret = 0;
    } else {
        ret = select(0, &wsr, &wsw, &wse, tv);
        if (ret == SOCKET_ERROR) return fail_wsa();
    }
    lin_fd_set ro = {{0}}, wo = {{0}}, eo = {{0}};
    int count = 0;
    for (int i = 0; i < nfds; i++) {
        const int asked_r = r && FD_ISSET(i, r), asked_w = wr && FD_ISSET(i, wr), asked_e = e && FD_ISSET(i, e);
        if (!asked_r && !asked_w && !asked_e) continue;
        int in_r = 0, in_w = 0, in_e = 0;
        for (u_int k = 0; k < wsr.fd_count; k++) in_r |= wsr.fd_array[k] == socks[i];
        for (u_int k = 0; k < wsw.fd_count; k++) in_w |= wsw.fd_array[k] == socks[i];
        for (u_int k = 0; k < wse.fd_count; k++) in_e |= wse.fd_array[k] == socks[i];
        if (asked_r && (in_r || (in_e && asked_w))) FD_SET(i, &ro), count++;
        if (asked_w && (in_w || in_e)) FD_SET(i, &wo), count++;
        if (asked_e && in_e && !asked_w) FD_SET(i, &eo), count++;
    }
    if (r) *r = ro;
    if (wr) *wr = wo;
    if (e) *e = eo;
    (void)ret;
    return count;
}

static int w_inet_aton(const char *cp, struct in_addr *a) {
    if (inet_pton(AF_INET, cp, a) == 1) return 1;
    const unsigned long v = inet_addr(cp);   /* (the short forms inet_aton takes, "127.1") */
    if (v == INADDR_NONE) return 0;
    a->s_addr = v;
    return 1;
}

/* host/nn_ssl.c: the SOCKET behind a guest fd, the non-blocking flag (returns the earlier state, -1 no socket), a wait */
uintptr_t nn_socket_win(int fd) { return (uintptr_t)wfd_sock(fd); }
int nn_socket_nonblock(int fd, int on) {
    const int was = wfd_flag(fd, 0);
    return w_fcntl(fd, F_SETFL, on ? O_NONBLOCK : 0) < 0 ? -1 : was;
}
int nn_socket_wait(int fd, int write, int ms) {
    struct lin_pollfd p = {fd, (short)(write ? POLLOUT : POLLIN), 0};
    return w_poll(&p, 1, ms);
}

#define socket w_socket
#define close w_close
#define connect w_connect
#define bind w_bind
#define listen w_listen
#define accept w_accept
#define shutdown w_shutdown
#define sendto w_sendto
#define send w_send
#define recvfrom w_recvfrom
#define recv w_recv
#define sendmsg w_sendmsg
#define recvmsg w_recvmsg
#define read w_read
#define write w_write
#define fcntl w_fcntl
#define setsockopt w_setsockopt
#define getsockopt w_getsockopt
#define getsockname w_getsockname
#define getpeername w_getpeername
#define poll w_poll
#define select w_select
#define eventfd w_eventfd
#define eventfd_read w_eventfd_read
#define eventfd_write w_eventfd_write
#define inet_aton w_inet_aton
