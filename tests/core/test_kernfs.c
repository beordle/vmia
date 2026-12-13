// The kernel's own file systems (core/kernfs.h), mounted on a mount table (core/fs/builtin.h) over a
// tmpfs root, through core's path resolution.

#include "abi_wire.h"
#include "check.h"
#include "instance.h"
#include "linux_errno.h"
#include "core/event/epoll.h"
#include "core/task/task.h"
#include "core/task/memory_usage.h"
#include "core/event/pipe.h"
#include "core/instance/instance.h"
#include "fs/builtin.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int64_t pid(void) { return 42; }
static int64_t ppid(void) { return 1; }


static const KernelFileOps *ops_of(GuestFdTable *table, int fd) {
    const GuestFdResource *resource = guest_fd_get(table, fd);
    return resource ? resource->ops : NULL;
}

static void *object_of(GuestFdTable *table, int fd) { return guest_fd_get(table, fd)->metadata; }

static int64_t read_fd(GuestFdTable *table, int fd, char *buffer, size_t length) {
    return ops_of(table, fd)->read(object_of(table, fd), buffer, length, 0);
}

static int64_t write_fd(GuestFdTable *table, int fd, const char *text) {
    return ops_of(table, fd)->write(object_of(table, fd), text, strlen(text), 0);
}

// Every name a directory descriptor lists, as " a b c".
static void list_fd(GuestFdTable *table, int fd, char *out, size_t cap) {
    uint8_t buffer[4096];
    out[0] = 0;
    int64_t length = ops_of(table, fd)->getdents(object_of(table, fd), buffer, sizeof(buffer));
    for (int64_t offset = 0; offset < length;) {
        uint16_t record;
        memcpy(&record, buffer + offset + 16, 2);
        strncat(out, " ", cap - strlen(out) - 1);
        strncat(out, (const char *)buffer + offset + 19, cap - strlen(out) - 1);
        offset += record;
    }
}

static KernelFiles files;

// The path-based calls the tests make, as core/fd/sys_file.c makes them on the mount table.
static int at(const char *path, unsigned flags, KernelPath *out) {
    return kernel_path_resolve(&files, KERNEL_AT_FDCWD, path, flags, out);
}

static int64_t try_open(const char *path, int dir_required, uint64_t kflags, uint32_t mode) {
    KernelPath resolved;
    int error = at(path, kflags & KOPEN_NOFOLLOW ? 0 : KERNEL_PATH_FOLLOW, &resolved);
    if (error) return error;
    if (dir_required || resolved.trailing_slash) kflags |= KOPEN_DIRECTORY;
    KernelOpened opened;
    const KernelMount *mount = resolved.mount;
    error = mount->ops->open ? mount->ops->open(mount->fs, resolved.node, resolved.rest, kflags, mode, NULL, &opened)
                             : -LINUX_EPERM;
    kernel_path_release(&resolved);
    return error ? error : kernel_files_install(files.table, &opened, kflags);
}

static int64_t try_stat(const char *path, int nofollow, KernelStat *out) {
    KernelPath resolved;
    int error = at(path, nofollow ? 0 : KERNEL_PATH_FOLLOW, &resolved);
    if (error) return error;
    const KernelMount *mount = resolved.mount;
    error = mount->ops->stat(mount->fs, resolved.node, resolved.rest, nofollow, out);
    if (error == KERNEL_FS_STAT_OPENED) {
        KernelOpened opened;
        error = mount->ops->open(mount->fs, resolved.node, resolved.rest, KOPEN_PATH, 0, NULL, &opened);
        const GuestFdResource *resource = error ? NULL : kernel_opened_resource(&opened);
        if (resource) error = resource->ops->stat(resource->metadata, out);
        if (resource) kernel_opened_release(&opened);
    }
    kernel_path_release(&resolved);
    return error;
}

static int64_t try_readlink(const char *path, char *out, size_t cap) {
    KernelPath resolved;
    int64_t result = at(path, 0, &resolved);
    if (result) return result;
    const KernelMount *mount = resolved.mount;
    result = mount->ops->readlink ? mount->ops->readlink(mount->fs, resolved.node, resolved.rest, out, cap)
                                  : -LINUX_EINVAL;
    kernel_path_release(&resolved);
    return result;
}

static int64_t try_mkdir(const char *path, uint32_t mode) {
    KernelPath resolved;
    int error = at(path, KERNEL_PATH_ENTRY, &resolved);
    if (error) return error;
    const KernelMount *mount = resolved.mount;
    error = mount->ops->mkdir ? mount->ops->mkdir(mount->fs, resolved.node, resolved.rest, mode, NULL) : -LINUX_EPERM;
    kernel_path_release(&resolved);
    return error;
}

static int64_t try_unlink(const char *path, int remove_directory) {
    KernelPath resolved;
    int error = at(path, KERNEL_PATH_ENTRY, &resolved);
    if (error) return error;
    const KernelMount *mount = resolved.mount;
    error = mount->ops->unlink ? mount->ops->unlink(mount->fs, resolved.node, resolved.rest, remove_directory)
                               : -LINUX_EPERM;
    kernel_path_release(&resolved);
    return error;
}

static int64_t try_rename(const char *from, const char *to) {
    KernelPath source, target;
    int error = at(from, KERNEL_PATH_ENTRY, &source);
    if (error) return error;
    if (!(error = at(to, KERNEL_PATH_ENTRY, &target))) {
        const KernelMount *mount = source.mount;
        error = mount != target.mount ? -LINUX_EXDEV
                : mount->ops->rename ? mount->ops->rename(mount->fs, source.node, source.rest, target.node, target.rest, 0)
                                     : -LINUX_EPERM;
        kernel_path_release(&target);
    }
    kernel_path_release(&source);
    return error;
}

static int64_t try_symlink(const char *target, const char *path) {
    KernelPath resolved;
    int error = at(path, KERNEL_PATH_ENTRY, &resolved);
    if (error) return error;
    const KernelMount *mount = resolved.mount;
    error = mount->ops->symlink ? mount->ops->symlink(mount->fs, target, resolved.node, resolved.rest, NULL) : -LINUX_EPERM;
    kernel_path_release(&resolved);
    return error;
}

static int64_t try_statfs(const char *path, KernelStatfs *out) {
    KernelPath resolved;
    int error = at(path, KERNEL_PATH_FOLLOW, &resolved);
    if (error) return error;
    const KernelMount *mount = resolved.mount;
    error = mount->ops->statfs ? mount->ops->statfs(mount->fs, resolved.node, resolved.rest, out) : -LINUX_ENOSYS;
    kernel_path_release(&resolved);
    return error;
}

static void check_tmpfs(KernelBuiltinMounts *vfs, GuestFdTable *table) {
    char buffer[256];
    CHECK_EQ(try_mkdir("/tmp/a", 0755), 0);
    CHECK_EQ(try_mkdir("/tmp/a", 0755), -LINUX_EEXIST);
    CHECK_EQ(try_mkdir("/tmp/missing/b", 0755), -LINUX_ENOENT);
    int fd = (int)try_open("/tmp/a/file", 0, KOPEN_RDWR | KOPEN_CREAT, 0600);
    CHECK(fd >= 0);
    CHECK_EQ(write_fd(table, fd, "hello"), 5);
    CHECK_EQ(ops_of(table, fd)->pread(object_of(table, fd), buffer, sizeof(buffer), 1), 4);
    CHECK(!memcmp(buffer, "ello", 4));
    guest_fd_close(table, fd);
    CHECK_EQ(try_open("/tmp/a/file", 0, KOPEN_RDWR | KOPEN_CREAT | KOPEN_EXCL, 0600), -LINUX_EEXIST);
    CHECK_EQ(try_open("/tmp/a/file", 1, KOPEN_RDONLY, 0), -LINUX_ENOTDIR);

    KernelStat status;
    CHECK_EQ(try_stat("/tmp/a/file", 0, &status), 0);
    CHECK_EQ(status.mode, 0100600u);
    CHECK_EQ(status.size, 5);

    // A directory descriptor of tmpfs is a starting point for relative paths.
    int dir = (int)try_open("/tmp/a", 0, KOPEN_RDONLY | KOPEN_DIRECTORY, 0);
    CHECK(dir >= 0);
    CHECK_EQ(kernel_files_directory_path(&files, dir, buffer, sizeof(buffer)), 0);
    CHECK(!strcmp(buffer, "/tmp/a"));
    KernelPath path;
    CHECK_EQ(kernel_path_resolve(&files, dir, "file", 0, &path), 0);
    CHECK(path.mount->ops == &kernel_tmpfs_ops && path.node_owned && !strcmp(path.rest, "file"));
    CHECK_EQ(path.mount->ops->stat(path.mount->fs, path.node, path.rest, 0, &status), 0);
    CHECK_EQ(status.size, 5);
    kernel_path_release(&path);
    list_fd(table, dir, buffer, sizeof(buffer));
    CHECK(!strcmp(buffer, " . .. file"));

    // Renames keep open directories working, and a directory cannot move below itself.
    CHECK_EQ(try_mkdir("/tmp/a/sub", 0755), 0);
    CHECK_EQ(try_rename("/tmp/a", "/tmp/a/sub/x"), -LINUX_EINVAL);
    CHECK_EQ(try_rename("/tmp/a", "/tmp/b"), 0);
    CHECK_EQ(kernel_files_directory_path(&files, dir, buffer, sizeof(buffer)), 0);
    CHECK(!strcmp(buffer, "/tmp/b"));
    CHECK_EQ(try_rename("/tmp/b/file", "/dev/shm/file"), -LINUX_EXDEV);
    CHECK_EQ(try_rename("/tmp/b/file", "/file"), -LINUX_EXDEV);

    CHECK_EQ(try_symlink("file", "/tmp/b/link"), 0);
    CHECK_EQ(try_readlink("/tmp/b/link", buffer, sizeof(buffer)), 4);
    CHECK(!memcmp(buffer, "file", 4));
    CHECK_EQ(try_readlink("/tmp/b/file", buffer, sizeof(buffer)), -LINUX_EINVAL);

    CHECK_EQ(try_unlink("/tmp/b", 1), -LINUX_ENOTEMPTY);
    CHECK_EQ(try_unlink("/tmp/b/sub", 0), -LINUX_EISDIR);
    CHECK_EQ(try_unlink("/tmp/b/sub", 1), 0);
    CHECK_EQ(try_unlink("/tmp/b/file", 0), 0);
    CHECK_EQ(try_unlink("/tmp/b/link", 0), 0);
    CHECK_EQ(try_unlink("/tmp/b", 1), 0);
    // The removed directory is still open: it has no path and takes no new entries.
    CHECK(kernel_files_directory_path(&files, dir, buffer, sizeof(buffer)) < 0);
    CHECK_EQ(kernel_tmpfs_ops.mkdir(&vfs->tmp, (KernelFsNode){0, 0}, "b/c", 0755, NULL), -LINUX_ENOENT);
    guest_fd_close(table, dir);

    KernelStatfs statfs;
    CHECK_EQ(try_statfs("/dev/shm", &statfs), 0);
    CHECK_EQ(statfs.f_type, LINUX_TMPFS_MAGIC);
}

static void check_procfs(GuestFdTable *table) {
    char buffer[512];
    CHECK_EQ(try_readlink("/proc/self", buffer, sizeof(buffer)), 2);
    CHECK(!memcmp(buffer, "42", 2));
    CHECK_EQ(try_readlink("/proc/self/exe", buffer, sizeof(buffer)), 8);
    CHECK(!memcmp(buffer, "/bin/app", 8));

    int fd = (int)try_open("/proc/42/status", 0, KOPEN_RDONLY, 0);
    CHECK(fd >= 0);
    int64_t length = read_fd(table, fd, buffer, sizeof(buffer) - 1);
    CHECK(length > 0);
    buffer[length > 0 ? length : 0] = 0;
    CHECK(strstr(buffer, "Name:\tapp\n") && strstr(buffer, "Pid:\t42\n"));
    CHECK_EQ(try_open("/proc/self/status", 0, KOPEN_WRONLY, 0), -LINUX_EACCES);

    int cmdline = (int)try_open("/proc/self/cmdline", 0, KOPEN_RDONLY, 0);
    CHECK_EQ(read_fd(table, cmdline, buffer, sizeof(buffer)), 9);
    CHECK(!memcmp(buffer, "/bin/app\0", 9));
    guest_fd_close(table, cmdline);

    // A magic link opens the open file it names, not a new one.
    int again = (int)try_open("/proc/self/fd/3", 0, KOPEN_RDONLY, 0);
    CHECK(again >= 0 && again != fd);
    CHECK(guest_fd_file(table, again) == guest_fd_file(table, fd));
    CHECK_EQ(try_open("/proc/self/fd/99", 0, KOPEN_RDONLY, 0), -LINUX_ENOENT);
    // stat follows it to that file; lstat sees the link.
    KernelStat status;
    CHECK_EQ(try_stat("/proc/self/fd/3", 0, &status), 0);
    CHECK_EQ(status.mode, 0100444u);
    CHECK_EQ(try_stat("/proc/self/fd/3", 1, &status), 0);
    CHECK_EQ(status.mode, 0120700u);
    guest_fd_close(table, again);

    int listing = (int)try_open("/proc/self/fd", 0, KOPEN_RDONLY, 0);
    list_fd(table, listing, buffer, sizeof(buffer));
    // The listing is taken at open, before the listing's own descriptor exists.
    CHECK(!strcmp(buffer, " . .. 0 1 2 3"));
    CHECK_EQ(kernel_files_directory_path(&files, listing, buffer, sizeof(buffer)), 0);
    CHECK(!strcmp(buffer, "/proc/42/fd")); // "self" is a link, which open followed
    // Relative paths from a procfs directory: below it, from it; above it, from the mount root.
    KernelPath path;
    CHECK_EQ(kernel_path_resolve(&files, listing, "0", 0, &path), 0);
    CHECK(path.mount->ops == &kernel_procfs_ops && path.node_owned && !strcmp(path.rest, "0"));
    CHECK_EQ(path.mount->ops->stat(path.mount->fs, path.node, path.rest, 1, &status), 0);
    CHECK_EQ(status.mode, 0120700u);
    kernel_path_release(&path);
    CHECK_EQ(kernel_path_resolve(&files, listing, "../maps", 0, &path), 0);
    CHECK(path.mount->ops == &kernel_procfs_ops && !path.node_owned && !strcmp(path.rest, "42/maps"));
    CHECK_EQ(path.mount->ops->stat(path.mount->fs, path.node, path.rest, 0, &status), 0);
    CHECK_EQ(status.mode, 0100444u);
    kernel_path_release(&path);
    guest_fd_close(table, listing);
    guest_fd_close(table, fd);

    CHECK_EQ(try_stat("/proc/missing", 0, &status), -LINUX_ENOENT);
    CHECK_EQ(try_mkdir("/proc/x", 0755), -LINUX_EPERM);

    // The descriptor links name what is open: a file by its path, any other object as Linux does.
    char link[64], expected[64];
    int tmp = (int)try_open("/tmp/named", 0, KOPEN_RDWR | KOPEN_CREAT, 0600);
    snprintf(link, sizeof(link), "/proc/self/fd/%d", tmp);
    int64_t size = try_readlink(link, buffer, sizeof(buffer));
    CHECK(size == 10 && !memcmp(buffer, "/tmp/named", 10));
    guest_fd_close(table, tmp);
    int ends[2];
    CHECK_EQ(kernel_pipe_create(table, 0, ends), 0);
    CHECK_EQ(ops_of(table, ends[0])->stat(object_of(table, ends[0]), &status), 0);
    snprintf(link, sizeof(link), "/proc/self/fd/%d", ends[0]);
    snprintf(expected, sizeof(expected), "pipe:[%llu]", (unsigned long long)status.ino);
    size = try_readlink(link, buffer, sizeof(buffer));
    CHECK(size == (int64_t)strlen(expected) && !memcmp(buffer, expected, strlen(expected)));
    guest_fd_close(table, ends[0]);
    guest_fd_close(table, ends[1]);
    int event = (int)kernel_eventfd_create(table, 0, 0);
    snprintf(link, sizeof(link), "/proc/self/fd/%d", event);
    size = try_readlink(link, buffer, sizeof(buffer));
    CHECK(size == 20 && !memcmp(buffer, "anon_inode:[eventfd]", 20));
    guest_fd_close(table, event);
}

// The text of the file at `path`, or "" with the errno of opening it in *error.
static void read_path(GuestFdTable *table, const char *path, char *buffer, size_t cap, int *error) {
    int fd = (int)try_open(path, 0, KOPEN_RDONLY, 0);
    *error = fd < 0 ? fd : 0;
    int64_t length = fd < 0 ? 0 : read_fd(table, fd, buffer, cap - 1);
    buffer[length > 0 ? length : 0] = 0;
    if (fd >= 0) guest_fd_close(table, fd);
}

// Report all pages except the first of the second alias. A hole in one
// mapping must not subtract a page present in another mapping.
static unsigned scans;
static int64_t resident_bits(const GuestMemory *memory, uint64_t bytes, uint64_t *bits) {
    ++scans;
    if (!bits) {
        CHECK_EQ(memory->region_count, 2);
        CHECK_EQ(bytes, 3 * 4096); // stack, image-backed private page, untracked page
        return (int64_t)bytes;
    }
    CHECK_EQ(memory->region_count, 1);
    CHECK_EQ(memory->stack.size, 0);
    size_t first = memory->regions[0].offset == 63 * 4096 ? 1 : 0;
    for (size_t i = first; i < bytes / 4096; ++i) bits[i / 64] |= UINT64_C(1) << (i % 64);
    return (int64_t)(bytes - first * 4096);
}

static void check_memory_summary(Instance *instance, GuestFdTable *table) {
    const uint64_t big = UINT64_C(1024) * 1024 * 1024;
    GuestRegion regions[] = {
        {.size = 4096, .object = {2, 7}},
        {.size = 4096, .permissions = GUEST_SHARED},
        {.size = 70 * 4096, .permissions = GUEST_SHARED, .object = {2, 7}, .offset = 4096},
        {.size = 68 * 4096, .permissions = GUEST_SHARED, .object = {2, 7}, .offset = 63 * 4096},
        {.size = 4096, .permissions = GUEST_SHARED, .object = {2, 8}, .offset = 4096},
        {.size = big, .permissions = GUEST_SHARED, .object = {3, 1}, .offset = UINT64_C(1) << 42},
    };
    GuestMemory memory = {.regions = regions, .region_count = sizeof(regions) / sizeof(*regions),
                          .stack = {.size = 4096}, .page_size = 4096};
    HostMem mem = {.resident = resident_bits};
    Host host = {.mem = &mem};
    KernelProcess process = {.instance = instance, .pid = 42, .host = &host, .memory = &memory};
    KernelTask task = {.process = &process, .tid = 42};
    kernel_locks_init(&process.locks);
    KernelTask *saved = kernel_current;
    kernel_current = &task;
    KernelProcessTable *pt = instance->processes;
    kernel_ptable_mappings(pt, 43, 0, 1);
    kernel_ptable_mappings(pt, 42, big + 142 * 4096, 1);
    kernel_ptable_sample(pt, (KernelUsageSample){.capacity = 2 * big}, 2);
    KernelStat st;
    CHECK_EQ(try_stat("/proc/meminfo", 0, &st), 0);
    char buffer[1024];
    int error;
    read_path(table, "/proc/stat", buffer, sizeof(buffer), &error);
    CHECK(!error && !scans);
    read_path(table, "/proc/meminfo", buffer, sizeof(buffer), &error);
    CHECK(!error && strstr(buffer, "Shmem: 1049100 kB"));
    CHECK(scans > 5); // 1 GiB, larger than one transfer
    unsigned once = scans;
    KernelUsageSample sample;
    CHECK(kernel_ptable_usage(pt, &sample));
    CHECK_EQ(kernel_memory_usage(&task, &sample), 0);
    // Object (2,7) covers [1,71) union [63,131). Generation 8 adds one.
    CHECK_EQ(sample.memory.shared, big + 131 * 4096);
    CHECK_EQ(sample.memory.resident, big + 134 * 4096);
    CHECK_EQ(scans, once);
    kernel_current = saved;
}

static unsigned resident_queries;
static int64_t count_resident(const GuestMemory *memory, uint64_t mapped, uint64_t *bits) {
    CHECK(!bits);
    CHECK_EQ(memory->page_size, 4096);
    CHECK_EQ(mapped, 8192);
    ++resident_queries;
    return 4096;
}

static void check_resident_cache(Instance *instance, GuestFdTable *table) {
    HostMem mem = {.resident = count_resident};
    Host host = {.mem = &mem};
    GuestMemory memory = {.page_size = 4096};
    KernelProcess process = {.instance = instance, .pid = 42, .host = &host, .memory = &memory};
    KernelTask task = {.process = &process, .tid = 42};
    kernel_locks_init(&process.locks);
    KernelTask *saved = kernel_current;
    kernel_current = &task;
    kernel_ptable_mappings(instance->processes, 42, 8192, 1);
    KernelStat st;
    int error;
    char buffer[2048];
    CHECK_EQ(try_stat("/proc/42/status", 0, &st), 0);
    read_path(table, "/proc/42/comm", buffer, sizeof(buffer), &error);
    CHECK(!error && resident_queries == 0);
    read_path(table, "/proc/42/stat", buffer, sizeof(buffer), &error);
    CHECK(!error && strstr(buffer, " 8192 1 "));
    read_path(table, "/proc/42/status", buffer, sizeof(buffer), &error);
    CHECK(!error && strstr(buffer, "VmRSS:\t4 kB\n"));
    read_path(table, "/proc/42/statm", buffer, sizeof(buffer), &error);
    CHECK(!error && !strcmp(buffer, "2 1 0 0 0 0 0\n"));
    CHECK_EQ(resident_queries, 1);
    kernel_ptable_mappings(instance->processes, 42, 8192, 1);
    read_path(table, "/proc/42/statm", buffer, sizeof(buffer), &error);
    CHECK(!error && resident_queries == 2);
    kernel_current = saved;
}

// Every process of the instance's table has its /proc/PID; what only its own memory holds is
// the process's alone.
static void check_procfs_processes(KernelBuiltinMounts *vfs, GuestFdTable *table) {
    KernelPidTable *records = calloc(1, sizeof(*records));
    kernel_ptable_format(records);
    KernelProcessTable processes;
    kernel_ptable_attach(&processes, records, NULL, NULL);
    Instance instance = {.processes = &processes};
    vfs->proc.instance = &instance;
    // This process is 42, a session's first; 43 is its child running another program, with a
    // second thread, and 44 its child that ended.
    CHECK_EQ(kernel_ptable_add_process(&processes, 42, 0, 17, 0, 0, "/bin/app"), 42);
    CHECK_EQ(kernel_ptable_add_process(&processes, 43, 42, 17, 0, 0, NULL), 43);
    char *argv[] = {"sleep", "30", NULL};
    CHECK_EQ(kernel_ptable_set_program(&processes, 43, "/bin/sleep", "/bin/busybox", 2, argv, NULL), 0);
    int32_t thread = kernel_ptable_add_thread(&processes, 43, 0);
    CHECK(thread > 0);
    CHECK_EQ(kernel_ptable_add_process(&processes, 45, 42, 17, 0, 0, NULL), 45);
    kernel_ptable_exit(&processes, 45, 3 << 8);

    char buffer[1024];
    int listing = (int)try_open("/proc", 0, KOPEN_RDONLY, 0);
    list_fd(table, listing, buffer, sizeof(buffer));
    guest_fd_close(table, listing);
    CHECK(strstr(buffer, " self ") && strstr(buffer, " 42 43 45"));
    CHECK(!strstr(buffer, " 44")); // a thread has no entry of its own here, as on Linux

    // A thread shows R until it says it sleeps (kernel_task_sleeping); the process shows its
    // first thread's state.
    int error;
    read_path(table, "/proc/43/stat", buffer, sizeof(buffer), &error);
    CHECK(!error && !strncmp(buffer, "43 (sleep) R 42 42 42 0 -1 ", 27));
    uint32_t slot = 0;
    kernel_ptable_set_sleeping(&processes, 43, &slot, 1);
    read_path(table, "/proc/43/stat", buffer, sizeof(buffer), &error);
    CHECK(!error && !strncmp(buffer, "43 (sleep) S 42 42 42 0 -1 ", 27));
    read_path(table, "/proc/43/status", buffer, sizeof(buffer), &error);
    CHECK(strstr(buffer, "Name:\tsleep\n") && strstr(buffer, "PPid:\t42\n") && strstr(buffer, "Threads:\t2\n"));
    CHECK(!strstr(buffer, "VmSize")); // no published memory yet
    CHECK_EQ(kernel_ptable_set_host(&processes, 43, 200, 0), 0);
    kernel_ptable_mappings(&processes, 43, 12 * 4096, 1);
    kernel_ptable_sample_worker(&processes, 200, 250000000, 30000000);
    KernelPidRecord owner;
    CHECK_EQ(kernel_ptable_get(&processes, 43, &owner), 0);
    CHECK_EQ(kernel_ptable_resident(&processes, 43, owner.identity, 5 * 4096, 100), 0);
    read_path(table, "/proc/43/stat", buffer, sizeof(buffer), &error);
    CHECK(!error && strstr(buffer, " 25 3 0 0 20 0 2 0 ") && strstr(buffer, " 49152 5 "));
    read_path(table, "/proc/43/status", buffer, sizeof(buffer), &error);
    CHECK(!error && strstr(buffer, "VmSize:\t48 kB\nVmRSS:\t20 kB\n"));
    read_path(table, "/proc/43/statm", buffer, sizeof(buffer), &error);
    CHECK(!error && !strcmp(buffer, "12 5 0 0 0 0 0\n"));
    read_path(table, "/proc/43/cmdline", buffer, sizeof(buffer), &error);
    CHECK(!error && !memcmp(buffer, "sleep\0" "30\0", 9));
    read_path(table, "/proc/43/comm", buffer, sizeof(buffer), &error);
    CHECK(!strcmp(buffer, "sleep\n"));
    CHECK_EQ(try_readlink("/proc/43/exe", buffer, sizeof(buffer)), 12);
    CHECK(!memcmp(buffer, "/bin/busybox", 12));
    // What lives in the other process's memory: EACCES, as for a process that is not dumpable.
    read_path(table, "/proc/43/environ", buffer, sizeof(buffer), &error);
    CHECK_EQ(error, -LINUX_EACCES);
    read_path(table, "/proc/43/maps", buffer, sizeof(buffer), &error);
    CHECK_EQ(error, -LINUX_EACCES);
    CHECK_EQ(try_open("/proc/43/fd", 1, KOPEN_RDONLY, 0), -LINUX_EACCES);
    CHECK_EQ(try_readlink("/proc/43/cwd", buffer, sizeof(buffer)), -LINUX_EACCES);
    CHECK_EQ(try_readlink("/proc/43/fd/0", buffer, sizeof(buffer)), -LINUX_EACCES);
    KernelStat status;
    CHECK_EQ(try_stat("/proc/43/cwd", 1, &status), 0); // the link is there to see
    CHECK_EQ(status.mode, 0120777u);
    CHECK_EQ(try_stat("/proc/43", 0, &status), 0);
    CHECK_EQ(status.mode, 0040555u);

    // Its threads, and each thread's directory, which has no task directory of its own.
    listing = (int)try_open("/proc/43/task", 1, KOPEN_RDONLY, 0);
    list_fd(table, listing, buffer, sizeof(buffer));
    guest_fd_close(table, listing);
    char expected[64];
    snprintf(expected, sizeof(expected), " . .. 43 %d", thread);
    CHECK(!strcmp(buffer, expected));
    char path[64];
    snprintf(path, sizeof(path), "/proc/43/task/%d/statm", thread);
    read_path(table, path, buffer, sizeof(buffer), &error);
    CHECK(!error && !strcmp(buffer, "12 5 0 0 0 0 0\n"));
    snprintf(path, sizeof(path), "/proc/43/task/%d/stat", thread);
    read_path(table, path, buffer, sizeof(buffer), &error);
    snprintf(expected, sizeof(expected), "%d (sleep) R 42 ", thread);
    CHECK(!error && !strncmp(buffer, expected, strlen(expected)));
    uint32_t thread_slot = KERNEL_PID_SLOTS + 1; // not looked for yet: it searches
    kernel_ptable_set_sleeping(&processes, thread, &thread_slot, 1);
    read_path(table, path, buffer, sizeof(buffer), &error);
    snprintf(expected, sizeof(expected), "%d (sleep) S 42 ", thread);
    CHECK(!error && !strncmp(buffer, expected, strlen(expected)));
    kernel_ptable_set_sleeping(&processes, 43, &slot, 0);
    read_path(table, "/proc/43/stat", buffer, sizeof(buffer), &error);
    CHECK(!error && !strncmp(buffer, "43 (sleep) R 42 42 42 0 -1 ", 27));
    snprintf(path, sizeof(path), "/proc/43/task/%d/task", thread);
    CHECK_EQ(try_stat(path, 0, &status), -LINUX_ENOENT);

    // An open /proc/ID names the allocation of the id it was opened on (pidfd_send_signal's), and
    // /proc/PID/task/TID or any other file of procfs names none.
    KernelPidRecord record;
    CHECK_EQ(kernel_ptable_get(&processes, 43, &record), 0);
    uint64_t identity = 0;
    int directory = (int)try_open("/proc/43", 1, KOPEN_RDONLY, 0);
    CHECK_EQ(kernel_procfs_process_directory(guest_fd_get(table, directory), &identity), 43);
    CHECK_EQ(identity, record.identity);
    guest_fd_close(table, directory);
    CHECK_EQ(kernel_ptable_get(&processes, thread, &record), 0);
    snprintf(path, sizeof(path), "/proc/%d", thread); // a thread's, which /proc does not list
    directory = (int)try_open(path, 1, KOPEN_RDONLY, 0);
    CHECK_EQ(kernel_procfs_process_directory(guest_fd_get(table, directory), &identity), thread);
    CHECK_EQ(identity, record.identity);
    guest_fd_close(table, directory);
    snprintf(path, sizeof(path), "/proc/43/task/%d", thread);
    directory = (int)try_open(path, 1, KOPEN_RDONLY, 0);
    CHECK(directory >= 0);
    CHECK_EQ(kernel_procfs_process_directory(guest_fd_get(table, directory), &identity), 0);
    guest_fd_close(table, directory);
    directory = (int)try_open("/proc/43/stat", 0, KOPEN_RDONLY, 0);
    CHECK(directory >= 0);
    CHECK_EQ(kernel_procfs_process_directory(guest_fd_get(table, directory), &identity), 0);
    guest_fd_close(table, directory);
    CHECK_EQ(try_stat("/proc/43/task/42/stat", 0, &status), -LINUX_ENOENT); // not one of its threads

    // A zombie: its state, its exit code, no arguments and no executable left.
    read_path(table, "/proc/45/stat", buffer, sizeof(buffer), &error);
    CHECK(!strncmp(buffer, "45 (app) Z 42 ", 14));
    CHECK(strstr(buffer, " 768\n") != NULL);
    read_path(table, "/proc/45/cmdline", buffer, sizeof(buffer), &error);
    CHECK(!error && !buffer[0]);
    CHECK_EQ(try_readlink("/proc/45/exe", buffer, sizeof(buffer)), -LINUX_ENOENT);
    CHECK_EQ(try_stat("/proc/46", 0, &status), -LINUX_ENOENT);
    CHECK_EQ(try_stat("/proc/046", 0, &status), -LINUX_ENOENT);

    // The process's own: its name from the table, its arguments whole, its working directory.
    read_path(table, "/proc/self/stat", buffer, sizeof(buffer), &error);
    CHECK(!strncmp(buffer, "42 (app) R 0 42 42 ", 19));
    CHECK_EQ(try_readlink("/proc/self/cwd", buffer, sizeof(buffer)), 1);
    CHECK_EQ(buffer[0], '/');
    read_path(table, "/proc/42/environ", buffer, sizeof(buffer), &error);
    CHECK_EQ(error, 0);
    check_resident_cache(&instance, table);
    check_memory_summary(&instance, table);
    vfs->proc.instance = NULL;
    free(records);
}

static void check_devfs(GuestFdTable *table) {
    char buffer[16];
    int null = (int)try_open("/dev/null", 0, KOPEN_RDWR, 0);
    CHECK_EQ(write_fd(table, null, "gone"), 4);
    CHECK_EQ(read_fd(table, null, buffer, sizeof(buffer)), 0);
    int random = (int)try_open("/dev/urandom", 0, KOPEN_RDONLY, 0);
    // The host's generator: 16 bytes are not all zero.
    CHECK_EQ(read_fd(table, random, buffer, 16), 16);
    static const char zero[16];
    CHECK(memcmp(buffer, zero, 16) != 0);
    int full = (int)try_open("/dev/full", 0, KOPEN_WRONLY, 0);
    CHECK_EQ(write_fd(table, full, "x"), -LINUX_ENOSPC);
    KernelStat status;
    CHECK_EQ(try_stat("/dev/zero", 0, &status), 0);
    CHECK_EQ(status.mode, 0020666u);
    CHECK_EQ(status.rdev_minor, 5);

    // Terminals are the host's devices (a host mounts them as /dev's fallback); the descriptor
    // links are not.
    CHECK_EQ(try_open("/dev/tty", 0, KOPEN_RDWR, 0), -LINUX_ENOENT);
    CHECK_EQ(try_stat("/dev/pts/0", 0, &status), -LINUX_ENOENT);
    CHECK_EQ(try_open("/dev/fd/99", 0, KOPEN_RDONLY, 0), -LINUX_ENOENT);
    int stdin_copy = (int)try_open("/dev/stdin", 0, KOPEN_RDONLY, 0);
    CHECK(stdin_copy >= 0 && guest_fd_file(table, stdin_copy) == guest_fd_file(table, 0));
    guest_fd_close(table, stdin_copy);
    CHECK_EQ(try_readlink("/dev/stderr", buffer, sizeof(buffer)), 15);
    CHECK(!memcmp(buffer, "/proc/self/fd/2", 15));
    guest_fd_close(table, null);
    guest_fd_close(table, random);
    guest_fd_close(table, full);
}

static void check_sysfs_and_etc(KernelBuiltinMounts *vfs, GuestFdTable *table) {
    char buffer[32];
    int online = (int)try_open("/sys/devices/system/cpu/online", 0, KOPEN_RDONLY, 0);
    CHECK(online >= 0);
    CHECK(read_fd(table, online, buffer, sizeof(buffer)) >= 2 && buffer[0] == '0');
    guest_fd_close(table, online);
    KernelStat status;
    CHECK_EQ(try_stat("/sys/devices/system", 0, &status), 0);
    CHECK_EQ(status.mode, 0040555u);

    // The default /etc files, a root file system's fallback.
    const KernelMount *etc = &vfs->etc;
    CHECK_EQ(etc->ops->stat(etc->fs, etc->root, "hosts", 0, &status), 0);
    CHECK_EQ(status.size, 76); // the guest network identity's hosts (core/net/identity.h)
    KernelOpened opened;
    CHECK_EQ(etc->ops->open(etc->fs, etc->root, "shadow", KOPEN_RDONLY, 0, NULL, &opened), -LINUX_ENOENT);
    // The users the instance's ids are (refactor/15-credentials.md): root, by default alone.
    CHECK_EQ(etc->ops->open(etc->fs, etc->root, "passwd", KOPEN_RDONLY, 0, NULL, &opened), 0);
    int passwd = kernel_files_install(table, &opened, 0);
    CHECK(passwd >= 0 && read_fd(table, passwd, buffer, 11) == 11 && !memcmp(buffer, "root:x:0:0:", 11));
    guest_fd_close(table, passwd);
    CHECK_EQ(etc->ops->open(etc->fs, etc->root, "hosts", KOPEN_RDONLY, 0, NULL, &opened), 0);
    int hosts = kernel_files_install(table, &opened, 0);
    CHECK(hosts >= 0 && read_fd(table, hosts, buffer, 9) == 9 && !memcmp(buffer, "127.0.0.1", 9));
    guest_fd_close(table, hosts);
}

int main(void) {
    static TestInstance instance;
    test_instance_start(&instance, 1);
    GuestFdTable table;
    guest_fd_table_init(&table);
    // Standard streams that are host files, which no kernel file system knows how to stat.
    for (int fd = 0; fd < 3; ++fd) guest_fd_install(&table, fd, (GuestFdResource){.kind = GUEST_FILE_NATIVE}, 0);
    static KernelBuiltinMounts vfs;
    static KernelTmpFs root;
    CHECK_EQ(kernel_files_init(&files, &table, GUEST_X86_64, NULL), 0);
    CHECK_EQ(kernel_tmpfs_init(&root), 0);
    CHECK(kernel_files_mount(&files, "/", &kernel_tmpfs_ops, &root, (KernelFsNode){0}, 0) != NULL);
    kernel_builtin_init(&vfs, GUEST_X86_64,
                        KERNEL_BUILTIN_PROC | KERNEL_BUILTIN_DEV | KERNEL_BUILTIN_SYS | KERNEL_BUILTIN_TMP, NULL, NULL,
                        &table, pid, ppid);
    CHECK_EQ(kernel_builtin_mount(&vfs, &files), 0);
    char *argv[] = {"/bin/app", NULL};
    kernel_builtin_set_process_info(&vfs, "/bin/app", 1, argv);

    CHECK_EQ(try_open("/home/user", 0, KOPEN_RDONLY, 0), -LINUX_ENOENT);
    check_tmpfs(&vfs, &table);
    check_procfs(&table);
    check_procfs_processes(&vfs, &table);
    check_devfs(&table);
    check_sysfs_and_etc(&vfs, &table);

    for (int fd = 0; fd < GUEST_FD_LIMIT; ++fd) guest_fd_close(&table, fd);
    return check_result();
}
