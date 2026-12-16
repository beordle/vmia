// The broker channel's requests for the guest's host directories (rootfs.h): the worker's calls and
// the launcher's answers.

#include "rootfs.h"
#include "../posix/ipc.h"
#include "instance_jobs.h"
#include "host/posix/errno_map.h"

#include <errno.h>
#include <pthread.h>
#include <fcntl.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <unistd.h>

enum { ROOTFS_REQUEST_MAGIC = 0x34464c45, ROOTFS_ATTACH_MAGIC = 0x35464c45, INLINE_PATH_BYTES = 1024 };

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

// The direct socket has one synchronous request outstanding. Send the length
// and payload together so a preempted writer cannot leave the shard waiting
// for a second send. The leading word aligns the message and stays local.
typedef struct {
    uint32_t pad, length;
    RootfsMessage message;
} RootfsFrame;

typedef struct {
    uint32_t pad, length;
    RootfsReply reply;
} RootfsReplyFrame;

_Static_assert(offsetof(RootfsFrame, message) == offsetof(RootfsFrame, length) + sizeof(uint32_t),
               "direct frame length must immediately precede the packet");
_Static_assert(offsetof(RootfsReplyFrame, reply) == offsetof(RootfsReplyFrame, length) + sizeof(uint32_t),
               "direct reply length must immediately precede the reply");

static size_t rootfs_reply_size(uint32_t query, uint32_t mode, const RootfsReply *r) {
    const size_t hdr = offsetof(RootfsReply, stat);
    if (r->error) return hdr;
    if (query == ROOTFS_LIST_SMALL || query == ROOTFS_GETXATTR ||
        query == ROOTFS_GETXATTR_FD || query == ROOTFS_LISTXATTR) {
        if (r->outcome > 0 && (size_t)r->outcome <= sizeof(r->records))
            return offsetof(RootfsReply, records) + (size_t)r->outcome;
        return offsetof(RootfsReply, xattr_size) + sizeof(r->xattr_size);
    }
    if (r->outcome == KERNEL_FS_LINK || r->outcome == KERNEL_FS_RAW_LINK)
        return offsetof(RootfsReply, path) + strnlen(r->path, sizeof(r->path) - 1) + 1;
    if (r->outcome) return hdr;
    switch (query) {
    case ROOTFS_STAT:
    case ROOTFS_STAT_WHOLE:
    case ROOTFS_LOOKUP:
    case ROOTFS_OVERLAY_OPEN_DIR:
        return offsetof(RootfsReply, stat) + sizeof(r->stat);
    case ROOTFS_OVERLAY_OPEN_READ:
        return (r->layer & ROOTFS_LAYER_OPENED) ? hdr : offsetof(RootfsReply, stat) + sizeof(r->stat);
    case ROOTFS_OVERLAY_STAT:
        return (mode & ROOTFS_TREE_VOLUME) ? offsetof(RootfsReply, volume) + sizeof(r->volume)
                                           : offsetof(RootfsReply, stat) + sizeof(r->stat);
    case ROOTFS_STATFS:
        return offsetof(RootfsReply, statfs) + sizeof(r->statfs);
    case ROOTFS_READLINK:
    case ROOTFS_DESCRIBE:
        return offsetof(RootfsReply, path) + strnlen(r->path, sizeof(r->path) - 1) + 1;
    case ROOTFS_RECORD_READ:
    case ROOTFS_RECORD_FD:
        return offsetof(RootfsReply, record) + sizeof(r->record);
    case ROOTFS_ROOT_DEVICE_STATUS:
        return offsetof(RootfsReply, root_device_status) + sizeof(r->root_device_status);
    case ROOTFS_MEASURE_PLATFORM_CODE:
        return offsetof(RootfsReply, code_digest) + sizeof(r->code_digest);
    case ROOTFS_MOUNTS:
    case ROOTFS_GETXATTR:
    case ROOTFS_GETXATTR_FD:
    case ROOTFS_LISTXATTR:
        return sizeof(*r);
    default:
        return hdr;
    }
}

int rootfs_host_error(int error) {
    error = -error;
    if (error <= LINUX_ERANGE) return error;
    if (error == LINUX_ELOOP) return ELOOP;
    if (error == LINUX_ENAMETOOLONG) return ENAMETOOLONG;
    return EINVAL;
}

// Large paths to the launcher and one-shot directory snapshots to the worker
// share this nonblocking transport. Only complete writes can reach the peer.
int rootfs_payload_pipe(const void *first, size_t length, const void *second, size_t extra) {
    int ends[2];
    if (pipe(ends)) return -1;
    int error = 0;
    if (fcntl(ends[0], F_SETFD, FD_CLOEXEC) || fcntl(ends[0], F_SETFL, O_NONBLOCK) ||
        fcntl(ends[1], F_SETFL, O_NONBLOCK)) error = errno;
    if (!error) {
        struct iovec vectors[] = {{(void *)first, length}, {(void *)second, extra}};
        ssize_t size;
        do { size = writev(ends[1], vectors, extra ? 2 : 1); } while (size < 0 && errno == EINTR);
        if (size != (ssize_t)(length + extra)) error = size < 0 ? errno : EIO;
    }
    close(ends[1]);
    if (!error) return ends[0];
    close(ends[0]);
    errno = error;
    return -1;
}

int rootfs_read_payload(int fd, void *buffer, size_t size) {
    unsigned char *bytes = buffer;
    struct stat info;
    if (fstat(fd, &info)) return errno;
    if (!S_ISFIFO(info.st_mode)) return EINVAL;
    int flags = fcntl(fd, F_GETFL);
    if (flags < 0) return errno;
    if (!(flags & O_NONBLOCK)) return EINVAL;
    size_t offset = 0;
    while (offset < size) {
        ssize_t count = read(fd, bytes + offset, size - offset);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) return count ? errno : EIO;
        offset += (size_t)count;
    }
    return 0;
}

// ---- The worker's side --------------------------------------------------------------------------

static _Thread_local struct {
    int fd;
    int channel;
    pid_t pid;
    int disabled;
} rootfs_direct = {.fd = -1};

// One key for the lifetime of the host, one stream per calling thread.
// The descriptor belongs to this thread even when pthread_exit ends it.
static pthread_once_t direct_once = PTHREAD_ONCE_INIT;
static pthread_key_t direct_key;
static int direct_key_error;

static void direct_close(void *value) { close((int)((uintptr_t)value - 1)); }

static void direct_init(void) { direct_key_error = pthread_key_create(&direct_key, direct_close); }

static void direct_reset(void) {
    pthread_setspecific(direct_key, NULL);
    close(rootfs_direct.fd);
    rootfs_direct.fd = -1;
}

static int stream_write_all(int fd, const void *buf, size_t size, const int *fds, size_t fd_count) {
    const unsigned char *p = buf;
    size_t sent_total = 0;
    while (sent_total < size) {
        ssize_t n = ipc_send_some(fd, p + sent_total, size - sent_total,
                                  sent_total == 0 ? fds : NULL, sent_total == 0 ? fd_count : 0, 0);
        if (n <= 0) return -1;
        sent_total += (size_t)n;
    }
    return 0;
}

static int stream_read_all(int fd, void *buf, size_t size, int *fds, size_t fd_cap, size_t *fd_count) {
    unsigned char *p = buf;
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

static int rootfs_ensure_direct(int channel) {
    pid_t pid = getpid();
    if (rootfs_direct.fd >= 0) {
        if (rootfs_direct.pid == pid && rootfs_direct.channel == channel) return rootfs_direct.fd;
        direct_reset();
        rootfs_direct.disabled = 0;
    }
    if (rootfs_direct.disabled && rootfs_direct.pid == pid && rootfs_direct.channel == channel) return -1;
    rootfs_direct.pid = pid;
    rootfs_direct.channel = channel;

    pthread_once(&direct_once, direct_init);
    if (direct_key_error) return -1;
    int pair[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, pair) != 0) {
        rootfs_direct.disabled = 1;
        return -1;
    }
    fcntl(pair[0], F_SETFD, FD_CLOEXEC);
    fcntl(pair[1], F_SETFD, FD_CLOEXEC);
    uint32_t magic = ROOTFS_ATTACH_MAGIC;
    int err = ipc_send(channel, &magic, sizeof(magic), &pair[1], 1, 0);
    if (err != 0) {
        close(pair[1]);
        close(pair[0]);
        rootfs_direct.disabled = 1;
        return -1;
    }
    // Keep pair[1] open until the broker acknowledges receipt so macOS XNU's unp_gc()
    // cannot reap an in-flight SCM_RIGHTS stream socket under concurrent load.
    uint32_t ack = 1;
    int ar = stream_read_all(pair[0], &ack, sizeof(ack), NULL, 0, NULL);
    close(pair[1]);
    if (ar != 0 || ack != 0 || pthread_setspecific(direct_key, (void *)((uintptr_t)pair[0] + 1))) {
        close(pair[0]);
        rootfs_direct.disabled = 1;
        return -1;
    }
    rootfs_direct.fd = pair[0];
    return pair[0];
}

int rootfs_call(int channel, const RootfsRequest *request, RootfsReply *reply, int *file) {
    *file = -1;
    unsigned query = request->query;
    if (channel < 0) return linux_errno_from_posix(ENOENT);
    const char *path = request->paths[0] ? request->paths[0] : "";
    const char *other = request->paths[1] ? request->paths[1] : "";
    size_t first_length = strlen(path) + 1, next_length = strlen(other) + 1;
    if (first_length > ROOTFS_PATH_MAX || next_length > ROOTFS_PATH_MAX) return linux_errno_from_posix(ENAMETOOLONG);
    RootfsFrame frame;
    frame.message.header = (RootfsPacket){
        .magic = ROOTFS_REQUEST_MAGIC, .query = query,
        .mounts = {request->nodes[0].mount, request->nodes[1].mount},
        .lengths = {(uint32_t)first_length, (uint32_t)next_length},
        .flags = request->flags, .mode = request->mode, .uid = request->uid, .gid = request->gid,
        .times = {request->times[0], request->times[1]},
        .owner = request->owner, .stage = request->stage,
    };
    int fds[4];
    size_t count = 0;
    for (int i = 0; i < 2; ++i)
        if (request->nodes[i].fd >= 0) {
            frame.message.header.node_fds |= 1u << i;
            fds[count++] = request->nodes[i].fd;
        }
    int pipe_fd = -1;
    size_t length = first_length + next_length;
    size_t bytes = sizeof(frame.message.header);
    if (length <= sizeof(frame.message.paths)) {
        memcpy(frame.message.paths, path, first_length);
        memcpy(frame.message.paths + first_length, other, next_length);
        bytes += length;
    } else {
        pipe_fd = rootfs_payload_pipe(path, first_length, other, next_length);
        if (pipe_fd < 0) return linux_errno_from_posix(errno);
        fds[count++] = pipe_fd;
    }
    int direct = rootfs_ensure_direct(channel);
    int result = -1;
    int error = 0;
    if (direct >= 0) {
        frame.length = (uint32_t)bytes;
        const unsigned char *start = (const unsigned char *)&frame + offsetof(RootfsFrame, length);
        if (stream_write_all(direct, start, sizeof(frame.length) + bytes, fds, count) == 0) {
            RootfsReplyFrame rframe;
            unsigned char *rstart = (unsigned char *)&rframe + offsetof(RootfsReplyFrame, length);
            size_t rcount = 0;
            ssize_t head = ipc_receive(direct, rstart, sizeof(rframe.length) + sizeof(rframe.reply), file, 1, &rcount, 0);
            int rok = 0;
            if (head > 0) {
                size_t got = (size_t)head;
                if (got < sizeof(rframe.length)) {
                    if (stream_read_all(direct, rstart + got, sizeof(rframe.length) - got, NULL, 0, NULL) == 0)
                        got = sizeof(rframe.length);
                    else
                        got = 0;
                }
                if (got >= sizeof(rframe.length)) {
                    size_t rlen = rframe.length;
                    size_t have = got - sizeof(rframe.length);
                    if (rlen >= offsetof(RootfsReply, stat) && rlen <= sizeof(rframe.reply) && have <= rlen) {
                        if (have == rlen ||
                            stream_read_all(direct, rstart + got, rlen - have, NULL, 0, NULL) == 0) {
                            memcpy(reply, &rframe.reply, rlen);
                            rok = 1;
                        }
                    }
                }
            }
            if (rok) {
                result = 0;
            } else {
                error = EIO;
                direct_reset();
                rootfs_direct.disabled = 1;
            }
        } else {
            error = errno;
            direct_reset();
            rootfs_direct.disabled = 1;
        }
    } else {
        result = ipc_call_fds(channel, &frame.message, bytes, fds, count, reply, sizeof(*reply), file);
        error = errno;
    }
    if (pipe_fd >= 0) close(pipe_fd);
    if (result) return linux_errno_from_posix(error);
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
        int error = rootfs_read_payload(fds[--count], storage, total);
        if (error) return error;
        payload = storage;
    }
    if (payload[first - 1] || payload[total - 1] || memchr(payload, 0, first - 1) ||
        memchr(payload + first, 0, second - 1))
        return EINVAL;
    *request = (RootfsRequest){.query = query, .paths = {payload, payload + first}, .flags = packet->flags,
                               .mode = packet->mode, .uid = packet->uid, .gid = packet->gid,
                               .times = {packet->times[0], packet->times[1]},
                               .owner = packet->owner, .stage = packet->stage};
    size_t used = 1;
    // Only two-path queries (and ROOTFS_SETXATTR's payload pipe) take a second fd.
    int nodes = query == ROOTFS_RENAME || query == ROOTFS_LINK || query == ROOTFS_SETXATTR ? 2
                : query == ROOTFS_MOUNTS ? 0 : 1;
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
        if (!(query == ROOTFS_SETXATTR && i == 1) && rootfs_check_node(fs, request->nodes[i])) return EACCES;
    }
    return used == count ? 0 : EINVAL;
}

static int received(const Rootfs *fs, const RootfsMessage *message, size_t bytes, const int *fds, size_t count,
                    RootfsReply *reply, int *file) {
    char storage[2 * ROOTFS_PATH_MAX];
    RootfsRequest request;
    int error = unpack(fs, message, bytes, fds, count, storage, &request);
    if (error) return linux_errno_from_posix(error);
    if (request.query == ROOTFS_MOUNTS) {
        reply->mounts.count = fs->count;
        if (request.flags < fs->count) {
            reply->mounts.flags = fs->mounts[request.flags].flags;
            strcpy(reply->mounts.prefix, fs->mounts[request.flags].prefix);
            snprintf(reply->mounts.host_path, sizeof(reply->mounts.host_path), "%s",
                     fs->mounts[request.flags].dir.host_path);
            if ((fs->mounts[request.flags].flags & ROOTFS_PACK) && fs->mounts[request.flags].pack_fd >= 0) {
                int duped = fcntl(fs->mounts[request.flags].pack_fd, F_DUPFD_CLOEXEC, 0);
                if (duped < 0) return linux_errno_from_posix(errno);
                *file = duped;
            }
        }
        reply->mounts.boot_code = fs->boot_code;
        return 0;
    }
    return -rootfs_answer(fs, &request, reply, file);
}

int rootfs_serve_direct(const Rootfs *fs, int channel) {
    RootfsFrame frame;
    unsigned char *start = (unsigned char *)&frame + offsetof(RootfsFrame, length);
    int fds[4];
    size_t count = 0;
    ssize_t head = ipc_receive(channel, start, sizeof(frame.length) + sizeof(frame.message), fds, 4, &count,
                               MSG_DONTWAIT);
    if (head < 0) return (errno == EAGAIN || errno == EWOULDBLOCK) ? 0 : -1;
    if (!head) return -1;
    size_t got = (size_t)head;
    if (got < sizeof(frame.length)) {
        if (stream_read_all(channel, start + got, sizeof(frame.length) - got, NULL, 0, NULL) != 0) {
            for (size_t i = 0; i < count; ++i) close(fds[i]);
            return -1;
        }
        got = sizeof(frame.length);
    }
    size_t payload = got - sizeof(frame.length);
    if (frame.length < sizeof(RootfsPacket) || frame.length > sizeof(frame.message) || payload > frame.length ||
        (payload < frame.length &&
         stream_read_all(channel, start + got, frame.length - payload, NULL, 0, NULL) != 0)) {
        for (size_t i = 0; i < count; ++i) close(fds[i]);
        return -1;
    }
    int all_fds[5];
    all_fds[0] = channel;
    for (size_t i = 0; i < count; ++i) all_fds[1 + i] = fds[i];
    RootfsReplyFrame rframe;
    rframe.reply.error = 0;
    rframe.reply.outcome = 0;
    rframe.reply.layer = 0;
    if (frame.message.header.query == ROOTFS_MOUNTS) memset(&rframe.reply.mounts, 0, sizeof(rframe.reply.mounts));
    int file = -1;
    rframe.reply.error = frame.message.header.magic == ROOTFS_REQUEST_MAGIC
        ? received(fs, &frame.message, frame.length, all_fds, 1 + count, &rframe.reply, &file) : EINVAL;
    size_t rlen = rootfs_reply_size(frame.message.header.query, frame.message.header.mode, &rframe.reply);
    rframe.length = (uint32_t)rlen;
    const unsigned char *rstart = (const unsigned char *)&rframe + offsetof(RootfsReplyFrame, length);
    stream_write_all(channel, rstart, sizeof(rframe.length) + rlen, &file, file >= 0 ? 1 : 0);
    if (file >= 0) close(file);
    for (size_t i = 0; i < count; ++i) close(fds[i]);
    return 1;
}

int rootfs_serve_one(const Rootfs *fs, int channel, InstanceJobs *jobs, int *attached) {
    if (attached) *attached = -1;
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
    if (size < 0 || !count) return 0;
    if (size == (ssize_t)sizeof(uint32_t) && packet.magic == ROOTFS_ATTACH_MAGIC && count == 1) {
        if (attached) {
            uint32_t ok = 0;
            ipc_send(fds[0], &ok, sizeof(ok), NULL, 0, MSG_DONTWAIT);
            *attached = fds[0];
        } else {
            uint32_t deny = 1;
            ipc_send(fds[0], &deny, sizeof(deny), NULL, 0, MSG_DONTWAIT);
            close(fds[0]);
        }
        return 1;
    }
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
            ? received(fs, &packet.fs, (size_t)size, fds, count, &reply, &file) : EINVAL;
        ipc_send(fds[0], &reply, sizeof(reply), &file, file >= 0 ? 1 : 0, MSG_DONTWAIT);
        if (file >= 0) close(file);
    }
    for (size_t i = 0; i < count; ++i) close(fds[i]);
    return 1;
}

void rootfs_serve(const Rootfs *fs, int channel, InstanceJobs *jobs) {
    rootfs_serve_one(fs, channel, jobs, NULL);
}
