// tmpfs files whose bytes are host memory objects (core/fs/tmpfs.h, core/host_memory.h): a
// MAP_SHARED mapping of the object and the file's read and write see one copy, growth reads as
// zero, and a snapshot of the tree (SNAPSHOT_TMPFS) restores into an empty tmpfs of the same name,
// unlinked files that are still open included.

#include "check.h"
#include "errno_map.h"
#include "fs/tmpfs.h"
#include "snapshot.h"

#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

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
    CHECK_EQ(kernel_tmpfs_ops.open(fs, (KernelFsNode){0}, path, flags, mode, &opened), 0);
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
    CHECK_EQ(kernel_tmpfs_ops.open(fs, (KernelFsNode){0}, "segment", KOPEN_RDWR | KOPEN_CREAT | KOPEN_EXCL, 0600, &again),
             -LINUX_EEXIST);
    CHECK_EQ(file.ops->ftruncate(file.metadata, 8192), 0);
    int64_t handle;
    uint64_t capacity, inode;
    CHECK_EQ(file.ops->memory_object(file.metadata, 8192, &handle, &capacity, &inode), 0);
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
    CHECK_EQ(kernel_tmpfs_ops.mkdir(fs, (KernelFsNode){0}, "dir", 0750), 0);
    GuestFdResource file = open_file(fs, "dir/file", KOPEN_RDWR | KOPEN_CREAT, 0640);
    CHECK_EQ(put(&file, "contents", 0), 8);
    CHECK_EQ(put(&file, "far", 3 * 4096), 3);
    CHECK_EQ(kernel_tmpfs_ops.symlink(fs, "dir/file", (KernelFsNode){0}, "link"), 0);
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

int main(void) {
    static KernelTmpFs fs, restored;
    CHECK_EQ(kernel_tmpfs_attach(&fs, NULL, "/dev/shm"), 0);
    CHECK_EQ(kernel_tmpfs_attach(&restored, NULL, "/dev/shm"), 0);
    test_mapping(&fs);
    test_snapshot(&fs, &restored);
    return check_result();
}
