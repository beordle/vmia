// Signals (core/task/sys_signal.h): rt_sigaction, rt_sigprocmask, the temporary masks of ppoll and the
// like, what execve and clone do with them, the pending queues, and delivery at the end of a
// system call through the x86-64 signal frame (abi/x86_64/signal_frame.c) and back.

#include "check.h"
#include "linux_errno.h"
#include "core/task/sys_signal.h"
#include "core/instance/instance.h"
#include "core/instance/process_table.h"
#include "core/task/sys_task.h"
#include "abi/guest_abi.h"
#include "abi/x86_64/context.h"

#include <pthread.h>
#include <sched.h>
#include <stdlib.h>
#include <string.h>

enum { SIGHUP_ = 1, SIGINT_ = 2, SIGUSR1_ = 10, SIGUSR2_ = 12, SIGTERM_ = 15, SIGCHLD_ = 17, SET = 8 };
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
    process.actions[SIGCHLD_ - 1].handler = KERNEL_SIG_IGN;
    process.actions[SIGTERM_ - 1].handler = 0x5678;
    task->altstack = (LinuxStackT){.ss_sp = 0x1000, .ss_size = 0x2000};
    kernel_signal_on_exec(task);
    CHECK_EQ(task->altstack.ss_size, 0);
    CHECK_EQ(kernel_signal_action(&process, SIGCHLD_)->handler, KERNEL_SIG_IGN);
    CHECK_EQ(kernel_signal_action(&process, SIGTERM_)->handler, KERNEL_SIG_DFL);
    CHECK_EQ(kernel_signal_action(&process, SIGUSR1_)->handler, KERNEL_SIG_DFL);

    KernelTask child;
    kernel_task_clone(&child, task, 1);
    CHECK(child.process == &process);
    CHECK_EQ(child.signal_mask, task->signal_mask);
}

static LinuxSignalfdSiginfo info_of(int signal, int32_t code) {
    return (LinuxSignalfdSiginfo){.ssi_signo = (uint32_t)signal, .ssi_code = code, .ssi_pid = 77};
}

static void check_shared_dispositions(KernelTask *parent) {
    KernelProcess first = {.memory = &memory}, second = {.memory = &memory};
    KernelTask first_task = {.process = &first};
    CHECK_EQ(kernel_signal_share_actions(parent->process, &first), 0);
    CHECK_EQ(kernel_signal_share_actions(&first, &second), 0);
    LinuxSigAction action = {.handler = 0x1234, .mask = bit(SIGTERM_)};
    memcpy(guest, &action, sizeof(action));
    CHECK_EQ(kernel_sigaction(&first_task, SIGUSR2_, at(0), 0, SET), 0);
    CHECK_EQ(kernel_signal_action(parent->process, SIGUSR2_)->handler, 0x1234);
    CHECK_EQ(kernel_signal_action(&second, SIGUSR2_)->mask, bit(SIGTERM_));
    LinuxSignalfdSiginfo info = info_of(SIGUSR2_, LINUX_SI_USER);
    kernel_signal_post(&first, &first_task, HOST_SIGNAL_PROCESS, &info);
    CHECK_EQ(kernel_signal_queue_pending(&first.shared_pending), bit(SIGUSR2_));
    CHECK_EQ(kernel_signal_queue_pending(&second.shared_pending), 0);

    kernel_signal_on_exec(&first_task);
    CHECK_EQ(kernel_signal_action(&first, SIGUSR2_)->handler, KERNEL_SIG_DFL);
    CHECK_EQ(kernel_signal_action(&second, SIGUSR2_)->handler, 0x1234);
    kernel_signal_unshare_actions(&second);
    CHECK(parent->process->shared_dispositions == NULL);
    CHECK_EQ(kernel_signal_action(parent->process, SIGUSR2_)->handler, 0x1234);
    parent->process->actions[SIGUSR2_ - 1] = (LinuxSigAction){0};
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

    // Real-time signals queue, each with its info, the oldest of a number first, wherever it is.
    enum { RT = 40 };
    for (int32_t code = 1; code <= 3; ++code) CHECK_EQ(kernel_signal_queue_post(&queue, &(LinuxSignalfdSiginfo){.ssi_signo = RT, .ssi_code = -code}), 1);
    CHECK_EQ(kernel_signal_queue_post(&queue, &(LinuxSignalfdSiginfo){.ssi_signo = RT + 1, .ssi_code = -9}), 1);
    CHECK_EQ(kernel_signal_queue_pending(&queue), bit(RT) | bit(RT + 1));
    CHECK_EQ(kernel_signal_queue_take(&queue, bit(RT), &out), RT);
    CHECK_EQ(out.ssi_code, -1);
    CHECK_EQ(kernel_signal_queue_post(&queue, &(LinuxSignalfdSiginfo){.ssi_signo = RT, .ssi_code = -4}), 1); // into the free slot
    for (int32_t code = 2; code <= 4; ++code) {
        CHECK_EQ(kernel_signal_queue_take(&queue, bit(RT), &out), RT);
        CHECK_EQ(out.ssi_code, -code);
    }
    CHECK_EQ(kernel_signal_queue_pending(&queue), bit(RT + 1));
    CHECK_EQ(kernel_signal_queue_take(&queue, ~UINT64_C(0), &out), RT + 1);
    CHECK_EQ(kernel_signal_queue_pending(&queue), 0);
    // A full queue refuses more.
    int refused = 0;
    for (int index = 0; index < KERNEL_SIGNAL_QUEUE_EXTRA + 2; ++index)
        refused += kernel_signal_queue_post(&queue, &(LinuxSignalfdSiginfo){.ssi_signo = RT}) < 0;
    CHECK_EQ(refused, 1);
    kernel_signal_queue_clear(&queue);
    CHECK_EQ(kernel_signal_queue_pending(&queue), 0);

    // siginfo_t and back.
    LinuxSignalfdSiginfo queued = {.ssi_signo = RT, .ssi_code = -1, .ssi_pid = 5, .ssi_uid = 6, .ssi_ptr = 0x1234567890};
    LinuxSigInfo encoded;
    kernel_siginfo_encode(&queued, &encoded);
    CHECK_EQ(encoded.queue.value, 0x1234567890);
    kernel_siginfo_decode(&encoded, &out, 0);
    CHECK_EQ(out.ssi_pid, 5);
    CHECK_EQ(out.ssi_uid, 6);
    CHECK_EQ(out.ssi_ptr, 0x1234567890);
    CHECK_EQ(out.ssi_int, 0x34567890);
    queued = (LinuxSignalfdSiginfo){.ssi_signo = SIGUSR1_, .ssi_code = 1, .ssi_pid = 37,
                                    .ssi_uid = 6, .ssi_status = 19, .child_event = 1};
    kernel_siginfo_encode(&queued, &encoded);
    CHECK_EQ(encoded.child.pid, 37);
    CHECK_EQ(encoded.child.status, 19);
    kernel_siginfo_decode(&encoded, &out, 1);
    CHECK_EQ(out.ssi_pid, 37);
    CHECK_EQ(out.ssi_status, 19);
    CHECK_EQ(out.child_event, 1);
    kernel_siginfo_decode(&encoded, &out, 0); // signalfd's layout for SIGUSR1 with a positive code
    CHECK_EQ(out.ssi_band, 37);
    CHECK_EQ(out.ssi_fd, 19);
    CHECK_EQ(out.child_event, 0);
}

// Posters and takers at once: every real-time signal is taken once, each poster's in the order it
// posted them, and the standard signal merges but is never lost.
enum { POSTERS = 4, POSTS = 20000, STRESS_RT = 50 };
static KernelSignalQueue shared;
static _Atomic int posting;

static void *post_many(void *argument) {
    int32_t poster = (int32_t)(intptr_t)argument;
    for (int32_t index = 0; index < POSTS; ++index) {
        LinuxSignalfdSiginfo info = {.ssi_signo = STRESS_RT, .ssi_code = -1, .ssi_pid = (uint32_t)poster,
                                     .ssi_int = index};
        while (kernel_signal_queue_post(&shared, &info) < 0) sched_yield();
        kernel_signal_queue_post(&shared, &(LinuxSignalfdSiginfo){.ssi_signo = SIGUSR1_});
    }
    atomic_fetch_sub(&posting, 1);
    return NULL;
}

static void *take_many(void *argument) {
    int32_t *next = argument; // per poster: the index it expects next
    LinuxSignalfdSiginfo info;
    for (;;) {
        int done = !atomic_load(&posting);
        int signal = kernel_signal_queue_take(&shared, bit(STRESS_RT), &info);
        if (signal == STRESS_RT) {
            CHECK_EQ(info.ssi_int, next[info.ssi_pid]);
            next[info.ssi_pid] = info.ssi_int + 1;
        } else if (done) {
            return NULL;
        }
    }
}

static void check_queue_concurrency(void) {
    pthread_t posters[POSTERS], taker;
    int32_t next[POSTERS] = {0};
    atomic_store(&posting, POSTERS);
    pthread_create(&taker, NULL, take_many, next);
    for (intptr_t index = 0; index < POSTERS; ++index) pthread_create(&posters[index], NULL, post_many, (void *)index);
    for (int index = 0; index < POSTERS; ++index) pthread_join(posters[index], NULL);
    pthread_join(taker, NULL);
    for (int index = 0; index < POSTERS; ++index) CHECK_EQ(next[index], POSTS);
    CHECK_EQ(kernel_signal_queue_pending(&shared), bit(SIGUSR1_));
    CHECK_EQ(kernel_signal_queue_take(&shared, ~UINT64_C(0), NULL), SIGUSR1_);
    CHECK_EQ(kernel_signal_queue_pending(&shared), 0);
}

// ---- Delivery, with a host that records what it is asked ----

static int routes[65], default_actions[8], default_count, posted;

static void record_route(int signal, HostSignalRoute route) { routes[signal] = (int)route + 1; }
static void record_default(int signal) { default_actions[default_count++ & 7] = signal; }
static int waits; // the times a thread slept: the time it had runs out at once
static int no_wait(KernelProcess *p, uint32_t seen, int64_t *timeout) {
    (void)p, (void)seen, ++waits;
    if (timeout) *timeout = 0;
    return -LINUX_ETIMEDOUT;
}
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
    process.actions[signal - 1] = (LinuxSigAction){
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
    kernel_signal_post(&process, task, HOST_SIGNAL_THREAD, &sent);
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
    kernel_signal_post(&process, NULL, HOST_SIGNAL_PROCESS, &sent); // to the process
    task->regs = &regs;
    kernel_syscall_exit(task, READ_, -LINUX_EINTR);
    CHECK_EQ(regs.rip, HANDLER);
    CHECK_EQ(task->signal_mask, bit(SIGINT_)); // NODEFER: the signal itself is not blocked
    CHECK_EQ(kernel_signal_action(&process, SIGUSR1_)->handler, KERNEL_SIG_DFL);
    CHECK_EQ(routes[SIGUSR1_], HOST_SIGNAL_CATCH + 1); // the host catches default actions too
    handler_returns(task, &regs);
    CHECK_EQ((int64_t)regs.rax, -LINUX_EINTR);
    CHECK_EQ(regs.rip, CODE);

    // A blocked signal waits, and sigpending shows it; the next one delivered is the lowest. Each
    // handler's frame goes on top of the one before: the last runs first.
    handle(SIGUSR1_, 0, 0);
    handle(SIGUSR2_, 0, 0);
    kernel_signal_post(&process, task, HOST_SIGNAL_THREAD, &(LinuxSignalfdSiginfo){.ssi_signo = SIGINT_});
    kernel_signal_post(&process, task, HOST_SIGNAL_THREAD, &(LinuxSignalfdSiginfo){.ssi_signo = SIGUSR2_});
    kernel_signal_post(&process, NULL, HOST_SIGNAL_PROCESS, &(LinuxSignalfdSiginfo){.ssi_signo = SIGUSR1_});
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
    kernel_signal_post(&process, task, HOST_SIGNAL_THREAD, &(LinuxSignalfdSiginfo){.ssi_signo = SIGTERM_});
    kernel_signal_post(&process, task, HOST_SIGNAL_THREAD, &(LinuxSignalfdSiginfo){.ssi_signo = SIGCHLD_}); // ignored by default
    kernel_syscall_exit(task, PAUSE_, -LINUX_EINTR);
    CHECK_EQ(default_count, 1);
    CHECK_EQ(default_actions[0], SIGTERM_);
    CHECK_EQ(regs.rip, CODE - 2);
    CHECK_EQ(regs.rax, PAUSE_);

    // Once exit_group has begun, a signal neither ends the process with another status nor waits:
    // it is dropped (Linux's SIGNAL_GROUP_EXIT).
    kernel_process_group_exit(&process);
    kernel_signal_post(&process, task, HOST_SIGNAL_THREAD, &(LinuxSignalfdSiginfo){.ssi_signo = SIGHUP_});
    kernel_signal_post(&process, NULL, HOST_SIGNAL_PROCESS, &(LinuxSignalfdSiginfo){.ssi_signo = SIGTERM_});
    CHECK_EQ(default_count, 1);
    CHECK_EQ(kernel_signal_deliverable(task), 0);
    atomic_store(&process.group_exit, 0); // the rest of the test goes on with a live process

    // sigsuspend: the handler runs with the temporary mask, and sigreturn restores the old one.
    uint64_t wait_mask = bit(SIGTERM_);
    memcpy(stack, &wait_mask, sizeof(wait_mask));
    regs = at_syscall(130);
    task->regs = &regs;
    kernel_signal_post(&process, task, HOST_SIGNAL_THREAD, &(LinuxSignalfdSiginfo){.ssi_signo = SIGUSR1_});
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
    kernel_signal_post(&process, task, HOST_SIGNAL_THREAD, &(LinuxSignalfdSiginfo){.ssi_signo = SIGUSR1_});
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
    kernel_signal_post(&process, task, HOST_SIGNAL_THREAD, &(LinuxSignalfdSiginfo){.ssi_signo = SIGUSR1_});
    kernel_syscall_exit(task, READ_, 0);
    CHECK_EQ(default_actions[(default_count - 1) & 7], 11);
}

// The frame as Linux writes it on a CPU of the guest's model (abi/signal_layout.h): x86-64-v2 has
// no XSAVE, so an FXSAVE image; v3 an XSAVE image of x87, SSE and AVX; v4 one with AVX-512's
// components as well. The engine's area here keeps x87, SSE and AVX (at the host's offset).
static void check_frames(KernelTask *task) {
    enum { UC_FP_XSTATE = 1, UC_FPSTATE = 8 + 40 + 184, MAGIC1 = 0x46505853, MAGIC2 = 0x46505845 };
    GuestX86Xstate host;
    guest_cpu_x86_host_xstate(&host);
    // Whether the engine's area can keep AVX on this host.
    int avx = (host.features >> 2 & 1) && host.offset[2] + 256 <= sizeof(xsave);
    static const struct {
        GuestCpuBaseline baseline;
        uint64_t features;
        uint32_t size;
    } models[] = {{GUEST_CPU_X86_64_V2, 0, 512}, {GUEST_CPU_X86_64_V3, 0x7, 832}, {GUEST_CPU_X86_64_V4, 0xe7, 2688}};
    handle(SIGUSR1_, LINUX_SA_SIGINFO, 0);
    task->signal_mask = 0;
    for (size_t i = 0; i < sizeof(models) / sizeof(models[0]); ++i) {
        GuestCpuModel model;
        CHECK(!guest_cpu_model_init(&model, GUEST_X86_64, models[i].baseline, NULL, NULL));
        CHECK_EQ(kernel_signal_set_cpu(&process, &model), 0);
        GuestContext regs = at_syscall(READ_);
        if (avx) {
            uint64_t in_use = 7;
            memcpy(xsave + 512, &in_use, sizeof(in_use));
            memset(xsave + host.offset[2], 0x5a, 256); // the upper halves of YMM0..15
        }
        task->regs = &regs;
        kernel_signal_post(&process, task, HOST_SIGNAL_THREAD, &(LinuxSignalfdSiginfo){.ssi_signo = SIGUSR1_});
        kernel_syscall_exit(task, READ_, 3);
        CHECK_EQ(regs.rip, HANDLER);
        unsigned char *frame = (unsigned char *)(uintptr_t)(regs.rsp);
        uint64_t uc_flags, fpstate_at;
        memcpy(&uc_flags, frame + 8, sizeof(uc_flags));
        memcpy(&fpstate_at, frame + UC_FPSTATE, sizeof(fpstate_at));
        CHECK_EQ((uc_flags & UC_FP_XSTATE) != 0, models[i].features != 0);
        CHECK_EQ(fpstate_at % 64, 0);
        CHECK(fpstate_at > regs.rsp + 440);
        unsigned char *fpstate = (unsigned char *)(uintptr_t)fpstate_at;
        CHECK_EQ(fpstate[160], 0xab); // XMM0
        uint32_t magic1, extended, size, magic2;
        uint64_t xfeatures, present;
        memcpy(&magic1, fpstate + 464, 4);
        memcpy(&extended, fpstate + 468, 4);
        memcpy(&xfeatures, fpstate + 472, 8);
        memcpy(&size, fpstate + 480, 4);
        if (models[i].features) {
            CHECK_EQ(magic1, MAGIC1);
            CHECK_EQ(extended, models[i].size + 4);
            CHECK_EQ(xfeatures, models[i].features);
            CHECK_EQ(size, models[i].size);
            memcpy(&magic2, fpstate + models[i].size, 4);
            CHECK_EQ(magic2, MAGIC2);
            memcpy(&present, fpstate + 512, 8);
            CHECK_EQ(present, avx ? 7 : 3); // AVX-512's are not in use (the engine keeps none here)
            if (avx) CHECK_EQ(fpstate[576 + 255], 0x5a);
        } else {
            CHECK_EQ(magic1, 0); // no software bytes in an FXSAVE image
            CHECK_EQ(xfeatures, 0);
        }
        // The handler changes XMM0, and YMM0's upper half where the model has it, in the frame;
        // and the registers themselves, which sigreturn undoes.
        memset(fpstate + 160, 0xcd, 16);
        if (models[i].features) memset(fpstate + 576, 0x77, 16);
        memset(xsave + 160, 0, 16);
        if (avx) memset(xsave + host.offset[2], 0, 256);
        CHECK_EQ(handler_returns(task, &regs), 3);
        CHECK_EQ(xsave[160], 0xcd);
        memcpy(&present, xsave + 512, 8);
        if (avx && models[i].features) {
            CHECK_EQ(present & 4, 4);
            CHECK_EQ(xsave[host.offset[2]], 0x77);
            CHECK_EQ(xsave[host.offset[2] + 16], 0x5a);
        } else {
            CHECK_EQ(present & 4, 0); // no AVX in the model: it starts over, nothing comes from the frame
        }
    }

    // sigreturn refuses what XRSTOR on a v3 CPU would: a component its XCR0 lacks (AVX-512's
    // opmask), a dirty header, a reserved MXCSR bit. The thread ends with SIGSEGV.
    GuestCpuModel v3;
    CHECK(!guest_cpu_model_init(&v3, GUEST_X86_64, GUEST_CPU_X86_64_V3, NULL, NULL));
    kernel_signal_set_cpu(&process, &v3);
    for (int bad = 0; bad < 3; ++bad) {
        GuestContext regs = at_syscall(READ_);
        task->regs = &regs;
        kernel_signal_post(&process, task, HOST_SIGNAL_THREAD, &(LinuxSignalfdSiginfo){.ssi_signo = SIGUSR1_});
        kernel_syscall_exit(task, READ_, 0);
        uint64_t fpstate_at;
        memcpy(&fpstate_at, (unsigned char *)(uintptr_t)regs.rsp + UC_FPSTATE, sizeof(fpstate_at));
        unsigned char *fpstate = (unsigned char *)(uintptr_t)fpstate_at;
        if (bad == 0) fpstate[512] |= 0x20;
        if (bad == 1) fpstate[512 + 30] = 1;
        if (bad == 2) fpstate[24 + 3] = 0x80;
        int defaults = default_count;
        handler_returns(task, &regs);
        CHECK_EQ(default_count, defaults + 1);
        CHECK_EQ(default_actions[defaults & 7], 11);
        task->signal_mask = 0; // the thread would be gone; this one goes on with the handler's mask undone
    }
    // Without its magic words the image is taken as FXSAVE's: x87 and SSE come back, AVX starts over.
    {
        GuestContext regs = at_syscall(READ_);
        task->regs = &regs;
        kernel_signal_post(&process, task, HOST_SIGNAL_THREAD, &(LinuxSignalfdSiginfo){.ssi_signo = SIGUSR1_});
        kernel_syscall_exit(task, READ_, 0);
        uint64_t fpstate_at, present = 7;
        memcpy(&fpstate_at, (unsigned char *)(uintptr_t)regs.rsp + UC_FPSTATE, sizeof(fpstate_at));
        unsigned char *fpstate = (unsigned char *)(uintptr_t)fpstate_at;
        memset(fpstate + 464, 0, 4); // magic1
        memcpy(fpstate + 512, &present, sizeof(present));
        int defaults = default_count;
        handler_returns(task, &regs);
        CHECK_EQ(default_count, defaults);
        CHECK_EQ(xsave[160], 0xab);
        memcpy(&present, xsave + 512, 8);
        CHECK_EQ(present, 3);
    }

    // Linux's x86 kernel lets no frame overflow the alternate stack: MINSIGSTKSZ (2048) holds a
    // v3 frame, not a v4 one, whose thread ends with SIGSEGV. AT_MINSIGSTKSZ says what holds one.
    handle(SIGUSR1_, LINUX_SA_ONSTACK, 0);
    for (int level = 3; level <= 4; ++level) {
        GuestCpuModel model;
        CHECK(!guest_cpu_model_init(&model, GUEST_X86_64, level == 3 ? GUEST_CPU_X86_64_V3 : GUEST_CPU_X86_64_V4,
                                    NULL, NULL));
        kernel_signal_set_cpu(&process, &model);
        LinuxStackT alt = {.ss_sp = (uint64_t)(uintptr_t)(stack + 12288), .ss_size = 2048};
        memcpy(stack, &alt, sizeof(alt));
        GuestContext regs = at_syscall(131);
        task->regs = &regs;
        CHECK_EQ(kernel_sigaltstack(task, (uint64_t)(uintptr_t)stack, 0), 0);
        kernel_syscall_exit(task, 131, 0);
        regs = at_syscall(READ_);
        task->regs = &regs;
        int defaults = default_count;
        kernel_signal_post(&process, task, HOST_SIGNAL_THREAD, &(LinuxSignalfdSiginfo){.ssi_signo = SIGUSR1_});
        kernel_syscall_exit(task, READ_, 0);
        if (level == 3) {
            CHECK_EQ(regs.rip, HANDLER);
            CHECK(regs.rsp > alt.ss_sp && regs.rsp < alt.ss_sp + alt.ss_size);
            handler_returns(task, &regs);
            CHECK_EQ(default_count, defaults);
        } else {
            CHECK_EQ(default_count, defaults + 1);
            CHECK_EQ(default_actions[defaults & 7], 11);
        }
        regs = at_syscall(131);
        task->regs = &regs;
        alt.ss_flags = LINUX_SS_DISABLE;
        memcpy(stack, &alt, sizeof(alt));
        CHECK_EQ(kernel_sigaltstack(task, (uint64_t)(uintptr_t)stack, 0), 0);
        kernel_syscall_exit(task, 131, 0);
    }
    process.actions[SIGUSR1_ - 1] = (LinuxSigAction){0};
    task->regs = NULL;
}

// The doorbells the instance's table rang: a signal for a process waits in the table, and the
// host process that runs it (here this one, host 1) is told.
static int rings;
static int64_t rung_host;
static void record_ring(KernelProcessTable *table, int64_t host) { (void)table, ++rings, rung_host = host; }

// What a signal does as it arrives; sigtimedwait; signals the guest sends, which go through the
// instance's process table: this process is pid 100 there, its thread 101, both on host process 1.
static void check_arrival_and_sending(KernelTask *task) {
    enum { RT = 40, TIMEDWAIT_ = 128 };
    static KernelInstanceShared shared;
    static KernelLocalInstance local;
    CHECK_EQ(kernel_local_instance_init(&local, &shared, 1, NULL, NULL, NULL), 0);
    KernelProcessTable *table = &local.processes;
    table->records->last = 99;
    CHECK_EQ(kernel_ptable_add_process(table, 0, 0, SIGCHLD_, 1, 0, NULL), 100);
    CHECK_EQ(kernel_ptable_add_thread(table, 100, 0, 2), 101);
    table->self = 100;
    table->ring = record_ring;
    process.pid = 100;
    process.instance = &local.instance;
    process.tasks = task;
    task->tid = 101;
    kernel_signal_queue_clear(&task->pending);
    kernel_signal_queue_clear(&process.shared_pending);
    task->signal_mask = bit(SIGTERM_) | bit(SIGCHLD_);
    process.actions[SIGTERM_ - 1] = (LinuxSigAction){0};
    process.actions[SIGCHLD_ - 1] = (LinuxSigAction){.handler = KERNEL_SIG_IGN};
    process.actions[SIGUSR2_ - 1] = (LinuxSigAction){.handler = KERNEL_SIG_IGN};
    process.actions[SIGINT_ - 1] = (LinuxSigAction){0};
    // Blocked signals wait whatever their disposition; an unblocked ignored one is dropped, and
    // an unblocked default action happens at once.
    int defaults = default_count;
    CHECK_EQ(kernel_signal_post(&process, task, HOST_SIGNAL_THREAD, &(LinuxSignalfdSiginfo){.ssi_signo = SIGTERM_}), 0);
    CHECK_EQ(kernel_signal_post(&process, task, HOST_SIGNAL_PROCESS, &(LinuxSignalfdSiginfo){.ssi_signo = SIGCHLD_}), 0);
    CHECK_EQ(kernel_signal_post(&process, task, HOST_SIGNAL_THREAD, &(LinuxSignalfdSiginfo){.ssi_signo = SIGUSR2_}), 0);
    CHECK_EQ(kernel_signal_post(&process, task, HOST_SIGNAL_THREAD, &(LinuxSignalfdSiginfo){.ssi_signo = SIGINT_}), 0);
    CHECK_EQ(default_count, defaults + 1);
    CHECK_EQ(default_actions[defaults & 7], SIGINT_);
    CHECK_EQ(kernel_signal_queue_pending(&task->pending), bit(SIGTERM_));
    CHECK_EQ(kernel_signal_queue_pending(&process.shared_pending), bit(SIGCHLD_));

    // sigtimedwait takes the blocked ones it waits for, with their siginfo.
    uint64_t wanted = bit(SIGCHLD_) | bit(RT);
    memcpy(stack, &wanted, sizeof(wanted));
    uint64_t set = (uint64_t)(uintptr_t)stack, info = (uint64_t)(uintptr_t)(stack + 128);
    GuestContext regs = at_syscall(TIMEDWAIT_);
    task->regs = &regs;
    CHECK_EQ(kernel_sigtimedwait(task, set, info, 0, 8), SIGCHLD_);
    int64_t limit[2] = {0, 1000};
    memcpy(stack + 64, limit, sizeof(limit));
    int slept = waits;
    CHECK_EQ(kernel_sigtimedwait(task, set, 0, (uint64_t)(uintptr_t)(stack + 64), 8), -LINUX_EAGAIN);
    CHECK_EQ(waits, slept + 1);
    limit[1] = 1000000000;
    memcpy(stack + 64, limit, sizeof(limit));
    CHECK_EQ(kernel_sigtimedwait(task, set, 0, (uint64_t)(uintptr_t)(stack + 64), 8), -LINUX_EINVAL);
    CHECK_EQ(kernel_sigtimedwait(task, set, 0, 0, 4), -LINUX_EINVAL);

    // rt_sigqueueinfo to itself: the signal queues with the guest's siginfo, and sigtimedwait
    // gets it back.
    task->signal_mask |= bit(RT);
    LinuxSigInfo sent = {.signo = 99, .code = -1, .queue = {.pid = 7, .uid = 8, .value = 0xabc}};
    memcpy(stack + 512, &sent, sizeof(sent));
    uint64_t sent_at = (uint64_t)(uintptr_t)(stack + 512);
    rings = 0;
    CHECK_EQ(kernel_rt_sigqueueinfo(task, 100, RT, sent_at), 0);
    CHECK_EQ(kernel_rt_sigqueueinfo(task, 100, RT, sent_at), 0);
    CHECK_EQ(rings, 2);
    CHECK_EQ(rung_host, 1);
    CHECK_EQ(kernel_signal_queue_pending(&process.shared_pending), bit(RT));
    CHECK_EQ(kernel_sigtimedwait(task, set, info, 0, 8), RT);
    LinuxSigInfo got;
    memcpy(&got, stack + 128, sizeof(got));
    CHECK_EQ(got.signo, RT);
    CHECK_EQ(got.code, -1);
    CHECK_EQ(got.queue.pid, 7);
    CHECK_EQ(got.queue.value, 0xabc);
    CHECK_EQ(kernel_sigtimedwait(task, set, 0, 0, 8), RT); // the second one queued behind it
    // Only the kernel's codes are refused, and only to another process.
    sent.code = LINUX_SI_USER;
    memcpy(stack + 512, &sent, sizeof(sent));
    CHECK_EQ(kernel_rt_sigqueueinfo(task, 200, RT, sent_at), -LINUX_EPERM);
    CHECK_EQ(kernel_rt_tgsigqueueinfo(task, 100, 0, RT, sent_at), -LINUX_EINVAL);
    CHECK_EQ(kernel_rt_tgsigqueueinfo(task, 100, 101, RT, sent_at), 0);
    CHECK_EQ(kernel_signal_queue_pending(&task->pending), bit(SIGTERM_) | bit(RT));
    CHECK_EQ(kernel_signal_queue_pending(&process.shared_pending), 0);
    kernel_signal_queue_clear(&task->pending);

    // kill, tkill and tgkill say who sent them.
    task->signal_mask |= bit(SIGUSR1_);
    CHECK_EQ(kernel_kill(task, 100, SIGUSR1_), 0);
    LinuxSignalfdSiginfo taken;
    CHECK(kernel_signal_queue_take(&process.shared_pending, bit(SIGUSR1_), &taken));
    CHECK_EQ(taken.ssi_pid, 100);
    CHECK_EQ(taken.ssi_code, LINUX_SI_USER);
    task->signal_mask &= ~bit(SIGUSR1_);
    CHECK_EQ(kernel_kill(task, 100, 0), 0);
    CHECK_EQ(kernel_kill(task, 100, 65), -LINUX_EINVAL);
    CHECK_EQ(kernel_kill(task, 300, 1), -LINUX_ESRCH);
    CHECK_EQ(kernel_kill(task, INT32_MIN, 1), -LINUX_ESRCH);
    CHECK_EQ(kernel_tkill(task, 0, 1), -LINUX_EINVAL);
    CHECK_EQ(kernel_tgkill(task, 0, 101, 1), -LINUX_EINVAL);
    CHECK_EQ(kernel_tgkill(task, 100, 101, SIGCHLD_), 0);
    CHECK_EQ(kernel_signal_queue_pending(&task->pending), bit(SIGCHLD_));
    LinuxSignalfdSiginfo tkill;
    CHECK(kernel_signal_queue_take(&task->pending, bit(SIGCHLD_), &tkill));
    CHECK_EQ(tkill.ssi_code, LINUX_SI_TKILL);
    CHECK_EQ(tkill.ssi_pid, 100);
    kernel_signal_queue_post(&task->pending, &tkill);

    // A signal sigtimedwait does not wait for interrupts it.
    task->signal_mask &= ~bit(SIGCHLD_);
    process.actions[SIGCHLD_ - 1] = (LinuxSigAction){.handler = HANDLER};
    wanted = bit(RT);
    memcpy(stack, &wanted, sizeof(wanted));
    CHECK_EQ(kernel_sigtimedwait(task, set, 0, 0, 8), -LINUX_EINTR);
    kernel_signal_queue_clear(&task->pending);
    task->regs = NULL;
}

// The host drops a signal the guest ignores only while no thread blocks it: one that does keeps
// it pending, as Linux does, for sigtimedwait or a signalfd to take.
static void check_ignored_routes(void) {
    KernelProcess ignoring = {.machine = GUEST_X86_64, .memory = &memory, .abi = &guest_abi_x86_64, .host = &fake_host};
    KernelTask first = {.process = &ignoring}, second = {.process = &ignoring};
    ignoring.tasks = &first;
    first.next_task = &second;
    LinuxSigAction ignore = {.handler = KERNEL_SIG_IGN};
    memcpy(guest, &ignore, sizeof(ignore));
    memset(routes, 0, sizeof(routes));
    CHECK_EQ(kernel_sigaction(&first, SIGUSR1_, at(0), 0, SET), 0);
    CHECK_EQ(routes[SIGUSR1_], HOST_SIGNAL_IGNORE + 1);
    // Another thread blocks it: the host catches it from then on; blocking a signal the guest
    // does not ignore tells the host nothing.
    routes[SIGUSR1_] = 0;
    kernel_signal_swap_mask(&second, bit(SIGUSR1_) | bit(SIGUSR2_));
    CHECK_EQ(routes[SIGUSR1_], HOST_SIGNAL_CATCH + 1);
    CHECK_EQ(routes[SIGUSR2_], 0);
    routes[SIGUSR1_] = 0;
    kernel_signal_swap_mask(&first, bit(SIGUSR1_)); // caught already
    CHECK_EQ(routes[SIGUSR1_], 0);
    // Ignored again while blocked: still caught, and pending as it arrives.
    CHECK_EQ(kernel_sigaction(&first, SIGUSR1_, at(0), 0, SET), 0);
    CHECK_EQ(routes[SIGUSR1_], HOST_SIGNAL_CATCH + 1);
    kernel_signal_post(&ignoring, &first, HOST_SIGNAL_PROCESS, &(LinuxSignalfdSiginfo){.ssi_signo = SIGUSR1_});
    CHECK_EQ(kernel_signal_queue_pending(&ignoring.shared_pending), bit(SIGUSR1_));
    kernel_signal_queue_clear(&ignoring.shared_pending);
    // One thread still blocks it: a new disposition keeps it caught. None does: dropped again.
    kernel_signal_swap_mask(&first, 0);
    CHECK_EQ(kernel_sigaction(&first, SIGUSR1_, at(0), 0, SET), 0);
    CHECK_EQ(routes[SIGUSR1_], HOST_SIGNAL_CATCH + 1);
    kernel_signal_swap_mask(&second, 0);
    CHECK_EQ(kernel_sigaction(&first, SIGUSR1_, at(0), 0, SET), 0);
    CHECK_EQ(routes[SIGUSR1_], HOST_SIGNAL_IGNORE + 1);
    kernel_signal_post(&ignoring, &first, HOST_SIGNAL_PROCESS, &(LinuxSignalfdSiginfo){.ssi_signo = SIGUSR1_});
    CHECK_EQ(kernel_signal_queue_pending(&ignoring.shared_pending), 0);
    // A handler: the host catches it, blocked or not.
    LinuxSigAction handled = {.handler = 0x1234};
    memcpy(guest, &handled, sizeof(handled));
    kernel_signal_swap_mask(&first, bit(SIGUSR1_));
    CHECK_EQ(kernel_sigaction(&first, SIGUSR1_, at(0), 0, SET), 0);
    CHECK_EQ(routes[SIGUSR1_], HOST_SIGNAL_CATCH + 1);
    CHECK_EQ(atomic_load(&ignoring.ignored), 0);
}

// ---- Child signals the process table publishes (child_signal_mailbox) ----

static KernelTask *interrupted_task;
static void record_interrupt(KernelTask *task) { interrupted_task = task; }
static const HostThread interrupting_thread = {.wait_signal = no_wait, .signal_posted = count_posted,
                                               .interrupt = record_interrupt};
static const Host interrupting_host = {.thread = &interrupting_thread, .proc = &fake_proc};

// A child's SIGCHLD reaches its parent once, however many takers look for it (the host's watch for
// the mailbox, a wait that found the child), and children that end before it is taken send one, as
// a standard signal does not queue. It is for the thread that forked them, when that one can take
// it; with the default action, for a thread that blocks it, which keeps it pending.
static void check_child_mailbox(void) {
    static const KernelProcessTableHost mailbox_host = {.child_signal_mailbox = 1};
    KernelPidTable *records = calloc(1, sizeof(*records));
    kernel_ptable_format(records);
    KernelProcessTable table;
    kernel_ptable_attach(&table, records, &mailbox_host, NULL);
    CHECK_EQ(kernel_ptable_add_process(&table, 1, 0, SIGCHLD_, 500, 500, NULL), 1);
    int32_t forker = kernel_ptable_add_thread(&table, 1, 0, 501);
    KernelProcess parent = {.machine = GUEST_X86_64, .memory = &memory, .abi = &guest_abi_x86_64,
                            .host = &interrupting_host, .pid = 1};
    KernelTask leader = {.process = &parent, .tid = 1}, other = {.process = &parent, .tid = forker};
    parent.tasks = &leader;
    leader.next_task = &other;
    parent.actions[SIGCHLD_ - 1].handler = HANDLER;

    int32_t first = kernel_ptable_add_process(&table, 0, forker, SIGCHLD_, 600, 600, NULL);
    int32_t second = kernel_ptable_add_process(&table, 0, forker, SIGCHLD_, 601, 601, NULL);
    kernel_ptable_exit(&table, first, 0);
    kernel_ptable_exit(&table, second, 0);
    interrupted_task = NULL;
    CHECK_EQ(kernel_signal_receive_children(&table, &parent, &leader), 1);
    CHECK_EQ(kernel_signal_receive_children(&table, &parent, NULL), 0);
    CHECK(interrupted_task == &other);
    LinuxSignalfdSiginfo info;
    CHECK_EQ(kernel_signal_queue_take(&parent.shared_pending, ~UINT64_C(0), &info), SIGCHLD_);
    CHECK_EQ(info.ssi_pid, (uint32_t)first);
    CHECK_EQ(info.ssi_code, 1); // CLD_EXITED
    CHECK_EQ(kernel_signal_queue_take(&parent.shared_pending, ~UINT64_C(0), &info), 0);

    // The default action: the thread that blocks it keeps it, which the forker does not.
    parent.actions[SIGCHLD_ - 1].handler = KERNEL_SIG_DFL;
    leader.signal_mask = bit(SIGCHLD_);
    int32_t third = kernel_ptable_add_process(&table, 0, forker, SIGCHLD_, 602, 602, NULL);
    kernel_ptable_exit(&table, third, 0);
    interrupted_task = NULL;
    CHECK_EQ(kernel_signal_receive_children(&table, &parent, &other), 1);
    CHECK_EQ(kernel_signal_queue_pending(&parent.shared_pending), bit(SIGCHLD_));
    CHECK(interrupted_task == &leader);
    kernel_signal_queue_clear(&parent.shared_pending);

    // Ignored: dropped.
    parent.actions[SIGCHLD_ - 1].handler = KERNEL_SIG_IGN;
    int32_t fourth = kernel_ptable_add_process(&table, 0, forker, SIGCHLD_, 603, 603, NULL);
    kernel_ptable_exit(&table, fourth, 0);
    CHECK_EQ(kernel_signal_receive_children(&table, &parent, &other), 1);
    CHECK_EQ(kernel_signal_queue_pending(&parent.shared_pending), 0);
    free(records);
}

// An engine that made the call from compiled code gives no registers: with nothing to deliver the
// return has nothing to do, and with work waiting it says so.
static void check_exit_without_registers(void) {
    KernelProcess quiet = {.machine = GUEST_X86_64, .memory = &memory, .abi = &guest_abi_x86_64, .host = &fake_host};
    KernelTask task = {.process = &quiet};
    CHECK_EQ(kernel_syscall_exit(&task, READ_, 7), 0);
    CHECK_EQ(kernel_syscall_exit(&task, READ_, -LINUX_EINTR), 1);
    CHECK_EQ(kernel_syscall_exit(&task, READ_, 7), 0);
    atomic_store(&task.exit_work, 1);
    CHECK_EQ(kernel_syscall_exit(&task, READ_, 7), 1);
    CHECK_EQ(kernel_syscall_exit(&task, READ_, 7), 0);
}

int main(void) {
    check_queue();
    check_queue_concurrency();
    stack_region = (GuestRegion){.start = {(uint64_t)(uintptr_t)stack}, .size = sizeof(stack), .permissions = GUEST_READ | GUEST_WRITE};
    stack_memory = (GuestMemory){.regions = &stack_region, .region_count = 1, .page_size = 4096};
    region = (GuestRegion){.start = {(uint64_t)(uintptr_t)guest}, .size = sizeof(guest), .permissions = GUEST_READ | GUEST_WRITE};
    memory = (GuestMemory){.regions = &region, .region_count = 1, .page_size = 4096};
    process = (KernelProcess){.machine = GUEST_X86_64, .memory = &memory};
    KernelTask task = {.process = &process};
    check_sigaction(&task);
    check_sigprocmask(&task);
    check_exec_and_clone(&task);
    check_shared_dispositions(&task);
    check_delivery(&task);
    check_frames(&task);
    check_arrival_and_sending(&task);
    check_exit_without_registers();
    check_ignored_routes();
    check_child_mailbox();
    return check_result();
}
