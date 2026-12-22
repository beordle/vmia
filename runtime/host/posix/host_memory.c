// Host memory objects on POSIX hosts (core/host_memory.h): a memfd on Linux, an unlinked
// temporary file elsewhere. Either is a file that grows and shrinks with ftruncate, and whose
// pages every process mapping it MAP_SHARED sees.

#include "../../core/host_memory.h"
#include "host/posix/errno_map.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#ifdef __linux__
#include <sys/syscall.h>
#ifndef MFD_CLOEXEC
#define MFD_CLOEXEC 1u
#endif
#endif

uint64_t host_memory_capacity(uint64_t requested) {
    (void)requested;
    return UINT64_MAX;
}

static int temporary_file(void) {
    int fd;
#ifdef __linux__
    fd = (int)syscall(SYS_memfd_create, "vmia-tmpfs", MFD_CLOEXEC);
    if (fd >= 0 || errno != ENOSYS) return fd;
#endif
    const char *directory = getenv("TMPDIR");
    char path[1024];
    snprintf(path, sizeof(path), "%s/vmia-tmpfs.XXXXXX", directory && *directory ? directory : "/tmp");
    fd = mkstemp(path);
    if (fd < 0) return -1;
    unlink(path);
    fcntl(fd, F_SETFD, FD_CLOEXEC);
    return fd;
}

int host_memory_capacity_committed(void) {
    return 0;
}

int host_memory_create(uint64_t capacity, int64_t *handle) {
    (void)capacity;
    int fd = temporary_file();
    if (fd < 0) return errno == EMFILE || errno == ENFILE ? -LINUX_ENFILE : -LINUX_ENOMEM;
    *handle = fd;
    return 0;
}

int host_memory_grow(int64_t handle, void *view, uint64_t from, uint64_t to) {
    (void)view, (void)from;
    if (to > (uint64_t)INT64_MAX) return -LINUX_EFBIG;
    struct stat status;
    if (fstat((int)handle, &status)) return -LINUX_EIO;
    if ((uint64_t)status.st_size >= to) return 0;
    return ftruncate((int)handle, (off_t)to) ? (errno == EFBIG ? -LINUX_EFBIG : -LINUX_ENOSPC) : 0;
}

// The file's holes are what the object does not hold: lseek finds them without touching a page.
int host_memory_extent(int64_t handle, void *view, uint64_t offset, uint64_t end, uint64_t *next, int *held) {
    (void)view;
    *next = end, *held = 0;
    if (offset >= end || offset > (uint64_t)INT64_MAX) return 0;
#if defined(SEEK_DATA) && defined(SEEK_HOLE)
    off_t data = lseek((int)handle, (off_t)offset, SEEK_DATA);
    if (data < 0) {
        // ENXIO: no data from `offset` to the end of the file. Anything else: the file system
        // cannot tell, and all of it counts as held.
        *held = errno != ENXIO;
        return 0;
    }
    if ((uint64_t)data > offset) {
        if ((uint64_t)data < end) *next = (uint64_t)data;
        return 0;
    }
    off_t hole = lseek((int)handle, (off_t)offset, SEEK_HOLE);
    *held = 1;
    if (hole >= 0 && (uint64_t)hole > offset && (uint64_t)hole < end) *next = (uint64_t)hole;
    return 0;
#else
    (void)handle;
    *held = 1;
    return 0;
#endif
}

int host_memory_trim(int64_t handle, uint64_t size) {
    if (size > (uint64_t)INT64_MAX) return -LINUX_EINVAL;
    return ftruncate((int)handle, (off_t)size) ? -LINUX_EIO : 0;
}

void *host_memory_map(int64_t handle, uint64_t length) {
    if (!length || length > SIZE_MAX) return NULL;
    void *view = mmap(NULL, (size_t)length, PROT_READ | PROT_WRITE, MAP_SHARED, (int)handle, 0);
    return view == MAP_FAILED ? NULL : view;
}

void host_memory_unmap(void *view, uint64_t length) {
    if (view) munmap(view, (size_t)length);
}

void host_memory_close(int64_t handle) {
    if (handle >= 0) close((int)handle);
}

// A guest's shared mapping maps the object itself (core/host_memory.h): nothing to bring or show.
void host_memory_fetch(int64_t handle, uint64_t offset, uint64_t length) { (void)handle, (void)offset, (void)length; }
void host_memory_publish(int64_t handle, uint64_t offset, uint64_t length) { (void)handle, (void)offset, (void)length; }

uint64_t host_memory_next_data(int64_t handle, uint64_t offset, uint64_t length) {
    if (offset >= length) return length;
#ifdef SEEK_DATA
    off_t next = lseek((int)handle, (off_t)offset, SEEK_DATA);
    if (next >= 0) return (uint64_t)next < length ? (uint64_t)next : length;
    if (errno == ENXIO) return length;
#endif
    return offset;
}

uint64_t host_memory_size(int64_t handle) {
    struct stat status;
    if (handle < 0 || fstat((int)handle, &status) != 0 || status.st_size < 0) return 0;
    return (uint64_t)status.st_size;
}
