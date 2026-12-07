#include "control.h"

#include "core/errno_map.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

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

// The socket's address through the directory's descriptor. -1 for a name too long for one.
static int socket_address(int directory, const char *name, struct sockaddr_un *address) {
    *address = (struct sockaddr_un){.sun_family = AF_UNIX};
    int length = snprintf(address->sun_path, sizeof(address->sun_path), "/proc/self/fd/%d/%s", directory, name);
    return length < (int)sizeof(address->sun_path) ? 0 : -1;
}

static int connect_to(int directory, const char *name) {
    struct sockaddr_un address;
    if (socket_address(directory, name, &address)) {
        errno = ENAMETOOLONG;
        return -1;
    }
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd >= 0 && connect(fd, (struct sockaddr *)&address, sizeof(address))) {
        int error = errno;
        close(fd);
        errno = error;
        fd = -1;
    }
    return fd;
}

int linux_control_listen(const char *state_dir, const char *name, char *message, size_t capacity) {
    if (capacity) *message = 0;
    int directory = open_run_directory(state_dir, 1);
    struct sockaddr_un address;
    if (directory < 0 || socket_address(directory, name, &address)) {
        snprintf(message, capacity, "cannot use %s/run for the name %s: %s", state_dir, name,
                 directory < 0 ? strerror(errno) : "the name is too long");
        if (directory >= 0) close(directory);
        return -1;
    }
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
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
    close(directory);
    if (bound && fd >= 0) close(fd);
    return bound ? -1 : fd;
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
        ssize_t count = send(fd, (const char *)data + done, size - done, MSG_NOSIGNAL);
        if (count < 0 && errno == ENOTSOCK) count = write(fd, (const char *)data + done, size - done);
        if (count < 0 && errno == EINTR) continue;
        if (count < 0) return -linux_errno_from_posix(errno);
        done += (size_t)count;
    }
    return 0;
}

static int stream_write(void *stream, const void *data, size_t size) { return write_all(*(const int *)stream, data, size); }

ControlStream linux_control_stream(int *fd) { return (ControlStream){stream_read, stream_write, fd}; }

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

int linux_control_request(const char *state_dir, const char *name, const char *command, const char *file,
                          char *message, size_t capacity) {
    int directory = open_run_directory(state_dir, 0);
    int fd = directory < 0 ? -1 : connect_to(directory, name);
    if (fd < 0) {
        // Nothing there, or nothing that answers: no instance has the name.
        int gone = errno == ENOENT || errno == ECONNREFUSED;
        snprintf(message, capacity, gone ? "no running instance is named %s%s" : "cannot reach the instance %s: %s", name,
                 gone ? "" : strerror(errno));
        if (directory >= 0) close(directory);
        return gone ? CONTROL_REJECTED : CONTROL_BROKEN;
    }
    close(directory);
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
    ControlStream stream = linux_control_stream(&fd);
    ControlSink control_sink = {sink_write, sink_publish, &sink};
    int result = kernel_control_request(&stream, command, file ? &control_sink : NULL, message, capacity);
    if (sink.fd >= 0) close(sink.fd);
    if (sink.partial[0]) unlink(sink.partial);
    close(fd);
    return result;
}
