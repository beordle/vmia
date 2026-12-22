#ifndef VMIA_HOST_POSIX_DIRECT_CHANNEL_H
#define VMIA_HOST_POSIX_DIRECT_CHANNEL_H

// Persistent per-thread direct AF_UNIX stream channel + sharded parallel poll() server pool.
// Extracted from host/darwin/rootfs_ipc.c + instance_service.c so both Darwin and Linux brokers
// avoid per-call socketpair()/SCM_RIGHTS/close() and serialize-on-one-thread contention.

#include "ipc.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/socket.h>
#include <unistd.h>

enum { POSIX_DIRECT_SHARD_LIMIT = 256 };

typedef struct {
    int fd;
    int channel;
    pid_t pid;
    int disabled;
} PosixDirectClient;

static inline int posix_direct_write_all(int fd, const void *buf, size_t size, const int *fds, size_t fd_count) {
    const unsigned char *p = (const unsigned char *)buf;
    size_t sent_total = 0;
    while (sent_total < size) {
        ssize_t n = ipc_send_some(fd, p + sent_total, size - sent_total,
                                  sent_total == 0 ? fds : NULL, sent_total == 0 ? fd_count : 0, 0);
        if (n <= 0) return -1;
        sent_total += (size_t)n;
    }
    return 0;
}

static inline int posix_direct_read_all(int fd, void *buf, size_t size, int *fds, size_t fd_cap, size_t *fd_count) {
    unsigned char *p = (unsigned char *)buf;
    size_t got_total = 0;
    if (fd_count) *fd_count = 0;
    while (got_total < size) {
        size_t c = 0;
        ssize_t n = ipc_receive(fd, p + got_total, size - got_total,
                                (got_total == 0 && fds) ? fds : NULL, (got_total == 0 && fds) ? fd_cap : 0, &c, 0);
        if (n <= 0) return n == 0 ? -2 : -1;
        if (got_total == 0 && fd_count) *fd_count = c;
        got_total += (size_t)n;
    }
    return 0;
}

static pthread_once_t posix_direct_once = PTHREAD_ONCE_INIT;
static pthread_key_t posix_direct_key;
static int posix_direct_key_error;

static void posix_direct_close_key(void *value) { close((int)((uintptr_t)value - 1)); }
static void posix_direct_init_key(void) {
    posix_direct_key_error = pthread_key_create(&posix_direct_key, posix_direct_close_key);
}

static inline void posix_direct_reset(PosixDirectClient *slot) {
    pthread_setspecific(posix_direct_key, NULL);
    if (slot->fd >= 0) close(slot->fd);
    slot->fd = -1;
}

// Ensures `slot` holds a persistent direct AF_UNIX stream attached to `channel` by sending
// `attach_msg` (attach_len bytes) + peer fd and reading a 4-byte ack == 0.
static inline int posix_direct_ensure(PosixDirectClient *slot, int channel, const void *attach_msg, size_t attach_len) {
    pid_t pid = getpid();
    if (slot->fd >= 0) {
        if (slot->pid == pid && slot->channel == channel) return slot->fd;
        posix_direct_reset(slot);
        slot->disabled = 0;
    }
    if (slot->disabled && slot->pid == pid && slot->channel == channel) return -1;
    slot->pid = pid;
    slot->channel = channel;

    pthread_once(&posix_direct_once, posix_direct_init_key);
    if (posix_direct_key_error) return -1;
    int pair[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, pair) != 0) {
        slot->disabled = 1;
        return -1;
    }
    fcntl(pair[0], F_SETFD, FD_CLOEXEC);
    fcntl(pair[1], F_SETFD, FD_CLOEXEC);
    int err = ipc_send(channel, attach_msg, attach_len, &pair[1], 1, 0);
    if (err != 0) {
        close(pair[1]);
        close(pair[0]);
        slot->disabled = 1;
        return -1;
    }
    // Keep pair[1] open until the broker acknowledges receipt so macOS XNU's unp_gc()
    // cannot reap an in-flight SCM_RIGHTS stream socket under concurrent load.
    uint32_t ack = 1;
    int ar = posix_direct_read_all(pair[0], &ack, sizeof(ack), NULL, 0, NULL);
    close(pair[1]);
    if (ar != 0 || ack != 0 || pthread_setspecific(posix_direct_key, (void *)((uintptr_t)pair[0] + 1))) {
        close(pair[0]);
        slot->disabled = 1;
        return -1;
    }
    slot->fd = pair[0];
    return pair[0];
}

// ---- Server side: sharded parallel poll() worker pool -------------------------------------------

typedef struct {
    pthread_t thread;
    pthread_mutex_t lock;
    int wake[2];
    int pending[POSIX_DIRECT_SHARD_LIMIT];
    size_t pending_count;
    int stop;
    int started;
    int (*serve)(void *ctx, int fd);
    void *ctx;
} PosixDirectShard;

static void *posix_direct_shard_loop(void *arg) {
    PosixDirectShard *shard = (PosixDirectShard *)arg;
    int local[POSIX_DIRECT_SHARD_LIMIT];
    size_t local_count = 0;
    struct pollfd pollers[1 + POSIX_DIRECT_SHARD_LIMIT];
    for (;;) {
        pollers[0] = (struct pollfd){shard->wake[0], POLLIN, 0};
        for (size_t i = 0; i < local_count; ++i) pollers[1 + i] = (struct pollfd){local[i], POLLIN, 0};
        if (poll(pollers, 1 + local_count, -1) < 0) {
            if (errno == EINTR) continue;
            break;
        }
        size_t write_idx = 0;
        for (size_t i = 0; i < local_count; ++i) {
            int fd = local[i];
            short rev = pollers[1 + i].revents;
            int dead = 0;
            if (rev & POLLIN) {
                int r;
                while ((r = shard->serve(shard->ctx, fd)) > 0) {}
                if (r < 0) dead = 1;
            }
            if (rev & (POLLHUP | POLLERR | POLLNVAL)) dead = 1;
            if (dead) close(fd);
            else local[write_idx++] = fd;
        }
        local_count = write_idx;
        if (pollers[0].revents & POLLIN) {
            char drain[32];
            while (read(shard->wake[0], drain, sizeof(drain)) > 0) {}
            pthread_mutex_lock(&shard->lock);
            int stopping = shard->stop;
            for (size_t i = 0; i < shard->pending_count; ++i) {
                if (local_count < POSIX_DIRECT_SHARD_LIMIT) local[local_count++] = shard->pending[i];
                else close(shard->pending[i]);
            }
            shard->pending_count = 0;
            pthread_mutex_unlock(&shard->lock);
            if (stopping) break;
        }
    }
    for (size_t i = 0; i < local_count; ++i) close(local[i]);
    return NULL;
}

static inline int posix_direct_shard_start(PosixDirectShard *shard, int (*serve)(void *ctx, int fd), void *ctx,
                                           const pthread_attr_t *attr) {
    if (pthread_mutex_init(&shard->lock, NULL)) return -1;
    shard->serve = serve;
    shard->ctx = ctx;
    if (pipe(shard->wake) == 0) {
        sigset_t all, saved;
        sigfillset(&all);
        if (!fcntl(shard->wake[0], F_SETFD, FD_CLOEXEC) && !fcntl(shard->wake[1], F_SETFD, FD_CLOEXEC) &&
            !fcntl(shard->wake[0], F_SETFL, O_NONBLOCK) && !pthread_sigmask(SIG_SETMASK, &all, &saved)) {
            int error = pthread_create(&shard->thread, attr, posix_direct_shard_loop, shard);
            pthread_sigmask(SIG_SETMASK, &saved, NULL);
            if (!error) {
                shard->started = 1;
                return 0;
            }
        }
        close(shard->wake[0]);
        close(shard->wake[1]);
    }
    pthread_mutex_destroy(&shard->lock);
    return -1;
}

static inline int posix_direct_shard_attach(PosixDirectShard *shard, int fd) {
    pthread_mutex_lock(&shard->lock);
    if (shard->stop || shard->pending_count >= POSIX_DIRECT_SHARD_LIMIT) {
        pthread_mutex_unlock(&shard->lock);
        return -1;
    }
    shard->pending[shard->pending_count++] = fd;
    pthread_mutex_unlock(&shard->lock);
    char b = 1;
    if (write(shard->wake[1], &b, 1) < 0) {}
    return 0;
}

static inline void posix_direct_shard_stop(PosixDirectShard *shard) {
    if (!shard->started) return;
    pthread_mutex_lock(&shard->lock);
    shard->stop = 1;
    pthread_mutex_unlock(&shard->lock);
    char b = 1;
    if (write(shard->wake[1], &b, 1) < 0) {}
    pthread_join(shard->thread, NULL);
    for (size_t i = 0; i < shard->pending_count; ++i) close(shard->pending[i]);
    shard->pending_count = 0;
    close(shard->wake[0]);
    close(shard->wake[1]);
    pthread_mutex_destroy(&shard->lock);
    shard->started = 0;
}

#endif
