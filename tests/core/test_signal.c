// Signals (core/sys_signal.h): rt_sigaction, rt_sigprocmask, the temporary masks of ppoll and the
// like, what execve and clone do with them, the pending queues, and delivery at the end of a
// system call through the x86-64 signal frame (abi/x86_64/signal_frame.c) and back.

#include "check.h"
#include "errno_map.h"
#include "sys_signal.h"
#include "sys_task.h"
#include "abi/guest_abi.h"
#include "abi/x86_64/context.h"

#include <string.h>

enum { SIGINT_ = 2, SIGUSR1_ = 10, SIGUSR2_ = 12, SIGTERM_ = 15, SIGCHLD_ = 17, SET = 8 };
enum { READ_ = 0, PAUSE_ = 34 };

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
    task->altstack = (LinuxStackT){.ss_sp = 0x1000, .ss_size = 0x2000};
    kernel_signal_on_exec(task);
    CHECK_EQ(task->altstack.ss_size, 0);
    CHECK_EQ(kernel_signal_action(&process, SIGCHLD_)->handler, KERNEL_SIG_IGN);
    CHECK_EQ(kernel_signal_action(&process, SIGTERM_)->handler, KERNEL_SIG_DFL);
    CHECK_EQ(kernel_signal_action(&process, SIGUSR1_)->handler, KERNEL_SIG_DFL);

    KernelTask child;
    kernel_task_clone(&child, task);
    CHECK(child.process == &process);
    CHECK_EQ(child.signal_mask, task->signal_mask);
}

static LinuxSignalfdSiginfo info_of(int signal, int32_t code) {
    return (LinuxSignalfdSiginfo){.ssi_signo = (uint32_t)signal, .ssi_code = code, .ssi_pid = 77};
}

static void check_queue(void) {
    KernelSignalQueue queue = {0};
    LinuxSignalfdSiginfo first = info_of(SIGUSR1_, 1), second = info_of(SIGUSR1_, 2), out;
    CHECK_EQ(kernel_signal_queue_post(&queue, &first), 1);
    CHECK_EQ(kernel_signal_queue_post(&queue, &second), 0); // merged: the first info stays
    CHECK_EQ(kernel_signal_queue_post(&queue, &(LinuxSignalfdSiginfo){.ssi_signo = SIGINT_}), 1);
    CHECK_EQ(kernel_signal_queue_pending(&queue), bit(SIGUSR1_) | bit(SIGINT_));
    CHECK_EQ(kernel_signal_queue_take(&queue, bit(SIGUSR1_), &out), SIGUSR1_);
    CHECK_EQ(out.ssi_code, 1);
    CHECK_EQ(kernel_signal_queue_take(&queue, bit(SIGUSR1_), &out), 0);
    CHECK_EQ(kernel_signal_queue_post(&queue, &second), 1); // its slot is free again
    CHECK_EQ(kernel_signal_queue_take(&queue, ~UINT64_C(0), &out), SIGINT_); // the lowest first
    CHECK_EQ(kernel_signal_queue_take(&queue, ~UINT64_C(0), &out), SIGUSR1_);
    CHECK_EQ(out.ssi_code, 2);
}

// ---- Delivery, with a host that records what it is asked ----

static int routes[65], default_actions[8], default_count, posted;

static void record_route(int signal, HostSignalRoute route) { routes[signal] = (int)route + 1; }
static void record_default(int signal) { default_actions[default_count++ & 7] = signal; }
static int no_wait(KernelProcess *p, uint32_t seen, int64_t timeout) { (void)p, (void)seen, (void)timeout; return 0; }
static void count_posted(KernelProcess *p) { (void)p, ++posted; }

static const HostThread fake_thread = {.wait_signal = no_wait, .signal_posted = count_posted};
static const HostProc fake_proc = {.route_signal = record_route, .default_action = record_default};
static const Host fake_host = {.thread = &fake_thread, .proc = &fake_proc};

static _Alignas(64) unsigned char stack[16384];
static _Alignas(64) unsigned char xsave[1024];
static GuestRegion stack_region;
static GuestMemory stack_memory;

enum { HANDLER = 0x401000, RESTORER = 0x402000, CODE = 0x403002 };

static GuestContext at_syscall(uint64_t number) {
    memset(xsave, 0, sizeof(xsave));
    uint32_t mxcsr = 0x1fa0; // a rounding mode the handler must not start with
    memcpy(xsave + 24, &mxcsr, sizeof(mxcsr));
    uint64_t features = 3;
    memcpy(xsave + 512, &features, sizeof(features));
    memset(xsave + 160, 0xab, 16); // XMM0
    return (GuestContext){.rax = number, .rbx = 0x1111, .r15 = 0x2222, .rsp = (uint64_t)(uintptr_t)(stack + 8192),
                          .rip = CODE, .rflags = 0x202 | 0x400, .xsave = xsave, .xsave_size = sizeof(xsave),
                          .xsave_features = 7};
}

static void handle(int signal, uint64_t flags, uint64_t mask) {
    *kernel_signal_action(&process, signal) = (LinuxSigAction){
        .handler = HANDLER, .flags = flags | LINUX_SA_RESTORER, .restorer = RESTORER, .mask = mask};
}

// The handler returns: into the restorer, which makes the rt_sigreturn call.
static int64_t handler_returns(KernelTask *task, GuestContext *regs) {
    regs->rsp += 8;
    regs->rax = 15;
    task->regs = regs;
    int64_t result = kernel_sigreturn(task);
    kernel_syscall_exit(task, 15, result);
    return result;
}

static void check_delivery(KernelTask *task) {
    process.memory = &stack_memory;
    process.abi = &guest_abi_x86_64;
    process.host = &fake_host;
    task->signal_mask = bit(SIGINT_);

    // read, interrupted: SA_RESTART makes the handler return into the call again.
    handle(SIGUSR1_, LINUX_SA_RESTART | LINUX_SA_SIGINFO, bit(SIGTERM_));
    GuestContext regs = at_syscall(READ_);
    LinuxSignalfdSiginfo sent = info_of(SIGUSR1_, LINUX_SI_TKILL);
    kernel_signal_post(&process, task, &sent);
    CHECK_EQ(posted, 1);
    CHECK_EQ(kernel_signal_deliverable(task), bit(SIGUSR1_));
    task->regs = &regs;
    kernel_syscall_exit(task, READ_, -LINUX_EINTR);
    CHECK(task->regs == NULL);
    CHECK_EQ(regs.rip, HANDLER);
    CHECK_EQ(regs.rdi, SIGUSR1_);
    CHECK_EQ((regs.rsp + 8) % 16, 0);                  // as after a call
    CHECK(regs.rsp < (uint64_t)(uintptr_t)(stack + 8192 - 128)); // below the red zone
    CHECK_EQ(regs.rflags & 0x400, 0);                  // DF clear
    uint64_t pretcode;
    memcpy(&pretcode, (void *)(uintptr_t)regs.rsp, sizeof(pretcode));
    CHECK_EQ(pretcode, RESTORER);
    LinuxSigInfo info;
    memcpy(&info, (void *)(uintptr_t)regs.rsi, sizeof(info));
    CHECK_EQ(info.signo, SIGUSR1_);
    CHECK_EQ(info.code, LINUX_SI_TKILL);
    CHECK_EQ(info.kill.pid, 77);
    CHECK_EQ(task->signal_mask, bit(SIGINT_) | bit(SIGUSR1_) | bit(SIGTERM_));
    uint32_t mxcsr;
    memcpy(&mxcsr, xsave + 24, sizeof(mxcsr));
    CHECK_EQ(mxcsr, 0x1f80); // the handler's floating-point state is the initial one
    regs.rbx = 0x9999;       // what the handler does to the registers is undone
    memset(xsave + 160, 0, 16);
    handler_returns(task, &regs);
    CHECK_EQ(regs.rip, CODE - 2); // the syscall instruction again
    CHECK_EQ(regs.rax, READ_);
    CHECK_EQ(regs.rbx, 0x1111);
    CHECK_EQ(regs.r15, 0x2222);
    CHECK_EQ(regs.rsp, (uint64_t)(uintptr_t)(stack + 8192));
    CHECK_EQ(regs.rflags, 0x202 | 0x400);
    memcpy(&mxcsr, xsave + 24, sizeof(mxcsr));
    CHECK_EQ(mxcsr, 0x1fa0);
    CHECK_EQ(xsave[160], 0xab);
    CHECK_EQ(task->signal_mask, bit(SIGINT_));

    // Without SA_RESTART, the call fails with EINTR; RESETHAND and NODEFER.
    handle(SIGUSR1_, LINUX_SA_RESETHAND | LINUX_SA_NODEFER, 0);
    regs = at_syscall(READ_);
    kernel_signal_post(&process, NULL, &sent); // to the process
    task->regs = &regs;
    kernel_syscall_exit(task, READ_, -LINUX_EINTR);
    CHECK_EQ(regs.rip, HANDLER);
    CHECK_EQ(task->signal_mask, bit(SIGINT_)); // NODEFER: the signal itself is not blocked
    CHECK_EQ(kernel_signal_action(&process, SIGUSR1_)->handler, KERNEL_SIG_DFL);
    CHECK_EQ(routes[SIGUSR1_], HOST_SIGNAL_DEFAULT + 1);
    handler_returns(task, &regs);
    CHECK_EQ((int64_t)regs.rax, -LINUX_EINTR);
    CHECK_EQ(regs.rip, CODE);

    // A blocked signal waits, and sigpending shows it; the next one delivered is the lowest. Each
    // handler's frame goes on top of the one before: the last runs first.
    handle(SIGUSR1_, 0, 0);
    handle(SIGUSR2_, 0, 0);
    kernel_signal_post(&process, task, &(LinuxSignalfdSiginfo){.ssi_signo = SIGINT_});
    kernel_signal_post(&process, task, &(LinuxSignalfdSiginfo){.ssi_signo = SIGUSR2_});
    kernel_signal_post(&process, NULL, &(LinuxSignalfdSiginfo){.ssi_signo = SIGUSR1_});
    regs = at_syscall(PAUSE_);
    task->regs = &regs;
    CHECK_EQ(kernel_sigpending(task, (uint64_t)(uintptr_t)stack, 8), 0);
    uint64_t pending;
    memcpy(&pending, stack, sizeof(pending));
    CHECK_EQ(pending, bit(SIGINT_));
    CHECK_EQ(kernel_pause(task), -LINUX_EINTR);
    kernel_syscall_exit(task, PAUSE_, -LINUX_EINTR);
    CHECK_EQ(regs.rdi, SIGUSR1_); // the thread's own (SIGUSR2) was taken first, so SIGUSR1 runs first
    CHECK_EQ(task->signal_mask, bit(SIGINT_) | bit(SIGUSR1_) | bit(SIGUSR2_));
    handler_returns(task, &regs);
    CHECK_EQ(regs.rdi, SIGUSR2_);
    handler_returns(task, &regs);
    CHECK_EQ((int64_t)regs.rax, -LINUX_EINTR); // pause returns EINTR once a handler ran
    CHECK_EQ(task->signal_mask, bit(SIGINT_));
    CHECK_EQ(kernel_signal_deliverable(task), 0);

    // No handler: the interrupted call starts again; a default action is the host's.
    kernel_signal_queue_clear(&task->pending);
    regs = at_syscall(PAUSE_);
    task->regs = &regs;
    kernel_signal_post(&process, task, &(LinuxSignalfdSiginfo){.ssi_signo = SIGTERM_});
    kernel_signal_post(&process, task, &(LinuxSignalfdSiginfo){.ssi_signo = SIGCHLD_}); // ignored by default
    kernel_syscall_exit(task, PAUSE_, -LINUX_EINTR);
    CHECK_EQ(default_count, 1);
    CHECK_EQ(default_actions[0], SIGTERM_);
    CHECK_EQ(regs.rip, CODE - 2);
    CHECK_EQ(regs.rax, PAUSE_);

    // sigsuspend: the handler runs with the temporary mask, and sigreturn restores the old one.
    uint64_t wait_mask = bit(SIGTERM_);
    memcpy(stack, &wait_mask, sizeof(wait_mask));
    regs = at_syscall(130);
    task->regs = &regs;
    kernel_signal_post(&process, task, &(LinuxSignalfdSiginfo){.ssi_signo = SIGUSR1_});
    CHECK_EQ(kernel_sigsuspend(task, (uint64_t)(uintptr_t)stack, 8), -LINUX_EINTR);
    kernel_syscall_exit(task, 130, -LINUX_EINTR);
    CHECK_EQ(task->signal_mask, bit(SIGTERM_) | bit(SIGUSR1_));
    handler_returns(task, &regs);
    CHECK_EQ(task->signal_mask, bit(SIGINT_));
    CHECK_EQ((int64_t)regs.rax, -LINUX_EINTR);

    // The alternate stack.
    LinuxStackT alt = {.ss_sp = (uint64_t)(uintptr_t)(stack + 12288), .ss_size = 4096};
    memcpy(stack, &alt, sizeof(alt));
    regs = at_syscall(131);
    task->regs = &regs;
    CHECK_EQ(kernel_sigaltstack(task, (uint64_t)(uintptr_t)stack, 0), 0);
    alt.ss_size = 1024;
    memcpy(stack + 64, &alt, sizeof(alt));
    CHECK_EQ(kernel_sigaltstack(task, (uint64_t)(uintptr_t)(stack + 64), 0), -LINUX_ENOMEM);
    kernel_syscall_exit(task, 131, 0);
    handle(SIGUSR1_, LINUX_SA_ONSTACK, 0);
    regs = at_syscall(READ_);
    task->regs = &regs;
    kernel_signal_post(&process, task, &(LinuxSignalfdSiginfo){.ssi_signo = SIGUSR1_});
    kernel_syscall_exit(task, READ_, 5);
    CHECK(regs.rsp >= (uint64_t)(uintptr_t)(stack + 12288) && regs.rsp < (uint64_t)(uintptr_t)(stack + 16384));
    task->regs = &regs;
    CHECK_EQ(kernel_sigaltstack(task, 0, (uint64_t)(uintptr_t)stack), 0);
    LinuxStackT now;
    memcpy(&now, stack, sizeof(now));
    CHECK_EQ(now.ss_flags, LINUX_SS_ONSTACK);
    CHECK_EQ(kernel_sigaltstack(task, (uint64_t)(uintptr_t)(stack + 64), 0), -LINUX_EPERM); // in use
    kernel_syscall_exit(task, 131, 0);
    handler_returns(task, &regs);
    CHECK_EQ((int64_t)regs.rax, 5);

    // A frame that does not fit ends the thread with SIGSEGV.
    handle(SIGUSR1_, 0, 0);
    regs = at_syscall(READ_);
    regs.rsp = 0x10;
    task->regs = &regs;
    kernel_signal_post(&process, task, &(LinuxSignalfdSiginfo){.ssi_signo = SIGUSR1_});
    kernel_syscall_exit(task, READ_, 0);
    CHECK_EQ(default_actions[(default_count - 1) & 7], 11);
}

int main(void) {
    check_queue();
    stack_region = (GuestRegion){{(uint64_t)(uintptr_t)stack}, sizeof(stack), GUEST_READ | GUEST_WRITE};
    stack_memory = (GuestMemory){.regions = &stack_region, .region_count = 1, .page_size = 4096};
    region = (GuestRegion){{(uint64_t)(uintptr_t)guest}, sizeof(guest), GUEST_READ | GUEST_WRITE};
    memory = (GuestMemory){.regions = &region, .region_count = 1, .page_size = 4096};
    process = (KernelProcess){.machine = GUEST_X86_64, .memory = &memory};
    KernelTask task = {.process = &process};
    check_sigaction(&task);
    check_sigprocmask(&task);
    check_exec_and_clone(&task);
    check_delivery(&task);
    return check_result();
}
