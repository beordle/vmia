#ifndef ELF_RUNTIME_LINUX_ZYGOTE_H
#define ELF_RUNTIME_LINUX_ZYGOTE_H

// The Linux worker's clean workers (HostProc.start_exec, core/task/exec_record.h): the zygote, a worker
// that the instance's first worker forks once its setup is done (the instance joined, the mounts
// made, the engine configured) and before it loads any guest program. It runs no guest code and
// holds nothing of a guest's: on request it forks a child, which goes on from where the zygote was
// forked as a worker for the exec record it was handed, instead of a host fork of the worker the
// vfork child ran in, whose guest memory the execve would throw away.
//
// Every worker inherits the zygote's SOCK_SEQPACKET socket. A request is the guest pid and the
// record's size, with a reply socket and the record's handles in SCM_RIGHTS; the record follows on
// the reply socket, whatever its size, and the reply is the new worker's host pid or a negative
// errno. The zygote forks with the worker's own fork (`fork_child`), which gives the process
// table the child's host pid and reaps it: the table reports it to the guest parent as the broker
// does an orphan's, the zygote being its host parent. The zygote blocks every signal; the watch of
// the broker ends it with the instance (host/linux/broker.h).

#include "core/task/exec_record.h"
#include "../posix/ipc.h"

#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

// What a worker the zygote started starts from: guest process `pid`, the exec record, and the
// handles that came with it (descriptors of this process now).
typedef struct {
    int32_t pid;
    const void *record;
    size_t size;
    int64_t handles[IPC_FD_LIMIT - 1];
    size_t handle_count;
} LinuxZygoteStart;

// Forks the zygote. Returns NULL in the caller, which goes on as it was; returns the start of a
// worker the zygote forked in that worker, which goes on from here as guest process start->pid.
// The zygote itself never returns. `fork_child` forks for guest process `pid` and returns as fork
// does; `context` is its first argument. Ends the process with a message when the host refuses:
// every worker of the instance has the zygote.
const LinuxZygoteStart *linux_zygote_start(KernelProcessTable *processes,
                                           pid_t (*fork_child)(void *context, int32_t pid), void *context);

// HostProc.start_exec: asks the zygote for a worker that runs `record` as guest process `pid`.
int64_t linux_zygote_exec(struct KernelTask *task, int32_t pid, const KernelHandoff *record);

#endif
