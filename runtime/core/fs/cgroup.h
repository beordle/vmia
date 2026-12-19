#ifndef VMIA_CORE_FS_CGROUP_H
#define VMIA_CORE_FS_CGROUP_H

// Control groups, as Linux's kernel/cgroup: the file systems "cgroup" (v1), "cgroup2" and "cpuset"
// (v1 with the cpuset controller and its files unprefixed), one set of hierarchies for the whole
// instance (refactor/43-android-devices.md, "cgroup").
//
// A hierarchy is a tree of cgroups; every thread of the instance is in one cgroup of each
// hierarchy (KernelPidRecord.cgroup, core/instance/process_table.h), its creator's at clone and
// fork, the root's at first. A v1 mount names its controllers (or name=), and mounting the same set
// again is the same hierarchy; a controller is in one v1 hierarchy at most (EBUSY). The v2
// hierarchy is one, with the controllers no v1 hierarchy took. Directories are cgroups: mkdir makes
// one, rmdir takes an empty one away (EBUSY while it has threads or children).
//
// cgroup.procs and tasks (v1), cgroup.procs and cgroup.threads (v2), list the live threads' process
// and thread ids, as the reader's PID namespace sees them, and a write moves a process (all its
// threads) or a thread into the cgroup. The controllers' files hold and show their values as Linux
// checks them; nothing applies them: the host schedules, places and accounts the instance's threads
// (cpu shares and quotas, memory limits, block I/O weights, CPU and memory node masks are kept, not
// enforced). cpuset's cpus and mems follow Linux's rules (a child's within its parent's, none
// emptied under threads, ENOSPC for a move into one without).
//
// Not done: v2 controller files (cgroup.subtree_control is kept, its controllers show no files),
// threaded v2 cgroups, delegation's ancestor check of a v2 move, the eventfd signal at the removal of
// a cgroup with registered events (cgroup.event_control checks a registration and keeps none: no
// event it can ask for happens in the instance), release agents, cgroup namespaces, renames. A
// snapshot of an instance that has a cgroup mounted is refused.

#include "core/instance/instance_limits.h"

#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>

enum {
    KERNEL_CGROUP_NODES = 512,
    KERNEL_CGROUP_NAME = 64,
    KERNEL_CGROUP_VALUES = 32,  // the integers a cgroup's controller files hold
    KERNEL_CGROUP_OWNERS = 256, // files chown'd or chmod'd away from their cgroup's owner
};

typedef struct {
    uint8_t used;
    uint8_t version;        // 1 or 2
    uint8_t noprefix;       // v1: the controllers' files without "controller." ("cpuset" mounts)
    uint8_t clone_children; // v1: the mount's clone_children, its root's cgroup.clone_children
    uint32_t controllers;   // v1: its controllers (1 << KernelCgroupController)
    uint16_t root;          // its root cgroup's node
    char name[32];          // v1: name=
    char release_agent[128];
} KernelCgroupHierarchy;

typedef struct {
    uint16_t hierarchy;  // slot + 1; 0: a free node
    uint16_t parent;     // node + 1; 0 for a hierarchy's root
    uint32_t generation; // a new one each time the node is made: its inode numbers, its open files'
    uint32_t uid, gid, mode;     // the directory's
    uint32_t file_uid, file_gid; // its files': who made it (Linux's cgroup_kn_set_ugid)
    uint32_t subtree_control;    // v2
    uint8_t notify_on_release, clone_children;
    uint64_t cpus, mems; // cpuset
    int64_t values[KERNEL_CGROUP_VALUES];
    char name[KERNEL_CGROUP_NAME];
} KernelCgroupNode;

typedef struct {
    uint16_t node; // + 1; 0: a free entry
    uint16_t file;
    uint32_t generation; // the node's when the entry was made
    uint32_t uid, gid, mode;
} KernelCgroupOwner;

// In the instance's shared memory (core/instance/instance.h). Pointer-free; zeroed is no
// hierarchy. Transient: a snapshot does not record it.
typedef struct KernelCgroups {
    _Atomic uint32_t lock;
    uint32_t last_generation;
    KernelCgroupHierarchy hierarchies[KERNEL_CGROUP_HIERARCHIES];
    KernelCgroupNode nodes[KERNEL_CGROUP_NODES];
    KernelCgroupOwner owners[KERNEL_CGROUP_OWNERS];
} KernelCgroups;

struct KernelFsType;
extern const struct KernelFsType kernel_cgroup_fs_type, kernel_cgroup2_fs_type, kernel_cpuset_fs_type;

struct Instance;
// /proc/PID/cgroup of a thread whose cgroups are `cgroup` (KernelPidRecord.cgroup), as Linux's
// proc_cgroup_show: "ID:CONTROLLERS:PATH" for each v1 hierarchy, the newest first (its ID its slot +
// 1, CONTROLLERS its controllers and name=), then "0::PATH" for the v2 one once it is mounted.
// NULL without memory; *length its bytes.
char *kernel_cgroup_proc_show(struct Instance *instance, const uint16_t cgroup[KERNEL_CGROUP_HIERARCHIES],
                              size_t *length);
// /proc/cgroups: each controller, its v1 hierarchy's ID (0: none), how many cgroups that one has
// (the v2 hierarchy's for a controller no v1 one took), and 1 for enabled.
char *kernel_cgroup_proc_list(struct Instance *instance, size_t *length);
// The CPUs thread `tid` may run on, as its cpuset says (Linux's cpuset_cpus_allowed): its cpuset's
// cpus in the v1 hierarchy with the cpuset controller, every online CPU without one.
// sched_setaffinity's mask is cut down to them (EINVAL when nothing is left), and what
// sched_getaffinity shows is the asked mask within them, or all of them when the two do not meet:
// as Linux keeps the asked mask (user_cpus_ptr) across a move to another cpuset or a change of
// its cpus (core/sys_misc.c).
uint64_t kernel_cgroup_cpus_allowed(struct Instance *instance, int32_t tid);

#endif
