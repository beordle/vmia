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
// same record (a tmpfs node, a host file), or is the record itself (shared anonymous memory and
// open file descriptions). The host only says what it has: a host file's identity is what its stat
// reports (dev and ino: st_dev and st_ino on Linux and macOS, the volume serial number and the file
// index on Windows, host/win32/nt.c), a tmpfs node's is the tmpfs's (KernelFileOps.memory_object).
//
// Lifetime. A process holds an object while its memory maps it (GuestRegion.object, core/guest.h):
// at most one hold each, under the guest pid of the host process whose address space it is
// (KernelProcessTable.self), so that a vfork child's mappings, which are its parent's, are held
// by the parent. core/mm/mm.c takes a hold as a mapping is made and lets go once no region of the
// memory names the object; a fork's parent takes its child's holds before the child exists
// (kernel_objects_fork); a dead process's go with it (kernel_objects_process_gone). An object no
// process or message holds is gone, and its number with it: the record's generation changes when it is used
// again, so that a number kept past its object's end names nothing.
//
// Plain data without pointers, under one lock word (kernel_ptable_lock_word). A snapshot saves
// none of it: numbers are this run's, and what a snapshot records of a mapping is the object's key
// (core/snapshot/snapshot.c).

#include "core/guest.h"
#include "core/instance/instance_limits.h"
#include "core/instance/process_table.h"
#include "core/types.h"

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
    KERNEL_OBJECT_TMPFS_DESCRIPTION = 4, // a unique open file description, with state in tmpfs
    KERNEL_OBJECT_HOST_DESCRIPTION = 5,  // a unique open file description, with flags in the object record
    KERNEL_OBJECT_EVENT = 6, // an eventfd, timerfd or epoll description, indexed in KernelSharedEvents
    KERNEL_OBJECT_FIFO_END = 7, // a pipe end's open description, indexed in KernelSharedFifos
    KERNEL_OBJECT_TMPFS_FIFO_END = 8, // a FIFO end with tmpfs inode and name references
    KERNEL_OBJECT_IMAGE = 9, // a program image (core/task/image.h): key[0] and key[1] are its slot and
                             // the slot's generation; a private mapping's pages started as it
    KERNEL_OBJECT_NETLINK = 10, // a netlink socket's open description, indexed in KernelNetlinkShared
    KERNEL_OBJECT_HOST_FIFO_END = 11, // a FIFO end of a marker file in a host directory (core/fs/hostfs.h)
    KERNEL_OBJECT_PTY_END = 12, // a pseudo-terminal end's open description, indexed in KernelPtyArea (core/tty/pty.h)
    KERNEL_OBJECT_DARWIN_SURFACE = 13, // key[0] is the broker's backing hold, key[1] its allocated size
    KERNEL_OBJECT_DARWIN_MEMORY = 14, // the same key for a shareable anonymous Mach mapping
    KERNEL_OBJECT_DARWIN_FILEPORT = 15, // Darwin fileport_makeport/makefd (unix endpoint or broker handle)
    KERNEL_OBJECT_DARWIN_SEMAPHORE = 16, // Darwin cross-process Mach semaphore_t shared backing
    KERNEL_OBJECT_MQUEUE = 17, // a POSIX message queue's open description, indexed in KernelSysvArea.mq_opens
};

typedef struct {
    uint32_t kind; // KERNEL_OBJECT_*
    uint32_t reserved;
    uint64_t key[2];
} KernelObjectKey;

// An open file description the instance shares (KERNEL_OBJECT_HOST_DESCRIPTION): its status flags,
// and for a file that is nothing but what it is and those flags (a device of /dev, a signalfd:
// core/fd/shared_status.h) what it is, from which any process of the instance makes it again.
typedef struct {
    _Atomic uint32_t lock;
    _Atomic uint32_t flags;
    _Atomic uint64_t identity;
    // Where its readers are, for such a file that has a position (/proc/PID/mem): one for the
    // description, as Linux's f_pos, whichever process moves it.
    _Atomic uint64_t position;
} KernelDescriptionStatus;

typedef struct {
    uint32_t kind;       // KERNEL_OBJECT_*; KERNEL_OBJECT_NONE in a free record
    uint32_t generation; // bumped each time the record is used again
    uint32_t holds;      // the first of its holds (index + 1), 0 for none
    union {
        uint32_t next_free; // free or retired list (index + 1)
        uint32_t next_key;  // key bucket while live (index, zero ends the chain)
    };
    uint32_t inflight;   // references owned by queued messages
    uint32_t payload_slot; // 1-based slot in the kind's primary typed pool (0 if none)
    uint32_t aux_slot;     // 1-based slot in a secondary pool (tmpfs description or broker socket)
    uint16_t local_holders; // holders with state that is private to their process
    uint8_t right_installed; // an SCM_RIGHTS receiver has installed this description
    union {
        uint64_t key[2];
        KernelDescriptionStatus status;
    };
} KernelObjectRecord;

typedef struct {
    uint32_t object; // the record's index; 0 in a free hold
    int32_t pid;     // the process that holds it
    uint32_t next;   // the record's next hold, or the next free hold (index + 1)
    uint32_t receipts; // rights dequeued by this process, awaiting installation
    uint8_t opened;    // the process owns this object independently of its receipts
    uint8_t writable_mapping; // at least one view of this tmpfs inode may be writable
    uint8_t local_only;       // this process has private state for the object
    // System V shared memory attaches (core/ipc/sysvipc.h) among this process's mappings of the
    // object: shm_nattch is the sum over its holds. A fork child's hold starts with its parent's;
    // they go with the hold (the last mapping unmapped, an exec, the process's end).
    uint32_t attaches;
} KernelObjectHold;

// In the instance's shared memory (core/instance/instance.h), given zeroed, and formatted by
// kernel_object_table_format, which writes its header alone.
typedef struct {
    _Atomic uint32_t lock;
    uint32_t records_used, holds_used; // never used beyond
    uint32_t free_record, free_hold;   // index + 1
    _Atomic uint32_t retired_descriptions; // index + 1, awaiting tmpfs's release of their backing refs
    uint32_t retired_darwin_backings; // index + 1, awaiting release of a broker hold
    uint32_t key_heads[KERNEL_OBJECTS];
    KernelObjectRecord records[KERNEL_OBJECTS]; // record 0 is never used: index 0 is "none"
    KernelObjectHold holds[KERNEL_OBJECT_HOLDS];
} KernelObjectTable;

// Which of the host process's guest memories map which object: a host
// process that runs several guest processes (refactor/22-single-process.md, section 15) holds an
// object for all of them, and lets go of it once none maps it any more.
typedef struct {
    const GuestMemory *memory;
    KernelObjectId id;
    int writable;
    size_t head, next; // head belongs to the bucket at this slot, next to its entry
} KernelObjectMapping;

// A process's view of the table: which process it is and whose lock words it takes; and, the host
// process's own, which of its memories map which object, under a spin lock.
typedef struct KernelObjects {
    KernelObjectTable *table;
    KernelProcessTable *processes;
    KernelObjectMapping *mappings;
    size_t mapping_count, mapping_capacity, mapping_reserved;
    _Atomic int mappings_lock;
} KernelObjects;

void kernel_object_table_format(KernelObjectTable *table);
void kernel_objects_attach(KernelObjects *view, KernelObjectTable *table, KernelProcessTable *processes);

// The object `key` names, which this process now holds: the one every process finds by that key,
// made when there is none; a new one for an unkeyed kind. 0 with *out, -ENFILE (the table
// is full, as Linux's file table) or -ENOMEM (no hold left).
int kernel_object_get(KernelObjects *view, const KernelObjectKey *key, KernelObjectId *out);
// Resolves a keyed object without adding a hold. Its generation protects against reuse.
KernelObjectId kernel_object_lookup(KernelObjects *view, const KernelObjectKey *key);
// Creates an unkeyed open description with `flags` and `identity`, held by this process. The
// returned state is valid while the process retains that hold.
int kernel_description_status_create(KernelObjects *view, uint32_t flags, uint64_t identity, KernelObjectId *id,
                                     KernelDescriptionStatus **status);
KernelDescriptionStatus *kernel_description_status(KernelObjects *view, KernelObjectId id);
// This process holds `id` no more (nothing when it did not); the object goes once nobody does.
void kernel_object_put(KernelObjects *view, KernelObjectId id);
// Process `pid` (a fork child, before it exists) holds `id` too, or no more (`release`). 0,
// -ESTALE (the object is gone) or -ENOMEM.
int kernel_object_hold(KernelObjects *view, KernelObjectId id, int32_t pid, int release);
int kernel_object_held(KernelObjects *view, KernelObjectId id, int32_t pid);
int kernel_object_live(KernelObjects *view, KernelObjectId id);
// Associates a 1-based subsystem pool slot with `id` (0 clears it) and reads it back safely.
int kernel_object_set_slot(KernelObjects *view, KernelObjectId id, uint32_t slot);
uint32_t kernel_object_slot(KernelObjects *view, KernelObjectId id);
int kernel_object_set_aux_slot(KernelObjects *view, KernelObjectId id, uint32_t slot);
uint32_t kernel_object_aux_slot(KernelObjects *view, KernelObjectId id);
// True when this process holds the description and no other process or queued right can use it.
int kernel_object_exclusive(KernelObjects *view, KernelObjectId id);
int kernel_object_has_writable_mapping(KernelObjects *view, KernelObjectId id);
// Queued references are independent of the sending process. Dequeue takes a receipt under
// the receiver's PID before releasing the queue reference. A process exit releases its receipts.
int kernel_object_inflight_take(KernelObjects *view, KernelObjectId id);
int kernel_object_inflight_drop(KernelObjects *view, KernelObjectId id); // true if retired
int kernel_object_receipt_take(KernelObjects *view, KernelObjectId id);
// Give a Mach memory or surface port its own hold, independently of its mapped views.
int kernel_object_darwin_memory_reference(KernelObjects *view, KernelObjectId id);
int kernel_object_darwin_backing_attach(KernelObjects *view, KernelObjectId id);
int kernel_object_receipt_drop(KernelObjects *view, KernelObjectId id); // true if retired
// Private state can coexist with normal holds only. Queued rights and receipts
// exclude it, as does a completed SCM_RIGHTS installation.
int kernel_object_local_only(KernelObjects *view, KernelObjectId id, int32_t pid, int local);
void kernel_object_right_installed(KernelObjects *view, KernelObjectId id);
// Removes one unheld description's ID from the table, or returns {0, 0}. Only tmpfs calls
// this, under its store lock, before releasing the inode and name held by the ID's record.
KernelObjectId kernel_object_take_retired_description(KernelObjects *view, uint32_t *aux_slot_out);
int64_t kernel_object_take_retired_darwin_backing(KernelObjects *view);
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
// `memory`'s region list goes whole (an execve that replaces it, not through core/mm/mm.h): the
// objects it maps are held no more.
void kernel_objects_forget(GuestMemory *memory);
// Under the MM write lock. A positive reservation is consumed once by
// finish, even on failure. No registry allocation after host replacement.
int kernel_mapping_reserve(const GuestMemory *memory, KernelObjectId id);
void kernel_mapping_finish(const GuestMemory *memory, KernelObjectId id, unsigned permissions,
                           int reserved, int committed);
// Records the access capability of a newly installed shared view.
void kernel_object_mapping_added(const GuestMemory *memory, KernelObjectId id, unsigned permissions);
// Refreshes the mapping's capabilities after an unmap, or drops the process hold when no region names
// it, of `memory` or of another memory of the host process.
void kernel_objects_unlisted(GuestMemory *memory, KernelObjectId id);
// This process's hold of `id` counts `delta` more System V attaches (shmat 1, shmdt -1). Nothing
// when it holds no such object.
void kernel_object_attach(KernelObjects *view, KernelObjectId id, int delta);
// Process `from`'s holds are process `to`'s: what a restore held before it knew the pid the
// snapshot gives the process (core/snapshot/snapshot.c, restore_process_table).
void kernel_objects_rename_holder(KernelObjects *view, int32_t from, int32_t to);
// The System V attaches of `id` in every process (shm_nattch).
uint64_t kernel_object_attaches(KernelObjects *view, KernelObjectId id);

#endif
