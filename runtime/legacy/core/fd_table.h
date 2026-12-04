#ifndef ELF_RUNTIME_FD_TABLE_H
#define ELF_RUNTIME_FD_TABLE_H

#include <stddef.h>
#include <stdint.h>
#include "types.h"

enum {
    GUEST_FD_LIMIT = 4096,
    GUEST_FD_BITMAP_WORDS = GUEST_FD_LIMIT / 64,
    GUEST_FD_CLOEXEC = 1,
};

typedef enum {
    GUEST_FILE_NATIVE, GUEST_FILE_STREAM, GUEST_FILE_DIRECTORY, GUEST_FILE_ROOTFS,
    GUEST_FILE_SOCKET, GUEST_FILE_EVENT, GUEST_FILE_PTY_MASTER, GUEST_FILE_PTY_SLAVE,
    GUEST_FILE_KERNEL,
} GuestFileKind;

struct KernelWaiter;
struct KernelWaiterQueue;
typedef struct GuestFdTable GuestFdTable;
struct KernelBlockHooks;

typedef struct KernelFileOps {
    int64_t (*read)(void *obj, void *buf, size_t len, unsigned open_flags);
    int64_t (*write)(void *obj, const void *buf, size_t len, unsigned open_flags);
    int64_t (*pread)(void *obj, void *buf, size_t len, int64_t offset);
    int64_t (*pwrite)(void *obj, const void *buf, size_t len, int64_t offset);
    int64_t (*lseek)(void *obj, int64_t offset, int whence);
    int64_t (*getdents)(void *obj, void *buf, size_t capacity);
    int (*ftruncate)(void *obj, int64_t length);
    int64_t (*ioctl)(void *obj, uint32_t req, void *arg);
    uint32_t (*poll_mask)(void *obj);
    struct KernelWaiterQueue *(*wait_queue)(void *obj, int for_write);
    void (*poll_generations)(void *obj, uint64_t *read, uint64_t *write);
    int (*wait_io)(void *obj, int for_write, size_t size, const struct KernelBlockHooks *hooks);
    int64_t (*next_deadline_ns)(void *obj); // >= 0 for active timerfd, -1 otherwise
    int (*set_flags)(void *obj, unsigned open_flags);
    int (*get_flags)(void *obj);
    int (*stat)(void *obj, KernelStat *out);
    int (*statfs)(void *obj, KernelStatfs *out);
    int (*shutdown)(void *obj, int how);
    int (*sendto)(void *obj, const void *buf, size_t len, uint32_t flags,
                  const void *addr, uint32_t addrlen);
    int64_t (*recvfrom)(void *obj, void *buf, size_t len, uint32_t flags,
                        void *addr, uint32_t *addrlen);
    int (*bind)(void *obj, const void *addr, uint32_t addrlen);
    int (*getsockname)(void *obj, void *addr, uint32_t *addrlen);
    int (*listen)(void *obj, int backlog);
    int (*connect)(void *obj, const void *addr, uint32_t addrlen);
    int (*accept)(void *obj, GuestFdTable *files, unsigned flags, void *addr, uint32_t *addrlen);
    void (*close)(void *obj);
} KernelFileOps;

typedef struct GuestFdResource GuestFdResource;
struct GuestFdResource {
    uintptr_t handle;
    void *metadata;
    GuestFileKind kind;
    void (*close)(GuestFdResource resource);
    const KernelFileOps *ops;
};

typedef struct GuestFileDescription GuestFileDescription;

typedef struct {
    GuestFileDescription *file;
    unsigned flags;
} GuestFdEntry;

struct GuestFdTable {
    GuestFdEntry entries[GUEST_FD_LIMIT];
    uint64_t used_bitmap[GUEST_FD_BITMAP_WORDS];
    int soft_limit; // RLIMIT_NOFILE soft cap (0 or > GUEST_FD_LIMIT means GUEST_FD_LIMIT)
    // Set by the event subsystem before installing the first descriptor.
    void (*on_file_destroy)(const GuestFileDescription *file);
    uint64_t (*new_description_id)(void);
};

// Serialize table access and file reference changes with the process's FD lock (Level 4).
void guest_fd_table_init(GuestFdTable *table);
void guest_fd_set_limit(GuestFdTable *table, int limit);
GuestFileDescription *guest_fd_file(const GuestFdTable *table, int fd);
const GuestFdResource *guest_fd_get(const GuestFdTable *table, int fd);
// Take an owned reference before dropping the lock. Release it after reacquiring the lock.
GuestFileDescription *guest_fd_acquire(const GuestFdTable *table, int fd);
const GuestFdResource *guest_file_resource(const GuestFileDescription *file);
uint64_t guest_file_id(const GuestFileDescription *file);
void guest_file_set_id(GuestFileDescription *file, uint64_t id);
void guest_file_release(GuestFileDescription *file);
// Install and add take ownership even on failure.
int guest_fd_install(GuestFdTable *table, int fd, GuestFdResource resource, unsigned flags);
int guest_fd_add(GuestFdTable *table, GuestFdResource resource, unsigned flags);
// Install a slot for an existing open description, taking a new reference on
// success. A caller's owned reference stays with the caller. The description
// keeps its resource and destroy callback, so offsets and status flags owned
// by that resource are shared. Only the destination slot's CLOEXEC is set from
// flags. Explicit slots use GUEST_FD_LIMIT, allowing import of already open FDs
// above the current allocation limit.
// Callers serialize all reference changes if a description spans tables.
int guest_fd_install_description(GuestFdTable *table, int fd, GuestFileDescription *file, unsigned flags);
int guest_fd_close(GuestFdTable *table, int fd);
void guest_fd_close_on_exec(GuestFdTable *table);
int guest_fd_get_flags(const GuestFdTable *table, int fd);
int guest_fd_set_flags(GuestFdTable *table, int fd, unsigned flags);
int guest_fd_dup(GuestFdTable *table, int fd, int first, unsigned flags);
int guest_fd_dup_exact(GuestFdTable *table, int fd, int target, unsigned flags);

#endif
