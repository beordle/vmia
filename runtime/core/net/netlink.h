#ifndef ELF_RUNTIME_CORE_NETLINK_H
#define ELF_RUNTIME_CORE_NETLINK_H

#include "core/fd/fd_table.h"

enum {
    LINUX_AF_NETLINK            = 16,
    LINUX_NETLINK_NFLOG         = 5,
    LINUX_NETLINK_ROUTE         = 0,
    LINUX_NETLINK_SOCK_DIAG     = 4,
    LINUX_NETLINK_GENERIC       = 16,
    LINUX_NETLINK_NETFILTER     = 12,
    LINUX_NETLINK_KOBJECT_UEVENT = 15,
};

// AF_NETLINK sockets, kept by the kernel: their records are
// the instance's (core/net/uevent.h, KernelNetlinkShared), so that every holder of a socket's open
// description (fork, SCM_RIGHTS, exec) reads its one queue, and ports are unique in the instance.

struct Instance;
// The instance owns one fixed uplink lease. The address can be removed and added again.
int kernel_net_uplink_assigned(const struct Instance *instance);
int kernel_net_uplink_set(struct Instance *instance, int present);
void kernel_netlink_quota(struct Instance *instance, unsigned hook, const char *in, const char *out, const char *name);

// A new socket of the calling process, installed as a GUEST_FILE_KERNEL descriptor. It has no port
// until it binds or sends: then the process's pid when free (Linux's autobind).
int kernel_netlink_create(GuestFdTable *table, int protocol, unsigned open_flags);
// This process's socket of shared description `id` (KERNEL_REMADE_BY_NETLINK, core/fd/shared_status.h),
// which it holds already.
int kernel_netlink_adopt(struct Instance *instance, KernelObjectId id, GuestFdResource *out);
// The records of sockets that no process holds any more (a right that was dropped, a process that
// ended) let go of what they keep. Making or closing a socket does it too.
void kernel_netlink_reap(struct Instance *instance);
// The open description of netlink socket `file` (mq_notify's SIGEV_THREAD keeps it): 0, or -EINVAL
// for a socket of another family.
int kernel_netlink_description(const GuestFdResource *file, KernelObjectId *id);
// `length` bytes queued whole for the socket of description `id`, whatever its port, and its readers
// woken, as Linux's netlink_sendskb (a POSIX message queue's notification, core/ipc/mqueue.c).
// 0, -ESTALE (no such socket any more) or -ENOBUFS.
int kernel_netlink_post(struct Instance *instance, KernelObjectId id, const void *bytes, size_t length);
// The socket's immutable protocol, or -ENOPROTOOPT for a different kind of resource.
int kernel_netlink_protocol(const GuestFdResource *file);
// SO_PASSCRED belongs to the netlink description. With value < 0, query the existing setting.
int kernel_netlink_passcred(const GuestFdResource *file, int value);
int64_t kernel_netlink_recvmsg(const GuestFdResource *file, void *buf, size_t len, unsigned flags,
                               void *addr, uint32_t *addrlen, uint32_t *pid);
extern const struct KernelSnapshotFileKind kernel_uevent_snapshot_kind;

#endif
