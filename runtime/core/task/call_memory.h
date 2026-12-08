// Memory a system call holds while it may sleep: the task's that makes the call, not the call's
// stack frame's.
//
// Linux's fork copies the calling thread alone. A thread that is blocked in a call when another
// forks is not in the child, and a block that only its stack frame knew of (a poll's array, a
// message on its way to the guest, a bounce buffer) would have no owner there: it would stay
// allocated, unreachable, for the child's whole life. The task has an owner in the child (the
// worker lets go of each task that did not come along, kernel_task_release), and so has what its
// calls hold.
//
// A call takes such a block with kernel_call_alloc (calloc, realloc) and gives it back with
// kernel_call_free, as with malloc and free. The block belongs to the task whose call this host
// thread runs (kernel_current) when it was taken; without one (a unit test, a host thread) it is
// an ordinary block. Only the task's own thread takes and frees its blocks, and
// kernel_task_release frees the ones a call still held: its thread is gone.

#ifndef CORE_TASK_CALL_MEMORY_H
#define CORE_TASK_CALL_MEMORY_H

#include <stddef.h>

struct KernelTask;

// Before each block: its place in its task's list (KernelTask.call_memory). `link` is what points
// to it (the task's head or the block before), NULL for a block of no task.
typedef struct KernelCallBlock KernelCallBlock;
struct KernelCallBlock {
    union {
        struct {
            KernelCallBlock *next;
            KernelCallBlock **link;
        };
        max_align_t align; // what follows is aligned as malloc's own blocks
    };
};

void *kernel_call_alloc(size_t size);
void *kernel_call_calloc(size_t count, size_t size);
// A block of kernel_call_alloc's, or NULL; on failure `block` stays as it was.
void *kernel_call_realloc(void *block, size_t size);
void kernel_call_free(void *block);

// Frees every block `task` still holds, and its transfer buffer (kernel_task_release).
void kernel_call_memory_release(struct KernelTask *task);

// The buffer a call copies through on its way between the guest and the host (a read's, a
// write's, a socket's staging), which the task keeps from one call to the next
// (KernelTask.transfer_buffer). Taking and giving back a fresh block on every call costs what the
// C library's allocator makes of it: musl's gives a block of this size back to the host at once,
// a munmap and a fresh mmap on every call. The task keeps at most KERNEL_TRANSFER_KEPT bytes; a
// larger transfer, one nested in another of the same task (the buffer is in use) and one with no
// task take a block of the call's instead (kernel_call_alloc). What the buffer held before is not
// kept. `bytes` is NULL when there is no memory.
enum { KERNEL_TRANSFER_KEPT = 64 * 1024 };
typedef struct {
    unsigned char *bytes;
    struct KernelTask *owner; // the task whose buffer it is, or NULL: a block of the call's
} KernelTransfer;

KernelTransfer kernel_transfer_take(size_t size);
void kernel_transfer_give(KernelTransfer transfer);

#endif
