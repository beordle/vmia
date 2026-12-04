// Signal delivery through the AArch64 signal frame (abi/aarch64/signal_frame.c) and back: what
// the handler starts with, the frame as Linux lays it out, and the restart of an interrupted call.

#include "check.h"
#include "errno_map.h"
#include "core/task/sys_signal.h"
#include "abi/guest_abi.h"
#include "abi/aarch64/context.h"

#include <string.h>

enum { SIGUSR1_ = 10, SIGSEGV_ = 11, SIGTERM_ = 15, READ_ = 63, PPOLL_ = 73, SIGRETURN_ = 139 };
enum { HANDLER = 0x401000, RESTORER = 0x402000, VDSO_SIGRETURN = 0x403000, CODE = 0x404004 };
enum { INFO = 0, UCONTEXT = 128, MCONTEXT = 304, FPSIMD = 592, FRAME_BYTES = 4688 };

static _Alignas(64) unsigned char stack[32768];
static unsigned char vectors[32][16], saved_vectors[32][16];
static KernelProcess process;
static int default_signal;

static uint64_t bit(int signal) { return UINT64_C(1) << (signal - 1); }
static uint64_t top(void) { return (uint64_t)(uintptr_t)(stack + 16384); }

static int no_wait(KernelProcess *p, uint32_t seen, int64_t *timeout) { (void)p, (void)seen, (void)timeout; return 0; }
static void no_post(KernelProcess *p) { (void)p; }
static void record_default(int signal) { default_signal = signal; }

static const HostThread fake_thread = {.wait_signal = no_wait, .signal_posted = no_post};
static const HostProc fake_proc = {.default_action = record_default};
static const Host fake_host = {.thread = &fake_thread, .proc = &fake_proc};

// The registers at system call `number`, just after its svc.
static GuestContext at_syscall(uint64_t number) {
    GuestContext regs = {.sp = top(), .pc = CODE, .pstate = 0x60000000 | 0x3c5, .fpsr = 0x10, .fpcr = 0x400000,
                         .v = vectors};
    for (int index = 0; index < 31; ++index) regs.x[index] = 0x1000 + (uint64_t)index;
    regs.x[8] = number;
    regs.orig_x0 = regs.x[0];
    for (int index = 0; index < 32; ++index) memset(vectors[index], 0x40 + index, sizeof(vectors[index]));
    memcpy(saved_vectors, vectors, sizeof(vectors));
    return regs;
}

static void handle(int signal, uint64_t flags) {
    *kernel_signal_action(&process, signal) = (LinuxSigAction){
        .handler = HANDLER, .flags = flags, .restorer = flags & LINUX_SA_RESTORER ? RESTORER : 0};
}

// The handler returns into its restorer, which makes the rt_sigreturn call.
static void handler_returns(KernelTask *task, GuestContext *regs) {
    regs->pc += 4;
    regs->x[8] = SIGRETURN_;
    regs->orig_x0 = regs->x[0];
    task->regs = regs;
    kernel_syscall_exit(task, SIGRETURN_, kernel_sigreturn(task));
}

static void post(KernelTask *task, int signal) {
    kernel_signal_post(&process, task, HOST_SIGNAL_THREAD,
                       &(LinuxSignalfdSiginfo){.ssi_signo = (uint32_t)signal, .ssi_code = LINUX_SI_TKILL, .ssi_pid = 9});
}

int main(void) {
    GuestRegion region = {.start = {(uint64_t)(uintptr_t)stack}, .size = sizeof(stack), .permissions = GUEST_READ | GUEST_WRITE};
    GuestMemory memory = {.regions = &region, .region_count = 1, .page_size = 4096};
    process = (KernelProcess){.machine = GUEST_AARCH64, .abi = &guest_abi_aarch64, .host = &fake_host,
                              .memory = &memory, .vdso_sigreturn = VDSO_SIGRETURN};
    KernelTask task = {.process = &process, .signal_mask = bit(SIGTERM_)};

    // read, interrupted: SA_RESTART takes it back to its svc, with x0 as the call found it.
    handle(SIGUSR1_, LINUX_SA_SIGINFO | LINUX_SA_RESTART | LINUX_SA_RESTORER);
    GuestContext regs = at_syscall(READ_);
    post(&task, SIGUSR1_);
    task.regs = &regs;
    kernel_syscall_exit(&task, READ_, -LINUX_EINTR);
    uint64_t frame = top() - 16 - ((FRAME_BYTES + 15) & ~15);
    CHECK_EQ(regs.pc, HANDLER);
    CHECK_EQ(regs.sp, frame);
    CHECK_EQ(regs.sp % 16, 0);
    CHECK_EQ(regs.x[0], SIGUSR1_);
    CHECK_EQ(regs.x[1], frame + INFO);
    CHECK_EQ(regs.x[2], frame + UCONTEXT);
    CHECK_EQ(regs.x[29], top() - 16); // the frame record, above the frame
    CHECK_EQ(regs.x[30], RESTORER);
    unsigned char *in_frame = stack + (frame - (uint64_t)(uintptr_t)stack);
    LinuxSigInfo info;
    memcpy(&info, in_frame + INFO, sizeof(info));
    CHECK_EQ(info.signo, SIGUSR1_);
    CHECK_EQ(info.code, LINUX_SI_TKILL);
    CHECK_EQ(info.kill.pid, 9);
    uint64_t saved[34], record[2], sigmask;
    memcpy(saved, in_frame + MCONTEXT + 8, sizeof(saved)); // after fault_address: x0..x30, sp, pc, pstate
    CHECK_EQ(saved[0], 0x1000); // restarted: x0 as the call found it
    CHECK_EQ(saved[29], 0x1000 + 29);
    CHECK_EQ(saved[31], top());
    CHECK_EQ(saved[32], CODE - 4); // restarted: the svc again
    CHECK_EQ(saved[33], 0x60000000);  // only NZCV
    memcpy(record, stack + (top() - 16 - (uint64_t)(uintptr_t)stack), sizeof(record));
    CHECK_EQ(record[0], 0x1000 + 29);
    CHECK_EQ(record[1], 0x1000 + 30);
    uint32_t fpsimd[4];
    memcpy(fpsimd, in_frame + FPSIMD, sizeof(fpsimd));
    CHECK_EQ(fpsimd[0], 0x46508001);
    CHECK_EQ(fpsimd[1], 528);
    CHECK_EQ(fpsimd[2], 0x10);
    CHECK_EQ(fpsimd[3], 0x400000);
    CHECK_EQ(in_frame[FPSIMD + 16 + 5 * 16], 0x45); // V5
    memcpy(&sigmask, in_frame + UCONTEXT + 40, sizeof(sigmask));
    CHECK_EQ(sigmask, bit(SIGTERM_));
    CHECK_EQ(task.signal_mask, bit(SIGTERM_) | bit(SIGUSR1_));

    // What the handler does to the registers is undone, and the call starts again.
    regs.x[19] = 0x9999;
    regs.fpsr = 0;
    memset(vectors[7], 0, sizeof(vectors[7]));
    handler_returns(&task, &regs);
    CHECK_EQ(regs.pc, CODE - 4);
    CHECK_EQ(regs.sp, top());
    CHECK_EQ(regs.x[0], 0x1000); // x0 as the call found it
    CHECK_EQ(regs.x[8], READ_);
    CHECK_EQ(regs.x[19], 0x1000 + 19);
    CHECK_EQ(regs.x[30], 0x1000 + 30);
    CHECK_EQ(regs.pstate, 0x60000000);
    CHECK_EQ(regs.fpsr, 0x10);
    CHECK(!memcmp(vectors, saved_vectors, sizeof(vectors)));
    CHECK_EQ(task.signal_mask, bit(SIGTERM_));

    // Without SA_RESTORER the handler returns through the vDSO; without SA_SIGINFO it gets the
    // number only. A call that is never restarted fails with EINTR.
    handle(SIGUSR1_, 0);
    regs = at_syscall(PPOLL_);
    post(&task, SIGUSR1_);
    task.regs = &regs;
    kernel_syscall_exit(&task, PPOLL_, -LINUX_EINTR);
    CHECK_EQ(regs.x[30], VDSO_SIGRETURN);
    CHECK_EQ(regs.x[1], 0x1001);
    handler_returns(&task, &regs);
    CHECK_EQ((int64_t)regs.x[0], -LINUX_EINTR);
    CHECK_EQ(regs.pc, CODE);

    // No handler ran: the call starts again, x0 restored.
    regs = at_syscall(PPOLL_);
    task.regs = &regs;
    kernel_syscall_exit(&task, PPOLL_, -LINUX_EINTR);
    CHECK_EQ(regs.pc, CODE - 4);
    CHECK_EQ(regs.x[0], 0x1000);

    // A frame the handler damaged, or a misaligned stack, ends the process with SIGSEGV.
    handle(SIGUSR1_, LINUX_SA_RESTORER);
    regs = at_syscall(READ_);
    post(&task, SIGUSR1_);
    task.regs = &regs;
    kernel_syscall_exit(&task, READ_, 0);
    memset(stack + (regs.sp - (uint64_t)(uintptr_t)stack) + FPSIMD, 0, 4);
    handler_returns(&task, &regs);
    CHECK_EQ(default_signal, SIGSEGV_);
    default_signal = 0;
    regs = at_syscall(SIGRETURN_);
    regs.sp = top() - 8;
    task.regs = &regs;
    kernel_syscall_exit(&task, SIGRETURN_, kernel_sigreturn(&task));
    CHECK_EQ(default_signal, SIGSEGV_);
    return check_result();
}
