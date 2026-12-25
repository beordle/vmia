// The Darwin personality's policy (core/policy.h): the Sandbox profiles and containers of its
// process-table area (core/instance/darwin_ptable.h), asked in the Sandbox's own operations.

#include "abi/darwin/sandbox.h"
#include "core/instance/darwin_ptable.h"
#include "core/linux_errno.h"
#include "core/task/darwin_state.h"
#include "core/task/policy.h"
#include "core/task/sys_cred.h"
#include "core/task/sys_process.h"

_Static_assert((int)KERNEL_POLICY_EXEC_LEAVES == (int) DARWIN_SANDBOX_EXEC_WITHOUT_PROFILE, "policy_file passes the decision on");

static KernelProcessTable *table_of(const KernelProcess *process) { return kernel_cred_table(process); }

static DarwinSandboxFile sandbox_file(const KernelPolicyFile *file) {
    return (DarwinSandboxFile){.path = file->path, .mount_path = file->mount_path, .xattr = file->xattr, .mode = file->mode};
}

static int policy_active(KernelProcess *process) {
    KernelProcessTable *table = table_of(process);
    return kernel_ptable_darwin_sandbox_schema(table) &&
           kernel_ptable_check_darwin_sandbox(table, process->pid, kernel_getpid(kernel_current), -1, 0, 0, NULL, NULL) != 0;
}

static int policy_operation(KernelProcess *process, KernelPolicyOp op) {
    KernelProcessTable *table = table_of(process);
    switch (op) {
    case KERNEL_POLICY_FORK: return kernel_ptable_darwin_sandbox_fork(table, process->pid);
    case KERNEL_POLICY_SETUGID: return kernel_ptable_darwin_sandbox_setugid(table, process->pid);
    case KERNEL_POLICY_CAMERA: return kernel_ptable_darwin_sandbox_camera(table, process->pid);
    case KERNEL_POLICY_HOSTNAME: return kernel_ptable_darwin_sandbox_sysctl(table, process->pid, "kern.hostname", 0);
    case KERNEL_POLICY_LINK_ADDRESS: return kernel_ptable_darwin_sandbox_info(table, process->pid, "net.link.addr");
    }
    return -LINUX_EINVAL;
}

static int policy_file(KernelProcess *process, KernelPolicyFileOp op, const KernelPolicyFile *file) {
    const DarwinSandboxFile subject = sandbox_file(file);
    return kernel_ptable_darwin_sandbox_file(table_of(process), process->pid, op, &subject);
}

static int policy_exec(KernelProcess *process, KernelPolicyFileOp op, const KernelPolicyFile *file, const char *subject,
                       uint16_t *release) {
    const DarwinSandboxFile program = sandbox_file(file);
    return kernel_ptable_prepare_darwin_exec(table_of(process), process->pid, op == KERNEL_POLICY_EXEC_INTERPRETER,
                                             &program, subject, release);
}

static int policy_walk(KernelProcess *process, uint32_t uid, const char *path) {
    return kernel_ptable_darwin_container_access(table_of(process), process->pid, uid, path);
}

static int policy_socket(KernelProcess *process, KernelPolicySocketOp op, const char *path,
                         KernelPolicyTransport transport) {
    static const unsigned operations[] = {
        [KERNEL_POLICY_SOCKET_CREATE] = DARWIN_SANDBOX_SYSTEM_SOCKET,
        [KERNEL_POLICY_SOCKET_BIND] = DARWIN_SANDBOX_NETWORK_BIND,
        [KERNEL_POLICY_SOCKET_CONNECT] = DARWIN_SANDBOX_NETWORK_OUTBOUND,
        [KERNEL_POLICY_SOCKET_RECEIVE] = DARWIN_SANDBOX_NETWORK_INBOUND,
        [KERNEL_POLICY_SOCKET_GETOPT] = DARWIN_SANDBOX_SOCKET_OPTION_GET,
        [KERNEL_POLICY_SOCKET_SETOPT] = DARWIN_SANDBOX_SOCKET_OPTION_SET,
    };
    static const enum DarwinSandboxSocket transports[] = {
        [KERNEL_POLICY_SOCKET_OTHER] = DARWIN_SANDBOX_SOCKET_OTHER,
        [KERNEL_POLICY_SOCKET_TCP] = DARWIN_SANDBOX_SOCKET_TCP,
        [KERNEL_POLICY_SOCKET_UDP] = DARWIN_SANDBOX_SOCKET_UDP,
    };
    KernelProcessTable *table = table_of(process);
    if (!kernel_ptable_darwin_sandbox_schema(table)) return 0;
    return kernel_ptable_darwin_sandbox_socket(table, process->pid, operations[op], path, transports[transport]);
}

static int policy_shm(KernelProcess *process, KernelPolicyShmOp op, const char *name) {
    return kernel_ptable_darwin_sandbox_shm(table_of(process), process->pid, op, name);
}

static int policy_process(KernelProcess *process, int32_t target, KernelPolicyProcessOp op) {
    static const unsigned operations[] = {
        [KERNEL_POLICY_PROCESS_LIST] = DARWIN_SANDBOX_PROCESS_LISTPIDS,
        [KERNEL_POLICY_PROCESS_INFO] = DARWIN_SANDBOX_PROCESS_PIDINFO,
        [KERNEL_POLICY_PROCESS_FILES] = DARWIN_SANDBOX_PROCESS_PIDFDINFO,
        [KERNEL_POLICY_PROCESS_USAGE] = DARWIN_SANDBOX_PROCESS_RUSAGE,
        [KERNEL_POLICY_PROCESS_CONTROL] = DARWIN_SANDBOX_PROCESS_SETCONTROL,
        [KERNEL_POLICY_PROCESS_TRACE] = DARWIN_SANDBOX_SYSTEM_DEBUG,
    };
    return kernel_ptable_darwin_proc_access(table_of(process), process->pid, target, operations[op]);
}

static int policy_signal(KernelProcess *process, const KernelSignalTarget *target) {
    return kernel_ptable_darwin_sandbox_signal(table_of(process), process->pid, target);
}

const KernelPolicy kernel_darwin_policy = {
    .active = policy_active,
    .operation = policy_operation,
    .file = policy_file,
    .exec = policy_exec,
    .walk = policy_walk,
    .socket = policy_socket,
    .shm = policy_shm,
    .process = policy_process,
    .signal = policy_signal,
};
