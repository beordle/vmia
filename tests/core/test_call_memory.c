// Memory a system call holds while it may sleep belongs to the calling task (core/task/call_memory.h):
// what a call gives back leaves the task's list, and kernel_task_release frees what a call still
// held when its thread was gone. Under AddressSanitizer (tests/core/run.sh, CFLAGS) a block freed
// twice, or held and never freed, fails the test.

#include "check.h"
#include "core/task/call_memory.h"
#include "core/task/sys_task.h"
#include "core/task/task.h"

#include <stdalign.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

static size_t held(const KernelTask *task) {
    size_t count = 0;
    for (const KernelCallBlock *block = task->call_memory; block; block = block->next) {
        CHECK(*block->link == block);
        ++count;
    }
    return count;
}

static int aligned(const void *block) { return (uintptr_t)block % alignof(max_align_t) == 0; }

int main(void) {
    KernelTask task = {0};
    kernel_current = &task;

    // Taken by the task's call: on its list until given back, aligned as malloc's blocks.
    unsigned char *first = kernel_call_alloc(100);
    unsigned char *second = kernel_call_calloc(10, 30);
    unsigned char *third = kernel_call_alloc(1);
    CHECK(first && second && third);
    CHECK(aligned(first) && aligned(second) && aligned(third));
    memset(first, 'a', 100);
    int zero = 1;
    for (int i = 0; i < 300; ++i) zero = zero && second[i] == 0;
    CHECK(zero);
    CHECK_EQ(held(&task), 3);

    // Given back from the middle, the list holds the others.
    kernel_call_free(second);
    CHECK_EQ(held(&task), 2);

    // Grown where realloc moves it, it stays on the list once, with its bytes.
    unsigned char *grown = kernel_call_realloc(first, 1 << 20);
    CHECK(grown && aligned(grown));
    CHECK(grown[0] == 'a' && grown[99] == 'a');
    CHECK_EQ(held(&task), 2);
    unsigned char *fresh = kernel_call_realloc(NULL, 16);
    CHECK(fresh);
    CHECK_EQ(held(&task), 3);

    // Sizes that do not fit: nothing taken, the block left as it was.
    CHECK(!kernel_call_alloc(SIZE_MAX));
    CHECK(!kernel_call_calloc(SIZE_MAX / 2, 4));
    CHECK(!kernel_call_realloc(fresh, SIZE_MAX));
    CHECK_EQ(held(&task), 3);
    kernel_call_free(NULL);

    // Without a task (a host thread, a test): an ordinary block, on no list.
    kernel_current = NULL;
    void *hostless = kernel_call_alloc(64);
    CHECK(hostless);
    hostless = kernel_call_realloc(hostless, 4096);
    CHECK(hostless);
    CHECK_EQ(held(&task), 3);
    kernel_call_free(hostless);

    // The thread is gone with three blocks held: the task lets go of them, once.
    kernel_task_release(&task);
    CHECK(!task.call_memory);
    kernel_task_release(&task);
    return check_result();
}
