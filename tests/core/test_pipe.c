// The in-memory pipe used by hosts that cannot fork (core/event/pipe.c).

#include "check.h"
#include "instance.h"
#include "linux_errno.h"
#include "core/event/pipe.h"
#include "core/event/shared_pipe.h"
#include "core/instance/instance.h"
#include "core/snapshot/snapshot.h"

#include <string.h>

static GuestFdResource at(GuestFdTable *files, int fd) { return *guest_fd_get(files, fd); }

enum { PIPE_UID = 65534, PIPE_GID = 65533 };

static void check_pipefs(GuestFdResource resource) {
    KernelStatfs status = {0};
    CHECK_EQ(resource.ops->statfs(resource.metadata, &status), 0);
    CHECK_EQ(status.f_type, KERNEL_PIPEFS_MAGIC);
    CHECK_EQ(status.f_bsize, 4096);
    CHECK_EQ(status.f_frsize, 4096);
    CHECK_EQ(status.f_namelen, 255);
    CHECK_EQ(status.f_flags, 0x20);
}

typedef struct {
    unsigned char bytes[256];
    size_t used;
} PipeSnapshot;

static int collect(void *context, const void *data, size_t size) {
    PipeSnapshot *snapshot = context;
    if (size > sizeof(snapshot->bytes) - snapshot->used) return -LINUX_ENOSPC;
    memcpy(snapshot->bytes + snapshot->used, data, size);
    snapshot->used += size;
    return 0;
}

static void check_pipe_snapshot(Instance *instance, GuestFdResource reader) {
    PipeSnapshot snapshot = {0};
    SnapshotWriter writer;
    snapshot_writer_init(&writer, collect, &snapshot);
    snapshot_begin(&writer, SNAPSHOT_FILE, SNAPSHOT_REQUIRED);
    CHECK_EQ(reader.ops->snapshot(reader.metadata, &writer), 0);
    snapshot_end(&writer);
    CHECK_EQ(snapshot_writer_finish(&writer), 0);
    snapshot_writer_release(&writer);
    SnapshotReader stream, payload;
    CHECK_EQ(snapshot_reader_init(&stream, snapshot.bytes, snapshot.used), 0);
    uint32_t section, flags;
    CHECK_EQ(snapshot_next(&stream, &section, &flags, &payload), 1);
    CHECK_EQ(section, SNAPSHOT_FILE);
    uint32_t version = 2; // unregistered pipes remain readable by workers that support reopen
    CHECK_EQ(snapshot_get_u32(&payload), KERNEL_SNAPSHOT_KIND(KERNEL_SNAPSHOT_FILE_PIPE, version));
    const SnapshotReader record = payload;
    CHECK(snapshot_get_u64(&payload) != 0);
    CHECK_EQ(snapshot_get_u32(&payload), KOPEN_NONBLOCK);
    CHECK_EQ(snapshot_get_u32(&payload), KERNEL_PIPE_CAP);
    size_t owner_offset = (size_t)(payload.data - snapshot.bytes) + payload.position;
    CHECK_EQ(snapshot_get_u32(&payload), PIPE_UID);
    CHECK_EQ(snapshot_get_u32(&payload), PIPE_GID);
    CHECK_EQ(snapshot_get_u16(&payload), 0);
    CHECK_EQ(snapshot_get_u16(&payload), 1);
    CHECK_EQ(snapshot_get_u16(&payload), 2);
    CHECK_EQ(snapshot_get_u16(&payload), 5);
    const void *bytes = snapshot_get_view(&payload, 3);
    CHECK(bytes && !memcmp(bytes, "llo", 3));

    KernelProcess process = {.instance = instance};
    KernelSnapshotRestore restore = {.process = &process};
    GuestFdResource first, second;
    SnapshotReader input = record, another = record;
    CHECK_EQ(kernel_shared_pipe_snapshot_kind.restore(&restore, version, &input, &first), 0);

    // A second description of this queue must report the same inode owner.
    PipeSnapshot wrong_owner = snapshot;
    wrong_owner.bytes[owner_offset] ^= 1u;
    SnapshotReader inconsistent = record;
    inconsistent.data = wrong_owner.bytes + (record.data - snapshot.bytes);
    CHECK_EQ(kernel_shared_pipe_snapshot_kind.restore(&restore, version, &inconsistent, &second), -LINUX_EINVAL);

    CHECK_EQ(kernel_shared_pipe_snapshot_kind.restore(&restore, version, &another, &second), 0);
    kernel_snapshot_restore_release(&restore);
    CHECK_EQ(second.ops->set_flags(second.metadata, 0), 0);
    CHECK_EQ(first.ops->get_flags(first.metadata), KOPEN_NONBLOCK);
    CHECK_EQ(second.ops->get_flags(second.metadata), 0);
    KernelStat status;
    CHECK_EQ(second.ops->stat(second.metadata, &status), 0);
    CHECK_EQ(status.uid, PIPE_UID);
    CHECK_EQ(status.gid, PIPE_GID);
    CHECK_EQ(status.mode, 0010000);
    char buffer[2];
    CHECK_EQ(kernel_file_read(first, buffer, 1, NULL), 1);
    CHECK_EQ(buffer[0], 'l');
    CHECK_EQ(kernel_file_read(second, buffer, sizeof(buffer), NULL), 2);
    CHECK(!memcmp(buffer, "lo", sizeof(buffer)));
    CHECK_EQ(kernel_file_read(first, buffer, sizeof(buffer), NULL), 0);
    guest_resource_close(second);
    guest_resource_close(first);

    // A truncated buffer must fail and release its partially restored pipe.
    another = record;
    --another.size;
    uint32_t reserved = instance->fifos->reserved_pages;
    CHECK_EQ(kernel_shared_pipe_snapshot_kind.restore(&restore, version, &another, &first), -LINUX_EINVAL);
    kernel_snapshot_restore_release(&restore);
    CHECK_EQ(instance->fifos->reserved_pages, reserved);
}

// A session's pipe comes back with the number its snapshots know it by, and no pipe made after it
// gets that number: another snapshot would hold two pipes as one.
static void check_pipe_numbers(void) {
    KernelInstanceShared *shared = test_instance_map();
    KernelLocalInstance local = {0};
    CHECK_EQ(kernel_local_instance_init(&local, shared, 1, NULL, NULL, NULL), 0);
    local.processes.self = 1;
    GuestFdTable files;
    guest_fd_table_init(&files);
    enum { NUMBER = 3, AFTER = 5 };
    unsigned char bytes[64];
    SnapshotReader record = {.data = bytes};
    const struct { uint64_t value; size_t size; } fields[] = {
        {NUMBER, 8}, {KOPEN_RDONLY, 4}, {KERNEL_PIPE_CAP, 4}, {PIPE_UID, 4}, {PIPE_GID, 4}, {0600, 2}, {0, 2}};
    for (size_t i = 0; i < sizeof(fields) / sizeof(fields[0]); ++i)
        for (size_t byte = 0; byte < fields[i].size; ++byte)
            bytes[record.size++] = (unsigned char)(fields[i].value >> (8 * byte));
    KernelProcess process = {.instance = &local.instance};
    const SnapshotSession session = {0};
    KernelSnapshotRestore restore = {.process = &process, .session = &session};
    GuestFdResource restored;
    CHECK_EQ(kernel_shared_pipe_snapshot_kind.restore(&restore, 1, &record, &restored), 0);
    KernelStat status;
    CHECK_EQ(restored.ops->stat(restored.metadata, &status), 0);
    CHECK_EQ(status.ino, NUMBER);
    uint64_t last = NUMBER;
    for (int i = 0; i < AFTER; ++i) {
        int fds[2];
        CHECK_EQ(kernel_shared_pipe_create(&local.instance, &files, 0, PIPE_UID, PIPE_GID, fds), 0);
        GuestFdResource reader = at(&files, fds[0]);
        CHECK_EQ(reader.ops->stat(reader.metadata, &status), 0);
        CHECK(status.ino > last);
        last = status.ino;
    }
    kernel_snapshot_restore_release(&restore);
    guest_resource_close(restored);
    guest_fd_table_close_all(&files);
    kernel_local_instance_destroy(&local);
    test_instance_unmap(shared);
}

static int commits;

static int commit_reserved(void *bytes, size_t size) {
    CHECK(bytes);
    CHECK_EQ(size, KERNEL_PIPE_BUF);
    return ++commits == 1 ? -LINUX_ENOMEM : 0;
}

static void check_pipe_pool(Instance *instance, GuestFdTable *files) {
    enum { PAIRS = KERNEL_PIPE_POOL_PAGES / KERNEL_PIPE_PAGES };
    int ends[PAIRS][2], extra[2];
    int commits_before = commits;
    for (unsigned i = 0; i < PAIRS; ++i) {
        CHECK_EQ(kernel_shared_pipe_create(instance, files, 0, PIPE_UID, PIPE_GID, ends[i]), 0);
        GuestFdResource writer = at(files, ends[i][1]);
        CHECK_EQ(writer.ops->pipe_capacity(writer.metadata, KERNEL_PIPE_MAX_CAPACITY), KERNEL_PIPE_MAX_CAPACITY);
    }
    CHECK_EQ(instance->fifos->reserved_pages, KERNEL_PIPE_POOL_PAGES);
    CHECK_EQ(kernel_shared_pipe_create(instance, files, 0, PIPE_UID, PIPE_GID, extra), -LINUX_ENFILE);
    CHECK_EQ(guest_fd_close(files, ends[0][0]), 0);
    CHECK_EQ(kernel_shared_pipe_create(instance, files, 0, PIPE_UID, PIPE_GID, extra), -LINUX_ENFILE);
    CHECK_EQ(guest_fd_close(files, ends[0][1]), 0);
    CHECK_EQ(kernel_shared_pipe_create(instance, files, 0, PIPE_UID, PIPE_GID, extra), 0);
    GuestFdResource writer = at(files, extra[1]);
    CHECK_EQ(writer.ops->pipe_capacity(writer.metadata, KERNEL_PIPE_MAX_CAPACITY), KERNEL_PIPE_MAX_CAPACITY);
    guest_fd_table_close_all(files);
    CHECK_EQ(instance->fifos->reserved_pages, 0);
    CHECK_EQ(commits, commits_before); // reserving capacity did not commit any more host pages
}

static void check_shared_pipe(void) {
    static KernelInstanceShared shared;
    KernelLocalInstance local = {0}; // given zeroed (core/instance/instance.h)
    CHECK_EQ(kernel_local_instance_init(&local, &shared, 1, NULL, NULL, NULL), 0);
    local.processes.self = 1;
    local.instance.commit_reserved = commit_reserved;
    GuestFdTable files;
    guest_fd_table_init(&files);
    int fds[2];
    CHECK_EQ(kernel_shared_pipe_create(&local.instance, &files, KOPEN_NONBLOCK | KOPEN_CLOEXEC, PIPE_UID, PIPE_GID, fds), 0);
    CHECK_EQ(guest_fd_get_flags(&files, fds[0]), GUEST_FD_CLOEXEC);
    GuestFdResource reader = at(&files, fds[0]), writer = at(&files, fds[1]);
    check_pipefs(reader);
    check_pipefs(writer);
    KernelStat status;
    CHECK_EQ(writer.ops->stat(writer.metadata, &status), 0);
    CHECK_EQ(status.uid, PIPE_UID);
    CHECK_EQ(status.gid, PIPE_GID);
    CHECK_EQ(status.mode, 0010000 | KERNEL_PIPE_DEFAULT_MODE);
    CHECK_EQ(writer.ops->chmod(writer.metadata, 0), 0);
    CHECK_EQ(reader.ops->stat(reader.metadata, &status), 0);
    CHECK_EQ(status.mode, 0010000);
    int32_t pending = -1;
    CHECK_EQ(writer.ops->ioctl(writer.metadata, KERNEL_FIONREAD, &pending), 0);
    CHECK_EQ(pending, 0);
    CHECK_EQ(commits, 0);
    CHECK_EQ(kernel_file_write(writer, "drop", 4, NULL), -LINUX_ENOMEM);
    CHECK_EQ(writer.ops->ioctl(writer.metadata, KERNEL_FIONREAD, &pending), 0);
    CHECK_EQ(pending, 0);
    int other[2];
    CHECK_EQ(kernel_shared_pipe_create(&local.instance, &files, KOPEN_NONBLOCK, PIPE_UID, PIPE_GID, other), 0);
    GuestFdResource idle = at(&files, other[0]);
    KernelWaiterQueue *queue = idle.ops->wait_queue(idle.metadata, 0);
    KernelThreadBlocker blocker;
    kernel_blocker_init(&blocker);
    KernelWaiter waiter = {.blocker = &blocker, .interest_mask = GUEST_EVENT_IN | GUEST_EVENT_HUP};
    kernel_wq_add(queue, &waiter);
    CHECK_EQ(idle.ops->poll_mask(idle.metadata), 0);
    CHECK_EQ(kernel_file_write(writer, "hello", 5, NULL), 5);
    CHECK_EQ(atomic_load(&blocker.signaled), 0);
    CHECK_EQ(guest_fd_close(&files, other[1]), 0);
    CHECK(atomic_load(&blocker.signaled));
    kernel_wq_remove(queue, &waiter);
    kernel_blocker_destroy(&blocker);
    CHECK_EQ(guest_fd_close(&files, other[0]), 0);
    CHECK_EQ(commits, 2);
    CHECK_EQ(reader.ops->ioctl(reader.metadata, KERNEL_FIONREAD, &pending), 0);
    CHECK_EQ(pending, 5);
    char prefix[2];
    CHECK_EQ(kernel_file_read(reader, prefix, sizeof(prefix), NULL), sizeof(prefix));
    CHECK(!memcmp(prefix, "he", sizeof(prefix)));
    CHECK_EQ(writer.ops->ioctl(writer.metadata, KERNEL_FIONREAD, &pending), 0);
    CHECK_EQ(pending, 3);
    check_pipe_snapshot(&local.instance, reader);
    CHECK_EQ(commits, 3);

    // The reader remains open in the child after the parent closes its descriptor.
    CHECK_EQ(reader.ops->fork_prepare(reader.metadata, 2, 0), 0);
    CHECK_EQ(guest_fd_close(&files, fds[0]), 0);
    CHECK_EQ(kernel_file_write(writer, "!", 1, NULL), 1);
    kernel_objects_process_gone(&local.objects, 2);
    kernel_shared_fifo_reap(&local.instance);
    CHECK_EQ(writer.ops->ioctl(writer.metadata, KERNEL_FIONREAD, &pending), 0);
    CHECK_EQ(pending, 4);
    CHECK_EQ(kernel_file_write(writer, "x", 1, NULL), -LINUX_EPIPE);
    CHECK_EQ(guest_fd_close(&files, fds[1]), 0);
    CHECK_EQ(shared.fifos.pipes[0].inode, 0);
    CHECK_EQ(kernel_shared_pipe_create(&local.instance, &files, KOPEN_NONBLOCK, PIPE_UID, PIPE_GID, fds), 0);
    CHECK_EQ(kernel_file_write(at(&files, fds[1]), "r", 1, NULL), 1);
    CHECK_EQ(commits, 3);
    guest_fd_table_close_all(&files);
    check_pipe_pool(&local.instance, &files);
    kernel_local_instance_destroy(&local);
}

static void check_local_resize(void) {
    enum { PAGE = KERNEL_PIPE_BUF, EXPANDED = 128 * 1024 };
    GuestFdTable files;
    guest_fd_table_init(&files);
    int fds[2];
    CHECK_EQ(kernel_pipe_create(&files, KOPEN_NONBLOCK, fds), 0);
    GuestFdResource reader = at(&files, fds[0]), writer = at(&files, fds[1]);
    CHECK_EQ(reader.ops->pipe_capacity(reader.metadata, 2 * PAGE), 2 * PAGE);
    CHECK_EQ(writer.ops->pipe_capacity(writer.metadata, 0), 2 * PAGE);

    static char data[EXPANDED], output[EXPANDED];
    memset(data, 'a', PAGE);
    CHECK_EQ(kernel_file_write(writer, data, PAGE, NULL), PAGE);
    CHECK_EQ(kernel_file_write(writer, "b", 1, NULL), 1);
    CHECK_EQ(kernel_file_read(reader, output, PAGE - 1, NULL), PAGE - 1);
    CHECK_EQ(writer.ops->pipe_capacity(writer.metadata, PAGE), -LINUX_EBUSY);
    CHECK_EQ(reader.ops->pipe_capacity(reader.metadata, 0), 2 * PAGE);
    CHECK_EQ(kernel_file_read(reader, output, 1, NULL), 1);
    CHECK_EQ(output[0], 'a');
    CHECK_EQ(reader.ops->pipe_capacity(reader.metadata, PAGE), PAGE);
    CHECK_EQ(kernel_file_read(reader, output, 1, NULL), 1);
    CHECK_EQ(output[0], 'b');

    for (size_t offset = 0; offset < sizeof(data); offset += PAGE)
        memset(data + offset, (int)(offset / PAGE + 1), PAGE);
    CHECK_EQ(writer.ops->pipe_capacity(writer.metadata, EXPANDED), EXPANDED);
    CHECK_EQ(reader.ops->pipe_capacity(reader.metadata, 0), EXPANDED);
    CHECK_EQ(kernel_file_write(writer, data, sizeof(data), NULL), EXPANDED);
    CHECK_EQ(kernel_file_write(writer, "x", 1, NULL), -LINUX_EAGAIN);
    CHECK_EQ(kernel_file_read(reader, output, sizeof(output), NULL), EXPANDED);
    CHECK(!memcmp(data, output, sizeof(data)));
    guest_fd_table_close_all(&files);
}

static void check_fifo_pollhup(void) {
    // 1. Local KernelFifo: POLLHUP depends on whether a writer was open since this reader opened.
    KernelFifo *fifo = kernel_fifo_new();
    CHECK(fifo != NULL);
    GuestFdResource r1 = {0}, r2 = {0}, r3 = {0}, w1 = {0}, w2 = {0};
    CHECK_EQ(kernel_fifo_open(fifo, KOPEN_RDONLY | KOPEN_NONBLOCK, NULL, &r1), 0);
    // No writer has ever opened: must NOT report POLLHUP.
    CHECK_EQ(r1.ops->poll_mask(r1.metadata), 0);
    // Open and close a writer: r1 now sees POLLHUP | POLLRDHUP.
    CHECK_EQ(kernel_fifo_open(fifo, KOPEN_WRONLY | KOPEN_NONBLOCK, NULL, &w1), 0);
    CHECK_EQ(r1.ops->poll_mask(r1.metadata), 0);
    guest_resource_close(w1);
    CHECK_EQ(r1.ops->poll_mask(r1.metadata), GUEST_EVENT_HUP | GUEST_EVENT_RDHUP);
    // A reader opened after the writer closed must NOT report POLLHUP yet, while r1 still does.
    CHECK_EQ(kernel_fifo_open(fifo, KOPEN_RDONLY | KOPEN_NONBLOCK, NULL, &r2), 0);
    CHECK_EQ(r2.ops->poll_mask(r2.metadata), 0);
    CHECK_EQ(r1.ops->poll_mask(r1.metadata), GUEST_EVENT_HUP | GUEST_EVENT_RDHUP);
    // A writer opens while r2 is open, r3 opens while w2 is open, then w2 closes: both r2 and r3 see POLLHUP.
    CHECK_EQ(kernel_fifo_open(fifo, KOPEN_WRONLY | KOPEN_NONBLOCK, NULL, &w2), 0);
    CHECK_EQ(kernel_fifo_open(fifo, KOPEN_RDONLY | KOPEN_NONBLOCK, NULL, &r3), 0);
    CHECK_EQ(r2.ops->poll_mask(r2.metadata), 0);
    CHECK_EQ(r3.ops->poll_mask(r3.metadata), 0);
    guest_resource_close(w2);
    CHECK_EQ(r2.ops->poll_mask(r2.metadata), GUEST_EVENT_HUP | GUEST_EVENT_RDHUP);
    CHECK_EQ(r3.ops->poll_mask(r3.metadata), GUEST_EVENT_HUP | GUEST_EVENT_RDHUP);
    guest_resource_close(r1);
    guest_resource_close(r2);
    guest_resource_close(r3);
    kernel_fifo_release(fifo);

    // 2. Shared instance FIFO: identical Linux semantics.
    // A mapping of its own: a second static KernelInstanceShared would not fit in .bss beside
    // check_shared_pipe's.
    KernelInstanceShared *shared = test_instance_map();
    KernelLocalInstance local = {0}; // given zeroed (core/instance/instance.h)
    CHECK_EQ(kernel_local_instance_init(&local, shared, 1, NULL, NULL, NULL), 0);
    KernelStat marker = {.dev = 77, .ino = 999, .mode = 0010600, .uid = PIPE_UID, .gid = PIPE_GID};
    r1 = r2 = r3 = w1 = w2 = (GuestFdResource){0};
    CHECK_EQ(kernel_host_fifo_open(&local.instance, &marker, KOPEN_RDONLY | KOPEN_NONBLOCK, NULL, &r1), 0);
    CHECK_EQ(r1.ops->poll_mask(r1.metadata), 0);
    CHECK_EQ(kernel_host_fifo_open(&local.instance, &marker, KOPEN_WRONLY | KOPEN_NONBLOCK, NULL, &w1), 0);
    CHECK_EQ(r1.ops->poll_mask(r1.metadata), 0);
    guest_resource_close(w1);
    CHECK_EQ(r1.ops->poll_mask(r1.metadata), GUEST_EVENT_HUP | GUEST_EVENT_RDHUP);
    CHECK_EQ(kernel_host_fifo_open(&local.instance, &marker, KOPEN_RDONLY | KOPEN_NONBLOCK, NULL, &r2), 0);
    CHECK_EQ(r2.ops->poll_mask(r2.metadata), 0);
    CHECK_EQ(r1.ops->poll_mask(r1.metadata), GUEST_EVENT_HUP | GUEST_EVENT_RDHUP);
    CHECK_EQ(kernel_host_fifo_open(&local.instance, &marker, KOPEN_WRONLY | KOPEN_NONBLOCK, NULL, &w2), 0);
    CHECK_EQ(kernel_host_fifo_open(&local.instance, &marker, KOPEN_RDONLY | KOPEN_NONBLOCK, NULL, &r3), 0);
    CHECK_EQ(r2.ops->poll_mask(r2.metadata), 0);
    CHECK_EQ(r3.ops->poll_mask(r3.metadata), 0);
    guest_resource_close(w2);
    CHECK_EQ(r2.ops->poll_mask(r2.metadata), GUEST_EVENT_HUP | GUEST_EVENT_RDHUP);
    CHECK_EQ(r3.ops->poll_mask(r3.metadata), GUEST_EVENT_HUP | GUEST_EVENT_RDHUP);
    guest_resource_close(r1);
    guest_resource_close(r2);
    guest_resource_close(r3);
    kernel_local_instance_destroy(&local);
    test_instance_unmap(shared);
}

int main(void) {
    GuestFdTable files;
    guest_fd_table_init(&files);
    int fds[2];
    CHECK_EQ(kernel_pipe_create(&files, KOPEN_NONBLOCK | KOPEN_CLOEXEC, fds), 0);
    CHECK(fds[0] >= 0 && fds[1] >= 0 && fds[0] != fds[1]);
    CHECK_EQ(guest_fd_get_flags(&files, fds[0]), GUEST_FD_CLOEXEC);
    check_pipefs(at(&files, fds[0]));
    check_pipefs(at(&files, fds[1]));
    GuestFdResource read_end = at(&files, fds[0]), write_end = at(&files, fds[1]);
    KernelStat status;
    CHECK_EQ(write_end.ops->chmod(write_end.metadata, 0), 0);
    CHECK_EQ(read_end.ops->stat(read_end.metadata, &status), 0);
    CHECK_EQ(status.mode, 0010000);

    char buf[64];
    CHECK_EQ(kernel_file_read(at(&files, fds[0]), buf, sizeof(buf), NULL), -LINUX_EAGAIN);
    CHECK_EQ(kernel_file_write(at(&files, fds[1]), "hello", 5, NULL), 5);
    CHECK_EQ(kernel_file_write(at(&files, fds[1]), " world", 6, NULL), 6);
    // A read returns what is buffered, in order, across writes.
    CHECK_EQ(kernel_file_read(at(&files, fds[0]), buf, 3, NULL), 3);
    CHECK(!memcmp(buf, "hel", 3));
    CHECK_EQ(kernel_file_read(at(&files, fds[0]), buf, sizeof(buf), NULL), 8);
    CHECK(!memcmp(buf, "lo world", 8));

    // A full pipe refuses a non-blocking write instead of splitting a PIPE_BUF-sized one.
    static char chunk[KERNEL_PIPE_CAP];
    CHECK_EQ(kernel_file_write(at(&files, fds[1]), chunk, sizeof(chunk), NULL), KERNEL_PIPE_CAP);
    CHECK_EQ(kernel_file_write(at(&files, fds[1]), "x", 1, NULL), -LINUX_EAGAIN);
    CHECK_EQ(kernel_file_read(at(&files, fds[0]), chunk, sizeof(chunk), NULL), KERNEL_PIPE_CAP);

    // Closing the write end turns an empty read into end of file.
    CHECK_EQ(guest_fd_close(&files, fds[1]), 0);
    CHECK_EQ(kernel_file_read(at(&files, fds[0]), buf, sizeof(buf), NULL), 0);

    // Writing after the read end is gone fails with EPIPE.
    CHECK_EQ(kernel_pipe_create(&files, KOPEN_NONBLOCK, fds), 0);
    CHECK_EQ(guest_fd_close(&files, fds[0]), 0);
    GuestFdResource writer = at(&files, fds[1]);
    CHECK_EQ(writer.ops->poll_mask(writer.metadata), GUEST_EVENT_OUT | GUEST_EVENT_WRNORM | GUEST_EVENT_ERR);
    CHECK_EQ(kernel_file_write(at(&files, fds[1]), "x", 1, NULL), -LINUX_EPIPE);

    // Closing the last end of each pipe releases it (checked by the leak sanitizer).
    for (int fd = 0; fd < GUEST_FD_LIMIT; ++fd)
        if (guest_fd_get(&files, fd)) CHECK_EQ(guest_fd_close(&files, fd), 0);
    check_local_resize();
    check_pipe_numbers();
    check_shared_pipe();
    check_fifo_pollhup();
    return check_result();
}
