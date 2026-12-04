#include "fd_table.h"
#include "errno_map.h"

#include <stdlib.h>
#include <string.h>

struct GuestFileDescription {
    GuestFdResource resource;
    void (*on_destroy)(const GuestFileDescription *file);
    unsigned references;
    uint64_t id;
};

static inline int in_range(int fd) {
    return fd >= 0 && fd < GUEST_FD_LIMIT;
}

static inline void bitmap_set(GuestFdTable *table, int fd) {
    table->used_bitmap[(unsigned)fd >> 6] |= UINT64_C(1) << ((unsigned)fd & 63u);
}

static inline void bitmap_clear(GuestFdTable *table, int fd) {
    table->used_bitmap[(unsigned)fd >> 6] &= ~(UINT64_C(1) << ((unsigned)fd & 63u));
}

static inline int effective_limit(const GuestFdTable *table) {
    return (table->soft_limit > 0 && table->soft_limit < GUEST_FD_LIMIT)
               ? table->soft_limit
               : GUEST_FD_LIMIT;
}

// O(1) lowest-free FD scan via 64-bit bitmap + CTZ, respecting RLIMIT_NOFILE.
static int find_free(const GuestFdTable *table, int first) {
    int limit = effective_limit(table);
    if (first < 0) first = 0;
    if (first >= limit) return -LINUX_EMFILE;
    unsigned word = (unsigned)first >> 6;
    unsigned bit  = (unsigned)first & 63u;
    uint64_t avail = ~table->used_bitmap[word] & (~UINT64_C(0) << bit);
    if (avail) {
        int fd = (int)(word * 64u + (unsigned)__builtin_ctzll(avail));
        return fd < limit ? fd : -LINUX_EMFILE;
    }
    unsigned max_word = (unsigned)(limit + 63) >> 6;
    for (++word; word < max_word; ++word) {
        avail = ~table->used_bitmap[word];
        if (avail) {
            int fd = (int)(word * 64u + (unsigned)__builtin_ctzll(avail));
            return fd < limit ? fd : -LINUX_EMFILE;
        }
    }
    return -LINUX_EMFILE;
}

void guest_fd_table_init(GuestFdTable *table) {
    memset(table, 0, sizeof(*table));
    table->soft_limit = GUEST_FD_LIMIT;
}

void guest_fd_set_limit(GuestFdTable *table, int limit) {
    if (limit < 0) limit = 0;
    if (limit > GUEST_FD_LIMIT) limit = GUEST_FD_LIMIT;
    table->soft_limit = limit;
}

GuestFileDescription *guest_fd_file(const GuestFdTable *table, int fd) {
    return in_range(fd) ? table->entries[fd].file : NULL;
}

const GuestFdResource *guest_file_resource(const GuestFileDescription *file) {
    return file ? &file->resource : NULL;
}

uint64_t guest_file_id(const GuestFileDescription *file) { return file->id; }
void guest_file_set_id(GuestFileDescription *file, uint64_t id) { file->id = id; }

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
    if (file->resource.close) file->resource.close(file->resource);
    else if (file->resource.ops && file->resource.ops->close)
        file->resource.ops->close(file->resource.metadata);
    free(file);
}

int guest_fd_close(GuestFdTable *table, int fd) {
    GuestFileDescription *file = guest_fd_file(table, fd);
    if (!file) return -LINUX_EBADF;
    table->entries[fd] = (GuestFdEntry){0};
    bitmap_clear(table, fd);
    guest_file_release(file);
    return 0;
}

static int install(GuestFdTable *table, int fd, GuestFileDescription *file, unsigned flags) {
    if (table->entries[fd].file) guest_fd_close(table, fd);
    table->entries[fd] = (GuestFdEntry){file, flags & GUEST_FD_CLOEXEC};
    bitmap_set(table, fd);
    return fd;
}

int guest_fd_install_description(GuestFdTable *table, int fd, GuestFileDescription *file, unsigned flags) {
    if (!in_range(fd) || !file) return -LINUX_EBADF;
    // The replaced slot may hold the last reference to this file.
    ++file->references;
    return install(table, fd, file, flags);
}

int guest_fd_install(GuestFdTable *table, int fd, GuestFdResource resource, unsigned flags) {
    if (!in_range(fd)) {
        if (resource.close) resource.close(resource);
        else if (resource.ops && resource.ops->close) resource.ops->close(resource.metadata);
        return -LINUX_EBADF;
    }
    GuestFileDescription *file = malloc(sizeof(*file));
    if (!file) {
        if (resource.close) resource.close(resource);
        else if (resource.ops && resource.ops->close) resource.ops->close(resource.metadata);
        return -LINUX_ENOMEM;
    }
    *file = (GuestFileDescription){.resource = resource, .on_destroy = table->on_file_destroy, .references = 1,
        .id = table->new_description_id ? table->new_description_id() : 0};
    return install(table, fd, file, flags);
}

int guest_fd_add(GuestFdTable *table, GuestFdResource resource, unsigned flags) {
    int fd = find_free(table, 0);
    if (fd >= 0) return guest_fd_install(table, fd, resource, flags);
    if (resource.close) resource.close(resource);
    else if (resource.ops && resource.ops->close) resource.ops->close(resource.metadata);
    return fd;
}

void guest_fd_close_on_exec(GuestFdTable *table) {
    for (unsigned word = 0; word < GUEST_FD_BITMAP_WORDS; ++word) {
        uint64_t bits = table->used_bitmap[word];
        while (bits) {
            unsigned bit = (unsigned)__builtin_ctzll(bits);
            bits &= bits - 1;
            int fd = (int)(word * 64u + bit);
            if (table->entries[fd].flags & GUEST_FD_CLOEXEC)
                guest_fd_close(table, fd);
        }
    }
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
    GuestFileDescription *file = guest_fd_file(table, fd);
    if (!file) return -LINUX_EBADF;
    if (first < 0 || first >= effective_limit(table)) return -LINUX_EINVAL;
    int target = find_free(table, first);
    return target < 0 ? target : guest_fd_install_description(table, target, file, flags);
}

int guest_fd_dup_exact(GuestFdTable *table, int fd, int target, unsigned flags) {
    GuestFileDescription *file = guest_fd_file(table, fd);
    if (!file || target < 0 || target >= effective_limit(table)) return -LINUX_EBADF;
    if (fd == target || (flags & ~GUEST_FD_CLOEXEC)) return -LINUX_EINVAL;
    return guest_fd_install_description(table, target, file, flags);
}
