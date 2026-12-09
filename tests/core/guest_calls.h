#ifndef VMIA_TESTS_CORE_GUEST_CALLS_H
#define VMIA_TESTS_CORE_GUEST_CALLS_H

// A guest's file system calls for tests/core: guest memory in an arena, a descriptor table and a
// mount table (`files`), and one helper per call, which goes through kernel_files_operation
// (core/fd/sys_file.h) as a guest's would. A test mounts what it needs on `files`.

#include "abi_wire.h"
#include "check.h"
#include "linux_errno.h"
#include "core/fd/sys_file.h"

#include <stdlib.h>
#include <string.h>

enum { ARENA_BYTES = 1 << 22, SEEK_SET_ = 0, SEEK_CUR_ = 1, SEEK_END_ = 2, SEEK_DATA_ = 3, SEEK_HOLE_ = 4 };
enum { R_OK_ = 4, W_OK_ = 2, X_OK_ = 1, F_OK_ = 0 };

static unsigned char *arena;
static size_t arena_used;
static GuestMemory memory;
static GuestRegion region;
static GuestFdTable table;
static KernelFiles files;

static inline int64_t pid(void) { return 42; }
static inline int64_t ppid(void) { return 1; }

static inline int fill_random(void *buffer, size_t length) {
    memset(buffer, 0x5a, length);
    return 0;
}

// ---- Guest memory and calls -------------------------------------------------------------------

static inline uint64_t guest_alloc(size_t size) {
    size_t at = (arena_used + 15) & ~(size_t)15;
    arena_used = at + size;
    if (arena_used > ARENA_BYTES) abort();
    memset(arena + at, 0, size);
    return (uint64_t)(uintptr_t)(arena + at);
}

static inline uint64_t guest_string(const char *text) {
    uint64_t address = guest_alloc(strlen(text) + 1);
    strcpy((char *)(uintptr_t)address, text);
    return address;
}

static inline void *host(uint64_t address) { return (void *)(uintptr_t)address; }

static inline int64_t call(KernelFileCall op, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4) {
    const uint64_t args[6] = {a0, a1, a2, a3, a4, 0};
    return kernel_files_operation(&files, &memory, op, args);
}

static const uint64_t CWD = (uint64_t)(int64_t)KERNEL_AT_FDCWD;

static inline int64_t open_at(int64_t dirfd, const char *path, uint64_t flags, uint32_t mode) {
    return call(KFILE_OPENAT, (uint64_t)dirfd, guest_string(path), flags, mode, 0);
}

static inline int64_t open_path(const char *path, uint64_t flags, uint32_t mode) {
    return open_at((int64_t)KERNEL_AT_FDCWD, path, flags, mode);
}

static inline int64_t transfer(int64_t fd, uint64_t address, size_t size, int writing) {
    GuestFileDescription *file = guest_fd_acquire(&table, (int)fd);
    if (!file) return -LINUX_EBADF;
    GuestIOVec vector = {{address}, size};
    int64_t result = kernel_files_transfer(&files, file, &memory, &vector, 1, writing, 1);
    guest_file_release(file);
    return result;
}

static inline int64_t write_text(int64_t fd, const char *text) {
    return transfer(fd, guest_string(text), strlen(text), 1);
}

// What a read of up to `size` bytes returns, as a string ("" on failure).
static inline const char *read_text(int64_t fd, size_t size) {
    static char text[256];
    uint64_t buffer = guest_alloc(size);
    int64_t count = transfer(fd, buffer, size, 0);
    text[0] = 0;
    if (count > 0) memcpy(text, host(buffer), (size_t)count), text[count] = 0;
    return text;
}

static inline int64_t pread_text(int64_t fd, char *out, size_t size, int64_t offset) {
    uint64_t buffer = guest_alloc(size);
    int64_t count = call(KFILE_PREAD, (uint64_t)fd, buffer, size, (uint64_t)offset, 0);
    if (count > 0) memcpy(out, host(buffer), (size_t)count);
    return count;
}

static inline int64_t stat_at(int64_t dirfd, const char *path, unsigned flags, LinuxStatX86_64 *out) {
    uint64_t buffer = guest_alloc(sizeof(*out));
    int64_t result = call(KFILE_STATAT, (uint64_t)dirfd, guest_string(path), buffer, flags, 0);
    memcpy(out, host(buffer), sizeof(*out));
    return result;
}

static inline int64_t stat_path(const char *path, LinuxStatX86_64 *out) {
    return stat_at(KERNEL_AT_FDCWD, path, 0, out);
}

static inline int64_t lstat_path(const char *path, LinuxStatX86_64 *out) {
    return stat_at(KERNEL_AT_FDCWD, path, KERNEL_AT_SYMLINK_NOFOLLOW, out);
}

static inline int64_t stat_fd(int64_t fd, LinuxStatX86_64 *out) {
    uint64_t buffer = guest_alloc(sizeof(*out));
    int64_t result = call(KFILE_FSTAT, (uint64_t)fd, buffer, 0, 0, 0);
    memcpy(out, host(buffer), sizeof(*out));
    return result;
}

static inline int64_t seek(int64_t fd, int64_t offset, int whence) {
    return call(KFILE_LSEEK, (uint64_t)fd, (uint64_t)offset, (uint64_t)whence, 0, 0);
}

static inline int64_t make_dir(const char *path, uint32_t mode) {
    return call(KFILE_MKDIRAT, CWD, guest_string(path), mode, 0, 0);
}

static inline int64_t unlink_at(const char *path, uint64_t flags) {
    return call(KFILE_UNLINKAT, CWD, guest_string(path), flags, 0, 0);
}

static inline int64_t remove_dir(const char *path) { return unlink_at(path, KERNEL_AT_REMOVEDIR); }

static inline int64_t rename_at(const char *from, const char *to, unsigned flags) {
    return call(KFILE_RENAMEAT, CWD, guest_string(from), CWD, guest_string(to), flags);
}

static inline int64_t link_at(const char *from, const char *to, unsigned flags) {
    return call(KFILE_LINKAT, CWD, guest_string(from), CWD, guest_string(to), flags);
}

static inline int64_t symlink_at(const char *target, const char *path) {
    return call(KFILE_SYMLINKAT, guest_string(target), CWD, guest_string(path), 0, 0);
}

// What readlink returns, as a string ("" on failure; *result is the call's result).
static inline const char *read_link(const char *path, int64_t *result) {
    static char text[KERNEL_PATH_MAX];
    uint64_t buffer = guest_alloc(sizeof(text));
    *result = call(KFILE_READLINKAT, CWD, guest_string(path), buffer, sizeof(text) - 1, 0);
    text[0] = 0;
    if (*result > 0) memcpy(text, host(buffer), (size_t)*result), text[*result] = 0;
    return text;
}

static inline int64_t access_path(const char *path, unsigned mode) {
    return call(KFILE_ACCESSAT, CWD, guest_string(path), mode, 0, 0);
}

static inline int64_t change_dir(const char *path) { return call(KFILE_CHDIR, guest_string(path), 0, 0, 0, 0); }

static inline const char *cwd(void) {
    static char text[KERNEL_PATH_MAX];
    uint64_t buffer = guest_alloc(sizeof(text));
    text[0] = 0;
    if (call(KFILE_GETCWD, buffer, sizeof(text), 0, 0, 0) > 0) strcpy(text, host(buffer));
    return text;
}

static inline int64_t set_times(const char *path, int64_t atime, int64_t mtime, int64_t mtime_nsec) {
    uint64_t times = guest_alloc(4 * sizeof(int64_t));
    int64_t values[4] = {atime, 0, mtime, mtime_nsec};
    memcpy(host(times), values, sizeof(values));
    return call(KFILE_UTIMENSAT, CWD, guest_string(path), times, 0, 0);
}

static inline void close_fd(int64_t fd) {
    if (fd >= 0) guest_fd_close(&table, (int)fd);
}

// The names an open directory lists from where it is, each followed by a space; and how many.
static inline int list_dir(int64_t fd, char *names, size_t cap, size_t buffer_size) {
    uint64_t buffer = guest_alloc(buffer_size);
    int count = 0;
    names[0] = 0;
    for (;;) {
        int64_t length = call(KFILE_GETDENTS, (uint64_t)fd, buffer, buffer_size, 0, 0);
        if (length <= 0) return length < 0 ? (int)length : count;
        for (int64_t offset = 0; offset < length;) {
            const unsigned char *record = (const unsigned char *)host(buffer) + offset;
            uint16_t size;
            memcpy(&size, record + 16, 2);
            strncat(names, (const char *)record + 19, cap - strlen(names) - 1);
            strncat(names, " ", cap - strlen(names) - 1);
            ++count;
            offset += size;
        }
    }
}

// How many entries the directory at `path` lists, as the smoke test's count_entries.
static inline int count_entries(const char *path) {
    int64_t fd = open_path(path, KOPEN_RDONLY | KOPEN_DIRECTORY, 0);
    if (fd < 0) return (int)fd;
    char names[1024];
    int count = list_dir(fd, names, sizeof(names), 4096);
    close_fd(fd);
    return count;
}

// The guest's memory, descriptor table and an empty mount table, with standard streams the kernel
// knows nothing about.
static inline void guest_calls_init(void) {
    arena = malloc(ARENA_BYTES);
    region = (GuestRegion){.start = {(uintptr_t)arena}, .size = ARENA_BYTES, .permissions = GUEST_READ | GUEST_WRITE};
    memory = (GuestMemory){.regions = &region, .region_count = 1, .page_size = 4096};
    guest_fd_table_init(&table);
    for (int fd = 0; fd < 3; ++fd) guest_fd_install(&table, fd, (GuestFdResource){.kind = GUEST_FILE_NATIVE}, 0);
    CHECK_EQ(kernel_files_init(&files, &table, GUEST_X86_64, NULL), 0);
}

#endif
