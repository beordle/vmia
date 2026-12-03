#ifndef ELF_RUNTIME_CORE_INSTANCE_H
#define ELF_RUNTIME_CORE_INSTANCE_H

// The kernel state every process of one instance shares (refactor/07-instance.md, 7.2;
// refactor/ARCHITECTURE.md, "Instance"): pids, process groups and sessions, the names of Unix
// domain sockets, the names of TCP and UDP sockets on the guest's own addresses (its loopback
// network), and where other network traffic goes (refactor/10-network.md). A process reaches it
// only through KernelProcess.instance, whatever holds it: this process (core/instance_local.c, for
// a worker that is its instance's only process), the host (a host whose processes are the guest's,
// as Linux's), or a supervisor over IPC.
//
// Operations return what the system call returns: a value, or a negative Linux errno. `caller`
// is the calling process's pid (KernelProcess.pid).

#include "host_sync.h"
#include "job_control.h"
#include "net/loopback.h"

#include <stdint.h>

// setpgid(pid, pgid), getpgid(pid), getsid(pid) and setsid(), with Linux's arguments; pid 0 is
// the caller.
typedef enum {
    KERNEL_JOB_SETPGID,
    KERNEL_JOB_GETPGID,
    KERNEL_JOB_GETSID,
    KERNEL_JOB_SETSID,
} KernelJobOperation;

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
    // A pid no process of the instance has had, for a host whose processes are not numbered by
    // the host. NULL where the host numbers them (getpid is the host's).
    int64_t (*pid_alloc)(Instance *instance);
    int64_t (*job_control)(Instance *instance, int32_t caller, KernelJobOperation operation, int64_t pid,
                           int64_t pgid);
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
    // signal_send and shared_object (ARCHITECTURE.md) join when their callers move here: the
    // macOS worker's signals with its remote implementation, SysV IPC with 7.3.
};

// ---- The instance in this process (core/instance_local.c) ---------------------------------------

typedef struct KernelLocalName KernelLocalName;

// An instance whose only process is this one, as a worker without a supervisor runs (Windows
// today): job control works within it, with Linux's rules. The first process is a member of its
// parent's process group and session when it has a parent (`parent` above 1), as a program a
// shell starts is; without one it leads a session of its own, as a container's first process.
// A process it does not know (another worker's) is ESRCH. A fork child makes an instance of its
// own the same way: its parent's group and session are those of the parent's pid, and its
// loopback network is a new one.
typedef struct {
    Instance instance;
    KernelMutex lock;
    GuestJobs jobs;
    KernelLocalName *names;
    KernelLoopbackTable *loopback;
    int64_t next_pid;
} KernelLocalInstance;

// Returns 0 or a negative Linux errno.
int kernel_local_instance_init(KernelLocalInstance *local, int32_t pid, int32_t parent);
void kernel_local_instance_destroy(KernelLocalInstance *local);

#endif
