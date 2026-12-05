#define _GNU_SOURCE
#include "network.h"
#include "runtime.h"
#include "../core/dns.h"
#include "../core/egress.h"

#include <errno.h>
#include <netinet/in.h>
#include <poll.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>

static int64_t native_result(int64_t result) {
    return result == -1 ? -errno : result;
}

static int span(LinuxFiles *fs, uint64_t address, size_t size, unsigned perms) {
    return guest_memory_access_prefix(fs->vfs.memory, (GuestAddress){address}, size, perms) == size;
}

static void *pointer(uint64_t address) {
    return (void *)(uintptr_t)address;
}

static void socket_unlock(void) { vmia_linux_block_hooks.unlock_before_sleep(vmia_linux_block_hooks.ctx); }
static void socket_lock(void) { vmia_linux_block_hooks.lock_after_sleep(vmia_linux_block_hooks.ctx); }

static GuestSockets sockets;

void linux_sockets_init(const GuestMemory *memory) {
    sockets = (GuestSockets){.memory = (GuestMemory *)memory,
        .files = &vmia_linux_files.table, .unlock = socket_unlock, .lock = socket_lock};
}

const GuestSockets *linux_guest_sockets(void) { return &sockets; }

static int net_address(LinuxFiles *fs, uint64_t address, uint64_t length,
                       struct sockaddr_storage *storage, int outbound) {
    if (length > sizeof(*storage) || length < sizeof(sa_family_t)) return -EINVAL;
    if (!span(fs, address, length, GUEST_READ)) return -EFAULT;
    memset(storage, 0, sizeof(*storage));
    memcpy(storage, pointer(address), length);
    struct sockaddr *sa = (struct sockaddr *)storage;
    if (sa->sa_family != AF_INET && sa->sa_family != AF_INET6 && sa->sa_family != AF_UNSPEC)
        return -EAFNOSUPPORT;
    if (outbound && vmia_dns_port() &&
        ((sa->sa_family == AF_INET && length < sizeof(struct sockaddr_in)) ||
         (sa->sa_family == AF_INET6 && length < sizeof(struct sockaddr_in6)))) return -EINVAL;
    return outbound ? vmia_egress_datagram(sa, length) : 0;
}

static int output_length(LinuxFiles *fs, uint64_t addr, uint64_t len) {
    if (!span(fs, len, sizeof(socklen_t), GUEST_READ | GUEST_WRITE)) return -EFAULT;
    socklen_t size;
    memcpy(&size, pointer(len), sizeof(size));
    return span(fs, addr, size, GUEST_WRITE) ? 0 : -EFAULT;
}

static int64_t socket_message(LinuxFiles *fs, int fd, const uint64_t args[6], int receive) {
    unsigned perms = receive ? GUEST_WRITE : GUEST_READ;
    if (!span(fs, args[1], sizeof(struct msghdr), GUEST_READ | (receive ? GUEST_WRITE : 0))) return -EFAULT;
    struct msghdr msg;
    memcpy(&msg, pointer(args[1]), sizeof(msg));
    size_t vectors = (size_t)msg.msg_iovlen;
    struct sockaddr_storage peer;
    void *guest_name = msg.msg_name;
    socklen_t name_capacity = msg.msg_namelen;
    if (vectors > 1024) return -EMSGSIZE;
    if (vectors && !span(fs, (uintptr_t)msg.msg_iov, vectors * sizeof(struct iovec), GUEST_READ))
        return -EFAULT;
    for (size_t i = 0; i < vectors; ++i) {
        if (!span(fs, (uintptr_t)msg.msg_iov[i].iov_base, msg.msg_iov[i].iov_len, perms)) return -EFAULT;
    }
    if (msg.msg_name && msg.msg_namelen) {
        if (receive && !span(fs, (uintptr_t)msg.msg_name, msg.msg_namelen, GUEST_WRITE)) return -EFAULT;
        if (!receive) {
            int error = net_address(fs, (uintptr_t)msg.msg_name, msg.msg_namelen, &peer, 1);
            if (error) return error;
            msg.msg_name = &peer;
        } else if (vmia_dns_port()) {
            msg.msg_name = &peer;
            if (msg.msg_namelen > sizeof(peer)) msg.msg_namelen = sizeof(peer);
        }
    }
    if (msg.msg_controllen) {
        int domain;
        socklen_t size = sizeof(domain);
        if (getsockopt(fd, SOL_SOCKET, SO_DOMAIN, &domain, &size)) return -errno;
        if (domain != AF_INET && domain != AF_INET6) return -EAFNOSUPPORT;
        if (!span(fs, (uintptr_t)msg.msg_control, msg.msg_controllen, perms)) return -EFAULT;
    }
    int64_t result = native_result(receive ? recvmsg(fd, &msg, (int)args[2]) : sendmsg(fd, &msg, (int)args[2]));
    if (receive && result >= 0) {
        if (msg.msg_name != guest_name) {
            vmia_dns_peer((struct sockaddr *)&peer, msg.msg_namelen);
            memcpy(guest_name, &peer, name_capacity < msg.msg_namelen ? name_capacity : msg.msg_namelen);
            msg.msg_name = guest_name;
        }
        memcpy(pointer(args[1]), &msg, sizeof(msg));
    }
    return result;
}

int64_t linux_socket_operation(LinuxFiles *fs, GuestOperation op, const uint64_t args[6]) {
    if (op == GUEST_SOCKET) {
        int family = (int)args[0];
        if (family != AF_INET && family != AF_INET6) return -EAFNOSUPPORT;
        int type = (int)args[1];
        if (vmia_egress_proxy() && (type & 15) == SOCK_STREAM)
            return guest_socket_operation(linux_guest_sockets(), op, args);
        if (vmia_dns_port() && (type & 15) != SOCK_STREAM && (type & 15) != SOCK_DGRAM)
            return -EACCES;
        return linux_files_adopt(socket(family, type | SOCK_CLOEXEC, (int)args[2]), (type & SOCK_CLOEXEC) != 0);
    }
    const GuestFdResource *file = guest_fd_get(&fs->table, (int32_t)args[0]);
    if (file && guest_socket_resource(*file)) return guest_socket_operation(linux_guest_sockets(), op, args);
    int fd = linux_native_fd(file);
    if (fd < 0) return -EBADF;
    int error;
    struct sockaddr_storage peer;
    struct sockaddr *address = (struct sockaddr *)&peer;
    switch (op) {
    case GUEST_CONNECT: case GUEST_BIND:
        error = net_address(fs, args[1], args[2], &peer, op == GUEST_CONNECT);
        if (error) return error;
        return native_result(op == GUEST_CONNECT ? connect(fd, address, (socklen_t)args[2]) :
                                                  bind(fd, address, (socklen_t)args[2]));
    case GUEST_SENDTO:
        if (!span(fs, args[1], (size_t)args[2], GUEST_READ)) return -EFAULT;
        if (args[4] && (error = net_address(fs, args[4], args[5], &peer, 1))) return error;
        return native_result(sendto(fd, pointer(args[1]), (size_t)args[2], (int)args[3],
                                    args[4] ? address : NULL, (socklen_t)args[5]));
    case GUEST_SENDMSG: case GUEST_RECVMSG:
        return socket_message(fs, fd, args, op == GUEST_RECVMSG);
    case GUEST_RECVFROM:
        if (!span(fs, args[1], (size_t)args[2], GUEST_WRITE)) return -EFAULT;
        if (args[4] && (error = output_length(fs, args[4], args[5]))) return error;
        if (!vmia_dns_port() || !args[4])
            return native_result(recvfrom(fd, pointer(args[1]), (size_t)args[2], (int)args[3],
                                          pointer(args[4]), args[4] ? pointer(args[5]) : NULL));
        socklen_t size = sizeof(peer), capacity;
        memcpy(&capacity, pointer(args[5]), sizeof(capacity));
        int64_t received = native_result(recvfrom(fd, pointer(args[1]), (size_t)args[2], (int)args[3], address, &size));
        if (received >= 0) {
            vmia_dns_peer(address, size);
            memcpy(pointer(args[4]), address, capacity < size ? capacity : size);
            memcpy(pointer(args[5]), &size, sizeof(size));
        }
        return received;
    case GUEST_GETSOCKNAME: case GUEST_GETPEERNAME:
        error = output_length(fs, args[1], args[2]);
        if (error) return error;
        if (op == GUEST_GETPEERNAME && vmia_dns_port()) {
            socklen_t capacity, size = sizeof(peer);
            memcpy(&capacity, pointer(args[2]), sizeof(capacity));
            int64_t result = native_result(getpeername(fd, address, &size));
            if (result >= 0) {
                vmia_dns_peer(address, size);
                memcpy(pointer(args[1]), address, capacity < size ? capacity : size);
                memcpy(pointer(args[2]), &size, sizeof(size));
            }
            return result;
        }
        return native_result(op == GUEST_GETSOCKNAME ? getsockname(fd, pointer(args[1]), pointer(args[2])) :
                                                      getpeername(fd, pointer(args[1]), pointer(args[2])));
    case GUEST_SETSOCKOPT:
        if (!span(fs, args[3], (socklen_t)args[4], GUEST_READ)) return -EFAULT;
        return native_result(setsockopt(fd, (int)args[1], (int)args[2], pointer(args[3]), (socklen_t)args[4]));
    case GUEST_GETSOCKOPT:
        error = output_length(fs, args[3], args[4]);
        if (error) return error;
        return native_result(getsockopt(fd, (int)args[1], (int)args[2], pointer(args[3]), pointer(args[4])));
    case GUEST_SHUTDOWN:
        return native_result(shutdown(fd, (int)args[1]));
    default:
        return -ENOSYS;
    }
}

static uint16_t socket_ready(GuestFdResource socket, uint16_t events) {
    unsigned wanted = events | ((events & POLLRDNORM) ? POLLIN : 0) | ((events & POLLWRNORM) ? POLLOUT : 0);
    unsigned flags = guest_socket_poll(socket, wanted);
    if (flags & POLLIN) flags |= POLLRDNORM;
    if (flags & POLLOUT) flags |= POLLWRNORM;
    return (uint16_t)(flags & (events | POLLHUP | POLLERR));
}

static int64_t poll_files(GuestPollFd *files, size_t count, int64_t *remaining) {
    struct pollfd native[GUEST_FD_LIMIT];
    GuestFileDescription *pins[GUEST_FD_LIMIT] = {0};
    for (size_t i = 0; i < count; ++i) {
        int guest = files[i].fd;
        const GuestFdResource *file = guest_fd_get(&vmia_linux_files.table, guest);
        native[i] = (struct pollfd){.fd = linux_native_fd(file), .events = (short)files[i].events};
        files[i].revents = 0;
        if (file && guest_socket_resource(*file)) native[i].fd = (int)guest_socket_handle(*file);
        if (native[i].fd >= 0) {
            pins[i] = guest_fd_acquire(&vmia_linux_files.table, guest);
            continue;
        }
        if (guest < 0) continue;
        if (!file) files[i].revents = POLLNVAL;
        else if (file->ops && file->ops->poll_mask)
            files[i].revents = (uint16_t)(file->ops->poll_mask(file->metadata) & (files[i].events | POLLHUP | POLLERR));
        else files[i].revents = files[i].events & (POLLIN | POLLOUT | POLLRDNORM | POLLWRNORM);
    }
    int result;
    for (;;) {
        int ready = 0, pending = 0;
        int64_t timeout = *remaining;
        for (size_t i = 0; i < count; ++i) {
            const GuestFdResource *file = pins[i] ? guest_file_resource(pins[i]) : NULL;
            if (file && guest_socket_resource(*file)) {
                files[i].revents = socket_ready(*file, files[i].events);
                short handshake = guest_socket_connect_events(*file);
                native[i].events = handshake ? handshake : (short)files[i].events;
                if (handshake) {
                    pending = 1;
                    int64_t deadline = (int64_t)guest_socket_connect_timeout(*file) * 1000000;
                    if (timeout < 0 || deadline < timeout) timeout = deadline;
                }
            } else if (native[i].fd >= 0) files[i].revents = 0;
            ready += files[i].revents != 0;
        }
        if (ready) timeout = 0;
        struct timespec time = {0};
        if (timeout > 0)
            time = (struct timespec){.tv_sec = timeout / 1000000000, .tv_nsec = timeout % 1000000000};
        int64_t start = kernel_clock_monotonic_ns();
        vmia_linux_block_hooks.unlock_before_sleep(vmia_linux_block_hooks.ctx);
        result = (int)native_result(ppoll(native, count, timeout >= 0 ? &time : NULL, NULL));
        vmia_linux_block_hooks.lock_after_sleep(vmia_linux_block_hooks.ctx);
        if (*remaining > 0) {
            int64_t elapsed = kernel_clock_monotonic_ns() - start;
            *remaining = elapsed < *remaining ? *remaining - elapsed : 0;
        }
        if (result < 0) break;
        ready = 0;
        for (size_t i = 0; i < count; ++i) {
            if (pins[i]) {
                GuestFdResource file = *guest_file_resource(pins[i]);
                files[i].revents = guest_socket_resource(file) ? socket_ready(file, files[i].events)
                                                              : (uint16_t)native[i].revents;
            }
            ready += files[i].revents != 0;
        }
        result = ready;
        if (ready || !pending || !*remaining) break;
    }
    for (size_t i = 0; i < count; ++i)
        if (pins[i]) guest_file_release(pins[i]);
    return result;
}

const GuestFdEventOps linux_fd_events = {.poll = poll_files};
