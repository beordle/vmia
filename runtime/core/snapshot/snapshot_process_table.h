#ifndef ELF_RUNTIME_CORE_SNAPSHOT_PROCESS_TABLE_H
#define ELF_RUNTIME_CORE_SNAPSHOT_PROCESS_TABLE_H

// The PROCESS_TABLE section of a snapshot (refactor/11-snapshot.md, "进程表和身份"): what the
// instance's process table (core/instance/process_table.h) holds, written field by field, which a restore
// makes into the table of the restoring build, whatever that build's memory layout is.
//
// Version 1:
//   u32 standard uid, u32 standard gid, u32 flags (KERNEL_PID_TABLE_*), i32 the last id handed out
//   u32 count, then that many terminals, each a nested record: u32 id, i32 sid, i32 foreground
//   u32 count, then that many processes and threads, each a nested record:
//     i32 id, tgid, parent, pgid, sid; u32 terminal; u8 state, kind, exit signal, flags (KERNEL_PID_*);
//     i32 status; u64 user ns, system ns, start ns, robust list head; string comm;
//     credentials: u32 uid, euid, suid, fsuid, gid, egid, sgid, fsgid; u64 inheritable, permitted,
//     effective, bounding and ambient capabilities; u32 securebits; u8 no_new_privs; u32 ngroups,
//     then the groups (u32 each);
//     the program others see (KernelPidProgram): string exe, u32 size, then the cmdline bytes
// Nested records grow at their end (snapshot_open_record). Host identities are never written: the
// restoring worker gives each process and thread its own (kernel_ptable_set_host); nor the wake-up
// counters, nor KERNEL_PID_HOST_GONE, which are about the host the table lived on.
// Version 2 adds each task's user namespace ID at the end of its record and an
// ordered table of namespaces after the process records. Each namespace has an
// ID, parent, canonical owner/group, depth, reference count, creation and setgroups
// flags, and its UID and GID extents. Version 0 and 1 tasks start in the initial namespace.
// Version 4 adds the hostname, and with it the first parts of a personality (KernelPtablePart).
// Version 9 appends oom_score_adj and its unprivileged floor to each record,
// each encoded as u16(value + 1000). Older records start at zero.
// Resident bytes belong to the current mappings and are recomputed on demand.
//
// Version 0 was the table's memory as it was (KernelPidTable with its magic, version and size),
// which two builds laid out differently: table version 2, with 104-byte records and no credentials
// (from c5f142a until 0289191), and table version 3, with 320-byte records and credentials (from
// 0289191). Both layouts are written down here as they were and read into this build's table.
//
// Upgrades. What an older form lacks gets what a fresh process would get on the restoring worker:
// a table version 2 record has no credentials, so each process and thread starts with the
// identity this worker's --user gives a first process, root by default
// (kernel_cred_initial); and the table has no standard user or set-ID setting, so it takes this
// worker's (kernel_identity).

#include "core/instance/process_table.h"
#include "core/snapshot/snapshot.h"

// Version 9 appends the
// processes' oom_score_adj; version 10 their personality (personality(2)).
// Version 10 appends each record's scheduling (KernelPidRecord.sched: CPU affinity, I/O priority,
// policy, real-time priority, SCHED_RESET_ON_FORK, nice) and personality, written only by a table
// where some thread's differs from the default, so that a worker of version 9 still restores the
// others.
// Version 11 appends each user namespace's max_user_namespaces, the initial one's first, written
// only by a table where one was written.
// Version 12 appends each record's parent death signal (KernelPidRecord.pdeath_signal), written only
// by a table where a thread has one.
// Version 13 appends each record's resource limits (a mask of those it set or inherited, then each
// one's soft and hard) and the table's RLIMIT_NOFILE: u8 whether the instance was given one
// (KernelPidTable.nofile_given), then u64 soft and hard (KernelPidTable.nofile; both 0 where not
// given, and {0, 0} where given is that limit), written only by a table where a process set or
// inherited a limit of its own (KernelPidRecord.rlimits_set). An older table has none: a process
// restored from it has the restoring worker's (refactor/11-snapshot.md).
enum { SNAPSHOT_PROCESS_TABLE_VERSION = 13 };

// The state that a personality (core/personality.h) keeps beside the table lies in these places of the
// format, in this order in a record and in the table. Core knows of each what it is when there is
// none: zero bytes, which core writes without a codec and then requires.
typedef enum {
    KERNEL_PTABLE_PART_LOGIN,       // a record's, from version 4: a string
    KERNEL_PTABLE_PART_RESPONSIBLE, // from version 6: 12 bytes
    KERNEL_PTABLE_PART_PROGRAM,     // from version 7: 43 bytes
    KERNEL_PTABLE_PART_PLATFORM,    // from version 7, optional before 9: 4 bytes
    KERNEL_PTABLE_RECORD_PARTS,
    KERNEL_PTABLE_PART_BOOT = KERNEL_PTABLE_RECORD_PARTS, // the table's, from version 4: 16 bytes
    KERNEL_PTABLE_PART_PATH,        // from version 5: a string
    KERNEL_PTABLE_PART_INIT,        // from version 7: 24 bytes
    KERNEL_PTABLE_PART_POLICIES,    // from version 7: KERNEL_PTABLE_POLICIES_BYTES, and what they count
    KERNEL_PTABLE_PART_CONTAINERS,  // from version 8: a u32 count, and as many
} KernelPtablePart;

enum { KERNEL_PTABLE_POLICIES_BYTES = 363520 };

typedef struct KernelPtableSnapshot {
    size_t area_size; // of the memory at KernelPidTable.personality_area; zeroed is empty
    uint32_t (*version)(const KernelPidTable *table); // the oldest that holds it all; 0 for nothing to hold
    void (*put)(SnapshotWriter *out, KernelPtablePart part, const KernelPidTable *table, const KernelPidRecord *record);
    // `record`: in `table` already; NULL for a part of the table's. 0 or a negative errno.
    int (*get)(SnapshotReader *in, uint32_t version, KernelPtablePart part, KernelPidTable *table,
               KernelPidRecord *record);
} KernelPtableSnapshot;

// `codec` below is the worker's personality's (KernelSnapshotPersonality.table), or NULL; it is used
// where the table has an area.

// Tables that have never held a user namespace can still be read by a version 1 worker.
uint32_t kernel_snapshot_process_table_version(const KernelPidTable *table, const KernelPtableSnapshot *codec);
// Writes the payload of a PROCESS_TABLE section of kernel_snapshot_process_table_version().
void kernel_snapshot_put_process_table(SnapshotWriter *out, const KernelPidTable *table,
                                       const KernelPtableSnapshot *codec);

// Reads a payload of version `version` (at most SNAPSHOT_PROCESS_TABLE_VERSION) into `table`,
// which kernel_ptable_format made empty. 0, or a negative errno with *why saying what is wrong.
int kernel_snapshot_get_process_table(SnapshotReader *in, uint32_t version, KernelPidTable *table,
                                      const KernelPtableSnapshot *codec, const char **why);

// An empty table to read one into, with an area where `like`, the table of this worker's instance,
// has one: NULL without memory; free() frees it. And its contents into `table`, which is `like` and
// still empty.
KernelPidTable *kernel_snapshot_process_table_new(const KernelPidTable *like, const KernelPtableSnapshot *codec);
void kernel_snapshot_process_table_take(KernelPidTable *table, const KernelPidTable *from,
                                        const KernelPtableSnapshot *codec);

#endif
