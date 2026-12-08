#include "unix_message.h"
#include "../posix/ipc.h"
#include "host/posix/errno_map.h"
#include "core/fd/file_io.h"
#include "core/fs/tmpfs.h"

#include <errno.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

enum {
    LINUX_MSG_CTRUNC = 8, LINUX_MSG_DONTWAIT = 0x40, LINUX_MSG_NOSIGNAL = 0x4000,
    LINUX_MSG_CMSG_CLOEXEC = 0x40000000, LINUX_SOL_SOCKET = 1, LINUX_SCM_RIGHTS = 1,
    MAX_IOV = 1024,
};

typedef struct { uint64_t length; int32_t level, type; } LinuxControl;
_Static_assert(sizeof(GuestSocketMessage) == 56 && sizeof(LinuxControl) == 16, "Linux socket ABI");

typedef struct {
    int native[IPC_FD_LIMIT];
    GuestFileDescription *files[IPC_FD_LIMIT];
    size_t count;
} Rights;

static int accessible(const GuestSockets *sockets, uint64_t address, size_t size, unsigned access) {
    return guest_memory_prefix(sockets->memory, (GuestAddress){address}, size, access) == size;
}

static int read_rights(const GuestSockets *sockets, const GuestSocketMessage *msg, Rights *rights) {
    if (msg->control_length > 512) return -22;
    size_t length = (size_t)msg->control_length;
    if (!accessible(sockets, msg->control, length, GUEST_READ)) return -14;
    const unsigned char *source = guest_memory_data(sockets->memory, msg->control);
    for (size_t at = 0; at + sizeof(LinuxControl) <= length;) {
        LinuxControl header;
        memcpy(&header, source + at, sizeof(header));
        if (header.length < sizeof(header) || header.length > length - at) return -22;
        if (header.level == LINUX_SOL_SOCKET && header.type == 2 /* SCM_CREDENTIALS */) {
            at += ((size_t)header.length + 7) & ~(size_t)7;
            continue;
        }
        if (header.level != LINUX_SOL_SOCKET || header.type != LINUX_SCM_RIGHTS) return -95;
        size_t bytes = (size_t)header.length - sizeof(header);
        if (bytes % sizeof(int) || bytes / sizeof(int) > IPC_FD_LIMIT - rights->count) return -22;
        for (size_t i = 0; i < bytes; i += sizeof(int)) {
            int fd;
            memcpy(&fd, source + at + sizeof(header) + i, sizeof(fd));
            GuestFileDescription *file = guest_fd_acquire(sockets->files, fd);
            if (!file) return -9;
            const GuestFdResource *resource = guest_file_resource(file);
            rights->files[rights->count] = file;
            if (resource->kind == GUEST_FILE_SOCKET) {
                int64_t handle = guest_socket_export_native(*resource);
                if (handle < 0) {
                    guest_file_release(file);
                    return (int)handle;
                }
                rights->native[rights->count++] = (int)handle;
            } else if (kernel_tmpfs_is_memfd(resource)) {
                // The internal backing handle is writable. Native SCM_RIGHTS cannot
                // carry a guest-only access mode with it.
                int access = resource->ops->get_flags(resource->metadata);
                if (access < 0 || (access & (KOPEN_ACCMODE | KOPEN_PATH)) != KOPEN_RDWR) {
                    guest_file_release(file);
                    return -LINUX_EOPNOTSUPP;
                }
                int64_t handle;
                uint64_t capacity, identity, offset = 0;
                int error = resource->ops->memory_object(resource->metadata, 0, &offset, &handle, &capacity, &identity);
                if (error) { guest_file_release(file); return error; }
                rights->native[rights->count++] = (int)handle;
            } else {
                rights->native[rights->count++] = (int)resource->handle;
                if (resource->kind != GUEST_FILE_NATIVE && resource->kind != GUEST_FILE_STREAM &&
                    resource->kind != GUEST_FILE_PTY_SLAVE) return -95;
            }
        }
        at += ((size_t)header.length + 7) & ~(size_t)7;
    }
    return 0;
}

static void publish_rights(const GuestSockets *sockets, GuestFdResource socket,
                           GuestSocketMessage *msg, Rights *rights, unsigned flags, DarwinUnixImport import) {
    int descriptors[IPC_FD_LIMIT];
    size_t installed = 0;
    int want_cred = guest_socket_passcred(socket);
    size_t cred_space = want_cred ? ((sizeof(LinuxControl) + 12u + 7u) & ~(size_t)7u) : 0;
    size_t avail_for_rights = msg->control_length > cred_space ? (size_t)msg->control_length - cred_space : 0;
    size_t capacity = avail_for_rights > sizeof(LinuxControl) ?
        (avail_for_rights - sizeof(LinuxControl)) / sizeof(int) : 0;
    for (size_t i = 0; i < rights->count && installed < capacity; ++i) {
        int fd = rights->native[i];
        struct stat info;
        if (fstat(fd, &info)) continue;
        int guest = -1;
        if (S_ISSOCK(info.st_mode)) {
            rights->native[i] = -1;
            guest = guest_socket_import(sockets, (uintptr_t)fd,
                                        (flags & LINUX_MSG_CMSG_CLOEXEC) ? GUEST_EVENT_CLOEXEC : 0);
            if (guest < 0) break;
        } else {
            // The open file takes the descriptor, and the table takes the open file even when it
            // is full.
            rights->native[i] = -1;
            GuestFdResource resource;
            int error = import(fd, info.st_mode, &resource);
            if (error) continue;
            guest = guest_fd_add(sockets->files, resource, flags & LINUX_MSG_CMSG_CLOEXEC ? GUEST_FD_CLOEXEC : 0);
            if (guest < 0) break;
        }
        descriptors[installed++] = guest;
    }
    if (installed != rights->count) msg->flags |= LINUX_MSG_CTRUNC;
    size_t available = (size_t)msg->control_length;
    msg->control_length = 0;
    if (!installed && !want_cred) return;
    unsigned char *output = guest_memory_data(sockets->memory, msg->control);
    size_t offset = 0;
    if (want_cred && offset + cred_space <= available) {
        LinuxControl chdr = {sizeof(chdr) + 12u, LINUX_SOL_SOCKET, 2 /* SCM_CREDENTIALS */};
        struct { int32_t pid; uint32_t uid, gid; } cred = {
            (int32_t)getpid(), guest_effective_uid(), guest_effective_gid()
        };
        memset(output + offset, 0, cred_space);
        memcpy(output + offset, &chdr, sizeof(chdr));
        memcpy(output + offset + sizeof(chdr), &cred, sizeof(cred));
        offset += cred_space;
    }
    if (installed) {
        LinuxControl header = {sizeof(header) + installed * sizeof(int), LINUX_SOL_SOCKET, LINUX_SCM_RIGHTS};
        size_t space = ((size_t)header.length + 7) & ~(size_t)7;
        if (offset + space > available) space = available - offset;
        memset(output + offset, 0, space);
        memcpy(output + offset, &header, sizeof(header));
        memcpy(output + offset + sizeof(header), descriptors, installed * sizeof(int));
        offset += space;
    }
    msg->control_length = offset;
}

static ssize_t transfer(const GuestSockets *sockets, GuestFdResource resource, int writing, unsigned flags,
                        void *data, size_t size, Rights *rights, int *message_flags) {
    int fd = (int)guest_socket_handle(resource);
    int blocking = !(flags & LINUX_MSG_DONTWAIT) && !(guest_socket_fcntl(resource, 3, 0) & GUEST_EVENT_NONBLOCK);
    sockets->unlock();
    ssize_t result;
    int error = 0;
    int native_flags = (!writing && (flags & 2u)) ? MSG_PEEK : 0;
    for (;;) {
        result = writing ? ipc_send_some(fd, data, size, rights->native, rights->count, 0) :
                           ipc_receive_some(fd, data, size, rights->native, IPC_FD_LIMIT, &rights->count, native_flags, message_flags);
        if (result >= 0) break;
        error = errno;
        if (!blocking || error != EAGAIN) break;
        struct pollfd wait = {.fd = fd, .events = writing ? POLLOUT : POLLIN};
        if (poll(&wait, 1, -1) < 0) { error = errno; break; }
    }
    sockets->lock();
    return result < 0 ? -linux_errno_from_posix(error) : result;
}

static int copy_vectors(const GuestSockets *sockets, const GuestIOVec *vectors, size_t count,
                        unsigned char *data, size_t size, int writing) {
    for (size_t i = 0, at = 0; i < count && at < size; ++i) {
        size_t length = vectors[i].length > size - at ? size - at : (size_t)vectors[i].length;
        if (!accessible(sockets, vectors[i].base.value, length, writing ? GUEST_READ : GUEST_WRITE)) return -14;
        void *guest = guest_memory_data(sockets->memory, vectors[i].base.value);
        if (length) {
            if (writing) memcpy(data + at, guest, length);
            else memcpy(guest, data + at, length);
        }
        at += length;
    }
    return 0;
}

static int64_t message_io(const GuestSockets *sockets, GuestFdResource socket, int writing,
                          uint64_t address, unsigned flags, DarwinUnixImport import) {
    unsigned allowed = LINUX_MSG_DONTWAIT | (writing ? LINUX_MSG_NOSIGNAL : (LINUX_MSG_CMSG_CLOEXEC | 2u /* MSG_PEEK */ | 0x20u /* MSG_TRUNC */));
    if (flags & ~allowed) return -95;
    GuestSocketMessage msg;
    if (!accessible(sockets, address, sizeof(msg), GUEST_READ | (writing ? 0 : GUEST_WRITE))) return -14;
    memcpy(&msg, guest_memory_data(sockets->memory, address), sizeof(msg));
    if (msg.name_length) return -95;
    if (msg.vector_count > MAX_IOV) return -90;
    size_t vector_size = (size_t)msg.vector_count * sizeof(GuestIOVec);
    if (!accessible(sockets, msg.vectors, vector_size, GUEST_READ)) return -14;
    if (!writing && !accessible(sockets, msg.control, (size_t)msg.control_length, GUEST_WRITE)) return -14;
    GuestIOVec vectors[MAX_IOV];
    if (vector_size) memcpy(vectors, guest_memory_data(sockets->memory, msg.vectors), vector_size);
    size_t size = 0, count = 0;
    while (count < msg.vector_count && size < GUEST_STREAM_CHUNK) {
        size_t left = GUEST_STREAM_CHUNK - size;
        size_t length = vectors[count].length > left ? left : (size_t)vectors[count].length;
        if (!writing && !accessible(sockets, vectors[count].base.value, length, GUEST_WRITE)) return -14;
        vectors[count++].length = length;
        size += length;
    }
    unsigned char *data = malloc(size ? size : 1);
    if (!data) return -12;
    Rights rights = {0};
    int64_t result = writing ? read_rights(sockets, &msg, &rights) : 0;
    if (!result && writing) result = copy_vectors(sockets, vectors, count, data, size, 1);
    int message_flags = 0;
    if (!result) result = transfer(sockets, socket, writing, flags, data, size, &rights, &message_flags);
    if (!writing && result >= 0) {
        if (!accessible(sockets, address, sizeof(msg), GUEST_WRITE) ||
            !accessible(sockets, msg.control, (size_t)msg.control_length, GUEST_WRITE)) result = -14;
        if (result >= 0 && copy_vectors(sockets, vectors, count, data, (size_t)result, 0)) result = -14;
        if (result >= 0) {
            msg.flags = message_flags & MSG_CTRUNC ? LINUX_MSG_CTRUNC : 0;
            publish_rights(sockets, socket, &msg, &rights, flags, import);
            memcpy(guest_memory_data(sockets->memory, address + offsetof(GuestSocketMessage, control_length)), &msg.control_length, 8);
            memcpy(guest_memory_data(sockets->memory, address + offsetof(GuestSocketMessage, flags)), &msg.flags, 4);
        }
    }
    for (size_t i = 0; i < rights.count; ++i) {
        if (writing) guest_file_release(rights.files[i]);
        else if (rights.native[i] >= 0) close(rights.native[i]);
    }
    free(data);
    return result;
}

int64_t darwin_unix_message(const GuestSockets *sockets, GuestOperation op, const uint64_t args[6],
                            DarwinUnixImport import) {
    GuestFileDescription *file = guest_fd_acquire(sockets->files, (int)(uint32_t)args[0]);
    if (!file) return -9;
    GuestFdResource resource = *guest_file_resource(file);
    int64_t result = guest_socket_is_local(resource) ?
        message_io(sockets, resource, op == GUEST_SENDMSG, args[1], (unsigned)args[2], import) :
        guest_socket_resource(resource) ? -95 : -88;
    guest_file_release(file);
    return result;
}
