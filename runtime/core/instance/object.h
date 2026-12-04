#ifndef ELF_RUNTIME_CORE_OBJECT_H
#define ELF_RUNTIME_CORE_OBJECT_H

// Kernel objects with an identity across the processes of an instance (refactor/21-object-scope.md,
// section 4): the object table, in the memory every process of the instance maps
// (KernelInstanceShared), which gives each object a number, KernelObjectId (core/types.h), the same
// in every process. Two processes that hold the same number hold the same object: what a shared
// futex is keyed by (core/event/futex.h), and what open file descriptions, locks and a multi-process
// snapshot's OBJECTS section (21-object-scope.md, section 7.3) are to be keyed by next.
//
// Kinds. An object either has a key of its own, by which every process that meets it finds the
// same record (a tmpfs node, a host file), or is the record itself (shared anonymous memory, which
// only fork passes on). The host only says what it has: a host file's identity is what its stat
// reports (dev and ino: st_dev and st_ino on Linux and macOS, the volume serial number and the file
// index on Windows, host/win32/nt.c), a tmpfs node's is the tmpfs's (KernelFileOps.memory_object).
//
// Lifetime. A process holds an object while its memory maps it (GuestRegion.object, core/guest.h):
// at most one hold each, under the guest pid of the host process whose address space it is
// (KernelProcessTable.self), so that a vfork child's mappings, which are its parent's, are held
// by the parent. An object may also be pinned (kernel_object_pin): a reference no process holds,
// what keeps an open file description in flight in SCM_RIGHTS. core/mm.c takes a hold as a mapping is made and lets go once no region of the
// memory names the object; a fork's parent takes its child's holds before the child exists
// (kernel_objects_fork); a dead process's go with it (kernel_objects_process_gone). An object no
// process holds is gone, and its number with it: the record's generation changes when it is used
// again, so that a number kept past its object's end names nothing.
//
// Plain data without pointers, under one lock word (kernel_ptable_lock_word). A snapshot saves
// none of it: numbers are this run's, and what a snapshot records of a mapping is the object's key
// (core/snapshot.c).

#include "../guest.h"
#include "instance_limits.h"
#include "process_table.h"
#include "../types.h"

#include <stdatomic.h>
#include <stdint.h>

// What an object is, which says what its key holds. Recorded nowhere outside this run: numbers
// may change.
enum {
    KERNEL_OBJECT_NONE = 0,
    KERNEL_OBJECT_TMPFS_NODE = 1, // a tmpfs file, whose bytes are a host memory object: key[0] is
                                  // its identity (core/fs/tmpfs.h, kernel_tmpfs_identity_ino)
    KERNEL_OBJECT_ANONYMOUS = 2,  // shared anonymous memory (MAP_SHARED | MAP_ANONYMOUS): no key
    KERNEL_OBJECT_HOST_FILE = 3,  // a host file: key[0] and key[1] are its dev and ino (KernelStat)
    KERNEL_OBJECT_DESCRIPTION = 4, // an open file description (core/fd/description.h): no key, the
                                   // record is the object, as an anonymous mapping's
};

typedef struct KernelObjectKey {
    uint32_t kind; // KERNEL_OBJECT_*
    uint32_t reserved;
    uint64_t key[2];
} KernelObjectKey;

typedef struct {
    uint32_t kind;       // KERNEL_OBJECT_*; KERNEL_OBJECT_NONE in a free record
    uint32_t generation; // bumped each time the record is used again
    uint32_t holds;      // the first of its holds (index + 1), 0 for none
    uint32_t next_free;  // in a free record, the next free one (index + 1)
    uint32_t pins;       // references that are no process's: a description in flight in SCM_RIGHTS
    uint32_t reserved;
    uint64_t key[2];
} KernelObjectRecord;

typedef struct {
    uint32_t object; // the record's index; 0 in a free hold
    int32_t pid;     // the process that holds it
    uint32_t next;   // the record's next hold, or the next free hold (index + 1)
    uint32_t reserved;
} KernelObjectHold;

// In the instance's shared memory (core/instance/instance.h). Formatted by kernel_object_table_format.
typedef struct {
    _Atomic uint32_t lock;
    uint32_t records_used, holds_used; // never used beyond
    uint32_t free_record, free_hold;   // index + 1
    KernelObjectRecord records[KERNEL_OBJECTS]; // record 0 is never used: index 0 is "none"
    KernelObjectHold holds[KERNEL_OBJECT_HOLDS];
} KernelObjectTable;

// A process's view of the table: which process it is and whose lock words it takes.
typedef struct KernelObjects {
    KernelObjectTable *table;
    KernelProcessTable *processes;
} KernelObjects;

void kernel_object_table_format(KernelObjectTable *table);
void kernel_objects_attach(KernelObjects *view, KernelObjectTable *table, KernelProcessTable *processes);

static inline int kernel_object_valid(KernelObjectId id) { return id.index != 0; }
static inline int kernel_object_same(KernelObjectId a, KernelObjectId b) {
    return a.index == b.index && a.generation == b.generation;
}

// The object `key` names, which this process now holds: the one every process finds by that key,
// made when there is none; a new one for KERNEL_OBJECT_ANONYMOUS. 0 with *out, -ENFILE (the table
// is full, as Linux's file table) or -ENOMEM (no hold left).
int kernel_object_get(KernelObjects *view, const KernelObjectKey *key, KernelObjectId *out);
// This process holds `id` no more (nothing when it did not); the object goes once nobody does.
void kernel_object_put(KernelObjects *view, KernelObjectId id);
// Process `pid` (a fork child, before it exists) holds `id` too, or no more (`release`). 0,
// -ESTALE (the object is gone) or -ENOMEM.
int kernel_object_hold(KernelObjects *view, KernelObjectId id, int32_t pid, int release);
// One more (`delta` 1) or one fewer (-1) reference to `id` that no process holds: an object in
// flight between two processes, which lives while it is pinned even when no process holds it. 0,
// or -ESTALE (the object is gone; a pin is never taken then).
int kernel_object_pin(KernelObjects *view, KernelObjectId id, int delta);
// The key of `id`: 0, or -ESTALE.
int kernel_object_key(KernelObjects *view, KernelObjectId id, KernelObjectKey *out);
// Process `pid` is gone: its holds go, and the objects only it held.
void kernel_objects_process_gone(KernelObjects *view, int32_t pid);

// The keys of a tmpfs file, by its identity (KernelFileOps.memory_object), and of a host file, by
// its stat.
static inline KernelObjectKey kernel_object_tmpfs_key(uint64_t identity) {
    return (KernelObjectKey){.kind = KERNEL_OBJECT_TMPFS_NODE, .key = {identity, 0}};
}
static inline KernelObjectKey kernel_object_host_file_key(const KernelStat *status) {
    return (KernelObjectKey){.kind = KERNEL_OBJECT_HOST_FILE, .key = {status->dev, status->ino}};
}

// ---- The objects a memory maps ------------------------------------------------------------------

// Before a fork, in the parent: fork child `child` holds every object `memory` maps (but in
// MADV_DONTFORK regions, which it does not have), or, with `undo`, holds them no more (the fork
// failed). 0 or -ENOMEM, with nothing held then.
int kernel_objects_fork(const GuestMemory *memory, int32_t child, int undo);
// `memory`'s region list goes whole (an execve that replaces it, not through core/mm.h): the
// objects it maps are held no more.
void kernel_objects_forget(GuestMemory *memory);
// The object at `id` is in no region of `memory` (a mapping of it failed, or went): this process
// lets go of it.
void kernel_objects_unlisted(GuestMemory *memory, KernelObjectId id);

#endif
