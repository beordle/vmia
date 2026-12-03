// A Windows directory mounted as the guest's root file system (windows/dir_fs.c) and the open
// files it makes (windows/host_file.c), driven through core's file system calls
// (core/sys_file.h) as a guest would. Runs on Windows, or under Wine (tests/windows/run.sh).

#include "../core/check.h"
#include "abi_wire.h"
#include "errno_map.h"
#include "sys_file.h"
#include "windows/dir_fs.h"
#include "windows/host_file.h"
#include "windows/host_pipe.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <stdlib.h>
#include <string.h>

enum { ARENA_BYTES = 1 << 20, SEEK_SET_ = 0, SEEK_CUR_ = 1 };

static unsigned char *arena;
static size_t arena_used;
static GuestMemory memory;
static GuestRegion region;
static GuestFdTable table;
static KernelFiles files;
static WindowsDirFs fs;
static wchar_t host_root[MAX_PATH];

// ---- Guest memory and calls -------------------------------------------------------------------

static uint64_t guest_alloc(size_t size) {
    size_t at = (arena_used + 15) & ~(size_t)15;
    arena_used = at + size;
    if (arena_used > ARENA_BYTES) abort();
    memset(arena + at, 0, size);
    return (uint64_t)(uintptr_t)(arena + at);
}

static uint64_t guest_string(const char *text) {
    uint64_t address = guest_alloc(strlen(text) + 1);
    strcpy((char *)(uintptr_t)address, text);
    return address;
}

static void *host(uint64_t address) { return (void *)(uintptr_t)address; }

static int64_t call(GuestOperation op, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4) {
    const uint64_t args[6] = {a0, a1, a2, a3, a4, 0};
    return kernel_files_operation(&files, &memory, op, args);
}

static const uint64_t CWD = (uint64_t)(int64_t)KERNEL_AT_FDCWD;

static int64_t open_at(uint64_t dirfd, const char *path, uint64_t flags, uint32_t mode) {
    return call(GUEST_OPENAT, dirfd, guest_string(path), flags, mode, 0);
}

static int64_t open_path(const char *path, uint64_t flags) { return open_at(CWD, path, flags, 0644); }

static int64_t transfer(int fd, uint64_t address, size_t size, int writing) {
    const GuestFdResource *resource = guest_fd_get(&table, fd);
    if (!resource) return -LINUX_EBADF;
    GuestIOVec vector = {{address}, size};
    return kernel_files_transfer(&files, &memory, *resource, &vector, 1, writing);
}

static int64_t write_text(int fd, const char *text) { return transfer(fd, guest_string(text), strlen(text), 1); }

// What a read of up to `size` bytes returns, as a string ("" on failure).
static const char *read_text(int fd, size_t size) {
    static char text[256];
    uint64_t buffer = guest_alloc(size);
    int64_t count = transfer(fd, buffer, size, 0);
    text[0] = 0;
    if (count > 0) memcpy(text, host(buffer), (size_t)count), text[count] = 0;
    return text;
}

static int64_t stat_path(const char *path, LinuxStatX86_64 *out) {
    uint64_t buffer = guest_alloc(sizeof(*out));
    int64_t result = call(GUEST_STATAT, CWD, guest_string(path), buffer, 0, 0);
    memcpy(out, host(buffer), sizeof(*out));
    return result;
}

static int64_t stat_fd(int fd, LinuxStatX86_64 *out) {
    uint64_t buffer = guest_alloc(sizeof(*out));
    int64_t result = call(GUEST_FSTAT, (uint64_t)fd, buffer, 0, 0, 0);
    memcpy(out, host(buffer), sizeof(*out));
    return result;
}

static int64_t seek(int fd, int64_t offset, int whence) {
    return call(GUEST_LSEEK, (uint64_t)fd, (uint64_t)offset, (uint64_t)whence, 0, 0);
}

static int64_t unlink_at(const char *path, uint64_t flags) {
    return call(GUEST_UNLINKAT, CWD, guest_string(path), flags, 0, 0);
}

static int64_t rename_at(const char *from, const char *to, unsigned flags) {
    return call(GUEST_RENAMEAT, CWD, guest_string(from), CWD, guest_string(to), flags);
}

static const char *cwd(void) {
    static char text[KERNEL_PATH_MAX];
    uint64_t buffer = guest_alloc(sizeof(text));
    text[0] = 0;
    if (call(GUEST_GETCWD, buffer, sizeof(text), 0, 0, 0) > 0) strcpy(text, host(buffer));
    return text;
}

static void close_fd(int64_t fd) {
    if (fd >= 0) guest_fd_close(&table, (int)fd);
}

// ---- Setup ------------------------------------------------------------------------------------

static void remove_tree(const wchar_t *path) {
    wchar_t pattern[MAX_PATH * 2];
    _snwprintf(pattern, sizeof(pattern) / sizeof(*pattern), L"%ls\\*", path);
    WIN32_FIND_DATAW found;
    HANDLE search = FindFirstFileW(pattern, &found);
    if (search != INVALID_HANDLE_VALUE) {
        do {
            if (!wcscmp(found.cFileName, L".") || !wcscmp(found.cFileName, L"..")) continue;
            wchar_t child[MAX_PATH * 2];
            _snwprintf(child, sizeof(child) / sizeof(*child), L"%ls\\%ls", path, found.cFileName);
            if (found.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
                remove_tree(child);
            } else {
                SetFileAttributesW(child, FILE_ATTRIBUTE_NORMAL);
                DeleteFileW(child);
            }
        } while (FindNextFileW(search, &found));
        FindClose(search);
    }
    RemoveDirectoryW(path);
}

static void setup(void) {
    arena = malloc(ARENA_BYTES);
    region = (GuestRegion){.start = {(uintptr_t)arena}, .size = ARENA_BYTES, .permissions = GUEST_READ | GUEST_WRITE};
    memory = (GuestMemory){.regions = &region, .region_count = 1, .page_size = 4096};
    wchar_t temporary[MAX_PATH];
    GetTempPathW(MAX_PATH, temporary);
    _snwprintf(host_root, MAX_PATH, L"%lsvmia-host-fs-%lu", temporary, GetCurrentProcessId());
    remove_tree(host_root);
    CHECK(CreateDirectoryW(host_root, NULL));
    CHECK_EQ(windows_dir_fs_init(&fs, host_root, NULL), 0);
    guest_fd_table_init(&table);
    kernel_files_init(&files, &table, GUEST_X86_64, NULL);
    CHECK(kernel_files_mount(&files, "/", &windows_dir_fs_ops, &fs, windows_dir_fs_root(&fs), 0) != NULL);
    files.umask = 022;
}

// ---- Cases ------------------------------------------------------------------------------------

static void test_read_write(void) {
    int64_t fd = open_path("/hello", KOPEN_RDWR | KOPEN_CREAT | KOPEN_EXCL);
    CHECK(fd >= 0);
    CHECK_EQ(open_path("/hello", KOPEN_RDWR | KOPEN_CREAT | KOPEN_EXCL), -LINUX_EEXIST);
    CHECK_EQ(write_text((int)fd, "hello world"), 11);
    CHECK_EQ(seek((int)fd, 0, SEEK_CUR_), 11);

    // pread and pwrite leave the offset where it is.
    uint64_t upper = guest_string("HELLO");
    CHECK_EQ(call(GUEST_PWRITE, (uint64_t)fd, upper, 5, 0, 0), 5);
    uint64_t buffer = guest_alloc(16);
    CHECK_EQ(call(GUEST_PREAD, (uint64_t)fd, buffer, 5, 6, 0), 5);
    CHECK(!memcmp(host(buffer), "world", 5));
    CHECK_EQ(call(GUEST_PREAD, (uint64_t)fd, buffer, 5, 100, 0), 0);
    CHECK_EQ(seek((int)fd, 0, SEEK_CUR_), 11);
    CHECK_EQ(seek((int)fd, -1, SEEK_SET_), -LINUX_EINVAL);
    CHECK_EQ(seek((int)fd, 0, SEEK_SET_), 0);
    CHECK(!strcmp(read_text((int)fd, 64), "HELLO world"));
    CHECK(!strcmp(read_text((int)fd, 64), ""));

    LinuxStatX86_64 by_fd, by_path;
    CHECK_EQ(stat_fd((int)fd, &by_fd), 0);
    CHECK_EQ(stat_path("/hello", &by_path), 0);
    CHECK_EQ(by_fd.st_size, 11);
    CHECK_EQ(by_fd.st_mode, 0100755);
    CHECK_EQ(by_fd.st_nlink, 1);
    CHECK_EQ(by_fd.st_ino, by_path.st_ino);
    CHECK_EQ(by_fd.st_dev, by_path.st_dev);
    CHECK(by_fd.st_ino != 0);
    CHECK(by_fd.st_mtime_sec > 1600000000);

    // Appending writes at the end whatever the offset; the file ends at ftruncate's length.
    int64_t append = open_path("/hello", KOPEN_WRONLY | KOPEN_APPEND);
    CHECK(append >= 0);
    CHECK_EQ(seek((int)append, 0, SEEK_SET_), 0);
    CHECK_EQ(write_text((int)append, "!"), 1);
    CHECK_EQ(stat_path("/hello", &by_path), 0);
    CHECK_EQ(by_path.st_size, 12);
    CHECK_EQ(seek((int)fd, 0, SEEK_SET_), 0);
    CHECK(!strcmp(read_text((int)fd, 64), "HELLO world!"));
    CHECK_EQ(call(GUEST_FTRUNCATE, (uint64_t)append, 5, 0, 0, 0), 0);
    CHECK_EQ(stat_fd((int)fd, &by_fd), 0);
    CHECK_EQ(by_fd.st_size, 5);
    close_fd(append);

    // A read-only file can read but not write, or be truncated.
    int64_t reader = open_path("/hello", KOPEN_RDONLY);
    CHECK(reader >= 0);
    CHECK_EQ(write_text((int)reader, "x"), -LINUX_EBADF);
    CHECK_EQ(call(GUEST_FTRUNCATE, (uint64_t)reader, 0, 0, 0, 0), -LINUX_EINVAL);
    CHECK(!strcmp(read_text((int)reader, 64), "HELLO"));
    close_fd(reader);
    close_fd(fd);

    // O_TRUNC empties what is there, and the mode of an existing file stays.
    fd = open_at(CWD, "/hello", KOPEN_RDWR | KOPEN_CREAT | KOPEN_TRUNC, 0444);
    CHECK(fd >= 0);
    CHECK_EQ(stat_fd((int)fd, &by_fd), 0);
    CHECK_EQ(by_fd.st_size, 0);
    CHECK_EQ(by_fd.st_mode, 0100755);
    CHECK_EQ(write_text((int)fd, "hello"), 5);
    close_fd(fd);
}

static void test_open_errors(void) {
    CHECK_EQ(call(GUEST_MKDIRAT, CWD, guest_string("/sub"), 0755, 0, 0), 0);
    CHECK_EQ(call(GUEST_MKDIRAT, CWD, guest_string("/sub"), 0755, 0, 0), -LINUX_EEXIST);
    LinuxStatX86_64 status;
    CHECK_EQ(stat_path("/sub", &status), 0);
    CHECK_EQ(status.st_mode, 040755);
    CHECK_EQ(open_path("/missing", KOPEN_RDONLY), -LINUX_ENOENT);
    CHECK_EQ(open_path("/missing/file", KOPEN_RDONLY | KOPEN_CREAT), -LINUX_ENOENT);
    CHECK_EQ(open_path("/hello/x", KOPEN_RDONLY), -LINUX_ENOTDIR);
    CHECK_EQ(open_path("/hello", KOPEN_RDONLY | KOPEN_DIRECTORY), -LINUX_ENOTDIR);
    CHECK_EQ(open_path("/sub", KOPEN_WRONLY), -LINUX_EISDIR);
    CHECK_EQ(open_path("/sub", KOPEN_RDONLY | KOPEN_CREAT), -LINUX_EISDIR);
    CHECK_EQ(open_path("/sub", KOPEN_RDONLY | KOPEN_CREAT | KOPEN_EXCL), -LINUX_EEXIST);
    int64_t fd = open_path("/sub", KOPEN_RDONLY);
    CHECK(fd >= 0);
    CHECK_EQ(write_text((int)fd, "x"), -LINUX_EBADF);
    CHECK_EQ(transfer((int)fd, guest_alloc(4), 4, 0), -LINUX_EISDIR);
    close_fd(fd);
}

// Names the host forbids or folds are stored encoded, and listed as the guest wrote them.
static const char *const NAMES[] = {"Makefile", "a:b", "CON", "x.", "plain"};
enum { NAME_COUNT = sizeof(NAMES) / sizeof(*NAMES) };

// The names a listing of `fd` gives with getdents buffers of `capacity` bytes, and each entry's
// d_off in `offsets`. Returns how many.
static int list(int fd, size_t capacity, char names[16][64], int64_t offsets[16]) {
    int count = 0;
    uint64_t buffer = guest_alloc(capacity);
    for (;;) {
        int64_t size = call(GUEST_GETDENTS, (uint64_t)fd, buffer, capacity, 0, 0);
        CHECK(size >= 0);
        if (size <= 0) break;
        for (int64_t at = 0; at < size;) {
            const unsigned char *record = (const unsigned char *)host(buffer) + at;
            uint16_t length;
            memcpy(&length, record + 16, sizeof(length));
            if (count < 16) {
                memcpy(&offsets[count], record + 8, sizeof(offsets[count]));
                strncpy(names[count], (const char *)record + 19, 63);
                names[count][63] = 0;
            }
            ++count;
            at += length;
        }
    }
    return count;
}

static int listed(char names[16][64], int count, const char *name) {
    int times = 0;
    for (int i = 0; i < count && i < 16; ++i) times += !strcmp(names[i], name);
    return times;
}

static void test_names_and_listing(void) {
    for (int i = 0; i < NAME_COUNT; ++i) {
        char path[64] = "/sub/";
        strcat(path, NAMES[i]);
        int64_t fd = open_path(path, KOPEN_WRONLY | KOPEN_CREAT | KOPEN_EXCL);
        CHECK(fd >= 0);
        close_fd(fd);
        LinuxStatX86_64 status;
        CHECK_EQ(stat_path(path, &status), 0);
    }
    // On the host, "Makefile" is stored encoded and no "CON" device is touched.
    wchar_t encoded[MAX_PATH * 2];
    _snwprintf(encoded, sizeof(encoded) / sizeof(*encoded), L"%ls\\sub\\.vx~4d616b6566696c65", host_root);
    CHECK(GetFileAttributesW(encoded) != INVALID_FILE_ATTRIBUTES);
    LinuxStatX86_64 status;
    CHECK_EQ(stat_path("/sub/makefile", &status), -LINUX_ENOENT);

    int64_t fd = open_path("/sub", KOPEN_RDONLY | KOPEN_DIRECTORY);
    CHECK(fd >= 0);
    char names[16][64], again[16][64];
    int64_t offsets[16], offsets_again[16];
    // Buffers that hold one or two records at a time: an entry that does not fit waits.
    int count = list((int)fd, 40, names, offsets);
    CHECK_EQ(count, NAME_COUNT + 2);
    CHECK_EQ(listed(names, count, "."), 1);
    CHECK_EQ(listed(names, count, ".."), 1);
    for (int i = 0; i < NAME_COUNT; ++i) CHECK_EQ(listed(names, count, NAMES[i]), 1);
    // A buffer too small for one record.
    CHECK_EQ(seek((int)fd, 0, SEEK_SET_), 0);
    CHECK_EQ(call(GUEST_GETDENTS, (uint64_t)fd, guest_alloc(16), 16, 0, 0), -LINUX_EINVAL);
    // From the start again, and from the middle: a d_off resumes after its entry.
    CHECK_EQ(seek((int)fd, 0, SEEK_SET_), 0);
    CHECK_EQ(list((int)fd, 4096, again, offsets_again), count);
    for (int i = 0; i < count; ++i) CHECK(!strcmp(names[i], again[i]));
    CHECK_EQ(seek((int)fd, offsets[2], SEEK_SET_), offsets[2]);
    CHECK_EQ(list((int)fd, 64, again, offsets_again), count - 3);
    CHECK(!strcmp(again[0], names[3]));
    CHECK_EQ(seek((int)fd, 0, SEEK_CUR_), -LINUX_EINVAL);
    close_fd(fd);
    CHECK_EQ(open_path("/sub/Makefile", KOPEN_RDONLY | KOPEN_DIRECTORY), -LINUX_ENOTDIR);
}

static void test_rename_link_unlink(void) {
    LinuxStatX86_64 status;
    CHECK_EQ(rename_at("/sub/plain", "/sub/renamed", 0), 0);
    CHECK_EQ(stat_path("/sub/plain", &status), -LINUX_ENOENT);
    CHECK_EQ(stat_path("/sub/renamed", &status), 0);
    CHECK_EQ(rename_at("/sub/renamed", "/z", 0), 0); // a short name
    CHECK_EQ(rename_at("/z", "/sub/renamed", 0), 0);
    CHECK_EQ(rename_at("/sub/renamed", "/sub/CON", KERNEL_RENAME_NOREPLACE), -LINUX_EEXIST);
    CHECK_EQ(rename_at("/sub/renamed", "/sub/CON", KERNEL_RENAME_EXCHANGE), -LINUX_EINVAL);
    CHECK_EQ(rename_at("/sub/renamed", "/sub/CON", 0), 0); // replaces
    CHECK_EQ(stat_path("/sub/renamed", &status), -LINUX_ENOENT);
    CHECK_EQ(rename_at("/sub", "/hello", 0), -LINUX_ENOTDIR);
    CHECK_EQ(rename_at("/hello", "/sub", 0), -LINUX_EISDIR);
    // A directory replaces an empty directory, and moves with what it holds.
    CHECK_EQ(call(GUEST_MKDIRAT, CWD, guest_string("/empty"), 0755, 0, 0), 0);
    CHECK_EQ(call(GUEST_MKDIRAT, CWD, guest_string("/moving"), 0755, 0, 0), 0);
    int64_t fd = open_path("/moving/inside", KOPEN_WRONLY | KOPEN_CREAT);
    CHECK(fd >= 0);
    close_fd(fd);
    CHECK_EQ(rename_at("/moving", "/empty", 0), 0);
    CHECK_EQ(stat_path("/empty/inside", &status), 0);
    CHECK_EQ(rename_at("/sub", "/empty", 0), -LINUX_ENOTEMPTY);

    // A second name of one file.
    CHECK_EQ(call(GUEST_LINKAT, CWD, guest_string("/hello"), CWD, guest_string("/sub/Hard Link"), 0), 0);
    CHECK_EQ(call(GUEST_LINKAT, CWD, guest_string("/hello"), CWD, guest_string("/sub/CON"), 0), -LINUX_EEXIST);
    CHECK_EQ(call(GUEST_LINKAT, CWD, guest_string("/sub"), CWD, guest_string("/dirlink"), 0), -LINUX_EPERM);
    CHECK_EQ(stat_path("/hello", &status), 0);
    CHECK_EQ(status.st_nlink, 2);
    LinuxStatX86_64 linked;
    CHECK_EQ(stat_path("/sub/Hard Link", &linked), 0);
    CHECK_EQ(linked.st_ino, status.st_ino);
    CHECK_EQ(rename_at("/hello", "/sub/Hard Link", 0), 0); // one file under both names: nothing changes
    CHECK_EQ(stat_path("/hello", &status), 0);

    CHECK_EQ(unlink_at("/sub", KERNEL_AT_REMOVEDIR), -LINUX_ENOTEMPTY);
    CHECK_EQ(unlink_at("/sub", 0), -LINUX_EISDIR);
    CHECK_EQ(unlink_at("/hello", KERNEL_AT_REMOVEDIR), -LINUX_ENOTDIR);
    CHECK_EQ(unlink_at("/sub/missing", 0), -LINUX_ENOENT);
    // An open file loses its name at once and stays usable.
    fd = open_path("/sub/x.", KOPEN_RDWR);
    CHECK(fd >= 0);
    CHECK_EQ(unlink_at("/sub/x.", 0), 0);
    CHECK_EQ(stat_path("/sub/x.", &status), -LINUX_ENOENT);
    CHECK_EQ(write_text((int)fd, "still"), 5);
    close_fd(fd);
    CHECK_EQ(unlink_at("/sub/Hard Link", 0), 0);
    CHECK_EQ(stat_path("/hello", &status), 0);
    CHECK_EQ(status.st_nlink, 1);
    CHECK_EQ(unlink_at("/empty/inside", 0), 0);
    CHECK_EQ(unlink_at("/empty", KERNEL_AT_REMOVEDIR), 0);
    CHECK_EQ(stat_path("/empty", &status), -LINUX_ENOENT);
}

static void test_attributes(void) {
    LinuxStatX86_64 status;
    KernelTimespec *times = host(guest_alloc(2 * sizeof(KernelTimespec)));
    times[0] = (KernelTimespec){1000000000, 500};
    times[1] = (KernelTimespec){1234567890, 0};
    CHECK_EQ(call(GUEST_UTIMENSAT, CWD, guest_string("/hello"), (uint64_t)(uintptr_t)times, 0, 0), 0);
    CHECK_EQ(stat_path("/hello", &status), 0);
    CHECK_EQ(status.st_atime_sec, 1000000000);
    CHECK_EQ(status.st_atime_nsec, 500);
    CHECK_EQ(status.st_mtime_sec, 1234567890);
    // An omitted time stays, through the open file as through the path.
    times[0] = (KernelTimespec){5, KERNEL_UTIME_OMIT};
    times[1] = (KernelTimespec){1300000000, 0};
    int64_t fd = open_path("/hello", KOPEN_RDONLY);
    CHECK(fd >= 0);
    CHECK_EQ(call(GUEST_UTIMENSAT, (uint64_t)fd, 0, (uint64_t)(uintptr_t)times, 0, 0), 0);
    CHECK_EQ(stat_path("/hello", &status), 0);
    CHECK_EQ(status.st_atime_sec, 1000000000);
    CHECK_EQ(status.st_mtime_sec, 1300000000);

    // No write bit: read-only on the host.
    CHECK_EQ(call(GUEST_FCHMODAT, CWD, guest_string("/hello"), 0444, 0, 0), 0);
    CHECK_EQ(stat_path("/hello", &status), 0);
    CHECK_EQ(status.st_mode, 0100555);
    // Wine runs as a Unix user, who may be root: a read-only file is writable then.
    if (!GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "wine_get_version"))
        CHECK_EQ(open_path("/hello", KOPEN_WRONLY), -LINUX_EACCES);
    CHECK_EQ(call(GUEST_FCHMOD, (uint64_t)fd, 0644, 0, 0, 0), 0);
    CHECK_EQ(stat_path("/hello", &status), 0);
    CHECK_EQ(status.st_mode, 0100755);
    close_fd(fd);
    // A file created without write bits is read-only, yet writable through the descriptor that made it.
    fd = open_at(CWD, "/sealed", KOPEN_WRONLY | KOPEN_CREAT, 0444);
    CHECK(fd >= 0);
    CHECK_EQ(write_text((int)fd, "x"), 1);
    close_fd(fd);
    CHECK_EQ(stat_path("/sealed", &status), 0);
    CHECK_EQ(status.st_mode, 0100555);
    CHECK_EQ(unlink_at("/sealed", 0), 0); // Linux removes a read-only file from a writable directory

    uint64_t buffer = guest_alloc(sizeof(LinuxStatfs));
    CHECK_EQ(call(GUEST_STATFS, guest_string("/"), buffer, 0, 0, 0), 0);
    LinuxStatfs volume;
    memcpy(&volume, host(buffer), sizeof(volume));
    CHECK(volume.f_bsize > 0);
    CHECK(volume.f_blocks > 0);
    CHECK(volume.f_bavail <= volume.f_blocks);

    uint64_t target = guest_alloc(64);
    CHECK_EQ(call(GUEST_READLINKAT, CWD, guest_string("/hello"), target, 64, 0), -LINUX_EINVAL);
    CHECK_EQ(call(GUEST_READLINKAT, CWD, guest_string("/missing"), target, 64, 0), -LINUX_ENOENT);
}

static void test_directories(void) {
    LinuxStatX86_64 status, root;
    CHECK_EQ(call(GUEST_CHDIR, guest_string("/sub"), 0, 0, 0, 0), 0);
    CHECK(!strcmp(cwd(), "/sub"));
    int64_t fd = open_path("a:b", KOPEN_RDONLY);
    CHECK(fd >= 0);
    close_fd(fd);
    CHECK_EQ(stat_path("../hello", &status), 0);
    CHECK_EQ(call(GUEST_CHDIR, guest_string(".."), 0, 0, 0, 0), 0);
    CHECK(!strcmp(cwd(), "/"));

    // ".." of the root is the root.
    CHECK_EQ(stat_path("/../../hello", &status), 0);
    CHECK_EQ(stat_path("/", &root), 0);
    CHECK_EQ(stat_path("/..", &status), 0);
    CHECK_EQ(status.st_ino, root.st_ino);

    // A directory descriptor is a place to start from, and to change to.
    int64_t dir = open_path("/sub", KOPEN_RDONLY | KOPEN_DIRECTORY);
    CHECK(dir >= 0);
    fd = open_at((uint64_t)dir, "Makefile", KOPEN_RDONLY, 0);
    CHECK(fd >= 0);
    char described[KERNEL_PATH_MAX];
    CHECK_EQ(windows_dir_fs_ops.describe_file(&fs, guest_fd_get(&table, (int)fd), described, sizeof(described)), 0);
    CHECK(!strcmp(described, "/sub/Makefile"));
    CHECK_EQ(windows_dir_fs_ops.describe_file(&fs, guest_fd_get(&table, (int)dir), described, sizeof(described)), 0);
    CHECK(!strcmp(described, "/sub"));
    close_fd(fd);
    CHECK_EQ(open_at((uint64_t)dir, "../hello", KOPEN_RDONLY, 0) >= 0, 1);
    CHECK_EQ(call(GUEST_FCHDIR, (uint64_t)dir, 0, 0, 0, 0), 0);
    CHECK(!strcmp(cwd(), "/sub"));
    CHECK_EQ(stat_path("CON", &status), 0);
    close_fd(dir);
    // O_PATH opens a directory as a place, not for reading.
    dir = open_path("/sub", KOPEN_PATH | KOPEN_DIRECTORY);
    CHECK(dir >= 0);
    CHECK_EQ(call(GUEST_GETDENTS, (uint64_t)dir, guest_alloc(256), 256, 0, 0), -LINUX_EBADF);
    CHECK_EQ(call(GUEST_FCHDIR, (uint64_t)dir, 0, 0, 0, 0), 0);
    close_fd(dir);
    CHECK_EQ(call(GUEST_CHDIR, guest_string("/"), 0, 0, 0, 0), 0);
}

static void test_pipe(void) {
    int fds[2];
    CHECK_EQ(windows_pipe_create(&table, KOPEN_NONBLOCK, NULL, fds), 0);
    const GuestFdResource *reader = guest_fd_get(&table, fds[0]), *writer = guest_fd_get(&table, fds[1]);
    CHECK(windows_file_handle(reader) != NULL);
    CHECK_EQ(reader->ops->poll_mask(reader->metadata), 0);
    CHECK(!strcmp(read_text(fds[0], 8), ""));
    CHECK_EQ(transfer(fds[0], guest_alloc(8), 8, 0), -LINUX_EAGAIN);
    CHECK_EQ(write_text(fds[1], "ping"), 4);
    CHECK_EQ(reader->ops->poll_mask(reader->metadata), GUEST_EVENT_IN);
    CHECK_EQ(writer->ops->poll_mask(writer->metadata), GUEST_EVENT_OUT);
    int32_t available = 0;
    CHECK_EQ(reader->ops->ioctl(reader->metadata, KERNEL_FIONREAD, &available), 0);
    CHECK_EQ(available, 4);
    CHECK(!strcmp(read_text(fds[0], 8), "ping"));
    CHECK_EQ(seek(fds[0], 0, SEEK_SET_), -LINUX_ESPIPE);
    CHECK_EQ(call(GUEST_PREAD, (uint64_t)fds[0], guest_alloc(8), 8, 0, 0), -LINUX_ESPIPE);
    LinuxStatX86_64 status;
    CHECK_EQ(stat_fd(fds[0], &status), 0);
    CHECK_EQ(status.st_mode, 010600);
    CHECK_EQ(call(GUEST_FCNTL, (uint64_t)fds[1], 3 /* F_GETFL */, 0, 0, 0), KOPEN_WRONLY | KOPEN_NONBLOCK);
    close_fd(fds[1]);
    CHECK_EQ(reader->ops->poll_mask(reader->metadata), GUEST_EVENT_HUP);
    CHECK(!strcmp(read_text(fds[0], 8), "")); // end of file
    close_fd(fds[0]);
}

int main(void) {
    setup();
    test_read_write();
    test_open_errors();
    test_names_and_listing();
    test_rename_link_unlink();
    test_attributes();
    test_directories();
    test_pipe();
    guest_fd_table_close_all(&table);
    windows_dir_fs_destroy(&fs);
    remove_tree(host_root);
    int result = check_result();
    printf("test_host_fs: %s\n", result ? "FAILED" : "ok");
    return result;
}
