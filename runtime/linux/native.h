#ifndef ELF_RUNTIME_LINUX_NATIVE_H
#define ELF_RUNTIME_LINUX_NATIVE_H

// The native (in-place) engine on a Linux x86-64 host: guest x86-64 code runs directly on the
// host CPU, at the guest's own addresses.
//
// Guest system calls are caught with Syscall User Dispatch (PR_SET_SYSCALL_USER_DISPATCH, Linux
// 5.11): every syscall instruction outside the host's address range raises SIGSYS, and the
// handler answers it through the kernel layer. The host's range is everything from the lowest
// host mapping to the top of the user address space; guest memory lives below it
// (linux_native_guest_limit). The two never mix: a guest mapping that would cross into the host
// range is refused.
//
// Each guest thread runs on a host thread. The guest owns the FS base (its TLS); the host's FS
// base is kept in the thread's LinuxGuestThread, which the GS base points to. The signal entry
// stub (native_x86_64.S) switches FS to the host's before any C code runs and back afterwards.
// The guest must not change the GS base.

#include <signal.h>
#include <stdint.h>

#include "../core/guest.h"

typedef struct LinuxGuestThread {
    // Read by native_x86_64.S: keep these two first.
    uint64_t host_fs;
    uint64_t guest_fs;
    uint32_t tid;
    uint64_t signal_mask;
    uint32_t *clear_child_tid;
    stack_t signal_stack;
} LinuxGuestThread;

// Answers one guest system call. Called on the guest thread, in the SIGSYS handler, with host
// signals blocked. It returns the value for RAX. To end the thread or process it does not return.
typedef int64_t (*LinuxSyscallHandler)(LinuxGuestThread *thread, const GuestSyscall *call,
                                       ucontext_t *context);

// Checks that the host supports the engine (FSGSBASE, Syscall User Dispatch), finds the host
// range and installs the signal handlers. Returns NULL or a message saying what is missing.
const char *linux_native_init(LinuxSyscallHandler handler);

// Guest memory must lie in [linux_native_guest_base(), linux_native_guest_limit()).
uint64_t linux_native_guest_base(void);
uint64_t linux_native_guest_limit(void);

// Makes the calling host thread a guest thread: sets the GS base to `thread`, gives it a signal
// stack and turns on syscall dispatch. Returns 0 or a negative Linux errno. Afterwards the thread
// must not make system calls from outside the host range, which only guest code does.
int linux_native_attach(LinuxGuestThread *thread);

// The guest thread that is running on this host thread.
LinuxGuestThread *linux_native_current(void);

// Starts guest code at `entry` with the stack pointer `sp`, FS base thread->guest_fs and every
// other register zero (the Linux process entry state). Does not return.
_Noreturn void linux_native_enter(uint64_t entry, uint64_t sp, uint64_t fs);

#endif
