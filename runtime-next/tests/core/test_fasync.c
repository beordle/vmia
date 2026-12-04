// Signal-driven I/O (core/fd/fasync.h): what fcntl's owner and signal commands and O_ASYNC keep with
// an open file description, shared by its duplicates, and what the host is asked to watch. The
// signals themselves go through the process table: smoke.c's async-* checks send them.

#include "check.h"
#include "errno_map.h"
#include "core/fd/fasync.h"

#include <string.h>

static void close_nothing(GuestFdResource resource) { (void)resource; }

static int watches, watched_async;
static uintptr_t watched_handle;
static int refuse;
static int watch(const GuestFdResource *resource, int async) {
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
    return check_result();
}
