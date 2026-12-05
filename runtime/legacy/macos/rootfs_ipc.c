#include "rootfs.h"
#include "ipc.h"
#include "instance_jobs.h"
#include "local_namespace.h"

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <unistd.h>

enum { ROOTFS_REQUEST_MAGIC = 0x33464c45, INLINE_PATH_BYTES = 1024 };

typedef struct {
    uint32_t magic, query;
    int mount[2];
    uint32_t lengths[2];
    int flags;
    mode_t mode;
    struct timespec times[2];
} RootfsPacket;

typedef struct {
    RootfsPacket header;
    char paths[INLINE_PATH_BYTES];
} RootfsMessage;

// Darwin limits Unix datagrams to 2 KiB by default. Queue larger path pairs
// in a pipe before giving the read endpoint to the broker.
static int path_pipe(const char *path, size_t first, const char *other, size_t second) {
    int ends[2];
    if (pipe(ends)) return -1;
    int error = 0;
    if (fcntl(ends[0], F_SETFD, FD_CLOEXEC) || fcntl(ends[0], F_SETFL, O_NONBLOCK) ||
        fcntl(ends[1], F_SETFL, O_NONBLOCK)) error = errno;
    if (!error) {
        struct iovec vectors[] = {{(void *)path, first}, {(void *)other, second}};
        ssize_t size;
        do { size = writev(ends[1], vectors, 2); } while (size < 0 && errno == EINTR);
        if (size != (ssize_t)(first + second)) error = size < 0 ? errno : EIO;
    }
    close(ends[1]);
    if (!error) return ends[0];
    close(ends[0]);
    errno = error;
    return -1;
}

static int read_path_pipe(int fd, char *paths, size_t size) {
    struct stat info;
    if (fstat(fd, &info)) return errno;
    if (!S_ISFIFO(info.st_mode)) return EINVAL;
    int flags = fcntl(fd, F_GETFL);
    if (flags < 0) return errno;
    if (!(flags & O_NONBLOCK)) return EINVAL;
    size_t offset = 0;
    while (offset < size) {
        ssize_t count = read(fd, paths + offset, size - offset);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) return count ? errno : EIO;
        offset += (size_t)count;
    }
    return 0;
}

static int request(int channel, enum RootfsQuery query, RootfsHandle start, const char *path,
                   RootfsHandle second, const char *other, int flags, mode_t mode, int socket,
                   const struct timespec times[2], RootfsReply *response, int *file) {
    *file = -1;
    if (channel < 0) { errno = ENOENT; return -1; }
    size_t first_length = strlen(path) + 1, next_length = strlen(other) + 1;
    if (first_length > ROOTFS_PATH_MAX || next_length > ROOTFS_PATH_MAX) { errno = ENAMETOOLONG; return -1; }
    RootfsMessage packet = {.header = {
        .magic = ROOTFS_REQUEST_MAGIC, .query = query, .mount = {start.mount, second.mount},
        .lengths = {first_length, next_length}, .flags = flags, .mode = mode,
    }};
    if (times) memcpy(packet.header.times, times, sizeof(packet.header.times));
    int fds[4];
    size_t count = 0;
    if (start.fd >= 0) fds[count++] = start.fd;
    if (second.fd >= 0) fds[count++] = second.fd;
    if (socket >= 0) fds[count++] = socket;
    int pipe_fd = -1;
    size_t length = first_length + next_length;
    size_t bytes = sizeof(packet.header);
    if (length <= sizeof(packet.paths)) {
        memcpy(packet.paths, path, first_length);
        memcpy(packet.paths + first_length, other, next_length);
        bytes += length;
    } else {
        pipe_fd = path_pipe(path, first_length, other, next_length);
        if (pipe_fd < 0) return -1;
        fds[count++] = pipe_fd;
    }
    int result = ipc_call_fds(channel, &packet, bytes, fds, count, response, sizeof(*response), file);
    int error = errno;
    if (pipe_fd >= 0) close(pipe_fd);
    if (result) { errno = error; return -1; }
    if (!response->error) return 0;
    if (*file >= 0) close(*file);
    *file = -1;
    errno = response->error;
    return -1;
}

int rootfs_at(int channel, enum RootfsQuery query, RootfsHandle start, const char *path,
              RootfsHandle second, const char *other, int flags, mode_t mode, RootfsReply *reply, int *file) {
    return request(channel, query, start, path, second, other, flags, mode, -1, NULL, reply, file);
}

int rootfs_request(int channel, enum RootfsQuery query, const char *path, RootfsReply *reply, int *file) {
    return rootfs_at(channel, query, ROOTFS_ROOT, path, ROOTFS_ROOT, "", O_RDONLY, 0, reply, file);
}

int rootfs_request_times(int channel, RootfsHandle start, const char *path, int flags,
                         const struct timespec times[2]) {
    RootfsReply reply;
    int file;
    return request(channel, ROOTFS_TIMES, start, path, ROOTFS_ROOT, "", flags, 0, -1, times, &reply, &file);
}

int rootfs_request_socket(int channel, enum RootfsQuery query, const char *path, int socket, RootfsReply *reply) {
    int file;
    int result = request(channel, query, ROOTFS_ROOT, path, ROOTFS_ROOT, "", 0, 0, socket, NULL, reply, &file);
    if (file >= 0) close(file);
    return result;
}

int rootfs_request_open(int channel, const char *path) {
    RootfsReply reply;
    int file;
    if (rootfs_request(channel, ROOTFS_OPEN, path, &reply, &file)) return -1;
    if (file < 0) errno = EIO;
    else if (reply.directory) { close(file); errno = EISDIR; return -1; }
    return file;
}

int rootfs_request_memfd(int channel) {
    RootfsReply reply;
    int file;
    if (rootfs_request(channel, ROOTFS_MEMFD_CREATE, "", &reply, &file)) return -1;
    if (file < 0) errno = EIO;
    return file;
}

int rootfs_reopen_memfd(int channel, int source, int flags) {
    RootfsReply reply;
    int file;
    if (request(channel, ROOTFS_MEMFD_REOPEN, ROOTFS_ROOT, "", ROOTFS_ROOT, "",
                flags, 0, source, NULL, &reply, &file)) return -1;
    if (file < 0) errno = EIO;
    return file;
}

int rootfs_checkpoint_desktop_stream(int channel, int snapshot, uint64_t id, int connection, int *imported) {
    char object[17];
    snprintf(object, sizeof(object), "%016" PRIx64, id);
    RootfsReply reply;
    enum RootfsQuery query = connection >= 0 ? ROOTFS_CHECKPOINT_DESKTOP_STREAM_HOLD : ROOTFS_CHECKPOINT_DESKTOP_STREAM_IMPORT;
    return request(channel, query, ROOTFS_ROOT, object, (RootfsHandle){snapshot, -1}, "", 0, 0,
                   connection, NULL, &reply, imported);
}

static int received_query(const Rootfs *fs, const RootfsMessage *message, size_t bytes, const int *fds,
                          size_t count, LocalNamespace *local, RootfsReply *response, int *file) {
    const RootfsPacket *packet = &message->header;
    unsigned query = packet->query;
    if (query > ROOTFS_CHECKPOINT_DESKTOP_STREAM_IMPORT) return EINVAL;
    size_t first = packet->lengths[0], second = packet->lengths[1];
    if (!first || first > ROOTFS_PATH_MAX || !second || second > ROOTFS_PATH_MAX) return EINVAL;
    size_t total = first + second;
    char storage[2 * ROOTFS_PATH_MAX];
    const char *payload = message->paths;
    if (total <= sizeof(message->paths)) {
        if (bytes != sizeof(*packet) + total) return EINVAL;
    } else {
        if (bytes != sizeof(*packet) || count < 2) return EINVAL;
        int error = read_path_pipe(fds[--count], storage, total);
        if (error) return error;
        payload = storage;
    }
    if (payload[first - 1] || payload[first + second - 1] || memchr(payload, 0, first - 1) ||
        memchr(payload + first, 0, second - 1)) return EINVAL;
    if (query == ROOTFS_CHECKPOINT_DESKTOP_STREAM_HOLD || query == ROOTFS_CHECKPOINT_DESKTOP_STREAM_IMPORT) {
        int holding = query == ROOTFS_CHECKPOINT_DESKTOP_STREAM_HOLD;
        uint64_t id;
        int parsed = 0;
        if (!local || count != (size_t)(2 + holding) || first != 17 || second != 1 ||
            packet->mount[0] != -1 || packet->mount[1] != -1 || packet->flags || packet->mode ||
            sscanf(payload, "%16" SCNx64 "%n", &id, &parsed) != 1 || parsed != 16 || !id) return EINVAL;
        return holding ? local_checkpoint_hold_stream(local, fds[1], id, fds[2]) :
                         local_checkpoint_import_stream(local, fds[1], id, file);
    }
    if (query == ROOTFS_MEMFD_CREATE || query == ROOTFS_MEMFD_REOPEN) {
        int reopen = query == ROOTFS_MEMFD_REOPEN;
        if (count != (size_t)(1 + reopen) || first != 1 || second != 1 ||
            packet->mount[0] != -1 || packet->mount[1] != -1 ||
            (packet->flags & O_ACCMODE) == O_ACCMODE ||
            (packet->flags & ~(O_ACCMODE | O_APPEND | O_NONBLOCK))) return EINVAL;
        return rootfs_memfd(fs, reopen ? fds[1] : -1, packet->flags, file);
    }
    if (fs->mounts[ROOT_MOUNT].fd < 0) return ENOENT;
    RootfsHandle starts[] = {ROOTFS_ROOT, ROOTFS_ROOT};
    size_t used = 1;
    for (size_t i = 0; i < 2; ++i) {
        if (packet->mount[i] == -1) continue;
        if (query >= ROOTFS_SOCKET_BIND || (i && query != ROOTFS_RENAME && query != ROOTFS_LINK) ||
            used == count || (packet->mount[i] < 0 || packet->mount[i] >= ROOTFS_MOUNT_COUNT ||
            fs->mounts[packet->mount[i]].fd < 0)) return EINVAL;
        starts[i] = (RootfsHandle){fds[used++], packet->mount[i]};
    }
    if (query < ROOTFS_SOCKET_BIND && used == count) {
        if (query == ROOTFS_TIMES)
            return rootfs_apply_times(fs, starts[0], payload, packet->flags, packet->times);
        if (query == ROOTFS_OPEN && ((packet->flags & O_ACCMODE) == O_ACCMODE ||
            (packet->flags & ~(O_ACCMODE | O_CREAT | O_EXCL | O_TRUNC | O_APPEND | O_DIRECTORY |
                               O_NOFOLLOW | O_NONBLOCK | O_SYMLINK)) ||
            ((packet->flags & O_SYMLINK) && (packet->flags & ~O_DIRECTORY) != (O_SYMLINK | O_NOFOLLOW))))
            return EINVAL;
        // In the single-threaded broker, creation modes already include the
        // calling guest's umask. Do not apply the supervisor's umask again.
        int creating = query == ROOTFS_MKDIR || (query == ROOTFS_OPEN && (packet->flags & O_CREAT));
        mode_t previous = creating ? umask(0) : 0;
        int error = rootfs_query(fs, query, starts[0], payload, starts[1], payload + first,
                                packet->flags, packet->mode, response, file);
        if (creating) umask(previous);
        int lookup_socket = error == ENOENT && (query == ROOTFS_STAT || query == ROOTFS_LSTAT);
        int chmod_socket = error == ENOENT && query == ROOTFS_CHMOD;
        int unlink_socket = (error == ENOENT || error == EROFS) && query == ROOTFS_UNLINK;
        if (local && local->names && (lookup_socket || chmod_socket || unlink_socket)) {
            char absolute[ROOTFS_PATH_MAX];
            const char *path = payload;
            if (payload[0] != '/') {
                if (rootfs_query(fs, ROOTFS_DESCRIBE, starts[0], "", ROOTFS_ROOT, "", 0, 0, response, file))
                    return error;
                int length = snprintf(absolute, sizeof(absolute), "%s/%s", response->path, payload);
                if (length < 0 || length >= (int)sizeof(absolute)) return ENAMETOOLONG;
                path = absolute;
            }
            if (lookup_socket) return local_namespace_stat(local, fs, path, &response->info);
            if (chmod_socket) return local_namespace_chmod(local, fs, path, packet->mode);
            int socket_error = local_namespace_query(local, fs, ROOTFS_SOCKET_UNLINK, path, -1, response);
            if (socket_error != ENOENT && socket_error != EINVAL) return socket_error;
        }
        return error;
    }
    if (query == ROOTFS_DEV_URANDOM && count == 1 && first == 1) {
        *file = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
        return *file < 0 ? errno : 0;
    }
    if (!local) return EINVAL;
    if (query == ROOTFS_DEV_NULL && count == 1 && first == 2 && payload[0] >= '0' && payload[0] <= '2') {
        const int modes[] = {O_RDONLY, O_WRONLY, O_RDWR};
        *file = open("/dev/null", modes[payload[0] - '0'] | O_CLOEXEC);
        return *file < 0 ? errno : 0;
    }
    if (query < ROOTFS_DEV_NULL && query >= ROOTFS_SOCKET_BIND) {
        int needs_socket = query == ROOTFS_SOCKET_BIND || query == ROOTFS_SOCKET_CONNECT;
        if (count == (size_t)(1 + needs_socket))
            return local_namespace_query(local, fs, query, payload, needs_socket ? fds[1] : -1, response);
    }
    return EINVAL;
}

void rootfs_serve(const Rootfs *fs, int channel, LocalNamespace *local, InstanceJobs *jobs) {
    union { RootfsMessage fs; JobRequest job; uint32_t magic; } packet;
    int fds[4];
    size_t count;
    ssize_t size = ipc_receive(channel, &packet, sizeof(packet), fds, 3, &count, MSG_DONTWAIT);
    if (size < 0 || !count) return;
    if (size == sizeof(JobRequest) && packet.magic == INSTANCE_JOB_MAGIC && count <= 2 &&
        (jobs || packet.job.operation == JOB_TTY_SET_STREAM_MODE)) {
        instance_jobs_serve(jobs, &packet.job, fds[0], count == 2 ? fds[1] : -1);
    } else {
        RootfsReply response = {.error = EINVAL};
        int file = -1;
        if (size >= (ssize_t)sizeof(RootfsPacket) && packet.magic == ROOTFS_REQUEST_MAGIC)
            response.error = received_query(fs, &packet.fs, (size_t)size, fds, count, local, &response, &file);
        ipc_send(fds[0], &response, sizeof(response), &file, file >= 0 ? 1 : 0, MSG_DONTWAIT);
        if (file >= 0) close(file);
    }
    for (size_t i = 0; i < count; ++i) close(fds[i]);
}
