// Signal delivery through the AArch32 signal frames (abi/aarch64/aarch32.c) and back: what the
// handler starts with, the frames as arm64's compat signal code lays them out
// (arch/arm64/kernel/signal32.c: struct compat_sigframe and compat_rt_sigframe, the VFP record in
// uc_regspace), the sigpage's return code, and the restart of an interrupted call in ARM and Thumb.

#include "check.h"
#include "linux_errno.h"
#include "core/task/sys_signal.h"
#include "abi/guest_abi.h"
#include "abi/aarch64/context.h"

#include <string.h>

// ARM EABI numbers: core restarts each as the AArch64 call it runs as (read, ppoll).
enum { SIGUSR1_ = 10, SIGSEGV_ = 11, SIGTERM_ = 15 };
enum { ARM_READ = 3, ARM_PPOLL = 336, ARM_SIGRETURN = 119, ARM_RT_SIGRETURN = 173 };
enum { BASE = 0x100000, HANDLER = 0x401000, RESTORER = 0x402000, SIGPAGE = 0x403000, CODE = 0x404004 };
// struct compat_rt_sigframe: siginfo, then compat_sigframe { compat_ucontext, retcode[2] }.
enum { RT_INFO = 0, RT_UC = 128, RT_BYTES = 880, SIG_BYTES = 752 };
// struct compat_ucontext: uc_flags, uc_link, uc_stack (12), uc_mcontext (84), uc_sigmask (8), ...,
// uc_regspace at 232.
enum { UC_STACK = 8, UC_MCONTEXT = 20, UC_SIGMASK = 104, UC_REGSPACE = 232 };
// struct compat_sigcontext: trap_no, error_code, oldmask, r0..r15, cpsr, fault_address.
enum { SC_OLDMASK = 8, SC_R0 = 12, SC_CPSR = 76 };
enum { CPSR_USR = 0x10, CPSR_T = 0x20, CPSR_IT = (3u << 25) | (0x3fu << 10), CPSR_GE = 0xfu << 16 };

static _Alignas(64) unsigned char stack[32768];
static unsigned char vectors[32][16], saved_vectors[32][16];
static KernelProcess process;
static int default_signal;

static uint64_t bit(int signal) { return UINT64_C(1) << (signal - 1); }
static uint64_t top(void) { return BASE + 16384; }
static unsigned char *at(uint64_t guest) { return stack + (guest - BASE); }
static uint32_t word(uint64_t guest) { uint32_t w; memcpy(&w, at(guest), 4); return w; }

static int no_wait(KernelProcess *p, uint32_t seen, int64_t *timeout) { (void)p, (void)seen, (void)timeout; return 0; }
static void no_post(KernelProcess *p) { (void)p; }
static void record_default(int signal) { default_signal = signal; }

static const HostThread fake_thread = {.wait_signal = no_wait, .signal_posted = no_post};
static const HostProc fake_proc = {.default_action = record_default};
static const Host fake_host = {.thread = &fake_thread, .proc = &fake_proc};

// The registers at ARM system call `number`, just after its svc (Thumb's 2 bytes or ARM's 4), in
// an IT block with GE and NZCV set.
static GuestContext at_syscall(uint64_t number, int thumb) {
    GuestContext regs = {.pc = CODE, .pstate = 0x60000000 | CPSR_GE | (1u << 10) | CPSR_USR | (thumb ? CPSR_T : 0),
                         .fpsr = 0x10, .fpcr = 0x400000, .v = vectors};
    for (int index = 0; index < 15; ++index) regs.x[index] = 0x1000 + (uint64_t)index;
    regs.x[13] = top();
    regs.x[7] = number;
    regs.orig_x0 = regs.x[0];
    for (int index = 0; index < 32; ++index) memset(vectors[index], 0x40 + index, sizeof(vectors[index]));
    memcpy(saved_vectors, vectors, sizeof(vectors));
    return regs;
}

static void handle(int signal, uint64_t flags, uint64_t handler) {
    process.actions[signal - 1] = (LinuxSigAction){
        .handler = handler, .flags = flags, .restorer = flags & LINUX_SA_RESTORER ? RESTORER : 0};
}

// The handler returns into its return code, which makes the (rt_)sigreturn call.
static void handler_returns(KernelTask *task, GuestContext *regs, int rt) {
    regs->pc = regs->x[14] & ~(uint64_t)1;
    regs->x[7] = rt ? ARM_RT_SIGRETURN : ARM_SIGRETURN;
    regs->orig_x0 = regs->x[0];
    task->regs = regs;
    kernel_syscall_exit(task, rt ? ARM_RT_SIGRETURN : ARM_SIGRETURN, rt ? kernel_sigreturn(task) : kernel_sigreturn_legacy(task));
}

static void post(KernelTask *task, int signal) {
    kernel_signal_post(&process, task, HOST_SIGNAL_THREAD,
                       &(LinuxSignalfdSiginfo){.ssi_signo = (uint32_t)signal, .ssi_code = LINUX_SI_TKILL, .ssi_pid = 9});
}

int main(void) {
    GuestRegion region = {.start = {BASE}, .size = sizeof(stack), .permissions = GUEST_READ | GUEST_WRITE};
    GuestMemory memory = {.regions = &region, .region_count = 1, .page_size = 4096,
                          .fixed_start = BASE, .fixed_end = BASE + sizeof(stack), .fixed_backing = stack};
    process = (KernelProcess){.machine = GUEST_AARCH64, .abi = &guest_abi_aarch32, .host = &fake_host,
                              .memory = &memory, .vdso_sigreturn = SIGPAGE};
    KernelTask task = {.process = &process, .signal_mask = bit(SIGTERM_)};

    // read in ARM code, interrupted: SA_RESTART takes it back to its svc (4 bytes), r0 as the call
    // found it. The handler is Thumb (bit 0): it starts in Thumb, outside the IT block, flags clear.
    handle(SIGUSR1_, LINUX_SA_SIGINFO | LINUX_SA_RESTART | LINUX_SA_RESTORER, HANDLER | 1);
    GuestContext regs = at_syscall(ARM_READ, 0);
    post(&task, SIGUSR1_);
    task.regs = &regs;
    kernel_syscall_exit(&task, ARM_READ, -LINUX_EINTR);
    uint64_t frame = (top() - RT_BYTES) & ~(uint64_t)7;
    CHECK_EQ(regs.pc, HANDLER);
    CHECK_EQ(regs.pstate & CPSR_T, CPSR_T);
    CHECK_EQ(regs.pstate & (CPSR_IT | 0xf0000000u), 0);
    CHECK_EQ(regs.pstate & CPSR_GE, CPSR_GE); // GE is not in the flags byte: it stays
    CHECK_EQ(regs.pstate & CPSR_USR, CPSR_USR);
    CHECK_EQ(regs.x[13], frame);
    CHECK_EQ(regs.x[0], SIGUSR1_);
    CHECK_EQ(regs.x[1], frame + RT_INFO);
    CHECK_EQ(regs.x[2], frame + RT_UC);
    CHECK_EQ(regs.x[14], RESTORER);
    LinuxSigInfo32 info;
    memcpy(&info, at(frame + RT_INFO), sizeof(info));
    CHECK_EQ(info.signo, SIGUSR1_);
    CHECK_EQ(info.code, LINUX_SI_TKILL);
    uint64_t uc = frame + RT_UC, sc = uc + UC_MCONTEXT;
    CHECK_EQ(word(sc + SC_R0), 0x1000); // restarted: r0 as the call found it
    CHECK_EQ(word(sc + SC_R0 + 4 * 11), 0x1000 + 11);
    CHECK_EQ(word(sc + SC_R0 + 4 * 13), top());
    CHECK_EQ(word(sc + SC_R0 + 4 * 15), CODE - 4); // the ARM svc again
    CHECK_EQ(word(sc + SC_CPSR), 0x60000000 | CPSR_GE | (1u << 10) | CPSR_USR); // the whole CPSR
    CHECK_EQ(word(sc + SC_OLDMASK), bit(SIGTERM_));
    CHECK_EQ(word(uc + UC_SIGMASK), bit(SIGTERM_));
    CHECK_EQ(word(uc + UC_STACK + 8), 0); // no alternate stack
    uint64_t vfp = uc + UC_REGSPACE;
    CHECK_EQ(word(vfp), 0x56465001);
    CHECK_EQ(word(vfp + 4), 288);
    CHECK_EQ(*at(vfp + 8 + 10 * 8), 0x45); // D10 = V5's low half
    CHECK_EQ(*at(vfp + 8 + 11 * 8), 0x45); // D11 = V5's high half
    CHECK_EQ(word(vfp + 8 + 256), 0x10 | 0x400000); // FPSCR
    CHECK_EQ(word(vfp + 288), 0); // the end of the records
    CHECK_EQ(task.signal_mask, bit(SIGTERM_) | bit(SIGUSR1_));

    // What the handler did is undone, the CPSR comes back whole, and the call starts again.
    regs.x[9] = 0x9999;
    regs.fpsr = 0;
    memset(vectors[7], 0, sizeof(vectors[7]));
    handler_returns(&task, &regs, 1);
    CHECK_EQ(regs.pc, CODE - 4);
    CHECK_EQ(regs.x[13], top());
    CHECK_EQ(regs.x[0], 0x1000);
    CHECK_EQ(regs.x[7], ARM_READ);
    CHECK_EQ(regs.x[9], 0x1000 + 9);
    CHECK_EQ(regs.x[14], 0x1000 + 14);
    CHECK_EQ(regs.pstate, 0x60000000 | CPSR_GE | (1u << 10) | CPSR_USR);
    CHECK_EQ(regs.fpsr, 0x10);
    CHECK(!memcmp(vectors, saved_vectors, sizeof(vectors)));
    CHECK_EQ(task.signal_mask, bit(SIGTERM_));

    // Thumb code without SA_RESTORER or SA_SIGINFO: the old frame, and an ARM handler returns
    // through the sigpage's ARM sigreturn (word 0). A call never restarted fails with EINTR, and a
    // restarted Thumb svc is 2 bytes back.
    handle(SIGUSR1_, 0, HANDLER);
    regs = at_syscall(ARM_PPOLL, 1);
    post(&task, SIGUSR1_);
    task.regs = &regs;
    kernel_syscall_exit(&task, ARM_PPOLL, -LINUX_EINTR);
    CHECK_EQ(regs.x[13], (top() - SIG_BYTES) & ~(uint64_t)7);
    CHECK_EQ(regs.x[14], SIGPAGE);
    CHECK_EQ(regs.pstate & CPSR_T, 0);
    CHECK_EQ(regs.x[1], 0x1001);
    CHECK_EQ(word(regs.x[13]), 0x5ac3c35a); // uc_flags of the old frame
    handler_returns(&task, &regs, 0);
    CHECK_EQ((int64_t)(int32_t)regs.x[0], -LINUX_EINTR);
    CHECK_EQ(regs.pc, CODE);
    CHECK_EQ(regs.pstate & CPSR_T, CPSR_T);

    // The sigpage's other entries: Thumb sigreturn (word 2, Thumb bit), ARM rt_sigreturn (word 3),
    // Thumb rt_sigreturn (word 5).
    handle(SIGUSR1_, 0, HANDLER | 1);
    regs = at_syscall(ARM_READ, 0);
    post(&task, SIGUSR1_);
    task.regs = &regs;
    kernel_syscall_exit(&task, ARM_READ, 0);
    CHECK_EQ(regs.x[14], SIGPAGE + 8 + 1);
    handler_returns(&task, &regs, 0);
    handle(SIGUSR1_, LINUX_SA_SIGINFO, HANDLER);
    regs = at_syscall(ARM_READ, 0);
    post(&task, SIGUSR1_);
    task.regs = &regs;
    kernel_syscall_exit(&task, ARM_READ, 0);
    CHECK_EQ(regs.x[14], SIGPAGE + 12);
    handler_returns(&task, &regs, 1);
    handle(SIGUSR1_, LINUX_SA_SIGINFO, HANDLER | 1);
    regs = at_syscall(ARM_READ, 1);
    post(&task, SIGUSR1_);
    task.regs = &regs;
    kernel_syscall_exit(&task, ARM_READ, 0);
    CHECK_EQ(regs.x[14], SIGPAGE + 20 + 1);
    handler_returns(&task, &regs, 1);

    // No handler ran: the Thumb svc again, r0 restored.
    regs = at_syscall(ARM_PPOLL, 1);
    task.regs = &regs;
    kernel_syscall_exit(&task, ARM_PPOLL, -LINUX_EINTR);
    CHECK_EQ(regs.pc, CODE - 2);
    CHECK_EQ(regs.x[0], 0x1000);

    // A frame whose CPSR asks for another mode keeps user mode, AArch32.
    handle(SIGUSR1_, LINUX_SA_SIGINFO | LINUX_SA_RESTORER, HANDLER);
    regs = at_syscall(ARM_READ, 0);
    post(&task, SIGUSR1_);
    task.regs = &regs;
    kernel_syscall_exit(&task, ARM_READ, 0);
    uint32_t privileged = 0x1f | 0x80 | 0x40;
    memcpy(at(regs.x[13] + RT_UC + UC_MCONTEXT + SC_CPSR), &privileged, 4);
    handler_returns(&task, &regs, 1);
    CHECK_EQ(regs.pstate, CPSR_USR);

    // A damaged VFP record, or a misaligned stack, ends the process with SIGSEGV.
    regs = at_syscall(ARM_READ, 0);
    post(&task, SIGUSR1_);
    task.regs = &regs;
    kernel_syscall_exit(&task, ARM_READ, 0);
    memset(at(regs.x[13] + RT_UC + UC_REGSPACE), 0, 4);
    handler_returns(&task, &regs, 1);
    CHECK_EQ(default_signal, SIGSEGV_);
    default_signal = 0;
    regs = at_syscall(ARM_RT_SIGRETURN, 0);
    regs.x[13] = top() - 4;
    task.regs = &regs;
    kernel_syscall_exit(&task, ARM_RT_SIGRETURN, kernel_sigreturn(&task));
    CHECK_EQ(default_signal, SIGSEGV_);
    return check_result();
}
