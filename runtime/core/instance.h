#ifndef ELF_RUNTIME_CORE_INSTANCE_H
#define ELF_RUNTIME_CORE_INSTANCE_H

// The kernel state every process of one instance shares (refactor/07-instance.md, 7.2;
// refactor/ARCHITECTURE.md, "Instance"): the process table, which holds pids and tids, parents,
// process groups, sessions and controlling terminals (core/process_table.h), the names of Unix
// domain sockets, the names of TCP and UDP sockets on the guest's own addresses (its loopback
// network, core/net/loopback.h), and where other network traffic goes (refactor/10-network.md). A process reaches it only through
// KernelProcess.instance, whatever holds it: memory every process of the instance maps
// (core/instance_local.c, with the table in memory the host shares between its processes), or a
// supervisor over IPC (macOS).
//
// Operations return what the system call returns: a value, or a negative Linux errno.

#include "host_sync.h"
#include "net/dns_map.h"
#include "net/loopback.h"
#include "process_table.h"

#include <stdint.h>

// The Unix domain socket name space: bind a name to a socket, find the socket bound to a name
// (connect), and free a name (the socket closed).
typedef enum {
    KERNEL_LOCAL_BIND,
    KERNEL_LOCAL_CONNECT,
    KERNEL_LOCAL_UNBIND,
} KernelLocalOperation;

struct KernelEgress;

typedef struct Instance Instance;
struct Instance {
    // The process table (core/process_table.h, core/sys_process.h). NULL where the worker keeps
    // ids itself: the macOS worker, whose guest pids are host pids and whose supervisor holds the
    // table (macos/instance_jobs.c).
    KernelProcessTable *processes;
    // `name` is a pathname or, starting with "@", an abstract name. BIND takes *socket and fails
    // with EADDRINUSE for a name in use; CONNECT sets *socket, or fails with ECONNREFUSED; UNBIND
    // frees the name when *socket holds it. NULL where the host's own sockets carry the names.
    int64_t (*local_bind)(Instance *instance, KernelLocalOperation operation, const char *name, uintptr_t *socket);
    // One operation on the instance's loopback network (core/net/loopback.h), which the
    // implementation applies to its table (kernel_loopback_apply) under its lock. NULL where the
    // instance has none: internet sockets are then the host's as they are, on its loopback.
    int64_t (*loopback)(Instance *instance, KernelLoopbackOperation operation, KernelLoopbackName *name,
                        KernelLoopbackName *other);
    // Where guest AF_INET and AF_INET6 traffic goes (core/net/egress.h), as the launcher
    // configured it; NULL sends every destination directly.
    const struct KernelEgress *egress;
    // The instance's table of names and the addresses its DNS strategies gave them
    // (core/net/dns_map.h), one operation at a time under its lock; NULL where the instance has
    // none. The egress handler reaches it through what it was given (kernel_egress_attach), and a
    // snapshot saves it.
    const KernelDnsMapAccess *dns_map;
    // signal_send and shared_object (ARCHITECTURE.md) join when their callers move here: the
    // macOS worker's signals with its remote implementation, SysV IPC with 7.3.
};

// ---- The instance in memory its processes map (core/instance_local.c) ---------------------------

typedef struct KernelLocalName KernelLocalName;

// What every process of the instance maps: its process table, and its loopback network's table and
// DNS name table, each with the lock word that guards it (kernel_ptable_lock_word). Fixed-size
// and without pointers,
// as the process table is: Linux maps it MAP_SHARED before the first fork, Windows puts it in the
// section each fork child inherits.
typedef struct {
    KernelPidTable processes;
    _Atomic uint32_t loopback_lock;
    _Atomic uint32_t dns_lock;
    KernelLoopbackTable loopback;
    KernelDnsMap dns;
} KernelInstanceShared;

// An instance whose state this process reaches directly: the process table and the loopback
// network in `shared`, which the host maps in every process of the instance (or which is this
// process's own, when it is the instance's only one), and a table of Unix domain socket names
// private to this process.
typedef struct {
    Instance instance;
    KernelInstanceShared *shared;
    KernelDnsMapAccess dns_map; // Instance.dns_map: shared->dns under shared->dns_lock
    KernelProcessTable processes;
    KernelMutex lock; // the names
    KernelLocalName *names;
} KernelLocalInstance;

// Sets up `local` over the shared state at `shared`: formatted first when `format` (a new
// instance), else the one another process of the instance formatted (a fork child's). `host` and
// `context` are the host's part of the process table. 0 or a negative Linux errno.
int kernel_local_instance_init(KernelLocalInstance *local, KernelInstanceShared *shared, int format,
                               const KernelProcessTableHost *host, void *context);
void kernel_local_instance_destroy(KernelLocalInstance *local);

#endif
