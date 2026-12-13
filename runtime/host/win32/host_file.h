#ifndef ELF_RUNTIME_WINDOWS_HOST_FILE_H
#define ELF_RUNTIME_WINDOWS_HOST_FILE_H

// A Windows handle as a guest open file (core/fd/fd_table.h), what host/posix/host_file.h is on a
// POSIX host: a disk file, a directory, a pipe or a console. Its KernelFileOps answer everything
// core/ asks of an open file (core/fd/sys_file.c), so a worker on the mount table has no file code
// of its own.
//
// The GuestFdResource is of kind GUEST_FILE_NATIVE, its handle the host handle. The guest's open
// flags (KOPEN_*) live in the file; the host handle's own wait mode follows O_NONBLOCK where the
// host has one (a pipe that is not overlapped).
//
// Transfers that can wait in the host (a pipe or a console) drop the worker's locks through the
// KernelBlockHooks the file was made with, and are interruptible: a signal the calling guest
// thread can take ends an overlapped transfer with EINTR, or with the bytes already moved
// (host/win32/threads.h, windows_wait_interruptible). A disk file's position is the host handle's
// file pointer, so a duplicate of the handle in another process (fork) shares it, as Linux shares
// the offset of an open file description.
//
// A disk file's advisory locks (flock and fcntl record locks) hold between all the worker
// processes that use the file, with Linux's semantics (host/win32/file_locks.h); the locks of other
// files are core's, for the process.

#include "core/fd/fd_table.h"
#include "core/fs/hostfs.h"
#include "core/snapshot/snapshot.h"
#include "core/event/waiter.h"

#include <stdint.h>

enum {
    // Properties of a handle, given when it becomes a file.
    WINDOWS_FILE_IMPORTED = 1,   // handed to the worker (standard handles): its pipe wait mode may be fixed
    WINDOWS_FILE_OVERLAPPED = 2, // opened with FILE_FLAG_OVERLAPPED
    // A duplicate of the worker's standard input (and WINDOWS_FILE_STDIN << 1, << 2: output,
    // error), which a snapshot records as that stream (KERNEL_SNAPSHOT_FILE_HOST_STREAM).
    WINDOWS_FILE_STDIN = 4,
    WINDOWS_FILE_PROJECT = 32, // preserve literal directory entries across fork and handoff
    WINDOWS_FILE_TMPFILE = 64, // opened by O_TMPFILE, may still have a staging name
};

extern const KernelFileOps windows_file_ops;

// Makes `handle` a guest open file with open flags `kflags` (KOPEN_*: the access mode,
// O_NONBLOCK, O_APPEND, O_PATH; O_DIRECTORY is set for a directory whatever is given). `owner` is
// the file system that opened it (host/win32/dir_fs.h), NULL for standard handles and pipes. Takes
// `handle` in every case. Returns 0 or a negative Linux errno.
int windows_file_open(void *handle, uint64_t kflags, unsigned properties, const void *owner,
                      const KernelBlockHooks *block, GuestFdResource *out);
int windows_serial_file(void *handle, unsigned port, uint64_t flags, const KernelBlockHooks *block,
                        GuestFdResource *out);
int windows_file_is_serial(const GuestFdResource *resource);

// The owner and host handle of a Windows file; NULL when `resource` is not one.
// A host directory's open file: the hostfs over that directory (core/fs/hostfs.h), which its listing
// asks before it reads records. NULL: none.
void windows_file_set_hostfs(GuestFdResource *resource, KernelHostfs *hostfs);
const void *windows_file_owner(const GuestFdResource *resource);
void *windows_file_handle(const GuestFdResource *resource);
uint32_t windows_pipe_ready(void *handle, int writer);

// Duplicates the worker's standard handles into guest fds 0, 1 and 2.
int windows_files_install_standard(GuestFdTable *files, const KernelBlockHooks *block);

// The host pipe (host/win32/host_pipe.h) a file is an end of: a key both ends share, unique among
// the pipes of the instance's processes, which a snapshot records to pair them.
void windows_file_set_pipe(const GuestFdResource *resource, uint64_t pipe);
uint64_t windows_file_snapshot_key(const GuestFdResource *resource);
int windows_file_tmpfile(const GuestFdResource *resource);
int windows_file_inherited_disk(const GuestFdResource *resource);

// ---- Snapshots (core/snapshot/snapshot.h) ------------------------------------------------------------------
//
// A file a mount opened is recorded by its path; the worker's standard streams and the guest's
// host pipes record themselves as the host kinds every host knows. This table restores them.
extern const KernelSnapshotFileKind windows_file_snapshot_kinds[2];

// ---- Across processes ---------------------------------------------------------------------------

// A Windows file as another process receives it (fork, host/win32/fork.h).
typedef struct {
    uint64_t handle;
    uint64_t flags;      // the open flags
    uint32_t properties; // WINDOWS_FILE_*
    uint32_t serial_port; // guest /dev slot for an inherited communications handle, or 0
    uint64_t description; // the open file description, to locks (host/win32/file_locks.h); 0: one of its own
    uint64_t pipe;        // windows_file_set_pipe's key, or 0
    KernelObjectId status; // the instance's shared status flags, in a descriptor handoff
    uint32_t mount;        // in a descriptor handoff: the mount whose file system opened it
                           // (kernel_files_mount_key), which makes it its own again; 0 for none
} WindowsFileRecord;

// Fills `record` for a Windows file: returns 1 with an inheritable duplicate of its handle, which
// the caller lists in the child's handle list and closes after CreateProcess; 0 for any other
// open file; a negative Linux errno when the duplicate cannot be made. The file's owner is not
// recorded: a file windows_file_adopt makes of the record is ownerless (its fstat, I/O and getdents
// work; openat in it and fchdir to it do not), where a descriptor handoff has the file's mount
// make it again (WindowsFileRecord.mount). A disk file's record names its open file description,
// so that the child's copy is the same description to locks (windows_file_locks_share).
int windows_file_inherit(const GuestFdResource *resource, WindowsFileRecord *record);

// In the child: the open file for a record (its handle is valid there). 0 or a negative Linux errno.
int windows_file_adopt(const WindowsFileRecord *record, const KernelBlockHooks *block, GuestFdResource *out);
int windows_file_snapshot_export(struct Instance *instance, const GuestFdResource *resource, WindowsFileRecord *record);
int windows_file_snapshot_import(struct Instance *instance, const WindowsFileRecord *record,
                                 const KernelBlockHooks *block, GuestFdResource *out);

// The two together, as what a fork snapshot's or exec record's descriptors (core/task/exec_record.h)
// need of Windows files: the handle the child inherits, and the rest of the record.
struct KernelHandoffFiles;
extern const struct KernelHandoffFiles windows_file_handoff;

#endif
