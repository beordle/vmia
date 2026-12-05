#include "unix_message.h"
#include "darwin_guest.h"
#include "ipc.h"
#include "../core/errno_map.h"
#include "../core/file_io.h"
#include "../core/vfs.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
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

typedef GuestSocketControl LinuxControl;

typedef struct {
    int native[IPC_FD_LIMIT];
    GuestFileDescription *files[IPC_FD_LIMIT];
    size_t count;
} Rights;

static int accessible(const GuestSockets *sockets, uint64_t address, size_t size, unsigned access) {
    return guest_memory_access_prefix(sockets->memory, (GuestAddress){address}, size, access) == size;
}

static int64_t snapshot_read(void *handle, void *buf, size_t size, unsigned flags) {
    (void)flags;
    ssize_t result = read((int)(intptr_t)handle, buf, size);
    return result < 0 ? -darwin_linux_errno(errno) : result;
}

static int64_t snapshot_pread(void *handle, void *buf, size_t size, int64_t offset) {
    ssize_t result = pread((int)(intptr_t)handle, buf, size, offset);
    return result < 0 ? -darwin_linux_errno(errno) : result;
}

static int64_t snapshot_lseek(void *handle, int64_t offset, int whence) {
    off_t result = lseek((int)(intptr_t)handle, offset, whence);
    return result < 0 ? -darwin_linux_errno(errno) : result;
}

static int snapshot_get_flags(void *handle) {
    int flags = fcntl((int)(intptr_t)handle, F_GETFL);
    return flags < 0 ? -darwin_linux_errno(errno) : (flags & O_NONBLOCK) ? KOPEN_NONBLOCK : KOPEN_RDONLY;
}

static int snapshot_set_flags(void *handle, unsigned flags) {
    int result = fcntl((int)(intptr_t)handle, F_SETFL, (flags & KOPEN_NONBLOCK) ? O_NONBLOCK : 0);
    return result < 0 ? -darwin_linux_errno(errno) : 0;
}

static void snapshot_close(GuestFdResource resource) {
    close((int)resource.handle);
}

static const KernelFileOps snapshot_ops = {
    .read = snapshot_read, .pread = snapshot_pread, .lseek = snapshot_lseek,
    .get_flags = snapshot_get_flags, .set_flags = snapshot_set_flags,
};

static int export_snapshot(const void *data, size_t size, int64_t offset, unsigned flags,
                           GuestFdResource *backing) {
    char path[PATH_MAX];
    const char suffix[] = "vmia-snapshot.XXXXXX";
    size_t prefix = confstr(_CS_DARWIN_USER_TEMP_DIR, path, sizeof(path));
    if (!prefix || prefix > sizeof(path) - sizeof(suffix)) snprintf(path, sizeof(path), "/tmp/%s", suffix);
    else memcpy(path + prefix - 1, suffix, sizeof(suffix));
    int writer = mkstemp(path);
    if (writer < 0) return -darwin_linux_errno(errno);
    int reader_flags = O_RDONLY | O_CLOEXEC | O_NOFOLLOW;
    if (flags & KOPEN_NONBLOCK) reader_flags |= O_NONBLOCK;
    int reader = open(path, reader_flags);
    int error = reader < 0 ? errno : 0;
    if (unlink(path) && !error) error = errno;
    const char *bytes = data;
    while (!error && size) {
        ssize_t written = write(writer, bytes, size);
        if (written < 0 && errno == EINTR) continue;
        if (written <= 0) { error = written < 0 ? errno : EIO; break; }
        bytes += written;
        size -= (size_t)written;
    }
    if (close(writer) && !error) error = errno;
    if (!error && lseek(reader, offset, SEEK_SET) < 0) error = errno;
    if (error) {
        if (reader >= 0) close(reader);
        return -darwin_linux_errno(error);
    }
    *backing = (GuestFdResource){.handle = (uintptr_t)reader, .metadata = (void *)(intptr_t)reader,
                                .kind = GUEST_FILE_NATIVE, .close = snapshot_close, .ops = &snapshot_ops};
    return 0;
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
            size_t index = rights->count++;
            rights->files[index] = file;
            if (resource->kind == GUEST_FILE_SOCKET) {
                rights->native[index] = (int)guest_socket_handle(*resource);
            } else if (resource->kind == GUEST_FILE_KERNEL) {
                uintptr_t native;
                int error = kernel_vfs_export_blob(*resource, export_snapshot, &native);
                if (error) return error;
                rights->native[index] = (int)native;
            } else {
                rights->native[index] = (int)resource->handle;
                if (darwin_path_only(*resource) || (resource->kind != GUEST_FILE_NATIVE &&
                    resource->kind != GUEST_FILE_STREAM && resource->kind != GUEST_FILE_PTY_SLAVE)) return -95;
            }
        }
        at += ((size_t)header.length + 7) & ~(size_t)7;
    }
    return 0;
}

static void publish_rights(const GuestSockets *sockets, GuestFdResource socket,
                           GuestSocketMessage *msg, Rights *rights, unsigned flags) {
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
        } else if (S_ISREG(info.st_mode) || S_ISFIFO(info.st_mode) || S_ISCHR(info.st_mode)) {
            GuestFdResource resource;
            if (S_ISCHR(info.st_mode)) {
                if (darwin_import_character_file(fd, &resource)) continue;
            } else {
                resource = S_ISREG(info.st_mode) ? darwin_native_file(fd) : darwin_stream_file(fd);
            }
            rights->native[i] = -1; // Ownership moves to the FD table even when it is full.
            guest = guest_fd_add(sockets->files, resource, flags & LINUX_MSG_CMSG_CLOEXEC ? GUEST_FD_CLOEXEC : 0);
            if (guest < 0) break;
        } else {
            continue;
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
    size_t send_count = rights->count;
    if (writing && !size && send_count) {
        int type;
        socklen_t length = sizeof(type);
        if (getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &length)) return -darwin_linux_errno(errno);
        // Linux streams attach rights to the first data byte. Darwin would
        // otherwise queue these rights and deliver them with the next send.
        if (type == SOCK_STREAM) send_count = 0;
    }
    int blocking = !(flags & LINUX_MSG_DONTWAIT) && !(guest_socket_fcntl(resource, 3, 0) & GUEST_EVENT_NONBLOCK);
    sockets->unlock();
    ssize_t result;
    int error = 0;
    int native_flags = (!writing && (flags & 2u)) ? MSG_PEEK : 0;
    for (;;) {
        result = writing ? ipc_send_some(fd, data, size, rights->native, send_count, 0) :
                           ipc_receive_some(fd, data, size, rights->native, IPC_FD_LIMIT, &rights->count, native_flags, message_flags);
        if (result >= 0) break;
        error = errno;
        if (!blocking || error != EAGAIN) break;
        struct pollfd wait = {.fd = fd, .events = writing ? POLLOUT : POLLIN};
        if (poll(&wait, 1, -1) < 0) { error = errno; break; }
    }
    sockets->lock();
    return result < 0 ? -darwin_linux_errno(error) : result;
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
                          uint64_t address, unsigned flags) {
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
            publish_rights(sockets, socket, &msg, &rights, flags);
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

int64_t darwin_unix_message(const GuestSockets *sockets, GuestOperation op, const uint64_t args[6]) {
    GuestFileDescription *file = guest_fd_acquire(sockets->files, (int)(uint32_t)args[0]);
    if (!file) return -9;
    GuestFdResource resource = *guest_file_resource(file);
    int64_t result = guest_socket_is_local(resource) ?
        message_io(sockets, resource, op == GUEST_SENDMSG, args[1], (unsigned)args[2]) :
        guest_socket_resource(resource) ? -95 : -88;
    guest_file_release(file);
    return result;
}
