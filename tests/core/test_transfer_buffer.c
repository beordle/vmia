// The buffer reads and writes copy through belongs to the calling task (KernelTask.transfer_buffer,
// core/fd/file_io.c): one call after another reuse it, a call nested in another of the same task
// and one larger than GUEST_STREAM_CHUNK take one of the call's (the task's too, call_memory.h),
// and kernel_task_release frees it. Under
// AddressSanitizer (tests/core/run.sh, CFLAGS) a buffer freed twice or never fails the test.

#include "check.h"
#include "core/fd/fd_table.h"
#include "core/fd/file_io.h"
#include "core/task/sys_task.h"
#include "core/task/task.h"

#include <string.h>

enum { GUEST_SIZE = 4 * GUEST_STREAM_CHUNK };

static unsigned char guest[GUEST_SIZE];
static GuestRegion region;
static GuestMemory memory;

typedef struct {
    KernelTask *task;
    void *seen;        // the buffer the transfer was given
    void *nested_seen; // the buffer a transfer nested in it was given
    int nest;          // the transfer starts another of the same task
    int held;          // the task held a block of the call's (core/task/call_memory.h) meanwhile
} Probe;

static int64_t nested_transfer(const void *context, GuestFdResource resource, void *buffer, size_t count,
                               int writing) {
    (void)resource, (void)writing;
    Probe *probe = (Probe *)context;
    probe->nested_seen = buffer;
    memset(buffer, 'n', count);
    return (int64_t)count;
}

// Reads give 'r'; writes check that the guest's bytes arrived.
static int64_t transfer(const void *context, GuestFdResource resource, void *buffer, size_t count, int writing) {
    Probe *probe = (Probe *)context;
    probe->seen = buffer;
    probe->held = probe->task && probe->task->call_memory;
    if (probe->nest) {
        // As a file whose read reads another file of the same task would.
        Probe inner = {.task = probe->task};
        CHECK_EQ(guest_stream_rw(&memory, resource, (GuestAddress){(uintptr_t)guest + GUEST_STREAM_CHUNK}, 16, 0,
                                 nested_transfer, &inner),
                 16);
        probe->nested_seen = inner.nested_seen;
    }
    if (writing) {
        for (size_t i = 0; i < count; ++i)
            if (((unsigned char *)buffer)[i] != 'w') return -5;
        return (int64_t)count;
    }
    memset(buffer, 'r', count);
    return (int64_t)count;
}

static GuestAddress at(size_t offset) { return (GuestAddress){(uintptr_t)guest + offset}; }

int main(void) {
    region = (GuestRegion){.start = {(uintptr_t)guest}, .size = sizeof(guest), .permissions = GUEST_READ | GUEST_WRITE};
    memory = (GuestMemory){.regions = &region, .region_count = 1};
    GuestFdResource resource = {0};
    KernelTask task = {0};
    kernel_current = &task;

    // One read, then another: the same buffer, the task's.
    Probe first = {.task = &task}, second = {.task = &task};
    CHECK_EQ(guest_stream_rw(&memory, resource, at(0), 100, 0, transfer, &first), 100);
    CHECK(first.seen && first.seen == task.transfer_buffer);
    CHECK(guest[0] == 'r' && guest[99] == 'r');
    CHECK_EQ(task.transfer_busy, 0);
    CHECK_EQ(guest_stream_rw(&memory, resource, at(0), 3000, 0, transfer, &second), 3000);
    CHECK(second.seen == first.seen);

    // A larger one grows it, up to GUEST_STREAM_CHUNK.
    memset(guest, 'w', GUEST_STREAM_CHUNK);
    GuestIOVec vectors[2] = {{at(0), GUEST_STREAM_CHUNK / 2}, {at(GUEST_STREAM_CHUNK / 2), GUEST_STREAM_CHUNK / 2}};
    Probe gathered = {.task = &task};
    CHECK_EQ(guest_stream_writev(&memory, resource, vectors, 2, transfer, &gathered), GUEST_STREAM_CHUNK);
    CHECK(gathered.seen == task.transfer_buffer);
    CHECK_EQ(task.transfer_capacity, GUEST_STREAM_CHUNK);
    Probe scattered = {.task = &task};
    CHECK_EQ(guest_stream_readv(&memory, resource, vectors, 2, transfer, &scattered), GUEST_STREAM_CHUNK);
    CHECK(scattered.seen == task.transfer_buffer);
    CHECK(guest[0] == 'r' && guest[GUEST_STREAM_CHUNK - 1] == 'r');

    // A transfer nested in another of the same task: a buffer of its own, which goes with it.
    Probe outer = {.task = &task, .nest = 1};
    CHECK_EQ(guest_stream_rw(&memory, resource, at(0), 64, 0, transfer, &outer), 64);
    CHECK(outer.seen == task.transfer_buffer);
    CHECK(outer.nested_seen && outer.nested_seen != outer.seen);
    CHECK(guest[GUEST_STREAM_CHUNK] == 'n');
    CHECK_EQ(task.transfer_busy, 0);

    // Past what a task keeps (a file's own transfer_limit): a buffer of the call's own.
    static const KernelFileOps large = {.transfer_limit = 2 * GUEST_STREAM_CHUNK};
    GuestFdResource big = {.ops = &large};
    Probe huge = {.task = &task};
    CHECK_EQ(guest_stream_rw(&memory, big, at(0), 2 * GUEST_STREAM_CHUNK, 0, transfer, &huge), 2 * GUEST_STREAM_CHUNK);
    CHECK(huge.seen && huge.seen != task.transfer_buffer);
    CHECK(huge.held && !task.call_memory); // the task's while the call held it, given back after
    CHECK_EQ(task.transfer_capacity, GUEST_STREAM_CHUNK);

    // Without a task (a host thread): the call's own.
    kernel_current = NULL;
    Probe hostless = {0};
    CHECK_EQ(guest_stream_rw(&memory, resource, at(0), 10, 0, transfer, &hostless), 10);
    CHECK(hostless.seen && hostless.seen != task.transfer_buffer);

    // The task lets go of it; a second release has nothing left to free.
    kernel_task_release(&task);
    CHECK(!task.transfer_buffer);
    CHECK_EQ(task.transfer_capacity, 0);
    kernel_task_release(&task);
    return check_result();
}
