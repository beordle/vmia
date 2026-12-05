#ifndef ELF_RUNTIME_CORE_NETLINK_H
#define ELF_RUNTIME_CORE_NETLINK_H

#include "core/fd/fd_table.h"

enum {
    LINUX_AF_NETLINK            = 16,
    LINUX_NETLINK_ROUTE         = 0,
    LINUX_NETLINK_KOBJECT_UEVENT = 15,
};

// Create an in-memory AF_NETLINK socket (NETLINK_ROUTE / NETLINK_KOBJECT_UEVENT)
// installed as a GUEST_FILE_KERNEL FD.
int kernel_netlink_create(GuestFdTable *table, int protocol, unsigned open_flags, uint32_t default_pid);
// The socket's immutable protocol, or -ENOPROTOOPT for a different kind of resource.
int kernel_netlink_protocol(const GuestFdResource *file);
// For NETLINK_KOBJECT_UEVENT. With value < 0, query the existing setting.
int kernel_netlink_passcred(const GuestFdResource *file, int value);
int64_t kernel_netlink_recvmsg(const GuestFdResource *file, void *buf, size_t len, unsigned flags,
                               void *addr, uint32_t *addrlen, uint32_t *pid);
extern const struct KernelSnapshotFileKind kernel_uevent_snapshot_kind;

#endif
