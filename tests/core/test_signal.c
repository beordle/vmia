// Signal dispositions and masks (core/sys_signal.h): rt_sigaction, rt_sigprocmask, the
// temporary masks of ppoll and the like, and what execve and clone do with them.

#include "check.h"
#include "errno_map.h"
#include "sys_signal.h"
#include "sys_task.h"

#include <string.h>

enum { SIGINT_ = 2, SIGUSR1_ = 10, SIGTERM_ = 15, SIGCHLD_ = 17, SET = 8 };

static unsigned char guest[256];
static GuestRegion region;
static GuestMemory memory;
static KernelProcess process;

static uint64_t at(size_t offset) { return (uint64_t)(uintptr_t)(guest + offset); }
static uint64_t bit(int signal) { return UINT64_C(1) << (signal - 1); }

static void check_sigaction(KernelTask *task) {
    LinuxSigAction handled = {.handler = 0x1234, .flags = 0x04000000, .mask = bit(SIGTERM_) | KERNEL_SIGNAL_UNBLOCKABLE};
    memcpy(guest, &handled, sizeof(handled));
    CHECK_EQ(kernel_sigaction(task, SIGUSR1_, at(0), at(64), SET), 0);
    LinuxSigAction previous;
    memcpy(&previous, guest + 64, sizeof(previous));
    CHECK_EQ(previous.handler, KERNEL_SIG_DFL);
    CHECK_EQ(kernel_signal_action(&process, SIGUSR1_)->handler, 0x1234);
    // SIGKILL and SIGSTOP are never in a handler's mask.
    CHECK_EQ(kernel_signal_action(&process, SIGUSR1_)->mask, bit(SIGTERM_));
    CHECK_EQ(kernel_sigaction(task, SIGUSR1_, 0, at(64), SET), 0);
    memcpy(&previous, guest + 64, sizeof(previous));
    CHECK_EQ(previous.handler, 0x1234);

    CHECK_EQ(kernel_sigaction(task, KERNEL_SIGKILL, at(0), 0, SET), -LINUX_EINVAL);
    CHECK_EQ(kernel_sigaction(task, KERNEL_SIGSTOP, 0, at(64), SET), 0); // reading them is allowed
    CHECK_EQ(kernel_sigaction(task, 0, 0, at(64), SET), -LINUX_EINVAL);
    CHECK_EQ(kernel_sigaction(task, 65, 0, at(64), SET), -LINUX_EINVAL);
    CHECK_EQ(kernel_sigaction(task, SIGUSR1_, 0, at(64), 4), -LINUX_EINVAL);
    CHECK_EQ(kernel_sigaction(task, SIGUSR1_, 0x10, 0, SET), -LINUX_EFAULT);
}

static void check_sigprocmask(KernelTask *task) {
    enum { BLOCK, UNBLOCK, SETMASK };
    uint64_t set = bit(SIGINT_) | bit(KERNEL_SIGKILL), old = 0;
    memcpy(guest, &set, sizeof(set));
    CHECK_EQ(kernel_sigprocmask(task, BLOCK, at(0), at(8), SET), 0);
    CHECK_EQ(task->signal_mask, bit(SIGINT_)); // SIGKILL cannot be blocked
    set = bit(SIGTERM_);
    memcpy(guest, &set, sizeof(set));
    CHECK_EQ(kernel_sigprocmask(task, BLOCK, at(0), at(8), SET), 0);
    memcpy(&old, guest + 8, sizeof(old));
    CHECK_EQ(old, bit(SIGINT_));
    CHECK_EQ(task->signal_mask, bit(SIGINT_) | bit(SIGTERM_));
    set = bit(SIGINT_);
    memcpy(guest, &set, sizeof(set));
    CHECK_EQ(kernel_sigprocmask(task, UNBLOCK, at(0), 0, SET), 0);
    CHECK_EQ(task->signal_mask, bit(SIGTERM_));
    CHECK_EQ(kernel_sigprocmask(task, SETMASK, at(0), 0, SET), 0);
    CHECK_EQ(task->signal_mask, bit(SIGINT_));
    CHECK_EQ(kernel_sigprocmask(task, 3, at(0), 0, SET), -LINUX_EINVAL);
    CHECK_EQ(kernel_sigprocmask(task, 3, 0, at(8), SET), 0); // `how` is only read with a set
    CHECK_EQ(kernel_sigprocmask(task, BLOCK, 0, 0, 16), -LINUX_EINVAL);

    CHECK_EQ(kernel_signal_swap_mask(task, ~UINT64_C(0)), bit(SIGINT_));
    CHECK_EQ(task->signal_mask, ~KERNEL_SIGNAL_UNBLOCKABLE);
    kernel_signal_swap_mask(task, bit(SIGINT_));
}

static void check_exec_and_clone(KernelTask *task) {
    kernel_signal_action(&process, SIGCHLD_)->handler = KERNEL_SIG_IGN;
    kernel_signal_action(&process, SIGTERM_)->handler = 0x5678;
    kernel_signal_on_exec(&process);
    CHECK_EQ(kernel_signal_action(&process, SIGCHLD_)->handler, KERNEL_SIG_IGN);
    CHECK_EQ(kernel_signal_action(&process, SIGTERM_)->handler, KERNEL_SIG_DFL);
    CHECK_EQ(kernel_signal_action(&process, SIGUSR1_)->handler, KERNEL_SIG_DFL);

    KernelTask child;
    kernel_task_clone(&child, task);
    CHECK(child.process == &process);
    CHECK_EQ(child.signal_mask, task->signal_mask);
}

int main(void) {
    region = (GuestRegion){{(uint64_t)(uintptr_t)guest}, sizeof(guest), GUEST_READ | GUEST_WRITE};
    memory = (GuestMemory){.regions = &region, .region_count = 1, .page_size = 4096};
    process = (KernelProcess){.machine = GUEST_X86_64, .memory = &memory};
    KernelTask task = {.process = &process};
    check_sigaction(&task);
    check_sigprocmask(&task);
    check_exec_and_clone(&task);
    return check_result();
}
