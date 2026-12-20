#ifndef ELF_RUNTIME_CORE_FASYNC_H
#define ELF_RUNTIME_CORE_FASYNC_H

// Signal-driven I/O, as Linux's fs/fcntl.c: fcntl's F_SETOWN, F_GETOWN, F_SETOWN_EX,
// F_GETOWN_EX, F_SETSIG, F_GETSIG and O_ASYNC. The owner (a process, a process group, or one
// thread), the signal and the descriptor O_ASYNC was set through stay with the open file
// description (GuestFileAsync). When the file becomes readable or writable and O_ASYNC is set,
// its owner gets SIGIO, with no siginfo of the file's (SI_KERNEL), or the F_SETSIG signal with
// si_code POLL_*, si_band and si_fd; a socket with out-of-band data sends SIGURG to its owner,
// O_ASYNC or not. They go through the process table as kill's do (kernel_process_signal).
//
// Core pipes store registrations on shared open descriptions and publish their I/O changes here.
// For a host file, HostAsync.watch watches it and tells the kernel what became of it
// (kernel_fasync_ready, kernel_fasync_urgent, kernel_fasync_overflow), from a thread of its own
// that holds the process's FD locks for it. A host without HostAsync keeps what fcntl sets and
// sends nothing. A file without a fasync operation (KernelFileOps.no_fasync: a directory of an
// overlay or an index, a generated file, an eventfd, a timerfd, a signalfd, an epoll file) never
// has O_ASYNC, as on Linux, whose setfl leaves FASYNC to ->fasync: F_SETFL leaves it clear and
// FIOASYNC to set it is ENOTTY.

#include "core/fd/fd_table.h"
#include "core/guest.h"
#include "core/task/task.h"

struct KernelProcessTable;

enum {
    LINUX_F_SETOWN = 8,
    LINUX_F_GETOWN = 9,
    LINUX_F_SETSIG = 10,
    LINUX_F_GETSIG = 11,
    LINUX_F_SETOWN_EX = 15,
    LINUX_F_GETOWN_EX = 16,
    LINUX_F_OWNER_TID = 0,
    LINUX_F_OWNER_PID = 1,
    LINUX_F_OWNER_PGRP = 2,
    // The si_code of a signal the kernel sends with no siginfo of its own (SEND_SIG_PRIV).
    KERNEL_FASYNC_SI_KERNEL = 0x80,
};

// fcntl's owner and signal commands on descriptor `fd` (F_SETOWN .. F_GETOWN_EX), for `task`,
// the argument a guest address for the _EX ones. What fcntl returns.
int64_t kernel_fasync_fcntl(KernelTask *task, GuestFdTable *table, const GuestMemory *memory, int fd,
                            unsigned command, uint64_t argument);
// F_SETFL turned O_ASYNC on or off (`on`) through descriptor `fd`. 0, or a negative Linux errno
// from the host, which leaves it as it was.
int kernel_fasync_set(KernelTask *task, GuestFdTable *table, int fd, int on);
// Whether O_ASYNC is set on the open file at `fd`, for F_GETFL.
int kernel_fasync_on(GuestFdTable *table, int fd);
// The same of an open file the caller holds a reference to (guest_fd_acquire).
int kernel_fasync_file_on(GuestFileDescription *file);
void kernel_fasync_update(GuestFileAsync *state, const GuestFileAsync *values, unsigned fields);
// A core object's subscription in its snapshot record: whether there is one to save (anything set
// but the defaults), and the record of one, which this layer owns as bytes for the object's
// snapshot code to carry (snapshot_put_bytes, snapshot_get_bytes): O_ASYNC, the owner's type and
// the signal, a byte each; the owner, the descriptor, the owner's uid and euid, 4 bytes each; the
// owner's identity, 8 bytes, which a pipe's record before version 4 has not
// (KERNEL_FASYNC_RECORD_OLD). Little-endian, as the snapshot's numbers. The decode checks what it
// read: -EINVAL for a record no fcntl could have made.
enum { KERNEL_FASYNC_RECORD = 27, KERNEL_FASYNC_RECORD_OLD = 19 };
int kernel_fasync_set_up(const GuestFileAsync *async);
void kernel_fasync_encode(const GuestFileAsync *async, uint8_t out[KERNEL_FASYNC_RECORD]);
int kernel_fasync_decode(const uint8_t *in, int identity, GuestFileAsync *async);
// A restored subscription can only name an owner that survived in its guest namespace.
void kernel_fasync_restore_owner(struct KernelProcessTable *table, GuestFileAsync *owner, int legacy);

// Posts a snapshot of a core object's subscriptions after releasing the object's lock.
// The process table routes them even when a reaper initiated the change.
void kernel_fasync_notify(struct KernelProcessTable *table, const GuestFileAsync *list, size_t count,
                         int32_t code, int64_t band);
// The same of out-of-band data: SIGURG to each owner, O_ASYNC or not.
void kernel_fasync_urgent_notify(struct KernelProcessTable *table, const GuestFileAsync *list, size_t count);

// What the host's watch matches: whether `resource` is the object it saw change.
typedef int (*KernelFasyncMatch)(const GuestFdResource *resource, void *context);

// The host saw the object of the open files `match` names change: si_code `code` (POLL_IN ..
// POLL_HUP) with poll band `band`. Each that has O_ASYNC and an owner sends its signal. The
// caller is `task`, a host thread's task that holds the process's FD locks; they are let go of
// while the signals are sent.
void kernel_fasync_ready(KernelTask *task, GuestFdTable *table, KernelFasyncMatch match, void *context,
                         int32_t code, int64_t band);
// Sends a lease break's signal to the owner registered on its description, with the task's
// locks released during delivery.
void kernel_fasync_send(KernelTask *task, const GuestFileAsync *owner, const LinuxSignalfdSiginfo *info);
// F_SETLEASE makes the caller's process the owner of `file` when it has none (Linux's lease_setup,
// __f_setown without force); removing the lease clears the owner and the F_SETSIG signal.
void kernel_fasync_claim(KernelTask *task, GuestFileDescription *file);
void kernel_fasync_disown(GuestFileDescription *file);
// Out-of-band data arrived at the sockets `match` names: SIGURG to each one's owner.
void kernel_fasync_urgent(KernelTask *task, GuestFdTable *table, KernelFasyncMatch match, void *context);
// The host lost what changed (its queue of them was full): SIGIO, with no siginfo of the file's,
// to the owner of every file with O_ASYNC, as Linux sends when its queue overflows.
void kernel_fasync_overflow(KernelTask *task, GuestFdTable *table);

#endif
