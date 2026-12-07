// Memory a system call holds while it may sleep (call_memory.h).

#include "core/task/call_memory.h"
#include "core/task/task.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

static KernelCallBlock *header(void *block) { return (KernelCallBlock *)block - 1; }

static void unlink_block(KernelCallBlock *head) {
    if (!head->link) return;
    *head->link = head->next;
    if (head->next) head->next->link = head->link;
}

static void link_block(KernelCallBlock *head, KernelCallBlock **link) {
    head->link = link;
    head->next = link ? *link : NULL;
    if (head->next) head->next->link = &head->next;
    if (link) *link = head;
}

void *kernel_call_alloc(size_t size) {
    if (size > SIZE_MAX - sizeof(KernelCallBlock)) return NULL;
    KernelCallBlock *head = malloc(sizeof(*head) + size);
    if (!head) return NULL;
    KernelTask *task = kernel_current;
    link_block(head, task ? &task->call_memory : NULL);
    return head + 1;
}

void *kernel_call_calloc(size_t count, size_t size) {
    if (size && count > SIZE_MAX / size) return NULL;
    void *block = kernel_call_alloc(count * size);
    if (block) memset(block, 0, count * size);
    return block;
}

void *kernel_call_realloc(void *block, size_t size) {
    if (!block) return kernel_call_alloc(size);
    if (size > SIZE_MAX - sizeof(KernelCallBlock)) return NULL;
    KernelCallBlock *head = header(block);
    KernelCallBlock **link = head->link;
    // Out of the list while realloc may move it: nothing may point into the old block after.
    unlink_block(head);
    KernelCallBlock *moved = realloc(head, sizeof(*head) + size);
    if (!moved) {
        link_block(head, link);
        return NULL;
    }
    link_block(moved, link);
    return moved + 1;
}

void kernel_call_free(void *block) {
    if (!block) return;
    KernelCallBlock *head = header(block);
    unlink_block(head);
    free(head);
}

void kernel_call_memory_release(KernelTask *task) {
    while (task->call_memory) {
        KernelCallBlock *head = task->call_memory;
        unlink_block(head);
        free(head);
    }
}
