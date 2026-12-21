#ifndef ELF_RUNTIME_CORE_GROUP_LISTS_H
#define ELF_RUNTIME_CORE_GROUP_LISTS_H

// The supplementary group lists too long to sit in a thread's credentials (core/task/cred.h):
// Linux's struct group_info, kept in the instance's process table (core/instance/process_table.h,
// KernelPidTable.group_lists) so that every host process of the instance reads the same list
// (refactor/15-credentials.md, section 29).
//
// A list is immutable once made and is named by a handle (its descriptor's index + 1). Its
// references are the process table's records whose credentials name it, and, for the moment between
// making it and committing it, the thread that made it: a record that takes credentials naming a
// list retains it, one that drops them releases it, and the last release frees it. A thread reads
// its own list without the table's lock: its record holds it, and nothing else writes a list's
// words while it is held. Every other operation runs under the table's lock.
//
// Zeroed is empty. Fixed-size and without pointers, as the table is.

#include <stddef.h>
#include <stdint.h>

#include "core/instance/instance_limits.h"

#ifndef HOST_GROUP_LISTS
#define HOST_GROUP_LISTS 1024
#endif
#ifndef HOST_GROUP_WORDS
#define HOST_GROUP_WORDS (1u << 20) // 4 MiB: sixteen lists of NGROUPS_MAX
#endif

enum {
    KERNEL_GROUP_LISTS = HOST_GROUP_LISTS, // lists of the whole instance
    KERNEL_GROUP_WORDS = HOST_GROUP_WORDS, // their groups, all together
};

typedef struct {
    uint32_t count;      // groups; 0 in a free descriptor
    uint32_t offset;     // where they start in `words`
    uint32_t references; // records (and makers) holding it
    uint32_t next;       // the list after it in `words`, by handle; 0 for none
} KernelGroupList;

typedef struct KernelGroupLists {
    uint32_t first; // the list lowest in `words`, by handle; 0 for none
    uint32_t reserved;
    KernelGroupList lists[KERNEL_GROUP_LISTS];
    uint32_t words[KERNEL_GROUP_WORDS];
} KernelGroupLists;

// A list of `count` groups (sorted, more than none): a new one, or one equal to it already made,
// retained. 0 with *handle (one reference for the caller), or -LINUX_ENOMEM when no descriptor or
// no room is left (Linux's groups_alloc failing).
int kernel_group_lists_add(KernelGroupLists *lists, const uint32_t *groups, uint32_t count, uint32_t *handle);
void kernel_group_lists_retain(KernelGroupLists *lists, uint32_t handle);
void kernel_group_lists_release(KernelGroupLists *lists, uint32_t handle);
// The groups of list `handle` when it has `count` of them; NULL for a handle that names no such list.
const uint32_t *kernel_group_lists_get(const KernelGroupLists *lists, uint32_t handle, uint32_t count);

#endif
