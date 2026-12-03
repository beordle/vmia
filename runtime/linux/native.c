#include "native.h"
#include "../core/errno_map.h"

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/prctl.h>
#include <unistd.h>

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

enum {
    GUEST_BASE = 0x10000,                          // the usual vm.mmap_min_addr
    SIGNAL_STACK_BYTES = 256 * 1024,
};
static const uint64_t user_top = UINT64_C(0x800000000000);
static const uint64_t host_alignment = UINT64_C(1) << 30;

static struct {
    LinuxSyscallHandler handler;
    uint64_t guest_limit;
} engine;

void linux_native_signal_entry(int signal, siginfo_t *info, void *context);
void linux_native_signal(int signal, siginfo_t *info, void *context);

static uint64_t read_fs_base(void) {
    uint64_t value;
    __asm__ volatile("rdfsbase %0" : "=r"(value));
    return value;
}

static void write_gs_base(uint64_t value) {
    __asm__ volatile("wrgsbase %0" : : "r"(value) : "memory");
}

LinuxGuestThread *linux_native_current(void) {
    uint64_t value;
    __asm__ volatile("rdgsbase %0" : "=r"(value));
    return (LinuxGuestThread *)(uintptr_t)value;
}

uint64_t linux_native_guest_base(void) { return GUEST_BASE; }
uint64_t linux_native_guest_limit(void) { return engine.guest_limit; }

// The lowest address any mapping of this process starts at. The host's executable (built as a
// PIE), its heap, libraries and stacks all lie above it, and the kernel places later host
// mappings top-down below the stack, far above it.
static uint64_t lowest_mapping(void) {
    int fd = open("/proc/self/maps", O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 0;
    char buffer[4096];
    ssize_t size = read(fd, buffer, sizeof(buffer) - 1);
    close(fd);
    if (size <= 0) return 0;
    buffer[size] = 0;
    // The file lists mappings in address order: the first line has the lowest start.
    return strtoull(buffer, NULL, 16);
}

static void dispatch_syscall(LinuxGuestThread *thread, ucontext_t *context) {
    greg_t *registers = context->uc_mcontext.gregs;
    GuestSyscall call = {
        .number = (uint64_t)registers[REG_RAX],
        .args = {(uint64_t)registers[REG_RDI], (uint64_t)registers[REG_RSI], (uint64_t)registers[REG_RDX],
                 (uint64_t)registers[REG_R10], (uint64_t)registers[REG_R8], (uint64_t)registers[REG_R9]},
    };
    registers[REG_RAX] = (greg_t)engine.handler(thread, &call, context);
}

void linux_native_signal(int signal, siginfo_t *info, void *context) {
    LinuxGuestThread *thread = linux_native_current();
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

const char *linux_native_init(LinuxSyscallHandler handler) {
    if (!(getauxval(AT_HWCAP2) & HWCAP2_FSGSBASE))
        return "the CPU or kernel does not allow FSGSBASE instructions in user mode";
    uint64_t lowest = lowest_mapping() & ~(host_alignment - 1);
    if (lowest < (UINT64_C(1) << 32))
        return "the worker must be a position-independent executable loaded high";
    engine.guest_limit = lowest;
    engine.handler = handler;
    struct sigaction action = {.sa_sigaction = linux_native_signal_entry,
                               .sa_flags = SA_SIGINFO | SA_ONSTACK};
    sigemptyset(&action.sa_mask);
    const int caught[] = {SIGSYS, SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGTRAP};
    for (size_t i = 0; i < sizeof(caught) / sizeof(caught[0]); ++i)
        if (sigaction(caught[i], &action, NULL)) return "cannot install the engine's signal handlers";
    return NULL;
}

int linux_native_attach(LinuxGuestThread *thread) {
    thread->host_fs = read_fs_base();
    void *stack = malloc(SIGNAL_STACK_BYTES);
    if (!stack) return -LINUX_ENOMEM;
    thread->signal_stack = (stack_t){.ss_sp = stack, .ss_size = SIGNAL_STACK_BYTES};
    if (sigaltstack(&thread->signal_stack, NULL)) {
        free(stack);
        return -LINUX_ENOMEM;
    }
    write_gs_base((uint64_t)(uintptr_t)thread);
    uint64_t limit = engine.guest_limit;
    if (prctl(PR_SET_SYSCALL_USER_DISPATCH, PR_SYS_DISPATCH_ON, limit, user_top - limit, 0)) {
        int error = errno;
        write_gs_base(0);
        return error == EINVAL ? -LINUX_ENOSYS : -LINUX_EPERM;
    }
    return 0;
}
