#include "control.h"

#include "host/posix/errno_map.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <termios.h>
#include <unistd.h>

#ifdef __linux__
// A send that finds the other end gone fails with EPIPE, and raises no SIGPIPE.
enum { NO_SIGNAL = MSG_NOSIGNAL };
#else
// macOS: the sockets say so themselves (SO_NOSIGPIPE, own_socket).
enum { NO_SIGNAL = 0 };
#endif

// Makes `fd`, a socket this process got, close on exec and raise no SIGPIPE. -1 with errno.
static int own_socket(int fd) {
    if (fcntl(fd, F_SETFD, FD_CLOEXEC)) return -1;
#ifdef SO_NOSIGPIPE
    int on = 1;
    if (setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof(on))) return -1;
#endif
    return 0;
}

// A stream socket of this process's own. -1 with errno.
static int stream_socket(void) {
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd >= 0 && own_socket(fd)) {
        int error = errno;
        close(fd);
        errno = error;
        fd = -1;
    }
    return fd;
}

// Opens STATE_DIR/run, making it and STATE_DIR when `make`. -1 with errno.
static int open_run_directory(const char *state_dir, int make) {
    char path[PATH_MAX];
    if (snprintf(path, sizeof(path), "%s/run", state_dir) >= (int)sizeof(path)) {
        errno = ENAMETOOLONG;
        return -1;
    }
    if (make && ((mkdir(state_dir, 0700) && errno != EEXIST) || (mkdir(path, 0700) && errno != EEXIST))) return -1;
    return open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
}

// The socket's address: through the directory's descriptor on Linux, its path elsewhere. -1 for
// a name too long for one.
static int socket_address(int directory, const char *name, struct sockaddr_un *address) {
    *address = (struct sockaddr_un){.sun_family = AF_UNIX};
#ifdef __linux__
    int length = snprintf(address->sun_path, sizeof(address->sun_path), "/proc/self/fd/%d/%s", directory, name);
#else
    char path[PATH_MAX];
    if (fcntl(directory, F_GETPATH, path)) return -1;
    int length = snprintf(address->sun_path, sizeof(address->sun_path), "%s/%s", path, name);
#endif
    return length < (int)sizeof(address->sun_path) ? 0 : -1;
}

static int connect_to(int directory, const char *name) {
    struct sockaddr_un address;
    if (socket_address(directory, name, &address)) {
        errno = ENAMETOOLONG;
        return -1;
    }
    int fd = stream_socket();
    if (fd >= 0 && connect(fd, (struct sockaddr *)&address, sizeof(address))) {
        int error = errno;
        close(fd);
        errno = error;
        fd = -1;
    }
    return fd;
}

int posix_control_listen(const char *state_dir, const char *name, PosixControlName *taken, char *message,
                         size_t capacity) {
    if (capacity) *message = 0;
    *taken = (PosixControlName){.listener = -1, .directory = -1};
    int directory = open_run_directory(state_dir, 1);
    struct sockaddr_un address;
    if (directory < 0 || strlen(name) >= sizeof(taken->name) || socket_address(directory, name, &address)) {
        snprintf(message, capacity, "cannot use %s/run for the name %s: %s", state_dir, name,
                 directory < 0 ? strerror(errno) : "the name is too long");
        if (directory >= 0) close(directory);
        return -1;
    }
    int fd = stream_socket();
    // The socket is this user's alone from the moment it has a name.
    mode_t mask = umask(0177);
    int bound = fd < 0 ? -1 : bind(fd, (struct sockaddr *)&address, sizeof(address));
    if (bound && fd >= 0 && errno == EADDRINUSE) {
        // A name is taken while something answers at it; what a dead instance left is not.
        int other = connect_to(directory, name);
        if (other >= 0) {
            close(other);
            snprintf(message, capacity, "an instance named %s is running", name);
        } else if (errno == ECONNREFUSED && !unlinkat(directory, name, 0)) {
            bound = bind(fd, (struct sockaddr *)&address, sizeof(address));
        }
    }
    umask(mask);
    if (bound && !*message) snprintf(message, capacity, "cannot take the name %s: %s", name, strerror(errno));
    if (!bound && listen(fd, 8)) {
        snprintf(message, capacity, "cannot listen as %s: %s", name, strerror(errno));
        bound = -1;
    }
    if (bound) {
        if (fd >= 0) close(fd);
        close(directory);
        return -1;
    }
    taken->listener = fd;
    taken->directory = directory;
    snprintf(taken->name, sizeof(taken->name), "%s", name);
    return 0;
}

void posix_control_forget(PosixControlName *taken) {
    if (taken->listener >= 0) close(taken->listener);
    if (taken->directory >= 0) close(taken->directory);
    taken->listener = taken->directory = -1;
}

void posix_control_release(PosixControlName *taken) {
    if (taken->listener >= 0) unlinkat(taken->directory, taken->name, 0);
    posix_control_forget(taken);
}

int posix_control_hand(int pair, int client, const char *line) {
    union {
        struct cmsghdr header;
        char space[CMSG_SPACE(sizeof(int))];
    } control = {0};
    struct iovec text = {(void *)(uintptr_t)line, strlen(line) + 1};
    struct msghdr message = {.msg_iov = &text, .msg_iovlen = 1, .msg_control = &control, .msg_controllen = sizeof(control)};
    control.header = (struct cmsghdr){.cmsg_len = CMSG_LEN(sizeof(int)), .cmsg_level = SOL_SOCKET, .cmsg_type = SCM_RIGHTS};
    memcpy(CMSG_DATA(&control.header), &client, sizeof(client));
    for (;;) {
        if (sendmsg(pair, &message, MSG_DONTWAIT | NO_SIGNAL) >= 0) return 0;
        if (errno != EINTR) return -linux_errno_from_posix(errno);
    }
}

int posix_control_take(int pair, int *client, char *line) {
    for (;;) {
        union {
            struct cmsghdr header;
            char space[CMSG_SPACE(sizeof(int))];
        } control;
        struct iovec text = {line, CONTROL_LINE_BYTES};
        struct msghdr message = {.msg_iov = &text, .msg_iovlen = 1, .msg_control = &control, .msg_controllen = sizeof(control)};
        ssize_t size = recvmsg(pair, &message, 0);
        if (size < 0 && errno == EINTR) continue;
        if (size < 0) return -linux_errno_from_posix(errno);
        if (!size) return -LINUX_EPIPE;
        struct cmsghdr *header = CMSG_FIRSTHDR(&message);
        int whole = header && header->cmsg_level == SOL_SOCKET && header->cmsg_type == SCM_RIGHTS &&
                    header->cmsg_len == CMSG_LEN(sizeof(int));
        if (whole) memcpy(client, CMSG_DATA(header), sizeof(*client));
        // A line is what the broker sent whole, ended by its zero.
        if (whole && !(message.msg_flags & (MSG_TRUNC | MSG_CTRUNC)) && !line[size - 1] && !own_socket(*client)) return 0;
        if (whole) close(*client);
    }
}

void posix_control_clients_init(PosixControlClients *clients) {
    *clients = (PosixControlClients){0};
    for (size_t i = 0; i < POSIX_CONTROL_PENDING; ++i) clients->slots[i].fd = -1;
}

void posix_control_clients_destroy(PosixControlClients *clients) {
    for (size_t i = 0; i < POSIX_CONTROL_PENDING; ++i)
        if (clients->slots[i].fd >= 0) close(clients->slots[i].fd);
    posix_control_clients_init(clients);
}

void posix_control_clients_waits(const PosixControlClients *clients, struct pollfd *waits) {
    for (size_t i = 0; i < POSIX_CONTROL_PENDING; ++i)
        waits[i] = (struct pollfd){.fd = clients->slots[i].fd, .events = POLLIN};
}

void posix_control_clients_accept(PosixControlClients *clients, int listener) {
    int client = posix_control_accept(listener);
    if (client < 0) return;
    size_t slot = 0;
    for (size_t i = 0; i < POSIX_CONTROL_PENDING; ++i) {
        if (clients->slots[i].fd < 0) {
            slot = i;
            break;
        }
        if (clients->slots[i].order < clients->slots[slot].order) slot = i;
    }
    if (clients->slots[slot].fd >= 0) close(clients->slots[slot].fd); // the one that has waited longest
    clients->slots[slot].fd = client;
    clients->slots[slot].order = ++clients->order;
    clients->slots[slot].used = 0;
}

int posix_control_clients_read(PosixControlClients *clients, size_t slot, char *out) {
    int client = clients->slots[slot].fd;
    char *line = clients->slots[slot].line;
    size_t used = clients->slots[slot].used;
    if (client < 0) return -1;
    ssize_t seen = recv(client, line + used, CONTROL_LINE_BYTES - used, MSG_PEEK | MSG_DONTWAIT);
    if (seen < 0 && (errno == EAGAIN || errno == EINTR)) return -1;
    char *end = seen > 0 ? memchr(line + used, '\n', (size_t)seen) : NULL;
    size_t take = end ? (size_t)(end - (line + used)) + 1 : seen > 0 ? (size_t)seen : 0;
    if (!take || recv(client, line + used, take, MSG_DONTWAIT) != (ssize_t)take ||
        (!end && used + take == CONTROL_LINE_BYTES)) {
        // Gone, or what it sends is no command line.
        close(client);
        clients->slots[slot].fd = -1;
        return -1;
    }
    clients->slots[slot].used = used + take;
    if (!end) return -1;
    *end = 0;
    memcpy(out, line, (size_t)(end - line) + 1);
    clients->slots[slot].fd = -1;
    return client;
}

// The process at the other end of the connected socket `fd`, or 0 when the host does not say.
static long peer_pid(int fd) {
#ifdef __linux__
    struct ucred peer = {0};
    socklen_t size = sizeof(peer);
    return getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &peer, &size) ? 0 : (long)peer.pid;
#else
    pid_t pid = 0;
    socklen_t size = sizeof(pid);
    return getsockopt(fd, SOL_LOCAL, LOCAL_PEERPID, &pid, &size) ? 0 : (long)pid;
#endif
}

int posix_control_accept(int listener) {
    for (;;) {
        int fd = accept(listener, NULL, NULL);
        if (fd < 0 && errno == EINTR) continue;
        if (fd >= 0 && own_socket(fd)) {
            int error = errno;
            close(fd);
            errno = error;
            fd = -1;
        }
        return fd;
    }
}

int posix_control_list(const char *state_dir, void (*each)(void *context, const PosixControlListed *listed),
                       void *context) {
    int directory = open_run_directory(state_dir, 0);
    if (directory < 0) return errno == ENOENT ? 0 : -linux_errno_from_posix(errno);
    int copy = dup(directory);
    DIR *entries = copy < 0 ? NULL : fdopendir(copy);
    if (!entries) {
        int error = -linux_errno_from_posix(errno);
        if (copy >= 0) close(copy);
        close(directory);
        return error;
    }
    for (struct dirent *entry; (entry = readdir(entries));) {
        if (entry->d_name[0] == '.') continue;
        int fd = connect_to(directory, entry->d_name);
        if (fd < 0) {
            // Nothing answers: what a dead instance left.
            if (errno == ECONNREFUSED) unlinkat(directory, entry->d_name, 0);
            continue;
        }
        long pid = peer_pid(fd);
        close(fd);
        each(context, &(PosixControlListed){.name = entry->d_name, .pid = pid});
    }
    closedir(entries);
    close(directory);
    return 0;
}

static int stream_read(void *stream, void *data, size_t size) {
    int fd = *(const int *)stream;
    for (size_t done = 0; done < size;) {
        ssize_t count = read(fd, (char *)data + done, size - done);
        if (count < 0 && errno == EINTR) continue;
        if (count < 0) return -linux_errno_from_posix(errno);
        if (!count) return -LINUX_EPIPE;
        done += (size_t)count;
    }
    return 0;
}

static int write_all(int fd, const void *data, size_t size) {
    for (size_t done = 0; done < size;) {
        ssize_t count = send(fd, (const char *)data + done, size - done, NO_SIGNAL);
        if (count < 0 && errno == ENOTSOCK) count = write(fd, (const char *)data + done, size - done);
        if (count < 0 && errno == EINTR) continue;
        if (count < 0) return -linux_errno_from_posix(errno);
        done += (size_t)count;
    }
    return 0;
}

static int stream_write(void *stream, const void *data, size_t size) { return write_all(*(const int *)stream, data, size); }

ControlStream posix_control_stream(int *fd) { return (ControlStream){stream_read, stream_write, fd}; }

// A snapshot on its way to `path`: written beside it, and renamed to it once it is whole and on
// the disk, so that whoever sees `path` sees a whole snapshot.
typedef struct {
    int fd;
    const char *path;
    char partial[PATH_MAX];
} FileSink;

static int sink_write(void *sink, const void *data, size_t size) { return write_all(((FileSink *)sink)->fd, data, size); }

static int sink_publish(void *context) {
    FileSink *sink = context;
    if (fsync(sink->fd) || rename(sink->partial, sink->path)) return -linux_errno_from_posix(errno);
    sink->partial[0] = 0;
    return 0;
}

// Connects to the instance `name` of `state_dir`: the descriptor, or -1 with the reason in `message`
// and what it means in *result (CONTROL_REJECTED: no instance has the name; CONTROL_BROKEN).
static int connect_instance(const char *state_dir, const char *name, int *result, char *message, size_t capacity) {
    int directory = open_run_directory(state_dir, 0);
    int fd = directory < 0 ? -1 : connect_to(directory, name);
    if (fd < 0) {
        // Nothing there, or nothing that answers: no instance has the name.
        int gone = errno == ENOENT || errno == ECONNREFUSED;
        snprintf(message, capacity, gone ? "no running instance is named %s%s" : "cannot reach the instance %s: %s", name,
                 gone ? "" : strerror(errno));
        *result = gone ? CONTROL_REJECTED : CONTROL_BROKEN;
    }
    if (directory >= 0) close(directory);
    return fd;
}

int posix_control_request(const char *state_dir, const char *name, const char *command, const char *file,
                          char *message, size_t capacity) {
    int result;
    int fd = connect_instance(state_dir, name, &result, message, capacity);
    if (fd < 0) return result;
    FileSink sink = {.fd = -1, .path = file};
    if (file) {
        if (snprintf(sink.partial, sizeof(sink.partial), "%s.partial", file) < (int)sizeof(sink.partial))
            sink.fd = open(sink.partial, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
        if (sink.fd < 0) {
            snprintf(message, capacity, "cannot create %s.partial: %s", file, strerror(errno));
            close(fd);
            return CONTROL_BROKEN;
        }
    }
    ControlStream stream = posix_control_stream(&fd);
    ControlSink control_sink = {sink_write, sink_publish, &sink};
    result = kernel_control_request(&stream, command, file ? &control_sink : NULL, message, capacity);
    if (sink.fd >= 0) close(sink.fd);
    if (sink.partial[0]) unlink(sink.partial);
    close(fd);
    return result;
}

int posix_control_take_request(int fd, void **data, size_t *size, int streams[3]) {
    unsigned char header[CONTROL_HEADER_BYTES];
    union {
        struct cmsghdr header;
        char space[CMSG_SPACE(3 * sizeof(int))];
    } control;
    struct iovec bytes = {header, sizeof(header)};
    struct msghdr message = {.msg_iov = &bytes, .msg_iovlen = 1, .msg_control = &control, .msg_controllen = sizeof(control)};
    ssize_t got;
    do got = recvmsg(fd, &message, MSG_WAITALL);
    while (got < 0 && errno == EINTR);
    if (got < 0) return -linux_errno_from_posix(errno);
    // The streams came with the frame's first bytes, all three, or the request is no request.
    struct cmsghdr *rights = CMSG_FIRSTHDR(&message);
    int whole = rights && rights->cmsg_level == SOL_SOCKET && rights->cmsg_type == SCM_RIGHTS;
    size_t count = whole ? (rights->cmsg_len - CMSG_LEN(0)) / sizeof(int) : 0;
    int received[3] = {-1, -1, -1};
    if (whole) memcpy(received, CMSG_DATA(rights), (count < 3 ? count : 3) * sizeof(int));
    for (size_t i = 0; i < 3 && i < count; ++i) fcntl(received[i], F_SETFD, FD_CLOEXEC);
    int error = got != (ssize_t)sizeof(header) ? -LINUX_EPIPE
              : count != 3 || (message.msg_flags & MSG_CTRUNC) ? -LINUX_EPROTO
              : kernel_control_request_size(header, size);
    void *bytes_in = NULL;
    if (!error && !(bytes_in = malloc(*size ? *size : 1))) error = -LINUX_ENOMEM;
    if (!error) {
        ControlStream stream = posix_control_stream(&fd);
        error = stream.read(stream.stream, bytes_in, *size);
    }
    if (error) {
        free(bytes_in);
        for (size_t i = 0; i < 3 && i < count; ++i) close(received[i]);
        return error;
    }
    *data = bytes_in;
    memcpy(streams, received, sizeof(received));
    return 0;
}

static int exec_winch_pipe[2] = {-1, -1};

static void on_exec_winch(int signal) {
    (void)signal;
    if (exec_winch_pipe[1] >= 0) (void)!write(exec_winch_pipe[1], "", 1);
}

static int send_exec_request(const char *state_dir, const char *name, const void *request, size_t size,
                             const int streams[3], int *out_fd, char *message, size_t capacity) {
    int result;
    int fd = connect_instance(state_dir, name, &result, message, capacity);
    if (fd < 0) return result;
    // The line, then the frame with the streams on its first bytes: the broker reads the line and
    // no further, and hands the connection on.
    unsigned char header[CONTROL_HEADER_BYTES];
    kernel_control_frame_header(header, CONTROL_REQUEST, size);
    union {
        struct cmsghdr header;
        char space[CMSG_SPACE(3 * sizeof(int))];
    } control = {0};
    control.header = (struct cmsghdr){.cmsg_len = CMSG_LEN(3 * sizeof(int)), .cmsg_level = SOL_SOCKET,
                                      .cmsg_type = SCM_RIGHTS};
    memcpy(CMSG_DATA(&control.header), streams, 3 * sizeof(int));
    struct iovec bytes = {header, sizeof(header)};
    struct msghdr frame = {.msg_iov = &bytes, .msg_iovlen = 1, .msg_control = &control, .msg_controllen = sizeof(control)};
    int error = write_all(fd, "exec\n", 5);
    if (!error) {
        ssize_t sent;
        do sent = sendmsg(fd, &frame, NO_SIGNAL);
        while (sent < 0 && errno == EINTR);
        error = sent == (ssize_t)sizeof(header) ? 0 : -linux_errno_from_posix(sent < 0 ? errno : EPIPE);
    }
    if (!error) error = write_all(fd, request, size);
    if (error) {
        snprintf(message, capacity, "cannot send the request (%d)", error);
        close(fd);
        return CONTROL_BROKEN;
    }
    *out_fd = fd;
    return CONTROL_OK;
}

int posix_control_exec(const char *state_dir, const char *name, const void *request, size_t size,
                       const int streams[3], int32_t *status, char *message, size_t capacity) {
    int fd = -1;
    int result = send_exec_request(state_dir, name, request, size, streams, &fd, message, capacity);
    if (result != CONTROL_OK) return result;
    ControlStream stream = posix_control_stream(&fd);
    result = kernel_control_exec_wait(&stream, status, message, capacity);
    close(fd);
    return result;
}

int posix_control_exec_tty(const char *state_dir, const char *name, const void *request, size_t size,
                           int slave, int master, int interactive, int32_t *status, char *message,
                           size_t capacity) {
    const int streams[3] = {slave, slave, slave};
    int fd = -1;
    int result = send_exec_request(state_dir, name, request, size, streams, &fd, message, capacity);
    close(slave);
    if (result != CONTROL_OK) return result;

    struct termios saved;
    int raw = 0;
    if (interactive && isatty(STDIN_FILENO) && !tcgetattr(STDIN_FILENO, &saved)) {
        struct termios mode = saved;
        cfmakeraw(&mode);
        raw = !tcsetattr(STDIN_FILENO, TCSANOW, &mode);
    }
    if ((isatty(STDOUT_FILENO) || isatty(STDIN_FILENO)) && exec_winch_pipe[0] < 0 && !pipe(exec_winch_pipe)) {
        for (int i = 0; i < 2; ++i) fcntl(exec_winch_pipe[i], F_SETFD, FD_CLOEXEC);
        fcntl(exec_winch_pipe[1], F_SETFL, O_NONBLOCK);
        struct sigaction action = {.sa_handler = on_exec_winch};
        sigemptyset(&action.sa_mask);
        sigaction(SIGWINCH, &action, NULL);
    }

    int stdin_fd = interactive ? STDIN_FILENO : -1;
    int winch_fd = exec_winch_pipe[0];
    int master_open = 1;
    for (;;) {
        struct pollfd pfds[4] = {
            {fd, POLLIN, 0},
            {master_open ? master : -1, POLLIN, 0},
            {stdin_fd, POLLIN, 0},
            {winch_fd, POLLIN, 0},
        };
        int ready = poll(pfds, 4, -1);
        if (ready < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (pfds[1].revents & (POLLIN | POLLHUP | POLLERR)) {
            char buf[4096];
            ssize_t n = read(master, buf, sizeof(buf));
            if (n > 0) {
                (void)write_all(STDOUT_FILENO, buf, (size_t)n);
            } else if (n == 0 || (errno != EINTR && errno != EAGAIN)) {
                master_open = 0;
            }
        }
        if (pfds[2].revents & (POLLIN | POLLHUP | POLLERR)) {
            char buf[1024];
            ssize_t n = read(stdin_fd, buf, sizeof(buf));
            if (n > 0) {
                (void)write_all(master, buf, (size_t)n);
            } else if (n == 0 || (errno != EINTR && errno != EAGAIN)) {
                stdin_fd = -1;
            }
        }
        if (pfds[3].revents & POLLIN) {
            char drain[32];
            (void)!read(winch_fd, drain, sizeof(drain));
            struct winsize ws;
            if (!ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) || !ioctl(STDIN_FILENO, TIOCGWINSZ, &ws))
                (void)ioctl(master, TIOCSWINSZ, &ws);
        }
        if (pfds[0].revents & (POLLIN | POLLHUP | POLLERR)) break;
    }

    if (master_open) {
        int flags = fcntl(master, F_GETFL);
        if (flags >= 0) fcntl(master, F_SETFL, flags | O_NONBLOCK);
        char buf[4096];
        for (;;) {
            ssize_t n = read(master, buf, sizeof(buf));
            if (n > 0) (void)write_all(STDOUT_FILENO, buf, (size_t)n);
            else if (n < 0 && errno == EINTR) continue;
            else break;
        }
    }
    if (raw) tcsetattr(STDIN_FILENO, TCSANOW, &saved);

    ControlStream stream = posix_control_stream(&fd);
    result = kernel_control_exec_wait(&stream, status, message, capacity);
    close(fd);
    return result;
}
