#ifndef ELF_RUNTIME_CORE_SYSCALL_FAST_H
#define ELF_RUNTIME_CORE_SYSCALL_FAST_H

// The system calls core/ answers in the no-vector zone (core/no_vector.h): the few it answers from
// the calling task's own state, under no lock, with no host, no guest memory and nothing to do on
// the way in or out. An engine asks here first, with the guest's vector registers still live, and
// saves them only for the full way (linux_*_syscall), which every other call takes.
//
// A call answered here is, as far as anything can tell, one the full way ran: seccomp has no
// filter to run, perf counts no task, --trace traces nothing, and at its end no signal is
// deliverable, no stop or freeze is to park for, no mask is to restore and no signal to pass on,
// so kernel_syscall_exit and kernel_signal_park would do nothing. A signal posted meanwhile
// interrupts the thread (kernel_signal_post) as it does one in guest code. The host's own work at
// a system call does not happen: the vDSO clock's refresh (guest_vdso_clock_tick) waits for the
// next call that takes the full way, as it would for a guest that made none.
//
// The calls: getpid and gettid, while the process's table has no PID namespace.

#include <stdint.h>

#include "core/guest.h"

struct KernelTask;

// True when neither syscall observation nor exit work requires dispatch.
int kernel_syscall_quiet(const struct KernelTask *task);

// Answers system call `number` of `machine`'s ABI for `task` when it is one of the calls above
// and nothing else is to happen: returns 1 with its result in *value. 0: the call takes the full
// way, as if this had not been asked.
int kernel_syscall_fast(struct KernelTask *task, GuestMachine machine, uint64_t number, int64_t *value);

#endif
