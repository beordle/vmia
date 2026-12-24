// tmpfs files whose bytes are host memory objects (core/fs/tmpfs.h, core/host_memory.h): a
// MAP_SHARED mapping of the object and the file's read and write see one copy, growth reads as
// zero, and a snapshot of the tree (SNAPSHOT_TMPFS) restores into an empty tmpfs of the same name,
// unlinked files that are still open included.

#include "check.h"
#include "instance.h"
#include "linux_errno.h"
#include "core/task/exec_record.h"
#include "fs/tmpfs.h"
#include "core/instance/instance.h"
#include "core/snapshot/snapshot.h"

#include <assert.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

typedef struct {
    unsigned char *data;
    size_t size;
} Stream;

static int collect(void *context, const void *data, size_t size) {
    Stream *stream = context;
    unsigned char *grown = realloc(stream->data, stream->size + size);
    if (!grown) return -LINUX_ENOMEM;
    memcpy(grown + stream->size, data, size);
    stream->data = grown;
    stream->size += size;
    return 0;
}

static GuestFdResource open_file(KernelTmpFs *fs, const char *path, uint64_t flags, uint32_t mode) {
    KernelOpened opened = {0};
    CHECK_EQ(kernel_tmpfs_ops.open(fs, (KernelFsNode){0}, path, flags, mode, NULL, &opened), 0);
    return opened.resource;
}

static int64_t put(const GuestFdResource *file, const char *text, int64_t offset) {
    return file->ops->pwrite(file->metadata, text, strlen(text), offset);
}

static int same(const GuestFdResource *file, const char *text, int64_t offset) {
    char buffer[64] = {0};
    size_t length = strlen(text);
    return file->ops->pread(file->metadata, buffer, length, offset) == (int64_t)length && !memcmp(buffer, text, length);
}

// read, write and ftruncate go through the object a mapping maps.
static void test_mapping(KernelTmpFs *fs) {
    GuestFdResource file = open_file(fs, "segment", KOPEN_RDWR | KOPEN_CREAT | KOPEN_EXCL, 0600);
    KernelOpened again;
    CHECK_EQ(kernel_tmpfs_ops.open(fs, (KernelFsNode){0}, "segment", KOPEN_RDWR | KOPEN_CREAT | KOPEN_EXCL, 0600, NULL, &again),
             -LINUX_EEXIST);
    CHECK_EQ(file.ops->ftruncate(file.metadata, 8192), 0);
    int64_t handle;
    uint64_t capacity, inode;
    uint64_t offset = 0;
    CHECK_EQ(file.ops->memory_object(file.metadata, 8192, &offset, &handle, &capacity, &inode), 0);
    CHECK_EQ(offset, 0);
    CHECK(inode != 0 && capacity >= 8192);
    unsigned char *view = mmap(NULL, 8192, PROT_READ | PROT_WRITE, MAP_SHARED, (int)handle, 0);
    CHECK(view != MAP_FAILED);
    CHECK(view[0] == 0 && view[8191] == 0);
    CHECK_EQ(put(&file, "hello", 0), 5);
    CHECK(!memcmp(view, "hello", 5));
    memcpy(view + 4096, "mapped", 6);
    CHECK(same(&file, "mapped", 4096));
    // Growing by a large write keeps what was there, and the mapping still sees the file.
    char *large = malloc(3 << 20);
    memset(large, 'x', 3 << 20);
    CHECK_EQ(file.ops->pwrite(file.metadata, large, 3 << 20, 8192), 3 << 20);
    free(large);
    CHECK(same(&file, "hello", 0) && same(&file, "xxxx", (3 << 20) + 8188));
    memcpy(view, "J", 1);
    CHECK(same(&file, "Jello", 0));
    // Shrinking and growing again reads as zero past the old end.
    CHECK_EQ(file.ops->ftruncate(file.metadata, 2), 0);
    CHECK_EQ(file.ops->ftruncate(file.metadata, 16), 0);
    CHECK(same(&file, "Je", 0));
    char zero[14] = {0}, got[14];
    CHECK_EQ(file.ops->pread(file.metadata, got, sizeof(got), 2), 14);
    CHECK(!memcmp(got, zero, sizeof(zero)));
    munmap(view, 8192);
    guest_resource_close(file);
}

static void test_snapshot(KernelTmpFs *fs, KernelTmpFs *restored) {
    CHECK_EQ(kernel_tmpfs_ops.mkdir(fs, (KernelFsNode){0}, "dir", 0750, NULL), 0);
    GuestFdResource file = open_file(fs, "dir/file", KOPEN_RDWR | KOPEN_CREAT, 0640);
    CHECK_EQ(put(&file, "contents", 0), 8);
    CHECK_EQ(put(&file, "far", 3 * 4096), 3);
    CHECK_EQ(kernel_tmpfs_ops.symlink(fs, "dir/file", (KernelFsNode){0}, "link", NULL), 0);
    CHECK_EQ(kernel_tmpfs_ops.link(fs, (KernelFsNode){0}, "dir/file", (KernelFsNode){0}, "hard", 0), 0);
    GuestFdResource gone = open_file(fs, "gone", KOPEN_RDWR | KOPEN_CREAT, 0600);
    CHECK_EQ(put(&gone, "unlinked", 0), 8);
    CHECK_EQ(kernel_tmpfs_ops.unlink(fs, (KernelFsNode){0}, "gone", 0), 0);
    char mount[KERNEL_TMPFS_MOUNT_NAME];
    uint64_t gone_ino;
    int64_t offset;
    unsigned flags;
    CHECK_EQ(kernel_tmpfs_file_identity(&gone, mount, sizeof(mount), &gone_ino, &offset, &flags), 0);
    CHECK(!strcmp(mount, "/dev/shm"));

    Stream stream = {0};
    SnapshotWriter writer;
    snapshot_writer_init(&writer, collect, &stream);
    snapshot_begin(&writer, SNAPSHOT_TMPFS, SNAPSHOT_REQUIRED);
    CHECK_EQ(kernel_tmpfs_snapshot_save(fs, &writer), 0);
    snapshot_end(&writer);
    CHECK_EQ(snapshot_writer_finish(&writer), 0);
    snapshot_writer_release(&writer);

    SnapshotReader reader, payload;
    CHECK_EQ(snapshot_reader_init(&reader, stream.data, stream.size), 0);
    uint32_t type, section_flags;
    CHECK(snapshot_next(&reader, &type, &section_flags, &payload) > 0);
    CHECK_EQ(type, SNAPSHOT_TMPFS);
    char name[KERNEL_TMPFS_MOUNT_NAME];
    kernel_tmpfs_snapshot_name(&payload, name, sizeof(name));
    CHECK(!strcmp(name, "/dev/shm"));
    CHECK_EQ(kernel_tmpfs_snapshot_restore(restored, &payload), 0);
    GuestFdResource reopened;
    CHECK_EQ(kernel_tmpfs_open_node(restored, gone_ino, KOPEN_RDWR, 0, &reopened), 0);
    kernel_tmpfs_snapshot_finish(restored);
    free(stream.data);

    KernelStat before, after;
    CHECK_EQ(kernel_tmpfs_ops.stat(fs, (KernelFsNode){0}, "dir/file", 0, &before), 0);
    CHECK_EQ(kernel_tmpfs_ops.stat(restored, (KernelFsNode){0}, "dir/file", 0, &after), 0);
    CHECK(before.ino == after.ino && before.mode == after.mode && before.size == after.size &&
          after.nlink == 2 && before.mtime.sec == after.mtime.sec && before.mtime.nsec == after.mtime.nsec);
    CHECK_EQ(kernel_tmpfs_ops.stat(restored, (KernelFsNode){0}, "dir", 0, &after), 0);
    CHECK_EQ(after.mode, 040750);
    char target[32] = {0};
    CHECK_EQ(kernel_tmpfs_ops.readlink(restored, (KernelFsNode){0}, "link", target, sizeof(target)), 8);
    CHECK(!strcmp(target, "dir/file"));
    GuestFdResource copy = open_file(restored, "hard", KOPEN_RDONLY, 0);
    CHECK(same(&copy, "contents", 0) && same(&copy, "far", 3 * 4096));
    char hole[8], zero[8] = {0};
    CHECK_EQ(copy.ops->pread(copy.metadata, hole, sizeof(hole), 4096), 8);
    CHECK(!memcmp(hole, zero, sizeof(zero)));
    // The unlinked file lasts while the restored process holds it open, and has no name.
    CHECK(same(&reopened, "unlinked", 0));
    CHECK_EQ(reopened.ops->stat(reopened.metadata, &after), 0);
    CHECK_EQ(after.nlink, 0);
    guest_resource_close(copy);
    guest_resource_close(reopened);
    guest_resource_close(gone);
    guest_resource_close(file);
}

// A file of a TiB that holds a byte a MiB before its end: its object holds that page alone, which
// lseek's SEEK_DATA and SEEK_HOLE, st_blocks and a read say, and its snapshot holds that page, not
// the TiB, and restores so (core/host_memory.h, host_memory_extent; refactor/03-files.md, "稀疏文件").
static void test_sparse(KernelTmpFs *fs, KernelTmpFs *restored) {
    const int64_t tib = INT64_C(1) << 40, at = tib - (1 << 20) + 100, page = at & ~INT64_C(4095);
    GuestFdResource file = open_file(fs, "sparse", KOPEN_RDWR | KOPEN_CREAT, 0600);
    CHECK_EQ(file.ops->ftruncate(file.metadata, tib), 0);
    CHECK_EQ(file.ops->lseek(file.metadata, 0, KERNEL_SEEK_DATA), -LINUX_ENXIO);
    CHECK_EQ(file.ops->lseek(file.metadata, 0, KERNEL_SEEK_HOLE), 0);
    CHECK_EQ(put(&file, "h", at), 1);
    CHECK_EQ(file.ops->lseek(file.metadata, 0, KERNEL_SEEK_DATA), page);
    CHECK_EQ(file.ops->lseek(file.metadata, 0, KERNEL_SEEK_HOLE), 0);
    CHECK_EQ(file.ops->lseek(file.metadata, at, KERNEL_SEEK_DATA), at);
    CHECK_EQ(file.ops->lseek(file.metadata, at, KERNEL_SEEK_HOLE), page + 4096);
    CHECK_EQ(file.ops->lseek(file.metadata, page + 4096, KERNEL_SEEK_DATA), -LINUX_ENXIO);
    CHECK_EQ(file.ops->lseek(file.metadata, page + 4096, KERNEL_SEEK_HOLE), page + 4096);
    CHECK_EQ(file.ops->lseek(file.metadata, tib, KERNEL_SEEK_HOLE), -LINUX_ENXIO);
    KernelStat status;
    CHECK_EQ(file.ops->stat(file.metadata, &status), 0);
    CHECK(status.size == tib && status.blocks == 8);
    // A read across the hole and the page.
    static unsigned char bytes[65536];
    memset(bytes, 0xEE, sizeof(bytes));
    CHECK_EQ(file.ops->pread(file.metadata, bytes, sizeof(bytes), page - 32768), (int64_t)sizeof(bytes));
    CHECK_EQ(bytes[at - (page - 32768)], 'h');
    bytes[at - (page - 32768)] = 0;
    int zero = 1;
    for (size_t i = 0; i < sizeof(bytes); ++i) zero = zero && !bytes[i];
    CHECK(zero);

    Stream stream = {0};
    SnapshotWriter writer;
    snapshot_writer_init(&writer, collect, &stream);
    snapshot_begin(&writer, SNAPSHOT_TMPFS, SNAPSHOT_REQUIRED);
    CHECK_EQ(kernel_tmpfs_snapshot_save(fs, &writer), 0);
    snapshot_end(&writer);
    CHECK_EQ(snapshot_writer_finish(&writer), 0);
    snapshot_writer_release(&writer);
    // The byte's page (it is the only one not all zero), and the records around it.
    CHECK(stream.size < 4096 + 1024);
    SnapshotReader reader, payload;
    CHECK_EQ(snapshot_reader_init(&reader, stream.data, stream.size), 0);
    uint32_t type, section_flags;
    CHECK(snapshot_next(&reader, &type, &section_flags, &payload) > 0);
    char name[KERNEL_TMPFS_MOUNT_NAME];
    kernel_tmpfs_snapshot_name(&payload, name, sizeof(name));
    CHECK_EQ(kernel_tmpfs_snapshot_restore(restored, &payload), 0);
    kernel_tmpfs_snapshot_finish(restored);
    free(stream.data);
    GuestFdResource copy = open_file(restored, "sparse", KOPEN_RDONLY, 0);
    CHECK(same(&copy, "h", at));
    CHECK_EQ(copy.ops->lseek(copy.metadata, 0, KERNEL_SEEK_DATA), page);
    CHECK_EQ(copy.ops->lseek(copy.metadata, page, KERNEL_SEEK_HOLE), page + 4096);
    CHECK_EQ(copy.ops->stat(copy.metadata, &status), 0);
    CHECK(status.size == tib && status.blocks == 8);

    // A shrink gives the page back, and a grow does not bring it.
    CHECK_EQ(file.ops->ftruncate(file.metadata, 4096), 0);
    CHECK_EQ(file.ops->ftruncate(file.metadata, tib), 0);
    CHECK_EQ(file.ops->lseek(file.metadata, 0, KERNEL_SEEK_DATA), -LINUX_ENXIO);
    CHECK_EQ(file.ops->stat(file.metadata, &status), 0);
    CHECK_EQ(status.blocks, 0);
    guest_resource_close(copy);
    guest_resource_close(file);
}

// A file made at its full size and then written whole (an installer's ftruncate, then the bytes)
// has no hole left, and lseek says so; growing it again leaves one past the old end
// (tmpfs.c, settle_holes).
static void test_filled(KernelTmpFs *fs) {
    GuestFdResource file = open_file(fs, "filled", KOPEN_RDWR | KOPEN_CREAT, 0600);
    CHECK_EQ(file.ops->ftruncate(file.metadata, 3 * 4096), 0);
    CHECK_EQ(file.ops->lseek(file.metadata, 0, KERNEL_SEEK_HOLE), 0);
    static char page[4096];
    for (int i = 0; i < 3; ++i) {
        memset(page, 'a' + i, sizeof(page));
        CHECK_EQ(file.ops->pwrite(file.metadata, page, sizeof(page), (int64_t)(2 - i) * 4096), 4096);
    }
    CHECK_EQ(file.ops->lseek(file.metadata, 0, KERNEL_SEEK_DATA), 0);
    CHECK_EQ(file.ops->lseek(file.metadata, 0, KERNEL_SEEK_HOLE), 3 * 4096);
    CHECK(same(&file, "a", 2 * 4096) && same(&file, "c", 0));
    CHECK_EQ(file.ops->ftruncate(file.metadata, 5 * 4096), 0);
    CHECK_EQ(file.ops->lseek(file.metadata, 0, KERNEL_SEEK_HOLE), 3 * 4096);
    CHECK_EQ(file.ops->lseek(file.metadata, 3 * 4096, KERNEL_SEEK_DATA), -LINUX_ENXIO);
    char zero[8] = {0}, got[8];
    CHECK_EQ(file.ops->pread(file.metadata, got, sizeof(got), 4 * 4096), 8);
    CHECK(!memcmp(got, zero, sizeof(zero)));
    guest_resource_close(file);
}

static int hold_memory(Instance *instance, int64_t handle, int64_t *hold) {
    (void)instance;
    int copy = dup((int)handle);
    if (copy < 0) return -LINUX_EIO;
    *hold = copy;
    return 0;
}

static int fetch_memory(Instance *instance, int64_t hold, int release, int64_t *handle) {
    if (!release) return hold_memory(instance, hold, handle);
    *handle = hold;
    return 0;
}

static int release_memory(Instance *instance, int64_t hold) {
    (void)instance;
    return close((int)hold) ? -LINUX_EIO : 0;
}

static void test_memfd_snapshot(void) {
    enum { ADD_SEALS = 1033, GET_SEALS = 1034, SEAL_GROW = 4, ALLOW_SEALING = 2 };
    KernelInstanceShared *shared = test_instance_map();
    if (!shared) return;
    static KernelLocalInstance local;
    static GuestFdTable table;
    KernelTmpFs view = {0}, restored = {0};
    CHECK_EQ(kernel_local_instance_init(&local, shared, 1, NULL, NULL, NULL), 0);
    local.processes.self = 1;
    local.instance.hold_handle = hold_memory;
    local.instance.fetch_handle = fetch_memory;
    local.instance.release_handle = release_memory;
    guest_fd_table_init(&table);
    CHECK_EQ(kernel_tmpfs_attach(&view, &local.instance, "/dev/shm"), 0);
    CHECK_EQ(kernel_tmpfs_attach(&restored, NULL, "/dev/shm"), 0);

    char name[] = "snapshot-memfd";
    GuestRegion region = {.start = {(uintptr_t)name}, .size = sizeof(name), .permissions = GUEST_READ};
    GuestMemory memory = {.regions = &region, .region_count = 1};
    int fd = kernel_tmpfs_memfd_create(&local.instance, &table, &memory, (uintptr_t)name, ALLOW_SEALING);
    CHECK(fd >= 0);
    const GuestFdResource *file = guest_fd_get(&table, fd);
    if (!file) return;
    CHECK_EQ(put(file, "anon", 0), 4);
    CHECK_EQ(file->ops->fcntl(file->metadata, ADD_SEALS, SEAL_GROW), 0);
    KernelStat before;
    CHECK_EQ(file->ops->stat(file->metadata, &before), 0);

    Stream stream = {0};
    SnapshotWriter writer;
    snapshot_writer_init(&writer, collect, &stream);
    snapshot_begin(&writer, SNAPSHOT_TMPFS, SNAPSHOT_REQUIRED);
    CHECK_EQ(kernel_tmpfs_snapshot_save(&view, &writer), 0);
    snapshot_end(&writer);
    CHECK_EQ(snapshot_writer_finish(&writer), 0);
    snapshot_writer_release(&writer);

    SnapshotReader reader, payload;
    CHECK_EQ(snapshot_reader_init(&reader, stream.data, stream.size), 0);
    uint32_t type, section_flags;
    CHECK(snapshot_next(&reader, &type, &section_flags, &payload) > 0);
    char mount[KERNEL_TMPFS_MOUNT_NAME];
    kernel_tmpfs_snapshot_name(&payload, mount, sizeof(mount));
    CHECK_EQ(kernel_tmpfs_snapshot_restore(&restored, &payload), 0);
    GuestFdResource reopened = {0};
    int error = kernel_tmpfs_open_node(&restored, before.ino, KOPEN_RDWR, 0, &reopened);
    CHECK_EQ(error, 0);
    kernel_tmpfs_snapshot_finish(&restored);
    if (!error) {
        char label[64];
        KernelStat after;
        CHECK_EQ(reopened.ops->stat(reopened.metadata, &after), 0);
        CHECK_EQ(after.nlink, 0);
        CHECK_EQ(reopened.ops->describe(reopened.metadata, label, sizeof(label)), 0);
        CHECK(!strcmp(label, "/memfd:snapshot-memfd (deleted)"));
        CHECK(same(&reopened, "anon", 0));
        CHECK_EQ(reopened.ops->fcntl(reopened.metadata, GET_SEALS, 0), SEAL_GROW);
        CHECK_EQ(reopened.ops->ftruncate(reopened.metadata, 5), -LINUX_EPERM);
        guest_resource_close(reopened);
    }
    free(stream.data);

    // Model a last close paused after its wrapper ceased to be discoverable.
    // A concurrent transfer of the same open description installs a replacement
    // before the old wrapper's close callback releases its process hold.
    KernelObjectId id = {0};
    CHECK_EQ(kernel_tmpfs_share_file(file, NULL, 0, &id), 1);
    CHECK_EQ(kernel_object_inflight_take(local.instance.objects, id), 0);
    guest_description_forget(local.instance.description_files, id.index, guest_fd_file(&table, fd));
    int replacement = kernel_tmpfs_install_right(&local.instance, &table, id, 0);
    CHECK(replacement >= 0 && replacement != fd);
    CHECK_EQ(kernel_object_inflight_drop(local.instance.objects, id), 0);
    CHECK_EQ(guest_fd_close(&table, fd), 0);
    int held = kernel_object_held(local.instance.objects, id, local.processes.self);
    CHECK(held);
    if (held && replacement >= 0) CHECK(same(guest_fd_get(&table, replacement), "anon", 0));
    guest_fd_table_close_all(&table);
    CHECK(!kernel_object_held(local.instance.objects, id, local.processes.self));
    CHECK_EQ(kernel_tmpfs_destroy(&restored), 0);
    CHECK_EQ(kernel_tmpfs_destroy(&view), 0);
    kernel_local_instance_destroy(&local);
    test_instance_unmap(shared);
}

// The clean worker path: an fd table is sent ahead of the child, which adopts its reserved holds.
static void test_description_handoff(void) {
    KernelInstanceShared *shared = test_instance_map();
    if (!shared) return;
    static KernelLocalInstance parent, child;
    static KernelTmpFs parent_fs, child_fs;
    static GuestFdTable parent_table, child_table;
    static KernelFiles parent_files, child_files;
    CHECK_EQ(kernel_local_instance_init(&parent, shared, 1, NULL, NULL, NULL), 0);
    CHECK_EQ(kernel_local_instance_init(&child, shared, 0, NULL, NULL, NULL), 0);
    parent.processes.self = 1;
    child.processes.self = 2;
    CHECK_EQ(kernel_tmpfs_attach(&parent_fs, &parent.instance, "/dev/shm"), 0);
    CHECK_EQ(kernel_tmpfs_attach(&child_fs, &child.instance, "/dev/shm"), 0);
    guest_fd_table_init(&parent_table);
    guest_fd_table_init(&child_table);
    CHECK_EQ(kernel_files_init(&parent_files, &parent_table, GUEST_X86_64, NULL), 0);
    CHECK_EQ(kernel_files_init(&child_files, &child_table, GUEST_X86_64, NULL), 0);
    CHECK(kernel_files_mount(&parent_files, "/dev/shm", &kernel_tmpfs_ops, &parent_fs, (KernelFsNode){0}, 0));
    CHECK(kernel_files_mount(&child_files, "/dev/shm", &kernel_tmpfs_ops, &child_fs, (KernelFsNode){0}, 0));

    GuestFdResource file = open_file(&parent_fs, "description", KOPEN_CREAT | KOPEN_RDWR, 0600);
    GuestFdResource independent = open_file(&parent_fs, "description", KOPEN_RDONLY, 0);
    CHECK_EQ(guest_fd_install(&parent_table, 0, file, 0), 0);
    CHECK_EQ(guest_fd_dup_exact(&parent_table, 0, 1, GUEST_FD_CLOEXEC), 1);
    CHECK_EQ(file.ops->lseek(file.metadata, 7, SEEK_SET), 7);
    KernelHandoff handoff;
    kernel_handoff_init(&handoff, NULL);
    CHECK_EQ(kernel_handoff_put_files(&handoff, &parent_files, 0), 0);
    CHECK_EQ(kernel_handoff_finish(&handoff), 0);
    KernelProcess child_process = {.instance = &child.instance};
    CHECK_EQ(kernel_files_fork_prepare(&parent_files, 2, 0), 0);
    CHECK_EQ(kernel_files_fork_prepare(&parent_files, 2, 1), 0);
    CHECK_EQ(kernel_handoff_get_files(handoff.data, handoff.size, &child_files, &child_process, NULL, NULL, 0),
             -LINUX_ESTALE);
    CHECK_EQ(kernel_files_fork_prepare(&parent_files, 2, 0), 0);
    CHECK_EQ(kernel_handoff_get_files(handoff.data, handoff.size, &child_files, &child_process, NULL, NULL, 0), 0);
    kernel_handoff_release(&handoff);
    const GuestFdResource *inherited = guest_fd_get(&child_table, 1);
    CHECK(inherited && guest_fd_file(&child_table, 0) == guest_fd_file(&child_table, 1));
    if (!inherited) return;
    CHECK_EQ(guest_fd_get_flags(&child_table, 0), 0);
    CHECK_EQ(guest_fd_get_flags(&child_table, 1), GUEST_FD_CLOEXEC);
    CHECK_EQ(inherited->ops->lseek(inherited->metadata, 0, SEEK_CUR), 7);
    CHECK_EQ(inherited->ops->lseek(inherited->metadata, 3, SEEK_CUR), 10);
    CHECK_EQ(inherited->ops->set_flags(inherited->metadata, KOPEN_APPEND | KOPEN_NONBLOCK), 0);
    CHECK_EQ(file.ops->lseek(file.metadata, 0, SEEK_CUR), 10);
    CHECK_EQ(file.ops->get_flags(file.metadata), KOPEN_RDWR | KOPEN_APPEND | KOPEN_NONBLOCK);
    CHECK_EQ(independent.ops->lseek(independent.metadata, 0, SEEK_CUR), 0);
    CHECK_EQ(independent.ops->get_flags(independent.metadata), KOPEN_RDONLY);

    CHECK_EQ(kernel_tmpfs_ops.unlink(&parent_fs, (KernelFsNode){0}, "description", 0), 0);
    guest_fd_table_close_all(&parent_table);
    guest_resource_close(independent);
    CHECK_EQ(guest_fd_close(&child_table, 0), 0);
    KernelStat status;
    CHECK_EQ(inherited->ops->stat(inherited->metadata, &status), 0);
    CHECK_EQ(status.nlink, 0);
    CHECK_EQ(inherited->ops->lseek(inherited->metadata, 0, SEEK_CUR), 10);

    // The last worker dies without closing. The next tmpfs operation drops the inode.
    kernel_objects_process_gone(parent.instance.objects, 2);
    KernelStatfs usage;
    CHECK_EQ(kernel_tmpfs_ops.statfs(&parent_fs, (KernelFsNode){0}, ".", &usage), 0);
    CHECK_EQ(usage.f_ffree, KERNEL_TMPFS_NODES - 1);
    guest_fd_table_close_all(&child_table);
    kernel_local_instance_destroy(&child);
    kernel_local_instance_destroy(&parent);
    test_instance_unmap(shared);
}

// A bind mount's hold on its root is let go of by the broker as a process's mount namespace goes,
// while processes that hold the store's lock may be calling the broker: the release does not wait
// for the lock but is left in the store, and the lock's next holder does it (kernel_tmpfs_bind_reference).
static void test_bind_release_while_locked(void) {
    KernelInstanceShared *shared = test_instance_map();
    if (!shared) return;
    static KernelLocalInstance local;
    static KernelTmpFs view;
    CHECK_EQ(kernel_local_instance_init(&local, shared, 1, NULL, NULL, NULL), 0);
    local.processes.self = 1;
    local.instance.hold_handle = hold_memory;
    local.instance.fetch_handle = fetch_memory;
    local.instance.release_handle = release_memory;
    CHECK_EQ(kernel_tmpfs_attach(&view, &local.instance, "/binds"), 0);
    CHECK_EQ(kernel_tmpfs_ops.mkdir(&view, (KernelFsNode){0}, "held", 0755, NULL), 0);
    uint32_t slot = 0;
    uint64_t handle = 0;
    CHECK_EQ(kernel_tmpfs_bind(&view, (KernelFsNode){0}, "held", &slot, &handle), 0);
    CHECK_EQ(kernel_tmpfs_ops.unlink(&view, (KernelFsNode){0}, "held", 1), 0);
    KernelTmpStore *store = view.store;
    // Another holder has the lock: the release returns at once, and waits in the store.
    kernel_ptable_lock_word(&local.processes, &store->lock);
    kernel_tmpfs_release_bind(&local.instance, slot, handle);
    CHECK_EQ(atomic_load(&store->deferred_pending), 1);
    kernel_ptable_unlock_word(&store->lock);
    // The next to take the lock lets go of it.
    KernelStat root;
    CHECK_EQ(kernel_tmpfs_ops.stat(&view, (KernelFsNode){0}, "", 0, &root), 0);
    CHECK_EQ(atomic_load(&store->deferred_pending), 0);
    int left = 0;
    for (unsigned i = 0; i < KERNEL_TMPFS_DEFERRED; ++i) left += atomic_load(&store->deferred[i]) != 0;
    CHECK_EQ(left, 0);
    // With the lock free, the release is done there and then.
    CHECK_EQ(kernel_tmpfs_ops.mkdir(&view, (KernelFsNode){0}, "free", 0755, NULL), 0);
    CHECK_EQ(kernel_tmpfs_bind(&view, (KernelFsNode){0}, "free", &slot, &handle), 0);
    kernel_tmpfs_release_bind(&local.instance, slot, handle);
    CHECK_EQ(atomic_load(&store->deferred_pending), 0);
    CHECK_EQ(kernel_tmpfs_ops.unlink(&view, (KernelFsNode){0}, "free", 1), 0);
    CHECK_EQ(kernel_tmpfs_destroy(&view), 0);
    kernel_local_instance_destroy(&local);
    test_instance_unmap(shared);
}

// Mounts go under the mount space's lock, a word the broker waits for as it reaps: a process that
// holds it neither takes the store's lock nor asks the broker (refactor/13-broker.md, section
// 3.1). The mount, or the bind's hold, is left in the store for the lock's next holder; the
// broker, whose requests are calls, does it at once when the lock is free.
static void test_release_under_a_broker_word(void) {
    KernelInstanceShared *shared = test_instance_map();
    if (!shared) return;
    static KernelLocalInstance local;
    static KernelTmpFs view;
    CHECK_EQ(kernel_local_instance_init(&local, shared, 1, NULL, NULL, NULL), 0);
    local.processes.self = 1;
    local.instance.hold_handle = hold_memory;
    local.instance.fetch_handle = fetch_memory;
    local.instance.release_handle = release_memory;
    CHECK_EQ(kernel_tmpfs_attach(&view, &local.instance, "/words"), 0);
    KernelTmpStore *store = view.store;
    _Atomic uint32_t mounts_word = 0; // the mount space's lock, for one
    KernelStat root;

    KernelMountRecord record = {0};
    CHECK_EQ(kernel_tmpfs_type.mount(&local.instance, NULL, "tmpfs", "", &record), 0);
    assert(record.key < KERNEL_TMPFS_MOUNTS);
    CHECK(!strcmp(store->mounts[record.key].name, (const char *)record.options));
    kernel_ptable_lock_word(&local.processes, &mounts_word);
    CHECK(!kernel_ptable_may_ask_broker());
    kernel_tmpfs_type.unmount(&local.instance, &record, 0);
    kernel_ptable_unlock_word(&mounts_word);
    // Not done, and not forgotten.
    CHECK(!strcmp(store->mounts[record.key].name, (const char *)record.options));
    CHECK_EQ(store->mounts[record.key].retired, 0);
    CHECK_EQ(atomic_load(&store->deferred_pending), 1);
    CHECK_EQ(kernel_tmpfs_ops.stat(&view, (KernelFsNode){0}, "", 0, &root), 0);
    CHECK_EQ(atomic_load(&store->deferred_pending), 0);
    CHECK_EQ(store->mounts[record.key].name[0], 0);
    for (unsigned i = 0; i < KERNEL_TMPFS_UNMOUNTS; ++i) CHECK_EQ(atomic_load(&store->unmounts[i].state), 0);
    // A record whose mount is gone, and its slot another mount's, retires nothing.
    KernelMountRecord stale = record, next = {0};
    CHECK_EQ(kernel_tmpfs_type.mount(&local.instance, NULL, "tmpfs", "", &next), 0);
    CHECK_EQ(next.key, stale.key);
    assert(next.key < KERNEL_TMPFS_MOUNTS);
    kernel_ptable_lock_word(&local.processes, &mounts_word);
    kernel_tmpfs_type.unmount(&local.instance, &stale, 0);
    kernel_ptable_unlock_word(&mounts_word);
    CHECK_EQ(kernel_tmpfs_ops.stat(&view, (KernelFsNode){0}, "", 0, &root), 0);
    CHECK(!strcmp(store->mounts[next.key].name, (const char *)next.options));

    // A bind's hold, the same.
    CHECK_EQ(kernel_tmpfs_ops.mkdir(&view, (KernelFsNode){0}, "held", 0755, NULL), 0);
    uint32_t slot = 0;
    uint64_t handle = 0;
    CHECK_EQ(kernel_tmpfs_bind(&view, (KernelFsNode){0}, "held", &slot, &handle), 0);
    CHECK_EQ(kernel_tmpfs_ops.unlink(&view, (KernelFsNode){0}, "held", 1), 0);
    kernel_ptable_lock_word(&local.processes, &mounts_word);
    kernel_tmpfs_release_bind(&local.instance, slot, handle);
    kernel_ptable_unlock_word(&mounts_word);
    CHECK_EQ(atomic_load(&store->deferred_pending), 1);
    CHECK_EQ(kernel_tmpfs_ops.stat(&view, (KernelFsNode){0}, "", 0, &root), 0);
    CHECK_EQ(atomic_load(&store->deferred_pending), 0);

    // The broker's process, under the same word: at once with the lock free, left in the store
    // with the lock taken (by a process that may be waiting for the broker's answer).
    CHECK_EQ(kernel_tmpfs_type.mount(&local.instance, NULL, "tmpfs", "", &record), 0);
    assert(record.key < KERNEL_TMPFS_MOUNTS && record.key != next.key);
    local.processes.broker = 1;
    kernel_ptable_lock_word(&local.processes, &mounts_word);
    kernel_tmpfs_type.unmount(&local.instance, &next, 0);
    CHECK_EQ(store->mounts[next.key].name[0], 0);
    CHECK_EQ(atomic_load(&store->deferred_pending), 0);
    _Atomic uint32_t *taken = &store->lock;
    atomic_store(taken, 77); // another process's
    kernel_tmpfs_type.unmount(&local.instance, &record, 0);
    atomic_store(taken, 0);
    kernel_ptable_unlock_word(&mounts_word);
    CHECK(!strcmp(store->mounts[record.key].name, (const char *)record.options));
    CHECK_EQ(atomic_load(&store->deferred_pending), 1);
    local.processes.broker = 0;
    CHECK_EQ(kernel_tmpfs_ops.stat(&view, (KernelFsNode){0}, "", 0, &root), 0);
    CHECK_EQ(store->mounts[record.key].name[0], 0);

    CHECK_EQ(kernel_tmpfs_destroy(&view), 0);
    kernel_local_instance_destroy(&local);
    test_instance_unmap(shared);
}

int main(void) {
    static KernelTmpFs fs, restored;
    CHECK_EQ(kernel_tmpfs_attach(&fs, NULL, "/dev/shm"), 0);
    CHECK_EQ(kernel_tmpfs_attach(&restored, NULL, "/dev/shm"), 0);
    test_mapping(&fs);
    test_snapshot(&fs, &restored);
    static KernelTmpFs sparse, sparse_restored;
    CHECK_EQ(kernel_tmpfs_attach(&sparse, NULL, "/sparse"), 0);
    CHECK_EQ(kernel_tmpfs_attach(&sparse_restored, NULL, "/sparse"), 0);
    test_sparse(&sparse, &sparse_restored);
    test_filled(&sparse);
    test_description_handoff();
    test_memfd_snapshot();
    test_bind_release_while_locked();
    test_release_under_a_broker_word();
    return check_result();
}
