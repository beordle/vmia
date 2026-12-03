#ifndef ELF_RUNTIME_HOST_POSIX_HOST_FILE_H
#define ELF_RUNTIME_HOST_POSIX_HOST_FILE_H

// An open file, directory or stream of a POSIX host as a guest open file (core/fd_table.h): a
// GuestFdResource of kind GUEST_FILE_NATIVE whose handle is the host descriptor, which is what a
// host maps or polls, and whose KernelFileOps do everything else core/ asks of it.
//
// Calls that can wait in the host (read and write of streams, fsync) drop the process locks
// through the KernelBlockHooks the file was opened with.

#include "../../core/fd_events.h"
#include "../../core/fd_table.h"
#include "../../core/fs.h"
#include "../../core/waiter.h"

#include <sys/stat.h>
#include <sys/statvfs.h>
#include <time.h>

extern const KernelFileOps host_file_ops;

// Makes `fd` a guest open file; takes `fd` in every case. `owner` is the file system that opened
// it (host/posix/dir_fs.h), NULL for standard streams and pipes. Returns 0 or a negative Linux
// errno.
int host_file_open(int fd, const void *owner, const KernelBlockHooks *block, GuestFdResource *out);

// The owner and the host descriptor of a host file; NULL and -1 when `resource` is not one.
const void *host_file_owner(const GuestFdResource *resource);
int host_file_fd(const GuestFdResource *resource);

// poll(2) over open files of `table` (GuestFdEventOps.poll): host files by their descriptors, other
// open files, such as the kernel's generated ones, as always ready to read and write. *remaining_ns
// is the time left to wait, -1 for no limit, and is updated. The process locks are dropped while it
// waits (`block`). Returns the number of ready entries or a negative Linux errno.
int64_t host_files_poll(const GuestFdTable *table, GuestPollFd *fds, size_t count, int64_t *remaining_ns,
                        const KernelBlockHooks *block);

// A host `struct stat` as Linux reports it. Files the host user owns belong to the guest user.
void host_stat_to_kernel(const struct stat *host, KernelStat *out);

// A host `struct statvfs` as Linux's statfs reports it.
void host_statfs_to_kernel(const struct statvfs *host, KernelStatfs *out);

// Times as KernelFsOps.utimens takes them, as the host's utimensat and futimens take them.
void host_times_from_kernel(const KernelTimespec times[2], struct timespec out[2]);

// KOPEN_* open flags as the host's O_* flags; O_CLOEXEC is always set, the guest's close-on-exec
// flag lives in its descriptor table. -1 for flags the host cannot express (O_TMPFILE).
int host_open_flags(uint64_t kflags);

#endif
