// The Linux worker's own system call filter (runtime/refactor/05-engine.md, "Isolation").
//
// The worker makes only x86-64 system calls through the syscall instruction. Any other way into
// the host kernel (int 0x80 and sysenter, which enter its 32-bit tables, or an x32 system call
// number) can only come from code that is not the worker's own, which the engines never run: the
// filter ends the process with SIGSYS before the kernel acts on one. It holds for every thread,
// those running and those started later, and for every process forked from them.
//
// --debug no-seccomp leaves the filter out, for debugging the worker under tools that
// need what it refuses. It is unsafe: nothing then stops a guest that escapes translation from
// using the host kernel's 32-bit system calls.
// Rosetta also runs without the filter when the translation layer rejects seccomp itself.
#pragma once

#include "core/util/debug_options.h"

// Installs the filter on every thread of the process. The instance's broker installs it once,
// before it forks the instance's first process (host/linux/broker.h): every process of the
// instance, the broker, the workers and their keepers, is forked from there and has it from its
// start, before any guest code runs. Returns 0 when installed or skipped as above, or -1 on
// other errors (errno set).
int linux_syscall_filter_install(void);

// Stacks a minimal pure-compute allowlist on the worker process (after initial mount dir fds are
// opened and brokered I/O hooks are installed). Removes ALL path-based filesystem syscalls
// (open/openat/openat2/stat/unlinkat/renameat2/...) and socket(2), killing any unauthorized call.
int linux_syscall_filter_install_worker_cage(void);

// Stacks a 0-IPC BPF rule for Linux 5.13+ workers (where Landlock handles filesystem confinement):
// kills broker-only/socket/xattr syscalls (SYS_socket, pidfd_getfd, pidfd_send_signal, tkill,
// seccomp, sync, fsetxattr, fremovexattr, fchown) and restricts kill/tgkill/rt_tgsigqueueinfo
// to POSIX-Ign signals (0/17/28). Socket creation is routed uniformly through BIO_SOCKET.
int linux_syscall_filter_harden_landlock_worker(void);

// Returns 1 if Landlock LSM ruleset was successfully enforced by host_sandbox_enter().
int linux_sandbox_landlock_active(void);

// The filter's debugging switch (core/util/debug_options.h).
extern const DebugOptionInfo linux_syscall_filter_debug_options[];
