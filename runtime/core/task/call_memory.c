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
    KernelCallBlock *head = task->call_memory;
    task->call_memory = NULL;
    while (head) {
        KernelCallBlock *next = head->next;
        free(head);
        head = next;
    }
    free(task->transfer_buffer);
    task->transfer_buffer = NULL;
    task->transfer_capacity = 0;
    task->transfer_busy = 0;
}

KernelTransfer kernel_transfer_take(size_t size) {
    KernelTask *task = kernel_current;
    if (task && !task->transfer_busy && size <= KERNEL_TRANSFER_KEPT) {
        if (task->transfer_capacity < size) {
            // Grown by powers of two from a page: the few sizes a thread uses settle soon.
            size_t capacity = 4096;
            while (capacity < size) capacity *= 2;
            unsigned char *grown = malloc(capacity);
            if (!grown) return (KernelTransfer){0};
            free(task->transfer_buffer);
            task->transfer_buffer = grown;
            task->transfer_capacity = capacity;
        }
        task->transfer_busy = 1;
        return (KernelTransfer){task->transfer_buffer, task};
    }
    return (KernelTransfer){kernel_call_alloc(size ? size : 1), NULL};
}

void kernel_transfer_give(KernelTransfer transfer) {
    if (transfer.owner) transfer.owner->transfer_busy = 0;
    else kernel_call_free(transfer.bytes);
}
