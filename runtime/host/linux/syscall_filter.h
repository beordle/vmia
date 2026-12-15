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

// Stacks the pure additive worker seccomp-bpf allowlist + graylist (default SECCOMP_RET_KILL_PROCESS)
// from host/linux/syscall_policy.h on the worker process.
//   landlock_fs == 0 (Linux < 5.13): zero path-taking filesystem syscalls (Brokered I/O).
//   landlock_fs == 1 (Linux 5.13+):  adds Landlock-confined path syscalls (0 IPC for FS).
// In BOTH modes, SYS_socket, SYS_fchmod/fchown/f*xattr, pidfd_getfd, tkill, seccomp, sync, mlock,
// and all fatal/stop signals to another thread are absent/denied.
int linux_syscall_filter_install_worker(int landlock_fs);

// Makes the host C library open no file of its own accord once the worker is caged, where its
// filter (landlock_fs == 0) kills the process at the first openat. Called first thing in a worker,
// before it starts a thread: every process of the instance is forked from it and keeps the
// setting. musl's allocator opens nothing; glibc's (a worker built with CC=cc or clang, as check K
// builds it) opens /sys/devices/system/cpu/online when a thread would make an arena past its eighth and
// /proc/sys/vm/overcommit_memory when one of its non-main arenas first shrinks, so it is held to
// its main arena, as musl's allocator is to its one lock.
void linux_syscall_filter_prepare_libc(void);

// Sends `signal` to the calling thread, as tgkill(getpid(), gettid(), signal) does: the one way the
// worker's filter lets a fatal or stop signal through (pidfd_send_signal to PIDFD_SELF_THREAD,
// host/linux/syscall_policy.h), with tgkill where the kernel has no such sentinel or no filter is
// installed. Returns 0, or -1 with errno set: then it was sent to nobody.
int linux_signal_self(int signal);

// Returns 1 if Landlock LSM ruleset was successfully enforced by host_sandbox_enter().
int linux_sandbox_landlock_active(void);

// The filter's debugging switch (core/util/debug_options.h).
extern const DebugOptionInfo linux_syscall_filter_debug_options[];
