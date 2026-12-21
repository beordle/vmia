// Supplementary group lists in the instance's shared memory (group_lists.h).

#include "core/task/group_lists.h"
#include "core/linux_errno.h"

#include <string.h>

static KernelGroupList *list_of(KernelGroupLists *lists, uint32_t handle) {
    return handle && handle <= KERNEL_GROUP_LISTS && lists->lists[handle - 1].count ? &lists->lists[handle - 1] : NULL;
}

const uint32_t *kernel_group_lists_get(const KernelGroupLists *lists, uint32_t handle, uint32_t count) {
    if (!handle || handle > KERNEL_GROUP_LISTS) return NULL;
    const KernelGroupList *list = &lists->lists[handle - 1];
    if (!count || list->count != count || list->offset > KERNEL_GROUP_WORDS || count > KERNEL_GROUP_WORDS - list->offset)
        return NULL;
    return &lists->words[list->offset];
}

void kernel_group_lists_retain(KernelGroupLists *lists, uint32_t handle) {
    KernelGroupList *list = list_of(lists, handle);
    if (list) ++list->references;
}

void kernel_group_lists_release(KernelGroupLists *lists, uint32_t handle) {
    KernelGroupList *list = list_of(lists, handle);
    if (!list || --list->references) return;
    // Out of the order of `words`, then free.
    uint32_t *link = &lists->first;
    for (unsigned steps = 0; *link && *link != handle && steps < KERNEL_GROUP_LISTS; ++steps)
        link = &lists->lists[*link - 1].next;
    if (*link == handle) *link = list->next;
    *list = (KernelGroupList){0};
}

int kernel_group_lists_add(KernelGroupLists *lists, const uint32_t *groups, uint32_t count, uint32_t *handle) {
    if (!count || count > KERNEL_GROUP_WORDS) return -LINUX_ENOMEM;
    // The same list already made: share it.
    uint32_t free_handle = 0;
    for (uint32_t index = 0; index < KERNEL_GROUP_LISTS; ++index) {
        KernelGroupList *list = &lists->lists[index];
        if (!list->count) {
            if (!free_handle) free_handle = index + 1;
            continue;
        }
        const uint32_t *words = kernel_group_lists_get(lists, index + 1, count);
        if (words && !memcmp(words, groups, (size_t)count * sizeof(*groups))) {
            ++list->references;
            *handle = index + 1;
            return 0;
        }
    }
    if (!free_handle) return -LINUX_ENOMEM;
    // The first gap of `count` words, walking the lists in the order of their words.
    uint32_t start = 0, *link = &lists->first;
    int found = 0;
    for (unsigned steps = 0; !found && steps <= KERNEL_GROUP_LISTS; ++steps) {
        const KernelGroupList *next = *link ? &lists->lists[*link - 1] : NULL;
        uint32_t end = next ? next->offset : KERNEL_GROUP_WORDS;
        if (end >= start && end - start >= count) {
            found = 1;
            break;
        }
        if (!next) break;
        start = next->offset + next->count;
        link = &lists->lists[*link - 1].next;
    }
    if (!found || start > KERNEL_GROUP_WORDS || KERNEL_GROUP_WORDS - start < count) return -LINUX_ENOMEM;
    memcpy(&lists->words[start], groups, (size_t)count * sizeof(*groups));
    lists->lists[free_handle - 1] = (KernelGroupList){.count = count, .offset = start, .references = 1, .next = *link};
    *link = free_handle;
    *handle = free_handle;
    return 0;
}
