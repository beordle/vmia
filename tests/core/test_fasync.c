// Signal-driven I/O (core/fd/fasync.h): what fcntl's owner and signal commands and O_ASYNC keep with
// an open file description, shared by its duplicates, and what the host is asked to watch. The
// signals themselves go through the process table: smoke.c's async-* checks send them.

#include "check.h"
#include "linux_errno.h"
#include "core/fd/fasync.h"
#include "core/instance/instance.h"
#include "core/instance/process_table.h"

#include <stdlib.h>
#include <string.h>

static void close_nothing(GuestFdResource resource) { (void)resource; }

static int watches, watched_async;
static uintptr_t watched_handle;
static int refuse;
static int watch(KernelProcess *process, const GuestFdResource *resource, int async) {
    (void)process;
    if (refuse) return refuse;
    ++watches;
    watched_async = async;
    watched_handle = resource->handle;
    return 0;
}
static const HostAsync host_async = {.watch = watch};
static const Host host = {.async = &host_async};

static unsigned char guest[64];
static GuestRegion region;
static GuestMemory memory;

// The table queues each signal for its receiver and rings the doorbell of the host process that
// runs it: what was queued, taken at the ring.
static int posts;
static int64_t posted_host;
static int32_t posted_thread;
static int32_t posted_to;
// A child's SIGCHLD rings its parent's (this process's) host process too: not a post.
static void ring(KernelProcessTable *table, int64_t host) {
    int32_t tid;
    LinuxSignalfdSiginfo info;
    if (!kernel_ptable_take_signal(table, posted_to, &tid, &info)) return;
    CHECK_EQ(info.ssi_signo, 29);
    ++posts;
    posted_host = host;
    posted_thread = tid;
}

static void check_reused_owner(void) {
    KernelPidTable *records = calloc(1, sizeof(*records));
    CHECK(records);
    if (!records) return;
    KernelProcessTable table;
    const KernelProcessTableHost process_host = {0};
    kernel_ptable_format(records);
    kernel_ptable_attach(&table, records, &process_host, NULL);
    table.ring = ring;
    table.self = kernel_ptable_add_process(&table, 0, 0, 17, 100, 100, NULL);
    CHECK_EQ(table.self, 1);
    Instance instance = {.processes = &table};
    KernelProcess process = {.pid = table.self, .instance = &instance};
    KernelTask task = {.process = &process};
    GuestFdTable files;
    guest_fd_table_init(&files);
    CHECK_EQ(guest_fd_install(&files, 3, (GuestFdResource){.handle = 33, .close = close_nothing}, 0), 3);

    records->last = KERNEL_PID_MAX - 1;
    int32_t child = kernel_ptable_add_process(&table, 0, table.self, 17, 200, 200, NULL);
    CHECK_EQ(child, 300);
    posted_to = child;
    CHECK_EQ(kernel_fasync_fcntl(&task, &files, &memory, 3, LINUX_F_SETOWN, child), 0);
    CHECK_EQ(kernel_fasync_set(&task, &files, 3, 1), 0);
    GuestFileAsync *owner = guest_file_async(guest_fd_file(&files, 3));
    kernel_fasync_notify(&table, owner, 1, 1, 1);
    CHECK_EQ(posts, 1);
    CHECK_EQ(posted_host, 200);

    kernel_ptable_exit(&table, child, 0);
    KernelWaitResult exited;
    CHECK_EQ(kernel_ptable_wait_once(&table, table.self, child, KERNEL_WEXITED, &exited, NULL), child);
    CHECK_EQ(kernel_fasync_fcntl(&task, &files, &memory, 3, LINUX_F_GETOWN, 0), 0);
    records->last = KERNEL_PID_MAX - 1;
    CHECK_EQ(kernel_ptable_add_process(&table, 0, table.self, 17, 300, 300, NULL), child);
    kernel_fasync_notify(&table, owner, 1, 1, 1);
    CHECK_EQ(posts, 1);
    CHECK_EQ(kernel_fasync_fcntl(&task, &files, &memory, 3, LINUX_F_GETOWN, 0), 0);
    GuestFileAsync snapshot = *owner;
    kernel_fasync_restore_owner(&table, &snapshot, 0);
    CHECK_EQ(snapshot.owner, 0);
    snapshot = *owner;
    kernel_fasync_restore_owner(&table, &snapshot, 1);
    CHECK_EQ(snapshot.owner, child); // a legacy snapshot only identified its recipient by number

    CHECK_EQ(kernel_fasync_fcntl(&task, &files, &memory, 3, LINUX_F_SETOWN, child), 0);
    kernel_fasync_notify(&table, owner, 1, 1, 1);
    CHECK_EQ(posts, 2);
    CHECK_EQ(posted_host, 300);

    int32_t tid = kernel_ptable_add_thread(&table, child, 0, 400);
    int32_t thread_owner[] = {LINUX_F_OWNER_TID, tid};
    uint64_t at = (uint64_t)(uintptr_t)guest;
    memcpy(guest, thread_owner, sizeof(thread_owner));
    CHECK_EQ(kernel_fasync_fcntl(&task, &files, &memory, 3, LINUX_F_SETOWN_EX, at), 0);
    kernel_fasync_notify(&table, owner, 1, 1, 1);
    CHECK_EQ(posts, 3);
    CHECK_EQ(posted_thread, tid);
    kernel_ptable_remove_thread(&table, tid);
    records->last = tid - 1;
    CHECK_EQ(kernel_ptable_add_thread(&table, child, 0, 500), tid);
    kernel_fasync_notify(&table, owner, 1, 1, 1);
    CHECK_EQ(posts, 3);
    CHECK_EQ(kernel_fasync_fcntl(&task, &files, &memory, 3, LINUX_F_GETOWN_EX, at), 0);
    memcpy(thread_owner, guest, sizeof(thread_owner));
    CHECK_EQ(thread_owner[0], LINUX_F_OWNER_TID);
    CHECK_EQ(thread_owner[1], 0);

    // A process group's identity lasts as long as any member, even if its leader is reaped.
    int32_t leader = kernel_ptable_add_process(&table, 0, table.self, 17, 600, 600, NULL);
    int32_t group;
    CHECK_EQ(kernel_ptable_job(&table, leader, JOB_SET_GROUP, 0, 0, 0, &group), 0);
    int32_t member = kernel_ptable_add_process(&table, 0, table.self, 17, 700, 700, NULL);
    CHECK_EQ(kernel_ptable_job(&table, table.self, JOB_SET_GROUP, member, 0, leader, &group), 0);
    CHECK_EQ(kernel_fasync_fcntl(&task, &files, &memory, 3, LINUX_F_SETOWN, (uint64_t)-(int64_t)leader), 0);
    kernel_ptable_exit(&table, leader, 0);
    CHECK_EQ(kernel_ptable_wait_once(&table, table.self, leader, KERNEL_WEXITED, &exited, NULL), leader);
    CHECK_EQ(kernel_fasync_fcntl(&task, &files, &memory, 3, LINUX_F_GETOWN, 0), -leader);
    posted_to = member;
    kernel_fasync_notify(&table, owner, 1, 1, 1);
    CHECK_EQ(posts, 4);
    CHECK_EQ(posted_host, 700);
    kernel_ptable_exit(&table, member, 0);
    CHECK_EQ(kernel_ptable_wait_once(&table, table.self, member, KERNEL_WEXITED, &exited, NULL), member);
    records->last = leader - 1;
    CHECK_EQ(kernel_ptable_add_process(&table, 0, table.self, 17, 800, 800, NULL), leader);
    CHECK_EQ(kernel_ptable_job(&table, leader, JOB_SET_GROUP, 0, 0, 0, &group), 0);
    kernel_fasync_notify(&table, owner, 1, 1, 1);
    CHECK_EQ(posts, 4);
    CHECK_EQ(kernel_fasync_fcntl(&task, &files, &memory, 3, LINUX_F_GETOWN, 0), 0);

    guest_fd_table_close_all(&files);
    free(records);
}

int main(void) {
    region = (GuestRegion){.start = {(uint64_t)(uintptr_t)guest}, .size = sizeof(guest), .permissions = GUEST_READ | GUEST_WRITE};
    memory = (GuestMemory){.regions = &region, .region_count = 1, .page_size = 4096};
    KernelProcess process = {.pid = 100, .host = &host, .memory = &memory};
    KernelTask task = {.process = &process, .tid = 100};
    GuestFdTable files;
    guest_fd_table_init(&files);
    CHECK_EQ(guest_fd_install(&files, 3, (GuestFdResource){.handle = 33, .close = close_nothing}, 0), 3);
    CHECK_EQ(guest_fd_dup(&files, 3, 7, 0), 7);
    uint64_t at = (uint64_t)(uintptr_t)guest;

    // A new file has no owner and sends SIGIO; F_GETOWN_EX reads F_OWNER_TID 0, as Linux's.
    CHECK_EQ(kernel_fasync_fcntl(&task, &files, &memory, 3, LINUX_F_GETOWN, 0), 0);
    CHECK_EQ(kernel_fasync_fcntl(&task, &files, &memory, 3, LINUX_F_GETSIG, 0), 0);
    memset(guest, 0xff, 8);
    CHECK_EQ(kernel_fasync_fcntl(&task, &files, &memory, 3, LINUX_F_GETOWN_EX, at), 0);
    int32_t owner[2];
    memcpy(owner, guest, sizeof(owner));
    CHECK_EQ(owner[0], LINUX_F_OWNER_TID);
    CHECK_EQ(owner[1], 0);
    CHECK(!kernel_fasync_on(&files, 3));

    // The owner stays with the open file: its duplicate reads it too. A group reads negative.
    CHECK_EQ(kernel_fasync_fcntl(&task, &files, &memory, 3, LINUX_F_SETOWN, 100), 0);
    CHECK_EQ(watches, 1); // the host owns it for SIGURG from now on
    CHECK_EQ(watched_handle, 33);
    CHECK_EQ(watched_async, 0);
    CHECK_EQ(kernel_fasync_fcntl(&task, &files, &memory, 7, LINUX_F_GETOWN, 0), 100);
    CHECK_EQ(kernel_fasync_fcntl(&task, &files, &memory, 3, LINUX_F_SETOWN, (uint64_t)(int64_t)-42), 0);
    CHECK_EQ(kernel_fasync_fcntl(&task, &files, &memory, 7, LINUX_F_GETOWN, 0), -42);
    CHECK_EQ(kernel_fasync_fcntl(&task, &files, &memory, 7, LINUX_F_GETOWN_EX, at), 0);
    memcpy(owner, guest, sizeof(owner));
    CHECK_EQ(owner[0], LINUX_F_OWNER_PGRP);
    CHECK_EQ(owner[1], 42);
    CHECK_EQ(kernel_fasync_fcntl(&task, &files, &memory, 3, LINUX_F_SETOWN, (uint64_t)(int64_t)INT32_MIN), -LINUX_EINVAL);
    owner[0] = 7, owner[1] = 101;
    memcpy(guest, owner, sizeof(owner));
    CHECK_EQ(kernel_fasync_fcntl(&task, &files, &memory, 3, LINUX_F_SETOWN_EX, at), -LINUX_EINVAL);
    owner[0] = LINUX_F_OWNER_TID;
    memcpy(guest, owner, sizeof(owner));
    CHECK_EQ(kernel_fasync_fcntl(&task, &files, &memory, 3, LINUX_F_SETOWN_EX, at), 0);
    CHECK_EQ(kernel_fasync_fcntl(&task, &files, &memory, 7, LINUX_F_GETOWN, 0), 101);

    // F_SETSIG takes 0 to 64.
    CHECK_EQ(kernel_fasync_fcntl(&task, &files, &memory, 3, LINUX_F_SETSIG, 65), -LINUX_EINVAL);
    CHECK_EQ(kernel_fasync_fcntl(&task, &files, &memory, 3, LINUX_F_SETSIG, 40), 0);
    CHECK_EQ(kernel_fasync_fcntl(&task, &files, &memory, 7, LINUX_F_GETSIG, 0), 40);

    // O_ASYNC through descriptor 7: the host watches the file for its changes, and the siginfo
    // will name 7. A host that cannot watch it fails the call, which changes nothing.
    CHECK_EQ(kernel_fasync_set(&task, &files, 7, 1), 0);
    CHECK_EQ(watched_async, 1);
    CHECK(kernel_fasync_on(&files, 3));
    CHECK_EQ(guest_file_async(guest_fd_file(&files, 3))->fd, 7);
    refuse = -LINUX_EPERM;
    CHECK_EQ(kernel_fasync_set(&task, &files, 3, 0), -LINUX_EPERM);
    CHECK(kernel_fasync_on(&files, 3));
    refuse = -LINUX_ENOTSUP; // a file the host cannot watch keeps O_ASYNC, and never signals
    CHECK_EQ(kernel_fasync_set(&task, &files, 3, 0), 0);
    CHECK(!kernel_fasync_on(&files, 7));
    CHECK_EQ(kernel_fasync_fcntl(&task, &files, &memory, 9, LINUX_F_GETOWN, 0), -LINUX_EBADF);
    guest_fd_table_close_all(&files);
    check_reused_owner();
    return check_result();
}
