// The Linux worker's own system call filter (runtime/refactor/05-engine.md, "Isolation").
//
// The worker makes only x86-64 system calls through the syscall instruction. Any other way into
// the host kernel (int 0x80 and sysenter, which enter its 32-bit tables, or an x32 system call
// number) can only come from code that is not the worker's own, which the engines never run: the
// filter ends the process with SIGSYS before the kernel acts on one. It holds for every thread,
// those running and those started later, and for every process forked from them.
//
// ELFRUN_UNSAFE_NO_SECCOMP=1 leaves the filter out, for debugging the worker under tools that
// need what it refuses. It is unsafe: nothing then stops a guest that escapes translation from
// using the host kernel's 32-bit system calls.
#pragma once

// Installs the filter on every thread of the process, after its setup and before any guest code
// runs. Returns 0, or -1 when the host refuses it (errno set); a worker that cannot filter does
// not start the guest.
int linux_syscall_filter_install(void);
