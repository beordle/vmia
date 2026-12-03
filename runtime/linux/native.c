// The native (in-place) engine of the Linux x86-64 worker (linux/engine.h): guest x86-64 code
// runs directly on the host CPU, at the guest's own addresses.
//
// Guest system calls are caught with Syscall User Dispatch (PR_SET_SYSCALL_USER_DISPATCH, Linux
// 5.11): every syscall instruction outside the host's address range raises SIGSYS, and the
// handler answers it through the kernel layer. The host's range is everything above the guest's
// (LinuxEngineConfig.guest_high).
//
// The guest owns the FS base (its TLS); the host's is kept in the thread block, which the GS base
// points to. The signal entry stub (native_x86_64.S) switches FS to the host's before any C code
// runs and back afterwards. The guest must not change the GS base.

#include "engine.h"
#include "../core/errno_map.h"

#include <errno.h>
#include <sys/auxv.h>
#include <sys/prctl.h>

#ifndef PR_SET_SYSCALL_USER_DISPATCH
#define PR_SET_SYSCALL_USER_DISPATCH 59
#define PR_SYS_DISPATCH_ON 1
#endif
#ifndef SYS_USER_DISPATCH
#define SYS_USER_DISPATCH 2
#endif
#ifndef HWCAP2_FSGSBASE
#define HWCAP2_FSGSBASE (1 << 1)
#endif

static const uint64_t user_top = UINT64_C(0x800000000000);

static struct {
    LinuxSyscallHandler handler;
    uint64_t guest_limit;
} engine;

// native_x86_64.S
void linux_native_signal_entry(int signal, siginfo_t *info, void *context);
_Noreturn void linux_native_enter(uint64_t entry, uint64_t sp, uint64_t fs);
void linux_native_signal(int signal, siginfo_t *info, void *context);

static uint64_t read_fs_base(void) {
    uint64_t value;
    __asm__ volatile("rdfsbase %0" : "=r"(value));
    return value;
}

static void write_gs_base(uint64_t value) {
    __asm__ volatile("wrgsbase %0" : : "r"(value) : "memory");
}

static void dispatch_syscall(LinuxGuestThread *thread, ucontext_t *context) {
    greg_t *registers = context->uc_mcontext.gregs;
    GuestSyscall call = {
        .number = (uint64_t)registers[REG_RAX],
        .args = {(uint64_t)registers[REG_RDI], (uint64_t)registers[REG_RSI], (uint64_t)registers[REG_RDX],
                 (uint64_t)registers[REG_R10], (uint64_t)registers[REG_R8], (uint64_t)registers[REG_R9]},
    };
    registers[REG_RAX] = (greg_t)engine.handler(thread, &call);
}

void linux_native_signal(int signal, siginfo_t *info, void *context) {
    LinuxGuestThread *thread = linux_thread_current();
    if (signal == SIGSYS && info->si_code == SYS_USER_DISPATCH && thread) {
        dispatch_syscall(thread, context);
        return;
    }
    // A fault in guest code. Guest signal delivery is not implemented yet, so the process ends
    // the way Linux ends a process with no handler: restore the default action and return, which
    // re-runs the faulting instruction and lets the kernel kill the process with this signal.
    struct sigaction action = {.sa_handler = SIG_DFL};
    sigemptyset(&action.sa_mask);
    sigaction(signal, &action, NULL);
}

static const char *native_init(const LinuxEngineConfig *config) {
    if (!x86_insn_policy_is_default(&config->insn_policy))
        return "guest code runs in place, so its instructions cannot be emulated or forbidden";
    if (!(getauxval(AT_HWCAP2) & HWCAP2_FSGSBASE))
        return "the CPU or kernel does not allow FSGSBASE instructions in user mode";
    engine.guest_limit = config->guest_high;
    engine.handler = config->handler;
    struct sigaction action = {.sa_sigaction = linux_native_signal_entry, .sa_flags = SA_SIGINFO | SA_ONSTACK};
    sigemptyset(&action.sa_mask);
    const int caught[] = {SIGSYS, SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGTRAP};
    for (size_t i = 0; i < sizeof(caught) / sizeof(caught[0]); ++i)
        if (sigaction(caught[i], &action, NULL)) return "cannot install the engine's signal handlers";
    return NULL;
}

static int native_attach(LinuxGuestThread *thread) {
    int error = linux_thread_prepare(thread, read_fs_base());
    if (error) return error;
    write_gs_base((uint64_t)(uintptr_t)thread);
    uint64_t limit = engine.guest_limit;
    if (prctl(PR_SET_SYSCALL_USER_DISPATCH, PR_SYS_DISPATCH_ON, limit, user_top - limit, 0)) {
        error = errno;
        write_gs_base(0);
        return error == EINVAL ? -LINUX_ENOSYS : -LINUX_EPERM;
    }
    return 0;
}

static _Noreturn void native_enter(LinuxGuestThread *thread, uint64_t entry, uint64_t sp) {
    linux_native_enter(entry, sp, thread->guest_fs);
}

const LinuxEngine linux_native_engine = {
    .name = "native",
    .init = native_init,
    .attach = native_attach,
    .enter = native_enter,
};
