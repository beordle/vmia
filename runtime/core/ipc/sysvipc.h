#ifndef ELF_RUNTIME_CORE_SYSVIPC_H
#define ELF_RUNTIME_CORE_SYSVIPC_H

// System V IPC: message queues, semaphore sets and shared memory segments, as objects of the
// instance (refactor/28-sysv-ipc.md). Every process of an instance sees the same ones: their
// records are in the memory all of them map (KernelInstanceShared.sysv), under one lock word
// (kernel_ptable_lock_word: a holder that died does not wedge the instance), and a process that
// sleeps for one (msgsnd, msgrcv, semop) sleeps on a wake point of the instance (core/event/wake.h),
// which any process wakes. A segment's bytes are an unnamed file of the instance's tmpfs, which a
// process maps as it maps any tmpfs file; how many attach it is the instance's object table's
// (KernelObjectHold.attaches). A process without an instance's shared memory keeps records of its
// own.
//
// The records hold no pointers and zeroed records are empty: formatting writes the headers only.

#include "core/event/wake.h"
#include "core/guest.h"
#include "core/instance/slot_pool.h"
#include "core/types.h"

#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>

struct Instance;
struct KernelTask;
struct SnapshotWriter;
struct SnapshotReader;
struct GuestMemory;

#include "core/instance/instance_limits.h"

#ifndef HOST_SYSV_MSGMNI
#define HOST_SYSV_MSGMNI 32000
#endif
#ifndef HOST_SYSV_SEMMNI
#define HOST_SYSV_SEMMNI 32000
#endif
#ifndef HOST_SYSV_SHMMNI
#define HOST_SYSV_SHMMNI 4096
#endif
#ifndef HOST_SYSV_SEMS
#define HOST_SYSV_SEMS (1 << 19)
#endif
#ifndef HOST_SYSV_UNDO_VALUES
#define HOST_SYSV_UNDO_VALUES 65536
#endif
#ifndef HOST_SYSV_UNDOS
#define HOST_SYSV_UNDOS 4096
#endif
#ifndef HOST_SYSV_MESSAGES
#define HOST_SYSV_MESSAGES 65536
#endif
#ifndef HOST_SYSV_UNITS
#define HOST_SYSV_UNITS 65536
#endif
#ifndef HOST_SYSV_WAITERS
#define HOST_SYSV_WAITERS 1024
#endif
#ifndef HOST_SYSV_WAKES
#define HOST_SYSV_WAKES 256
#endif

enum {
    // Linux's defaults (include/uapi/linux/{msg,sem,shm}.h): what IPC_INFO reports, and, but for
    // the pools below, what is enforced.
    KERNEL_SYSV_MSGMNI = HOST_SYSV_MSGMNI,  // queues
    KERNEL_SYSV_MSGMAX = 8192,   // bytes in one message
    KERNEL_SYSV_MSGMNB = 16384,  // a queue's default capacity in bytes (msg_qbytes)
    KERNEL_SYSV_SEMMNI = HOST_SYSV_SEMMNI,  // semaphore sets
    KERNEL_SYSV_SEMMSL = 32000,  // semaphores in a set
    KERNEL_SYSV_SEMOPM = 500,    // operations in one semop
    KERNEL_SYSV_SEMVMX = 32767,  // a semaphore's largest value
    KERNEL_SYSV_SEMAEM = 32767,  // the largest adjustment SEM_UNDO keeps
    KERNEL_SYSV_SHMMNI = HOST_SYSV_SHMMNI,   // segments
    // The pools: what this implementation holds at once, below Linux's limits. Beyond, semget
    // fails with ENOSPC, semop with SEM_UNDO with ENOMEM, and msgsnd waits as for a full queue.
    KERNEL_SYSV_SEMS = HOST_SYSV_SEMS,      // semaphores of every set (LTP's semget05 fills SEMMNI sets of 10)
    KERNEL_SYSV_UNDO_VALUES = HOST_SYSV_UNDO_VALUES, // SEM_UNDO adjustments of every (set, process)
    KERNEL_SYSV_UNDOS = HOST_SYSV_UNDOS,        // (set, process) pairs with SEM_UNDO adjustments
    KERNEL_SYSV_MESSAGES = HOST_SYSV_MESSAGES,    // messages on every queue
    KERNEL_SYSV_UNIT = 64,           // message bytes are kept in units of this many
    KERNEL_SYSV_UNITS = HOST_SYSV_UNITS,       // 4 MiB of message bytes
    KERNEL_SYSV_WAITERS = HOST_SYSV_WAITERS,      // semop sleepers counted for GETNCNT and GETZCNT
    KERNEL_SYSV_WAKES = HOST_SYSV_WAKES,         // wake points, shared by the objects whose index they hash
    KERNEL_SYSV_MAGIC = 0x56535953,  // "SYSV"
    KERNEL_SYSV_VERSION = 2, // 2: POSIX message queues
};

// Linux's 64-bit layouts, the same for x86-64 and aarch64 (struct ipc64_perm, msqid64_ds,
// semid64_ds, shmid64_ds).
typedef struct {
    int32_t key;
    uint32_t uid, gid, cuid, cgid;
    uint32_t mode;
    uint16_t seq;
    uint16_t pad;
    uint64_t unused[2];
} LinuxIpcPerm;

typedef struct {
    LinuxIpcPerm msg_perm;
    int64_t msg_stime, msg_rtime, msg_ctime;
    uint64_t msg_cbytes, msg_qnum, msg_qbytes;
    int32_t msg_lspid, msg_lrpid;
    uint64_t unused[2];
} LinuxMsqidDs;

typedef struct {
    LinuxIpcPerm sem_perm;
    int64_t sem_otime, sem_ctime;
    uint64_t sem_nsems;
    uint64_t unused[2];
} LinuxSemidDs;

typedef struct {
    LinuxIpcPerm shm_perm;
    uint64_t shm_segsz;
    int64_t shm_atime, shm_dtime, shm_ctime;
    int32_t shm_cpid, shm_lpid;
    uint64_t shm_nattch;
    uint64_t unused[2];
} LinuxShmidDs;

// A buddy allocator over `units` units (a power of two): blocks of 2^order units, each free one on
// its order's list. Its metadata is in the caller's arrays, one entry per unit, which zeroed say
// nothing: kernel_sysv_buddy_format puts the whole range on the list of the largest order.
enum { KERNEL_SYSV_BUDDY_ORDERS = 20 }; // up to 2^19 units
typedef struct {
    uint32_t units;
    uint32_t heads[KERNEL_SYSV_BUDDY_ORDERS]; // first free block of each order (index + 1)
} KernelSysvBuddy;
typedef struct {
    uint32_t next, prev; // a free block's neighbours on its list (index + 1)
    uint8_t order;       // of the block that starts here
    uint8_t free;
    uint16_t reserved;
} KernelSysvBuddyUnit;

void kernel_sysv_buddy_format(KernelSysvBuddy *buddy, KernelSysvBuddyUnit *unit, uint32_t units);
// The first unit of a block of at least `count` units, or -1 when there is none.
int64_t kernel_sysv_buddy_alloc(KernelSysvBuddy *buddy, KernelSysvBuddyUnit *unit, uint32_t count);
void kernel_sysv_buddy_free(KernelSysvBuddy *buddy, KernelSysvBuddyUnit *unit, uint32_t first, uint32_t count);

// The records. Free when `used` is 0. A record's `seq` is the sequence number in its id
// (kernel_sysv_id), which changes each time the record is used again.
typedef struct {
    uint8_t used;
    uint8_t reserved[3];
    LinuxMsqidDs ds;
    uint32_t first, last; // its messages, oldest first (index + 1 in KernelSysvArea.messages)
} KernelSysvQueue;

typedef struct {
    uint8_t used;
    uint8_t reserved[3];
    uint32_t base;  // its semaphores in KernelSysvArea.sems
    uint32_t undos; // its SEM_UNDO records (index + 1 in KernelSysvArea.undos)
    LinuxSemidDs ds;
} KernelSysvSet;

typedef struct {
    uint8_t used;      // a record still being made has no identity yet, and is found by nothing
    uint8_t destroyed; // IPC_RMID came while it was attached (SHM_DEST): it goes with its last attach
    uint8_t held;      // the record holds its node (until IPC_RMID); after, the attaches' mappings do
    uint8_t reserved;
    uint32_t mount;    // the tmpfs store mount its node is in
    uint64_t node;     // its node's inode number
    uint64_t identity; // what a mapping of the node names (KernelFileOps.memory_object's inode)
    LinuxShmidDs ds;   // shm_nattch is the object table's
} KernelSysvSegment;

typedef struct {
    int32_t val, pid; // its value, and the last process that changed it (sempid)
} KernelSysvSem;

typedef struct {
    uint32_t next;    // the next message of its queue, or the next free one (index + 1)
    uint32_t first;   // its first unit (index + 1 in KernelSysvArea.units), 0 for an empty one
    int64_t type;
    uint32_t size;
    uint32_t reserved;
} KernelSysvMessage;

typedef struct {
    uint32_t set;   // the set (index + 1), 0 in a free record
    uint32_t next;  // the set's next record, or the next free one (index + 1)
    int32_t pid;
    uint32_t base;  // its adjustments in KernelSysvArea.undo_values, one per semaphore of the set
    uint16_t seq;   // the set's when made
    uint16_t reserved;
} KernelSysvUndo;

typedef struct {
    uint32_t set;  // the set (index + 1) whose semaphore a semop sleeps for; 0 in a free record
    uint16_t sem;
    uint8_t zero;  // for it to be zero (GETZCNT), else for it to grow (GETNCNT)
    uint8_t reserved;
    int32_t pid;
} KernelSysvWaiter;

// POSIX message queues (core/ipc/mqueue.h, refactor/28-sysv-ipc.md section 9): the instance's
// queues, by name, and their open file descriptions, which every process holding one shares
// (fork, SCM_RIGHTS, exec), each the record of its object (KERNEL_OBJECT_MQUEUE). A queue goes once
// its name is gone and no description names it; a description once no process holds its object.
enum {
    KERNEL_MQ_QUEUES = 256,  // Linux's default queues_max (fs.mqueue.queues_max)
    KERNEL_MQ_OPENS = 1024,  // open descriptions of every queue
    KERNEL_MQ_NAME = 255,    // NAME_MAX
    KERNEL_MQ_COOKIE = 32,   // NOTIFY_COOKIE_LEN: SIGEV_THREAD's message
    // fs.mqueue's settings, Linux's defaults (/proc/sys/fs/mqueue shows them; read only).
    KERNEL_MQ_MSG_MAX = 10, KERNEL_MQ_MSGSIZE_MAX = 8192,
    KERNEL_MQ_MSG_DEFAULT = 10, KERNEL_MQ_MSGSIZE_DEFAULT = 8192,
};

typedef struct {
    uint8_t unlinked;    // mq_unlink: it goes with its last open description
    uint8_t notify;      // a process is registered (mq_notify): notify_pid
    uint8_t notify_kind; // its SIGEV_*, kept after it goes (the status line's NOTIFY)
    uint8_t reserved0;
    uint16_t seq;        // changes each time the record is used again
    uint16_t reserved1;
    uint32_t mode, uid, gid; // its permissions and owner
    uint32_t user;       // the real uid of its creator, whose RLIMIT_MSGQUEUE its size counts against
    uint32_t opens;      // open descriptions that name it
    uint32_t receivers;  // receivers asleep on it: a message for them notifies no one
    uint32_t first;      // its messages (index + 1 in KernelSysvArea.messages), whose type is the
                         // priority: highest first, oldest first within one
    int64_t maxmsg, msgsize, curmsgs;
    uint64_t bytes;      // of its messages (QSIZE)
    int32_t notify_pid;  // the registered process (canonical), with `notify`
    uint32_t notify_signo;
    uint64_t notify_value;
    uint64_t ino;        // its inode number
    KernelObjectId notify_socket; // SIGEV_THREAD: the netlink socket the cookie goes to, held by an
                                  // in-flight reference (core/instance/object.h)
    unsigned char cookie[KERNEL_MQ_COOKIE];
    int64_t atime, mtime, ctime; // realtime nanoseconds
    char name[KERNEL_MQ_NAME + 1];
} KernelMqQueue;

typedef struct {
    KernelObjectId id; // its object; {0, 0} in a free record
    uint32_t queue;    // index + 1
    uint16_t seq;      // the queue's when opened
    uint16_t reserved;
    uint32_t flags;    // its status flags (the access mode, O_NONBLOCK)
    uint32_t reserved2;
    uint64_t position; // read(2) of the queue's status line
} KernelMqOpen;

typedef struct {
    uint32_t magic, version, size, reserved;
    _Atomic uint32_t lock;
    uint16_t queue_seq, set_seq, segment_seq; // the next sequence number of each kind
    uint16_t reserved2;
    uint32_t queues_used, sets_used, segments_used;      // records above these were never used
    uint32_t queues_in_use, sets_in_use, segments_in_use; // records in use now
    uint32_t sems_in_use;     // semaphores of the sets in use (SEM_INFO's semaem)
    uint32_t messages_in_use; // MSG_INFO's msgmap
    uint64_t message_bytes;   // MSG_INFO's msgtql
    uint32_t free_message, messages_used; // free list, and never used above
    uint32_t free_unit, units_used;
    uint32_t free_undo, undos_used;
    KernelSysvBuddy sem_buddy, undo_buddy;
    // Which records are in use, for the lowest free one (Linux's idr_alloc).
    uint64_t queue_bits[(KERNEL_SYSV_MSGMNI + 63) / 64];
    uint64_t set_bits[(KERNEL_SYSV_SEMMNI + 63) / 64];
    uint64_t segment_bits[(KERNEL_SYSV_SHMMNI + 63) / 64];
    KernelWakePoint wakes[KERNEL_SYSV_WAKES];
    KernelSysvWaiter waiters[KERNEL_SYSV_WAITERS];
    KernelSysvQueue queues[KERNEL_SYSV_MSGMNI];
    KernelSysvSet sets[KERNEL_SYSV_SEMMNI];
    KernelSysvSegment segments[KERNEL_SYSV_SHMMNI];
    KernelSysvMessage messages[KERNEL_SYSV_MESSAGES];
    uint32_t unit_next[KERNEL_SYSV_UNITS]; // a message's next unit, or the next free one (index + 1)
    unsigned char units[KERNEL_SYSV_UNITS][KERNEL_SYSV_UNIT];
    KernelSysvUndo undos[KERNEL_SYSV_UNDOS];
    KernelSysvSem sems[KERNEL_SYSV_SEMS];
    KernelSysvBuddyUnit sem_units[KERNEL_SYSV_SEMS];
    int16_t undo_values[KERNEL_SYSV_UNDO_VALUES];
    KernelSysvBuddyUnit undo_units[KERNEL_SYSV_UNDO_VALUES];
    uint16_t mq_seq; // the next queue's
    uint16_t reserved3;
    uint32_t reserved4;
    KERNEL_SLOT_POOL_STORAGE(mq_queue_pool, KERNEL_MQ_QUEUES);
    KERNEL_SLOT_POOL_STORAGE(mq_open_pool, KERNEL_MQ_OPENS);
    KernelMqQueue mq_queues[KERNEL_MQ_QUEUES];
    KernelMqOpen mq_opens[KERNEL_MQ_OPENS];
} KernelSysvArea;

void kernel_sysv_format(KernelSysvArea *area);
// 0 when `area` is one kernel_sysv_format made, else -LINUX_EINVAL.
int kernel_sysv_check(const KernelSysvArea *area);

// Linux's ids: the record's index and its sequence number (ipc_buildid, IPCMNI_SHIFT 15).
static inline int32_t kernel_sysv_id(uint32_t index, uint16_t seq) {
    return (int32_t)(((uint32_t)(seq & 0xffff) << 15) + index);
}

// The System V IPC system calls of `task`'s process, by the aarch64 numbers less 186 (msgget 0 ...
// shmdt 11; core/syscall.c maps x86-64's onto them). `memory` is the guest's; shmat and shmdt map
// through `map` (HostMem.map_file) and `unmap` (munmap of the range). The result, or a negative
// Linux errno.
enum {
    KERNEL_SYSV_MSGGET, KERNEL_SYSV_MSGCTL, KERNEL_SYSV_MSGRCV, KERNEL_SYSV_MSGSND,
    KERNEL_SYSV_SEMGET, KERNEL_SYSV_SEMCTL, KERNEL_SYSV_SEMTIMEDOP, KERNEL_SYSV_SEMOP,
    KERNEL_SYSV_SHMGET, KERNEL_SYSV_SHMCTL, KERNEL_SYSV_SHMAT, KERNEL_SYSV_SHMDT,
};
struct GuestFdResource;
typedef struct {
    int64_t (*map)(void *context, const struct GuestFdResource *file, const uint64_t args[6]);
    int64_t (*unmap)(void *context, uint64_t address, uint64_t size);
    void *context;
} KernelSysvMapper;
int64_t kernel_sysv_call(struct KernelTask *task, const struct GuestMemory *memory, const KernelSysvMapper *mapper,
                         unsigned operation, const uint64_t args[5]);

// Opens the tmpfs backing resource of a System V shared memory segment by `id` (for in-host
// services such as the X11 MIT-SHM server). Returns 0 on success, else negative Linux errno.
int kernel_sysv_shm_open_resource(struct Instance *instance, int32_t id, int writable,
                                  struct GuestFdResource *out_file, size_t *out_size);

// /proc/sysvipc/msg, sem and shm (kind 0, 1, 2): every object, as Linux lists them. A string of
// *length bytes the caller frees, or NULL.
char *kernel_sysv_render_proc(struct Instance *instance, unsigned kind, size_t *length);

// Process `pid` of `instance` is ending (its exit, or its death as reported): its SEM_UNDO
// adjustments are applied and its semop sleeps are forgotten, before its parent can wait for it,
// as Linux's exit_sem does.
void kernel_sysv_process_exit(struct Instance *instance, int32_t pid);

// ---- Snapshots ------------------------------------------------------------------------------------
//
// The records of the instance (SNAPSHOT_SYSV_IPC): queues and their messages, sets with their
// values and SEM_UNDO records, and segments by their tmpfs node, whose bytes the tmpfs section
// saves (kernel_sysv_segment_nodes). A restore comes after the tmpfs's, into an instance without
// records.
// Writes nothing when there is no record.
int kernel_sysv_snapshot_save(struct Instance *instance, struct SnapshotWriter *out);
int kernel_sysv_snapshot_restore(struct Instance *instance, struct SnapshotReader *in);
// A version 0 section (the macOS worker's before these records): its sets and segments, at their
// ids, the segments' bytes into new tmpfs nodes; and its attaches, which its memory's
// REGION_SYSV_SHM regions then map (kernel_sysv_snapshot_legacy_source: the segment's object, and
// the offset in it of the region's start).
int kernel_sysv_snapshot_restore_legacy(struct Instance *instance, const GuestMemory *memory,
                                        struct SnapshotReader *in);
struct MmSource;
int kernel_sysv_snapshot_legacy_source(struct Instance *instance, const GuestRegion *region, struct MmSource *source,
                                       uint64_t *offset);
void kernel_sysv_snapshot_legacy_attached(struct Instance *instance, const GuestRegion *region);
// A restored process's memory is back: each region that maps a segment from its start is an attach
// of this process again (shm_nattch, KernelObjectHold.attaches).
void kernel_sysv_snapshot_attached(struct Instance *instance, const GuestMemory *memory);

#endif
