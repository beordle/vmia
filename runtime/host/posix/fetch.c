// TCP connections and files of trusted roots on a POSIX system (core/fetch/fetch_host.h,
// refactor/34-fetch.md, section 3). The system's own part is host/posix/fetch.h's.

#include "host/posix/fetch.h"

#include "core/fetch/fetch_host.h"
#include "host/posix/host_net_broker.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <poll.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

enum {
    ATTEMPT_SECONDS = 10,          // one address of a name, at most
    ROOTS_FILE_MAX = 64 << 20,     // a file of roots, at most
};

struct FetchSocket {
    int fd;
};

static int fail(char *message, size_t capacity, const char *format, ...) {
    if (capacity) {
        va_list arguments;
        va_start(arguments, format);
        vsnprintf(message, capacity, format, arguments);
        va_end(arguments);
    }
    return -1;
}

static long long now_ms(void) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (long long)now.tv_sec * 1000 + now.tv_nsec / 1000000;
}

// Connects `fd` to `address` within `timeout_ms`. 0, or an errno value.
static int connect_within(int fd, const struct sockaddr *address, socklen_t length, long long timeout_ms) {
    int flags = fcntl(fd, F_GETFL);
    if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0) return errno;
    if (connect(fd, address, length) < 0) {
        if (errno != EINPROGRESS) return errno;
        long long deadline = now_ms() + timeout_ms;
        for (;;) {
            struct pollfd poll_fd = {.fd = fd, .events = POLLOUT};
            long long left = deadline - now_ms();
            if (left <= 0) return ETIMEDOUT;
            int ready = poll(&poll_fd, 1, (int)left);
            if (ready < 0 && errno == EINTR) continue;
            if (ready < 0) return errno;
            if (!ready) return ETIMEDOUT;
            break;
        }
        int error = 0;
        socklen_t size = sizeof(error);
        if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &size) < 0) return errno;
        if (error) return error;
    }
    if (fcntl(fd, F_SETFL, flags) < 0) return errno;
    return 0;
}

FetchSocket *fetch_socket_connect(const char *host, unsigned port, char *message, size_t capacity) {
    char service[8];
    snprintf(service, sizeof(service), "%u", port);
    struct addrinfo hints;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags = AI_NUMERICSERV;
    struct addrinfo *found = NULL;
    int status = getaddrinfo(host, service, &hints, &found);
    if (status) {
        fail(message, capacity, "cannot find the address of %s: %s", host, gai_strerror(status));
        return NULL;
    }
    long long deadline = now_ms() + FETCH_CONNECT_SECONDS * 1000LL;
    int error = ETIMEDOUT, fd = -1;
    for (struct addrinfo *address = found; address; address = address->ai_next) {
        long long left = deadline - now_ms();
        if (left <= 0) break;
        fd = posix_host_socket(address->ai_family, address->ai_socktype, address->ai_protocol);
        if (fd < 0) {
            error = errno;
            continue;
        }
        (void)fcntl(fd, F_SETFD, FD_CLOEXEC);
        error = connect_within(fd, address->ai_addr, address->ai_addrlen,
                               left < ATTEMPT_SECONDS * 1000LL ? left : ATTEMPT_SECONDS * 1000LL);
        if (!error) break;
        close(fd);
        fd = -1;
    }
    freeaddrinfo(found);
    if (fd < 0) {
        fail(message, capacity, "cannot connect to %s port %u: %s", host, port, strerror(error));
        return NULL;
    }
    // Nothing for FETCH_IDLE_SECONDS is a failure; a closed peer is not a SIGPIPE.
    struct timeval idle = {.tv_sec = FETCH_IDLE_SECONDS};
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &idle, sizeof(idle));
    (void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &idle, sizeof(idle));
#ifdef SO_NOSIGPIPE
    int on = 1;
    (void)setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof(on));
#endif
    FetchSocket *socket_ = malloc(sizeof(*socket_));
    if (!socket_) {
        close(fd);
        fail(message, capacity, "out of memory");
        return NULL;
    }
    socket_->fd = fd;
    return socket_;
}

long fetch_socket_send(FetchSocket *socket_, const void *data, size_t size, char *message, size_t capacity) {
#ifdef MSG_NOSIGNAL
    int flags = MSG_NOSIGNAL;
#else
    int flags = 0;
#endif
    for (;;) {
        ssize_t sent = send(socket_->fd, data, size, flags);
        if (sent >= 0) return (long)sent;
        if (errno == EINTR) continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK)
            return fail(message, capacity, "nothing could be sent for %d seconds", FETCH_IDLE_SECONDS);
        return fail(message, capacity, "%s", strerror(errno));
    }
}

long fetch_socket_receive(FetchSocket *socket_, void *buffer, size_t capacity, char *message, size_t message_capacity) {
    for (;;) {
        ssize_t got = recv(socket_->fd, buffer, capacity, 0);
        if (got >= 0) return (long)got;
        if (errno == EINTR) continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK)
            return fail(message, message_capacity, "nothing came for %d seconds", FETCH_IDLE_SECONDS);
        return fail(message, message_capacity, "%s", strerror(errno));
    }
}

void fetch_socket_close(FetchSocket *socket_) {
    if (!socket_) return;
    close(socket_->fd);
    free(socket_);
}

// ---- Files of trusted roots

// Gives `add` the bytes of the file `path`: 1, or 0 when it is not a regular file that can be read
// (an error, with why in `message`, when `must`), or -1 when `add` failed.
static int give_file(const char *path, FetchAddRoots add, void *context, int must, char *message, size_t capacity) {
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    struct stat status;
    if (fd < 0 || fstat(fd, &status) || !S_ISREG(status.st_mode) || status.st_size > ROOTS_FILE_MAX) {
        int error = fd < 0 ? errno : 0;
        if (fd >= 0) close(fd);
        if (!must) return 0;
        return fail(message, capacity, "cannot read the roots %s: %s", path,
                    error ? strerror(error) : "not a regular file, or too large");
    }
    size_t size = (size_t)status.st_size, got = 0;
    unsigned char *bytes = malloc(size ? size : 1);
    if (!bytes) {
        close(fd);
        return fail(message, capacity, "out of memory");
    }
    while (got < size) {
        ssize_t n = read(fd, bytes + got, size - got);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        got += (size_t)n;
    }
    close(fd);
    int result = 1;
    if (got != size) result = must ? fail(message, capacity, "cannot read the roots %s", path) : 0;
    else if (add(context, bytes, size)) result = fail(message, capacity, "out of memory");
    free(bytes);
    return result;
}

// Each file of the directory `path` (names starting with '.' left out). How many were given, or
// -1.
static int give_directory(const char *path, FetchAddRoots add, void *context, int must, char *message, size_t capacity) {
    DIR *directory = opendir(path);
    if (!directory) return must ? fail(message, capacity, "cannot read the roots %s: %s", path, strerror(errno)) : 0;
    int given = 0;
    struct dirent *entry;
    while ((entry = readdir(directory))) {
        if (entry->d_name[0] == '.') continue;
        char file[4096];
        if ((size_t)snprintf(file, sizeof(file), "%s/%s", path, entry->d_name) >= sizeof(file)) continue;
        int status = give_file(file, add, context, 0, message, capacity);
        if (status < 0) {
            closedir(directory);
            return -1;
        }
        given += status;
    }
    closedir(directory);
    return given;
}

int fetch_trust_roots(const char *file, const char *directory, FetchAddRoots add, void *context, char *message,
                      size_t capacity) {
    if (file || directory) {
        int given = 0;
        if (file) {
            int status = give_file(file, add, context, 1, message, capacity);
            if (status < 0) return -1;
            given += status;
        }
        if (directory) {
            int status = give_directory(directory, add, context, 1, message, capacity);
            if (status < 0) return -1;
            given += status;
        }
        if (!given) return fail(message, capacity, "there are no files of roots in %s", directory);
        return given;
    }
    for (const char *const *path = posix_fetch_root_files; *path; ++path) {
        int status = give_file(*path, add, context, 0, message, capacity);
        if (status) return status;
    }
    if (posix_fetch_root_directory) {
        int status = give_directory(posix_fetch_root_directory, add, context, 0, message, capacity);
        if (status) return status;
    }
    if (posix_fetch_host_verifies) return 0;
    return fail(message, capacity,
                "no trusted root certificates were found where this system keeps them: name a file of them with "
                "SSL_CERT_FILE");
}
