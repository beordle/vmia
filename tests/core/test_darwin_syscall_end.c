// The end of a Darwin program's system call (personality/darwin/syscall_end.c) as a signal is delivered at
// it: the handler's frame holds what the call returned, the call again, or the start its thread got.
// tests/linux/darwin_signal.c is a program that sees the first two; what a workqueue's thread sees needs a
// libpthread there, so it is here.

#include "check.h"
#include "core/linux_errno.h"
#include "core/task/sys_signal.h"
#include "core/task/sys_task.h"
#include "core/task/task.h"
#include "abi/aarch64/context.h"
#include "abi/guest_abi.h"
#include "personality/darwin/state.h"

#include <stdlib.h>
#include <string.h>

enum { SIGUSR1_ = 10, HANDLER = 0x401000, TRAMPOLINE = 0x402000, CODE = 0x404004, SVC = CODE - 4 };
enum { READ = 3, CONNECT = 98, WORKQ_KERNRETURN = 368, ULOCK_WAIT = 515, SEMAPHORE_WAIT_TRAP = -36 };
enum { CARRY = 1 << 29, DARWIN_EINTR = 4, DARWIN_EAGAIN = 35 };

// Darwin's signal frame (abi/darwin/signal.c): the ucontext, the siginfo, the machine context.
typedef struct {
    unsigned char context[56], info[104], fault[16];
    uint64_t x[31], sp, pc;
    uint32_t cpsr;
} Frame;

static _Alignas(16) unsigned char stack[16384], other_stack[16384];
static uint64_t thread_base;

static void no_default(int signal) { (void)signal; CHECK(0); }
static void no_post(KernelProcess *process) { (void)process; }
static void set_bases(KernelTask *task, int set, uint64_t bases[2]) {
    (void)task;
    CHECK(set);
    thread_base = bases[0];
}
static const HostThread host_thread = {.signal_posted = no_post};
static const HostProc host_proc = {.default_action = no_default};
static const HostTask host_task = {.thread_bases = set_bases};
static const Host host = {.thread = &host_thread, .proc = &host_proc, .task = &host_task};

static uint64_t top(unsigned char *of) { return (uint64_t)(uintptr_t)of + sizeof(stack); }

// The end of call `end`, made with `x0`, that returned `value`: the registers after it, in the frame of
// the handler of a signal that comes with it when `handled`.
static Frame ends(KernelTask *task, DarwinCallEnd end, uint64_t x0, int64_t value, uint64_t flags, int handled) {
    GuestContext regs = {.sp = top(stack), .pc = CODE, .pstate = value < 0 ? 0 : CARRY, .orig_x0 = x0};
    for (int i = 0; i < 31; ++i) regs.x[i] = 0x1000 + (uint64_t)i;
    regs.x[0] = x0;
    kernel_darwin_thread(task)->call_end = end;
    if (handled) {
        task->process->actions[SIGUSR1_ - 1] =
            (LinuxSigAction){.handler = HANDLER, .flags = flags | LINUX_SA_NODEFER, .restorer = TRAMPOLINE};
        kernel_signal_post(task->process, task, HOST_SIGNAL_THREAD,
                           &(LinuxSignalfdSiginfo){.ssi_signo = SIGUSR1_, .ssi_code = LINUX_SI_TKILL, .ssi_pid = 9});
    }
    task->regs = &regs;
    kernel_syscall_exit(task, (uint64_t)end.number, value);
    kernel_lock_release(task);
    Frame frame = {.sp = regs.sp, .pc = regs.pc, .cpsr = (uint32_t)regs.pstate};
    memcpy(frame.x, regs.x, sizeof(frame.x));
    if (handled) {
        CHECK_EQ(regs.pc, TRAMPOLINE);
        CHECK_EQ(regs.x[0], HANDLER);
        memcpy(&frame, (const void *)(uintptr_t)regs.sp, sizeof(frame));
    }
    return frame;
}

int main(void) {
    GuestRegion regions[2] = {
        {.start = {(uintptr_t)stack}, .size = sizeof(stack), .permissions = GUEST_READ | GUEST_WRITE},
        {.start = {(uintptr_t)other_stack}, .size = sizeof(other_stack), .permissions = GUEST_READ | GUEST_WRITE},
    };
    if (regions[0].start.value > regions[1].start.value) {
        GuestRegion first = regions[1];
        regions[1] = regions[0];
        regions[0] = first;
    }
    GuestMemory memory = {.regions = regions, .region_count = 2, .page_size = 4096};
    KernelProcess *process = calloc(1, sizeof(*process));
    CHECK(process != NULL);
    if (!process) return check_result();
    *process = (KernelProcess){.machine = GUEST_AARCH64, .abi = &guest_abi_aarch64, .host = &host, .memory = &memory};
    KernelTask task = {.process = process};
    CHECK_EQ(kernel_darwin_activate_process(process, &task, NULL, NULL, 0, NULL, NULL, 0), 0);

    for (int handled = 0; handled < 2; ++handled) {
        // A result, its second register, and no error whatever the flags were.
        Frame f = ends(&task, (DarwinCallEnd){.number = READ, .second = 7}, 5, 12, 0, handled);
        CHECK_EQ(f.x[0], 12);
        CHECK_EQ(f.x[1], 7);
        CHECK_EQ(f.cpsr & CARRY, 0);
        CHECK_EQ(f.pc, CODE);
        // An error: Darwin's number and the carry flag; x1 is as it was.
        f = ends(&task, (DarwinCallEnd){.number = READ}, 5, -LINUX_EAGAIN, 0, handled);
        CHECK_EQ(f.x[0], DARWIN_EAGAIN);
        CHECK_EQ(f.x[1], 0x1001);
        CHECK_EQ(f.cpsr & CARRY, CARRY);
        // A ulock call that asks for no errno has it negative, without the flag.
        f = ends(&task, (DarwinCallEnd){.number = ULOCK_WAIT}, 0x1000001, -LINUX_EAGAIN, 0, handled);
        CHECK_EQ(f.x[0], (uint64_t)-DARWIN_EAGAIN);
        CHECK_EQ(f.cpsr & CARRY, 0);
        // A Mach trap has a kern_return_t and leaves the flags alone.
        f = ends(&task, (DarwinCallEnd){.number = SEMAPHORE_WAIT_TRAP}, 5, 14, 0, handled);
        CHECK_EQ(f.x[0], 14);
        CHECK_EQ(f.x[1], 0x1001);
        CHECK_EQ(f.cpsr & CARRY, CARRY);
        // A thread its workqueue gives work goes on in the start it got.
        const DarwinThreadStart start = {.pc = 0x405000, .sp = top(other_stack), .tls = 0x7000, .registers = {1, 2, 3, 4, 5, 6}};
        thread_base = 0;
        f = ends(&task, (DarwinCallEnd){.number = WORKQ_KERNRETURN, .start = start}, 4, 0, 0, handled);
        CHECK_EQ(f.pc, start.pc);
        CHECK_EQ(f.sp, start.sp);
        CHECK_EQ(memcmp(f.x, start.registers, sizeof(start.registers)), 0);
        CHECK_EQ(f.x[6], 0);
        CHECK_EQ(thread_base, start.tls);
        // One that is to wait again does so without the changes it brought, which are made.
        f = ends(&task, (DarwinCallEnd){.number = WORKQ_KERNRETURN}, 0x100, -LINUX_ERESTARTNOINTR, 0, handled);
        CHECK_EQ(f.pc, SVC);
        CHECK_EQ(f.x[0], 0x40);
        CHECK_EQ(f.x[1], 0);
        CHECK_EQ(f.x[2], 0);
        CHECK_EQ(f.x[3], 0x1003);
    }

    // An interrupted call: EINTR, or again with SA_RESTART where XNU restarts it. The numbers are
    // Darwin's: Linux's 98 is futex, which does start again.
    Frame f = ends(&task, (DarwinCallEnd){.number = READ}, 5, -LINUX_EINTR, 0, 1);
    CHECK_EQ(f.pc, CODE);
    CHECK_EQ(f.x[0], DARWIN_EINTR);
    CHECK_EQ(f.cpsr & CARRY, CARRY);
    f = ends(&task, (DarwinCallEnd){.number = READ}, 5, -LINUX_EINTR, LINUX_SA_RESTART, 1);
    CHECK_EQ(f.pc, SVC);
    CHECK_EQ(f.x[0], 5);
    CHECK_EQ(f.x[1], 0x1001);
    f = ends(&task, (DarwinCallEnd){.number = CONNECT}, 5, -LINUX_EINTR, LINUX_SA_RESTART, 1);
    CHECK_EQ(f.pc, CODE);
    CHECK_EQ(f.x[0], DARWIN_EINTR);
    CHECK_EQ(f.cpsr & CARRY, CARRY);

    kernel_task_release(&task);
    kernel_darwin_detach(process);
    free(process);
    return check_result();
}
