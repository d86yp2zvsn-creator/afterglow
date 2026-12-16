/* (macOS) eventfd as a pipe: the game holds the read end, which holds one byte while the counter here is not zero, so
   poll and select see it as an eventfd. Closing the read end (mac_efd_close) closes the write end too. */
#pragma once
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdint.h>
#include <unistd.h>

typedef uint64_t eventfd_t;
#define EFD_SEMAPHORE 1
#define EFD_NONBLOCK 04000
#define EFD_CLOEXEC 02000000

typedef struct { int rd, wr, semaphore, nonblock; uint64_t count; } MacEventFd;
static MacEventFd mac_efd[256];
static int mac_nefd;
static pthread_mutex_t mac_efd_mu = PTHREAD_MUTEX_INITIALIZER;

static MacEventFd *mac_efd_find(int fd) {   /* (under mac_efd_mu) */
    for (int i = 0; i < mac_nefd; i++)
        if (mac_efd[i].rd == fd) return &mac_efd[i];
    return NULL;
}
static int mac_efd_is(int fd) {   /* is fd the read end of one of these? (nn_socket.c: the game's plain read and write) */
    pthread_mutex_lock(&mac_efd_mu);
    const int r = mac_efd_find(fd) != NULL;
    pthread_mutex_unlock(&mac_efd_mu);
    return r;
}
static void mac_efd_close(int fd) {   /* (nn_socket.c: before the game's close of fd) */
    pthread_mutex_lock(&mac_efd_mu);
    MacEventFd *e = mac_efd_find(fd);
    if (e) {
        close(e->wr);
        *e = mac_efd[--mac_nefd];
    }
    pthread_mutex_unlock(&mac_efd_mu);
}
static void mac_efd_signal(MacEventFd *e, int on) {   /* (under mac_efd_mu) the pipe's byte follows the counter */
    char b = 1;
    if (on) { ssize_t w = write(e->wr, &b, 1); (void)w; }
    else { ssize_t r = read(e->rd, &b, 1); (void)r; }
}
static int eventfd(unsigned int initval, int flags) {
    int p[2];
    if (pipe(p)) return -1;
    for (int i = 0; i < 2; i++) {
        fcntl(p[i], F_SETFD, FD_CLOEXEC);
        fcntl(p[i], F_SETFL, fcntl(p[i], F_GETFL) | O_NONBLOCK);   /* (the pipe itself never blocks: read waits below) */
    }
    pthread_mutex_lock(&mac_efd_mu);
    if (mac_nefd == 256) { pthread_mutex_unlock(&mac_efd_mu); close(p[0]), close(p[1]); errno = EMFILE; return -1; }
    MacEventFd *e = &mac_efd[mac_nefd++];
    e->rd = p[0], e->wr = p[1], e->semaphore = !!(flags & EFD_SEMAPHORE), e->nonblock = !!(flags & EFD_NONBLOCK);
    e->count = initval;
    if (initval) mac_efd_signal(e, 1);
    pthread_mutex_unlock(&mac_efd_mu);
    return p[0];
}
static int eventfd_read(int fd, eventfd_t *value) {
    for (;;) {
        pthread_mutex_lock(&mac_efd_mu);
        MacEventFd *e = mac_efd_find(fd);
        if (!e) { pthread_mutex_unlock(&mac_efd_mu); errno = EBADF; return -1; }
        if (e->count) {
            const uint64_t take = e->semaphore ? 1 : e->count;
            e->count -= take;
            if (!e->count) mac_efd_signal(e, 0);
            pthread_mutex_unlock(&mac_efd_mu);
            *value = take;
            return 0;
        }
        const int nonblock = e->nonblock;
        pthread_mutex_unlock(&mac_efd_mu);
        if (nonblock) { errno = EAGAIN; return -1; }
        struct pollfd pf = {fd, POLLIN, 0};
        poll(&pf, 1, -1);
    }
}
static int eventfd_write(int fd, eventfd_t value) {
    pthread_mutex_lock(&mac_efd_mu);
    MacEventFd *e = mac_efd_find(fd);
    if (!e) { pthread_mutex_unlock(&mac_efd_mu); errno = EBADF; return -1; }
    if (value == UINT64_MAX || e->count > UINT64_MAX - 1 - value) { pthread_mutex_unlock(&mac_efd_mu); errno = EAGAIN; return -1; }
    const int was = e->count != 0;
    e->count += value;
    if (!was && e->count) mac_efd_signal(e, 1);
    pthread_mutex_unlock(&mac_efd_mu);
    return 0;
}
