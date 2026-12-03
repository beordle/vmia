// Signals (core/sys_signal.h): rt_sigaction, rt_sigprocmask, the temporary masks of ppoll and the
// like, what execve and clone do with them, the pending queues, and delivery at the end of a
// system call through the x86-64 signal frame (abi/x86_64/signal_frame.c) and back.

#include "check.h"
#include "errno_map.h"
#include "sys_signal.h"
#include "sys_task.h"
#include "abi/guest_abi.h"
#include "abi/x86_64/context.h"

#include <pthread.h>
#include <sched.h>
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
    kernel_siginfo_decode(&encoded, &out);
    CHECK_EQ(out.ssi_pid, 5);
    CHECK_EQ(out.ssi_uid, 6);
    CHECK_EQ(out.ssi_ptr, 0x1234567890);
    CHECK_EQ(out.ssi_int, 0x34567890);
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
// The host's send_signal: this process is pid 100, its thread 101.
static HostSignalTarget sent_kind;
static int32_t sent_target, sent_group;
static LinuxSignalfdSiginfo sent_info;
static KernelTask *own_thread;
static int64_t record_send(KernelTask *sender, HostSignalTarget kind, int32_t target, int32_t group,
                           const LinuxSignalfdSiginfo *info) {
    sent_kind = kind, sent_target = target, sent_group = group, sent_info = *info;
    if (kind == HOST_SIGNAL_PROCESS ? target != 100 : target != 101) return -LINUX_ESRCH;
    return kernel_signal_post(sender->process, own_thread, kind, info);
}
static const HostProc fake_proc = {
    .route_signal = record_route, .default_action = record_default, .send_signal = record_send};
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

// What a signal does as it arrives; sigtimedwait; signals the guest sends.
static void check_arrival_and_sending(KernelTask *task) {
    enum { RT = 40, TIMEDWAIT_ = 128 };
    own_thread = task;
    process.pid = 100;
    kernel_signal_queue_clear(&task->pending);
    kernel_signal_queue_clear(&process.shared_pending);
    task->signal_mask = bit(SIGTERM_) | bit(SIGCHLD_);
    *kernel_signal_action(&process, SIGTERM_) = (LinuxSigAction){0};
    *kernel_signal_action(&process, SIGCHLD_) = (LinuxSigAction){.handler = KERNEL_SIG_IGN};
    *kernel_signal_action(&process, SIGUSR2_) = (LinuxSigAction){.handler = KERNEL_SIG_IGN};
    *kernel_signal_action(&process, SIGINT_) = (LinuxSigAction){0};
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
    CHECK_EQ(kernel_rt_sigqueueinfo(task, 100, RT, sent_at), 0);
    CHECK_EQ(kernel_rt_sigqueueinfo(task, 100, RT, sent_at), 0);
    CHECK_EQ(sent_kind, HOST_SIGNAL_PROCESS);
    CHECK_EQ(sent_info.ssi_signo, RT);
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
    CHECK_EQ(sent_kind, HOST_SIGNAL_THREAD);
    CHECK_EQ(sent_group, 100);
    CHECK_EQ(kernel_signal_queue_pending(&task->pending), bit(SIGTERM_) | bit(RT));
    kernel_signal_queue_clear(&task->pending);

    // kill, tkill and tgkill say who sent them.
    CHECK_EQ(kernel_kill(task, 100, 0), 0);
    CHECK_EQ(sent_info.ssi_pid, 100);
    CHECK_EQ(sent_info.ssi_code, LINUX_SI_USER);
    CHECK_EQ(kernel_kill(task, 100, 65), -LINUX_EINVAL);
    CHECK_EQ(kernel_kill(task, 300, 1), -LINUX_ESRCH);
    CHECK_EQ(kernel_kill(task, INT32_MIN, 1), -LINUX_ESRCH);
    CHECK_EQ(kernel_tkill(task, 0, 1), -LINUX_EINVAL);
    CHECK_EQ(kernel_tgkill(task, 0, 101, 1), -LINUX_EINVAL);
    CHECK_EQ(kernel_tgkill(task, 100, 101, SIGCHLD_), 0);
    CHECK_EQ(sent_info.ssi_code, LINUX_SI_TKILL);
    CHECK_EQ(sent_target, 101);
    CHECK_EQ(kernel_signal_queue_pending(&task->pending), bit(SIGCHLD_));

    // A signal sigtimedwait does not wait for interrupts it.
    task->signal_mask &= ~bit(SIGCHLD_);
    *kernel_signal_action(&process, SIGCHLD_) = (LinuxSigAction){.handler = HANDLER};
    wanted = bit(RT);
    memcpy(stack, &wanted, sizeof(wanted));
    CHECK_EQ(kernel_sigtimedwait(task, set, 0, 0, 8), -LINUX_EINTR);
    kernel_signal_queue_clear(&task->pending);
    task->regs = NULL;
}

int main(void) {
    check_queue();
    check_queue_concurrency();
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
    check_arrival_and_sending(&task);
    return check_result();
}
