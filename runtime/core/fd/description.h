#ifndef ELF_RUNTIME_CORE_FD_DESCRIPTION_H
#define ELF_RUNTIME_CORE_FD_DESCRIPTION_H

// Open file descriptions that more than one process holds (refactor/21-object-scope.md, section
// 5.2, gVisor's FileDescription): what fork, vfork's execve in a new worker and SCM_RIGHTS share.
//
// A process's open file description (GuestFileDescription, core/fd/fd_table.h) is its own, counted
// by its references, and the descriptors of its table are references to it. When a second process
// is to hold it (a fork's child, before it exists; the receiver of SCM_RIGHTS, as it is sent),
// it is promoted: it gets a record in the instance's object table (core/instance/object.h, kind
// KERNEL_OBJECT_DESCRIPTION), and its file keeps its offset and status flags in that record
// (KernelFileOps.share) instead of in its own memory. A program of one process never pays for it.
//
// Each process that has the description has its own GuestFileDescription of it, with its own
// file (the same memory a Linux fork copied, or one opened again: a Windows fork child's, a
// receiver's), and holds the record once (KernelObjectHold under its pid). The record goes with
// the last hold, or with the process that held it last (kernel_instance_process_gone); a
// description in flight in SCM_RIGHTS pins it meanwhile (kernel_object_pin).
//
// What the record holds is what is the description's and not its object's:
//   - a tmpfs file's offset and status flags (core/fs/tmpfs.c), which every access reads there
//     under the tmpfs's lock;
//   - a Windows host file's or host pipe's status flags (host/win32/host_file.c); its offset is
//     the host's, which the processes' handles of it share already;
//   - what another process opens to have it again: a tmpfs file's identity (`underlying`).
// A host file on a POSIX host has no record: the host shares its open file description already.
// A tmpfs FIFO's pipe stays each process's (21-object-scope.md, G3).

#include "fd_table.h"
#include "../host_sync.h"
#include "../instance/instance_limits.h"
#include "../instance/object.h"

#include <stdint.h>

typedef struct {
    KernelFileState state;
    KernelObjectKey underlying; // KERNEL_OBJECT_NONE: only fork passes the description on
} KernelDescriptionRecord;

// In the instance's shared memory (core/instance/instance.h), by the index of the description's
// object. Zeroed is empty.
typedef struct {
    KernelDescriptionRecord records[KERNEL_OBJECTS];
} KernelDescriptionTable;

// A process's view: the records, the object table their lifetimes are in, and this process's
// descriptions that have a record (GuestFileShare), under `lock`.
typedef struct KernelDescriptions {
    KernelDescriptionTable *table;
    KernelObjects *objects;
    KernelMutex lock;
    GuestFileDescription *shared;
} KernelDescriptions;

void kernel_descriptions_attach(KernelDescriptions *view, KernelDescriptionTable *table, KernelObjects *objects);
// In a fork child whose memory the host's fork copied: the lock a thread of the parent may have held.
void kernel_descriptions_forked(KernelDescriptions *view);

// The record of `file`, made now if it has none: 0, or -EOPNOTSUPP (its file keeps no state that
// processes share, or `view` is NULL), -ENFILE or -ENOMEM (the object table is full).
int kernel_description_share(KernelDescriptions *view, GuestFileDescription *file);
// Its record's number; {0, 0} while it has none.
KernelObjectId kernel_description_id(GuestFileDescription *file);

// Before a fork, in the parent: each open file description of `table` that can have a record has
// one, and fork child `child` holds it; with `undo` (the fork failed), the child holds them no
// more. A description that finds no record left stays its process's: the child gets a copy, as
// before records. 0 or -ENOMEM, with nothing held then.
int kernel_descriptions_fork(KernelDescriptions *view, const GuestFdTable *table, int32_t child, int undo);
// The same without a child: what vfork's execve in a new worker does before it writes the
// descriptors down (core/exec_record.h).
void kernel_descriptions_share_all(KernelDescriptions *view, const GuestFdTable *table);

// In a process that has description `id` again from a file it just opened (`file`, which no other
// thread knows of yet): a fork child that the handoff gave it to (core/exec_record.c), or the
// receiver of SCM_RIGHTS. This process holds the record, and the file keeps its state there. 0;
// -ESTALE when the record is gone (the file stays its own then), or another negative errno.
int kernel_description_adopt(KernelDescriptions *view, GuestFileDescription *file, KernelObjectId id);

struct KernelFiles;
// SCM_RIGHTS, in the receiver: description `id`, which the right pins, as an open file of this
// process with a reference for the caller: the one this process has of it already, else its
// object opened again (KernelDescriptionRecord.underlying) through `files`'s mounts. NULL with
// *error (-ESTALE, -ENOENT: no mount of this process has its file, -ENOMEM).
GuestFileDescription *kernel_description_receive(KernelDescriptions *view, GuestFdTable *table,
                                                 const struct KernelFiles *files, KernelObjectId id,
                                                 unsigned open_flags, int *error);

// `file`'s last reference went (guest_file_release): it leaves this process's list, and this
// process holds its record no more unless another of its files is of the same description.
void kernel_description_forget(GuestFileDescription *file);

#endif
