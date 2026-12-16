// clone requests (kernel_clone_decode, kernel_clone_fork) and "#!" lines (kernel_exec_shebang).

#include "check.h"
#include "linux_errno.h"
#include "core/fd/fd_table.h"
#include "core/fd/files.h"
#include "core/instance/instance.h"
#include "core/syscall.h"
#include "core/task/sys_exec.h"
#include "core/task/sys_task.h"
#include "core/task/task.h"

#include <stdlib.h>
#include <string.h>

enum {
    SIGCHLD_ = 17,
    // What glibc's and musl's pthread_create pass.
    PTHREAD = KERNEL_CLONE_VM | KERNEL_CLONE_FS | KERNEL_CLONE_FILES | KERNEL_CLONE_SIGHAND | KERNEL_CLONE_THREAD |
              KERNEL_CLONE_SYSVSEM | KERNEL_CLONE_SETTLS | KERNEL_CLONE_PARENT_SETTID |
              KERNEL_CLONE_CHILD_CLEARTID,
};

static int decode(GuestMachine machine, uint64_t flags, KernelCloneArgs *out) {
    const uint64_t raw[6] = {flags, 0x1000, 0x2000, 0x3000, 0x4000, 0};
    return kernel_clone_decode(machine, raw, out);
}

static void check_clone(void) {
    KernelCloneArgs args;
    CHECK_EQ(decode(GUEST_X86_64, PTHREAD, &args), KERNEL_TASK_THREAD);
    CHECK_EQ(args.flags, PTHREAD);
    CHECK_EQ(args.stack, 0x1000);
    CHECK_EQ(args.parent_tid, 0x2000);
    // x86-64 passes the child's tid pointer before the TLS, AArch64 after it.
    CHECK_EQ(args.child_tid, 0x3000);
    CHECK_EQ(args.tls, 0x4000);
    CHECK_EQ(decode(GUEST_AARCH64, PTHREAD, &args), KERNEL_TASK_THREAD);
    CHECK_EQ(args.tls, 0x3000);
    CHECK_EQ(args.child_tid, 0x4000);

    // fork as glibc spells it with clone, and as fork and vfork are.
    CHECK_EQ(decode(GUEST_X86_64, SIGCHLD_ | KERNEL_CLONE_CHILD_SETTID | KERNEL_CLONE_CHILD_CLEARTID, &args),
             KERNEL_TASK_PROCESS);
    CHECK_EQ(decode(GUEST_X86_64, SIGCHLD_ | KERNEL_CLONE_VM | KERNEL_CLONE_VFORK, &args), KERNEL_TASK_PROCESS);
    CHECK_EQ(decode(GUEST_X86_64, SIGCHLD_ | KERNEL_CLONE_VM | KERNEL_CLONE_VFORK | KERNEL_CLONE_SIGHAND, &args),
             KERNEL_TASK_PROCESS);
    CHECK_EQ(decode(GUEST_X86_64, SIGCHLD_ | KERNEL_CLONE_VM | KERNEL_CLONE_VFORK | KERNEL_CLONE_FILES, &args),
             KERNEL_TASK_PROCESS);
    CHECK_EQ(decode(GUEST_X86_64, SIGCHLD_ | KERNEL_CLONE_FILES, &args), KERNEL_TASK_PROCESS);
    // CLONE_PIDFD: clone writes the descriptor where CLONE_PARENT_SETTID writes the tid, so not both;
    // a thread's names that thread (Linux 6.9 and later); not with CLONE_DETACHED.
    CHECK_EQ(decode(GUEST_X86_64, SIGCHLD_ | KERNEL_CLONE_PIDFD, &args), KERNEL_TASK_PROCESS);
    CHECK_EQ(args.pidfd, 0x2000);
    CHECK_EQ(decode(GUEST_X86_64, SIGCHLD_ | KERNEL_CLONE_PIDFD | KERNEL_CLONE_PARENT_SETTID, &args), -LINUX_EINVAL);
    CHECK_EQ(decode(GUEST_X86_64, SIGCHLD_ | KERNEL_CLONE_PIDFD | KERNEL_CLONE_DETACHED, &args), -LINUX_EINVAL);
    CHECK_EQ(decode(GUEST_X86_64, (PTHREAD & ~(uint64_t)KERNEL_CLONE_PARENT_SETTID) | KERNEL_CLONE_PIDFD, &args),
             KERNEL_TASK_THREAD);
    CHECK_EQ(decode(GUEST_X86_64, SIGCHLD_, &args), KERNEL_TASK_PROCESS);
    CHECK_EQ(args.pidfd, 0);
    KernelCloneArgs fork = kernel_clone_fork(0), vfork = kernel_clone_fork(1);
    CHECK_EQ(fork.flags, SIGCHLD_);
    CHECK_EQ(vfork.flags, SIGCHLD_ | KERNEL_CLONE_VM | KERNEL_CLONE_VFORK);

    // What Linux refuses.
    CHECK_EQ(decode(GUEST_X86_64, PTHREAD & ~(uint64_t)KERNEL_CLONE_SIGHAND, &args), -LINUX_EINVAL);
    CHECK_EQ(decode(GUEST_X86_64, KERNEL_CLONE_SIGHAND, &args), -LINUX_EINVAL);
    // CLONE_FILES and CLONE_FS are independent of thread membership.
    CHECK_EQ(decode(GUEST_X86_64, PTHREAD & ~(uint64_t)KERNEL_CLONE_FILES, &args), KERNEL_TASK_THREAD);
    CHECK_EQ(decode(GUEST_X86_64, PTHREAD & ~(uint64_t)KERNEL_CLONE_FS, &args), KERNEL_TASK_THREAD);
    CHECK_EQ(decode(GUEST_X86_64, PTHREAD & ~(uint64_t)(KERNEL_CLONE_FS | KERNEL_CLONE_FILES), &args),
             KERNEL_TASK_THREAD);
    CHECK_EQ(decode(GUEST_X86_64, SIGCHLD_ | KERNEL_CLONE_VM, &args), -LINUX_EINVAL);
    CHECK_EQ(decode(GUEST_X86_64, SIGCHLD_ | KERNEL_CLONE_VM | KERNEL_CLONE_FS | KERNEL_CLONE_FILES |
                                      KERNEL_CLONE_SIGHAND, &args), -LINUX_EINVAL);
    CHECK_EQ(decode(GUEST_X86_64, SIGCHLD_ | KERNEL_CLONE_NEWPID, &args), KERNEL_TASK_PROCESS);
    CHECK_EQ(decode(GUEST_X86_64, SIGCHLD_ | KERNEL_CLONE_NEWUTS, &args), KERNEL_TASK_PROCESS);
    CHECK_EQ(decode(GUEST_X86_64, SIGCHLD_ | KERNEL_CLONE_VM | KERNEL_CLONE_VFORK |
                                      KERNEL_CLONE_NEWNS | KERNEL_CLONE_FS, &args), -LINUX_EINVAL);
    KernelProcess process = {0};
    KernelTask task = {.process = &process, .has_cred = 1};
    CHECK_EQ(kernel_clone_check_namespaces(&task, KERNEL_CLONE_NEWUTS), -LINUX_EPERM);
    CHECK_EQ(kernel_clone_check_namespaces(&task, KERNEL_CLONE_NEWPID), -LINUX_EPERM);
    CHECK_EQ(kernel_clone_check_namespaces(&task, KERNEL_CLONE_NEWUSER | KERNEL_CLONE_NEWUTS), -LINUX_EINVAL);
    task.cred.user_namespace = 1;
    task.cred.cap_effective = KERNEL_CAP_BIT(KERNEL_CAP_SYS_ADMIN);
    CHECK_EQ(kernel_clone_check_namespaces(&task, KERNEL_CLONE_NEWUTS), -LINUX_EINVAL);
    CHECK_EQ(kernel_clone_check_namespaces(&task, KERNEL_CLONE_NEWPID), -LINUX_EINVAL); // No process table.
    KernelProcessTable table = {0};
    Instance instance = {.processes = &table};
    process.instance = &instance;
    CHECK_EQ(kernel_clone_check_namespaces(&task, KERNEL_CLONE_NEWPID), 0);
    task.cred.cap_effective = 0;
    CHECK_EQ(kernel_clone_check_namespaces(&task, KERNEL_CLONE_NEWPID), -LINUX_EPERM);
    CHECK_EQ(kernel_clone_check_namespaces(&task, KERNEL_CLONE_NEWUSER | KERNEL_CLONE_NEWPID), 0);
}

static void check_clone3(void) {
    uint64_t wire[12] = {
        [0] = PTHREAD, [2] = 0x2000, [3] = 0x3000,
        [5] = 0x4000, [6] = 0x5000, [7] = 0x6000,
    };
    const uint64_t base = 0x10000;
    GuestMemory memory = {
        .stack = {.start = {base}, .size = sizeof(wire), .permissions = GUEST_READ},
        .page_size = 4096,
        .fixed_start = base,
        .fixed_end = base + sizeof(wire),
        .fixed_backing = (unsigned char *)wire,
    };
    KernelCloneArgs args;
    CHECK_EQ(kernel_clone3_decode(&memory, UINT64_C(1) << 47, base, 64, &args), KERNEL_TASK_THREAD);
    CHECK_EQ(args.flags, PTHREAD);
    CHECK_EQ(args.stack, 0x9000);
    CHECK_EQ(args.child_tid, 0x2000);
    CHECK_EQ(args.parent_tid, 0x3000);
    CHECK_EQ(args.tls, 0x6000);
    wire[4] = SIGCHLD_;
    CHECK_EQ(kernel_clone3_decode(&memory, UINT64_C(1) << 47, base, 88, &args), -LINUX_EINVAL);
    wire[0] = KERNEL_CLONE_PARENT;
    CHECK_EQ(kernel_clone3_decode(&memory, UINT64_C(1) << 47, base, 88, &args), -LINUX_EINVAL);
    wire[4] = 0;
    CHECK_EQ(kernel_clone3_decode(&memory, UINT64_C(1) << 47, base, 88, &args), KERNEL_TASK_PROCESS);
    CHECK_EQ(args.flags, KERNEL_CLONE_PARENT);
    wire[4] = SIGCHLD_;
    wire[0] = KERNEL_CLONE_VM | KERNEL_CLONE_VFORK;
    CHECK_EQ(kernel_clone3_decode(&memory, UINT64_C(1) << 47, base, sizeof(wire), &args), KERNEL_TASK_PROCESS);
    CHECK_EQ(args.flags, KERNEL_CLONE_VM | KERNEL_CLONE_VFORK | SIGCHLD_);
    wire[0] |= KERNEL_CLONE_DETACHED;
    CHECK_EQ(kernel_clone3_decode(&memory, UINT64_C(1) << 47, base, 88, &args), -LINUX_EINVAL);
    wire[0] = SIGCHLD_;
    CHECK_EQ(kernel_clone3_decode(&memory, UINT64_C(1) << 47, base, 88, &args), -LINUX_EINVAL);
    // clone3's CLONE_PIDFD has a word of its own; the same word as parent_tid is EINVAL.
    wire[0] = KERNEL_CLONE_PIDFD;
    wire[1] = 0x7000;
    CHECK_EQ(kernel_clone3_decode(&memory, UINT64_C(1) << 47, base, 88, &args), KERNEL_TASK_PROCESS);
    CHECK_EQ(args.pidfd, 0x7000);
    wire[0] = KERNEL_CLONE_PIDFD | KERNEL_CLONE_PARENT_SETTID;
    CHECK_EQ(kernel_clone3_decode(&memory, UINT64_C(1) << 47, base, 88, &args), KERNEL_TASK_PROCESS);
    wire[1] = wire[3];
    CHECK_EQ(kernel_clone3_decode(&memory, UINT64_C(1) << 47, base, 88, &args), -LINUX_EINVAL);
}

static int shebang(const char *head, const char *interpreter, const char *argument) {
    char name[256], arg[256];
    int has_argument = -1;
    if (!kernel_exec_shebang(head, strlen(head), name, arg, &has_argument)) return interpreter == NULL;
    if (!interpreter || strcmp(name, interpreter)) return 0;
    if (!argument) return has_argument == 0;
    return has_argument == 1 && !strcmp(arg, argument);
}

static void check_shebang(void) {
    CHECK(shebang("#!/bin/sh\necho hi\n", "/bin/sh", NULL));
    CHECK(shebang("#! /bin/sh  \r\n", "/bin/sh", NULL));
    CHECK(shebang("#!/usr/bin/env python3\n", "/usr/bin/env", "python3"));
    // The rest of the line is one argument, spaces included.
    CHECK(shebang("#!/usr/bin/awk -f -v x=1\n", "/usr/bin/awk", "-f -v x=1"));
    CHECK(shebang("#!/bin/sh", "/bin/sh", NULL)); // no newline in what was read
    CHECK(shebang("#!\n", NULL, NULL));
    CHECK(shebang("#!   \n", NULL, NULL));
    CHECK(shebang("\x7f" "ELF", NULL, NULL));
    CHECK(shebang("# comment\n", NULL, NULL));
}

static void check_rlimits(void) {
    uint64_t buf[4] = {0};
    const uint64_t base = 0x10000;
    GuestMemory memory = {
        .stack = {.start = {base}, .size = sizeof(buf), .permissions = GUEST_READ | GUEST_WRITE},
        .page_size = 4096,
        .fixed_start = base,
        .fixed_end = base + sizeof(buf),
        .fixed_backing = (unsigned char *)buf,
    };
    GuestFdTable fds;
    guest_fd_table_init(&fds);
    KernelFiles files = {.table = &fds};
    KernelProcess *proc = calloc(1, sizeof(*proc));
    CHECK(proc != NULL);
    proc->machine = GUEST_X86_64;
    proc->memory = &memory;
    proc->files = &files;
    KernelTask *task = calloc(1, sizeof(*task));
    CHECK(task != NULL);
    task->process = proc;
    // Unprivileged user (uid 1000, no CAP_SYS_RESOURCE).
    task->cred.uid = task->cred.euid = task->cred.suid = task->cred.fsuid = 1000;

    // Default RLIMIT_NOFILE (7) is GUEST_FD_LIMIT.
    GuestSyscall call = {.number = 97, .args = {7, base}}; // getrlimit
    CHECK_EQ(guest_syscall_dispatch(task, call).value, 0);
    CHECK_EQ(buf[0], (uint64_t)GUEST_FD_LIMIT);
    CHECK_EQ(buf[1], (uint64_t)GUEST_FD_LIMIT);

    // Lowering soft and hard RLIMIT_NOFILE updates both getrlimit and fd_table.soft_limit.
    buf[0] = 64;
    buf[1] = 128;
    call = (GuestSyscall){.number = 160, .args = {7, base}}; // setrlimit
    CHECK_EQ(guest_syscall_dispatch(task, call).value, 0);
    CHECK_EQ(fds.soft_limit, 64);

    // Read back via prlimit64 (302) with old_limit at base+16.
    call = (GuestSyscall){.number = 302, .args = {0, 7, 0, base + 16}};
    CHECK_EQ(guest_syscall_dispatch(task, call).value, 0);
    CHECK_EQ(buf[2], 64u);
    CHECK_EQ(buf[3], 128u);

    // Raising hard limit without CAP_SYS_RESOURCE fails with EPERM.
    buf[0] = 64;
    buf[1] = 256;
    call = (GuestSyscall){.number = 302, .args = {0, 7, base, 0}};
    CHECK_EQ(guest_syscall_dispatch(task, call).value, -LINUX_EPERM);

    // Inverted soft > hard fails with EINVAL.
    buf[0] = 200;
    buf[1] = 100;
    CHECK_EQ(guest_syscall_dispatch(task, call).value, -LINUX_EINVAL);

    // Non-NOFILE limit (RLIMIT_MEMLOCK = 8) persists across setrlimit/getrlimit.
    buf[0] = 4096;
    buf[1] = 8192;
    call = (GuestSyscall){.number = 160, .args = {8, base}};
    CHECK_EQ(guest_syscall_dispatch(task, call).value, 0);
    call = (GuestSyscall){.number = 97, .args = {8, base + 16}};
    CHECK_EQ(guest_syscall_dispatch(task, call).value, 0);
    CHECK_EQ(buf[2], 4096u);
    CHECK_EQ(buf[3], 8192u);

    free(task);
    free(proc);
}

int main(void) {
    check_clone();
    check_clone3();
    check_shebang();
    check_rlimits();
    return check_result();
}
