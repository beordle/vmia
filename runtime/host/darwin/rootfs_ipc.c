// The broker channel's requests for the guest's host directories (rootfs.h): the worker's calls and
// the launcher's answers.

#include "rootfs.h"
#include "../posix/ipc.h"
#include "instance_jobs.h"
#include "local_namespace.h"
#include "host/posix/errno_map.h"

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <unistd.h>

enum { ROOTFS_REQUEST_MAGIC = 0x34464c45, INLINE_PATH_BYTES = 1024 };

// A request as it travels. The descriptors follow the reply channel in this order: the nodes'
// that are not a mount's root, the socket, and a pipe holding the paths when they do not fit.
typedef struct {
    uint32_t magic, query;
    int32_t mounts[2];
    uint32_t node_fds; // bit i: node i comes with a descriptor
    uint32_t lengths[2];
    uint64_t flags;
    uint32_t mode, uid, gid;
    KernelTimespec times[2];
    KernelOwner owner;
    int32_t stage;
} RootfsPacket;

typedef struct {
    RootfsPacket header;
    char paths[INLINE_PATH_BYTES];
} RootfsMessage;

static int socket_query(unsigned query) {
    return query >= ROOTFS_SOCKET_BIND && query <= ROOTFS_SOCKET_CONNECT_INODE;
}

static int socket_argument(unsigned query) {
    return query == ROOTFS_SOCKET_BIND || query == ROOTFS_SOCKET_CONNECT ||
           query == ROOTFS_SOCKET_BIND_INODE || query == ROOTFS_SOCKET_CONNECT_INODE;
}

int rootfs_host_error(int error) {
    error = -error;
    if (error <= LINUX_ERANGE) return error;
    if (error == LINUX_ELOOP) return ELOOP;
    if (error == LINUX_ENAMETOOLONG) return ENAMETOOLONG;
    return EINVAL;
}

// Darwin limits Unix datagrams to 2 KiB by default. Larger paths go through a pipe whose read
// end goes to the launcher.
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

// ---- The worker's side --------------------------------------------------------------------------

static int channel_error(unsigned query, int error) {
    return socket_query(query) ? error : linux_errno_from_posix(error);
}

int rootfs_call(int channel, const RootfsRequest *request, RootfsReply *reply, int *file) {
    *file = -1;
    unsigned query = request->query;
    if (channel < 0) return channel_error(query, ENOENT);
    const char *path = request->paths[0] ? request->paths[0] : "";
    const char *other = request->paths[1] ? request->paths[1] : "";
    size_t first_length = strlen(path) + 1, next_length = strlen(other) + 1;
    if (first_length > ROOTFS_PATH_MAX || next_length > ROOTFS_PATH_MAX) return channel_error(query, ENAMETOOLONG);
    RootfsMessage packet = {.header = {
        .magic = ROOTFS_REQUEST_MAGIC, .query = query,
        .mounts = {request->nodes[0].mount, request->nodes[1].mount},
        .lengths = {(uint32_t)first_length, (uint32_t)next_length},
        .flags = request->flags, .mode = request->mode, .uid = request->uid, .gid = request->gid,
        .times = {request->times[0], request->times[1]},
        .owner = request->owner, .stage = request->stage,
    }};
    int fds[4];
    size_t count = 0;
    for (int i = 0; i < 2; ++i)
        if (request->nodes[i].fd >= 0) {
            packet.header.node_fds |= 1u << i;
            fds[count++] = request->nodes[i].fd;
        }
    if (socket_argument(query)) fds[count++] = request->socket;
    int pipe_fd = -1;
    size_t length = first_length + next_length;
    size_t bytes = sizeof(packet.header);
    if (length <= sizeof(packet.paths)) {
        memcpy(packet.paths, path, first_length);
        memcpy(packet.paths + first_length, other, next_length);
        bytes += length;
    } else {
        pipe_fd = path_pipe(path, first_length, other, next_length);
        if (pipe_fd < 0) return channel_error(query, errno);
        fds[count++] = pipe_fd;
    }
    int result = ipc_call_fds(channel, &packet, bytes, fds, count, reply, sizeof(*reply), file);
    int error = errno;
    if (pipe_fd >= 0) close(pipe_fd);
    if (result) return channel_error(query, error);
    if (reply->error && *file >= 0) {
        close(*file);
        *file = -1;
    }
    return reply->error;
}

// ---- The launcher's side ------------------------------------------------------------------------

// The request in `message`, with its paths in `storage` when they came through a pipe. `fds`
// starts with the reply channel. Returns 0 or a host errno.
static int unpack(const Rootfs *fs, const RootfsMessage *message, size_t bytes, const int *fds, size_t count,
                  char storage[2 * ROOTFS_PATH_MAX], RootfsRequest *request) {
    const RootfsPacket *packet = &message->header;
    unsigned query = packet->query;
    if (query >= ROOTFS_QUERY_COUNT || (packet->node_fds & ~3u)) return EINVAL;
    size_t first = packet->lengths[0], second = packet->lengths[1];
    if (!first || first > ROOTFS_PATH_MAX || !second || second > ROOTFS_PATH_MAX) return EINVAL;
    size_t total = first + second;
    const char *payload = message->paths;
    if (total <= sizeof(message->paths)) {
        if (bytes != sizeof(*packet) + total) return EINVAL;
    } else {
        if (bytes != sizeof(*packet) || count < 2) return EINVAL;
        int error = read_path_pipe(fds[--count], storage, total);
        if (error) return error;
        payload = storage;
    }
    if (payload[first - 1] || payload[total - 1] || memchr(payload, 0, first - 1) ||
        memchr(payload + first, 0, second - 1))
        return EINVAL;
    *request = (RootfsRequest){.query = query, .paths = {payload, payload + first}, .flags = packet->flags,
                               .mode = packet->mode, .uid = packet->uid, .gid = packet->gid,
                               .times = {packet->times[0], packet->times[1]},
                               .owner = packet->owner, .stage = packet->stage, .socket = -1};
    size_t used = 1;
    // Only the queries of two paths take a second node.
    int by_inode = query == ROOTFS_SOCKET_BIND_INODE || query == ROOTFS_SOCKET_CONNECT_INODE;
    int nodes = query == ROOTFS_RENAME || query == ROOTFS_LINK ? 2 : (by_inode || query == ROOTFS_MOUNTS) ? 0 : 1;
    for (int i = 0; i < 2; ++i) {
        request->nodes[i] = (RootfsNode){.fd = -1, .mount = packet->mounts[i]};
        if (i >= nodes) {
            if (packet->node_fds & (1u << i)) return EINVAL;
            continue;
        }
        if (packet->node_fds & (1u << i)) {
            if (used == count) return EINVAL;
            request->nodes[i].fd = fds[used++];
        }
        if (query != ROOTFS_SOCKET_NAME && rootfs_check_node(fs, request->nodes[i])) return EACCES;
    }
    if (socket_argument(query)) {
        if (used == count) return EINVAL;
        request->socket = fds[used++];
    }
    return used == count ? 0 : EINVAL;
}

// A guest socket's name stands in the guest's directories where nothing of the mount does: stat,
// chmod and unlink of a path that the mount lacks ask the guest's socket names next.
static int socket_fallback(const Rootfs *fs, LocalNamespace *local, const RootfsRequest *request, int error,
                           RootfsReply *reply) {
    RootfsNode node = request->nodes[0];
    const char *path = request->paths[0];
    int host;
    switch (request->query) {
    case ROOTFS_STAT:
    case ROOTFS_STAT_WHOLE:
        if (error != LINUX_ENOENT) return error;
        host = local_namespace_stat(local, fs, node, path, &reply->stat);
        break;
    case ROOTFS_CHMOD:
        if (error != LINUX_ENOENT) return error;
        host = local_namespace_chmod(local, fs, node, path, (mode_t)request->mode);
        break;
    case ROOTFS_UNLINK:
        if (request->flags || (error != LINUX_ENOENT && error != LINUX_EROFS)) return error;
        host = local_namespace_query(local, fs, ROOTFS_SOCKET_UNLINK, node, path, -1, reply);
        if (host == ENOENT || host == EINVAL) return error;
        break;
    default:
        return error;
    }
    return linux_errno_from_posix(host);
}

static int received(const Rootfs *fs, const RootfsMessage *message, size_t bytes, const int *fds, size_t count,
                    LocalNamespace *local, RootfsReply *reply, int *file) {
    char storage[2 * ROOTFS_PATH_MAX];
    RootfsRequest request;
    int error = unpack(fs, message, bytes, fds, count, storage, &request);
    if (error) return socket_query(message->header.query) ? error : linux_errno_from_posix(error);
    if (request.query == ROOTFS_MOUNTS) {
        for (int mount = 0; mount < ROOTFS_MOUNT_COUNT; ++mount) {
            reply->mounts.present |= (unsigned)fs->mounts[mount].present << mount;
            reply->mounts.writable |= (unsigned)(fs->mounts[mount].present && fs->mounts[mount].writable) << mount;
            reply->mounts.immutable |= (unsigned)(fs->mounts[mount].present && fs->mounts[mount].immutable) << mount;
        }
        reply->mounts.boot_code = fs->boot_code;
        if (fs->mounts[VOLUME_MOUNT].present) strcpy(reply->mounts.volume, fs->volume);
        return 0;
    }
    if (socket_query(request.query)) {
        if (!local) return EINVAL;
        if (request.query == ROOTFS_SOCKET_BIND_INODE || request.query == ROOTFS_SOCKET_CONNECT_INODE)
            return local_namespace_inode(local, request.query, request.paths[0], request.paths[1], request.socket);
        return local_namespace_query(local, fs, request.query, request.nodes[0], request.paths[0], request.socket,
                                     reply);
    }
    error = -rootfs_answer(fs, &request, reply, file);
    return local && local->names ? socket_fallback(fs, local, &request, error, reply) : error;
}

void rootfs_serve(const Rootfs *fs, int channel, LocalNamespace *local, InstanceJobs *jobs) {
    union {
        RootfsMessage fs;
        JobRequest job;
        KernelBrokerRequest broker;
        unsigned char dial[sizeof(KernelBrokerRequest) + sizeof(KernelDialRequest)];
        uint32_t magic;
    } packet;
    int fds[5];
    size_t count;
    ssize_t size = ipc_receive(channel, &packet, sizeof(packet), fds, 5, &count, MSG_DONTWAIT);
    if (size < 0 || !count) return;
    if (size == sizeof(JobRequest) && packet.magic == INSTANCE_JOB_MAGIC && count <= 2 &&
        (jobs || packet.job.operation == JOB_TTY_SET_STREAM_MODE)) {
        instance_jobs_serve(jobs, &packet.job, fds[0], count == 2 ? fds[1] : -1);
    } else if (jobs && size == sizeof(packet.dial) && packet.magic == KERNEL_BROKER_MAGIC && count == 1) {
        instance_jobs_dial(jobs, packet.dial, (size_t)size, fds[0]);
    } else if (jobs && size == sizeof(KernelBrokerRequest) && packet.magic == KERNEL_BROKER_MAGIC && count <= 2) {
        instance_jobs_broker(jobs, &packet.broker, fds[0], count == 2 ? fds[1] : -1);
    } else {
        RootfsReply reply = {0};
        int file = -1;
        reply.error = size >= (ssize_t)sizeof(RootfsPacket) && packet.magic == ROOTFS_REQUEST_MAGIC
            ? received(fs, &packet.fs, (size_t)size, fds, count, local, &reply, &file) : EINVAL;
        ipc_send(fds[0], &reply, sizeof(reply), &file, file >= 0 ? 1 : 0, MSG_DONTWAIT);
        if (file >= 0) close(file);
    }
    for (size_t i = 0; i < count; ++i) close(fds[i]);
}
