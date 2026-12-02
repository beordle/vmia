#include "fd_table.h"

#include <stdlib.h>

enum { LINUX_EBADF = 9, LINUX_ENOMEM = 12, LINUX_EINVAL = 22, LINUX_EMFILE = 24 };

struct GuestFileDescription {
    GuestFdResource resource;
    void (*on_destroy)(const GuestFileDescription *file);
    unsigned references;
};

static int in_range(int fd) {
    return fd >= 0 && fd < GUEST_FD_LIMIT;
}

static int find_free(const GuestFdTable *table, int first) {
    for (int fd = first; fd < GUEST_FD_LIMIT; ++fd)
        if (!table->entries[fd].file) return fd;
    return -LINUX_EMFILE;
}

void guest_fd_table_init(GuestFdTable *table) {
    *table = (GuestFdTable){0};
}

GuestFileDescription *guest_fd_file(const GuestFdTable *table, int fd) {
    return in_range(fd) ? table->entries[fd].file : NULL;
}

const GuestFdResource *guest_file_resource(const GuestFileDescription *file) {
    return file ? &file->resource : NULL;
}

const GuestFdResource *guest_fd_get(const GuestFdTable *table, int fd) {
    return guest_file_resource(guest_fd_file(table, fd));
}

GuestFileDescription *guest_fd_acquire(const GuestFdTable *table, int fd) {
    GuestFileDescription *file = guest_fd_file(table, fd);
    if (file) ++file->references;
    return file;
}

void guest_file_release(GuestFileDescription *file) {
    if (--file->references) return;
    if (file->on_destroy) file->on_destroy(file);
    file->resource.close(file->resource);
    free(file);
}

int guest_fd_close(GuestFdTable *table, int fd) {
    GuestFileDescription *file = guest_fd_file(table, fd);
    if (!file) return -LINUX_EBADF;
    table->entries[fd] = (GuestFdEntry){0};
    guest_file_release(file);
    return 0;
}

static int install(GuestFdTable *table, int fd, GuestFileDescription *file, unsigned flags) {
    if (table->entries[fd].file) guest_fd_close(table, fd);
    table->entries[fd] = (GuestFdEntry){file, flags & GUEST_FD_CLOEXEC};
    return fd;
}

int guest_fd_install(GuestFdTable *table, int fd, GuestFdResource resource, unsigned flags) {
    if (!in_range(fd)) {
        resource.close(resource);
        return -LINUX_EBADF;
    }
    GuestFileDescription *file = malloc(sizeof(*file));
    if (!file) {
        resource.close(resource);
        return -LINUX_ENOMEM;
    }
    *file = (GuestFileDescription){.resource = resource, .on_destroy = table->on_file_destroy, .references = 1};
    return install(table, fd, file, flags);
}

int guest_fd_add(GuestFdTable *table, GuestFdResource resource, unsigned flags) {
    int fd = find_free(table, 0);
    if (fd >= 0) return guest_fd_install(table, fd, resource, flags);
    resource.close(resource);
    return fd;
}

void guest_fd_close_on_exec(GuestFdTable *table) {
    for (int fd = 0; fd < GUEST_FD_LIMIT; ++fd)
        if (table->entries[fd].flags & GUEST_FD_CLOEXEC) guest_fd_close(table, fd);
}

int guest_fd_get_flags(const GuestFdTable *table, int fd) {
    if (!guest_fd_file(table, fd)) return -LINUX_EBADF;
    return (int)table->entries[fd].flags;
}

int guest_fd_set_flags(GuestFdTable *table, int fd, unsigned flags) {
    if (!guest_fd_file(table, fd)) return -LINUX_EBADF;
    table->entries[fd].flags = flags & GUEST_FD_CLOEXEC;
    return 0;
}

int guest_fd_dup(GuestFdTable *table, int fd, int first, unsigned flags) {
    if (!guest_fd_file(table, fd)) return -LINUX_EBADF;
    if (!in_range(first)) return -LINUX_EINVAL;
    int target = find_free(table, first);
    return target < 0 ? target : install(table, target, guest_fd_acquire(table, fd), flags);
}

int guest_fd_dup_exact(GuestFdTable *table, int fd, int target, unsigned flags) {
    if (!guest_fd_file(table, fd) || !in_range(target)) return -LINUX_EBADF;
    if (fd == target || (flags & ~GUEST_FD_CLOEXEC)) return -LINUX_EINVAL;
    return install(table, target, guest_fd_acquire(table, fd), flags);
}
