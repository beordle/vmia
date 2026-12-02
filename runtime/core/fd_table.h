#ifndef ELF_RUNTIME_FD_TABLE_H
#define ELF_RUNTIME_FD_TABLE_H

#include <stdint.h>

enum { GUEST_FD_LIMIT = 256, GUEST_FD_CLOEXEC = 1 };

typedef enum {
    GUEST_FILE_NATIVE, GUEST_FILE_STREAM, GUEST_FILE_DIRECTORY, GUEST_FILE_ROOTFS,
    GUEST_FILE_SOCKET, GUEST_FILE_EVENT, GUEST_FILE_PTY_MASTER, GUEST_FILE_PTY_SLAVE,
} GuestFileKind;

typedef struct GuestFdResource GuestFdResource;
struct GuestFdResource {
    uintptr_t handle;
    void *metadata;
    GuestFileKind kind;
    void (*close)(GuestFdResource resource);
};

typedef struct GuestFileDescription GuestFileDescription;

typedef struct {
    GuestFileDescription *file;
    unsigned flags;
} GuestFdEntry;

typedef struct {
    GuestFdEntry entries[GUEST_FD_LIMIT];
    // Set by the event subsystem before installing the first descriptor.
    void (*on_file_destroy)(const GuestFileDescription *file);
} GuestFdTable;

// Serialize table access and file reference changes with the process's FD lock.
void guest_fd_table_init(GuestFdTable *table);
GuestFileDescription *guest_fd_file(const GuestFdTable *table, int fd);
const GuestFdResource *guest_fd_get(const GuestFdTable *table, int fd);
// Take an owned reference before dropping the lock. Release it after reacquiring the lock.
GuestFileDescription *guest_fd_acquire(const GuestFdTable *table, int fd);
const GuestFdResource *guest_file_resource(const GuestFileDescription *file);
void guest_file_release(GuestFileDescription *file);
// Install and add take ownership even on failure.
int guest_fd_install(GuestFdTable *table, int fd, GuestFdResource resource, unsigned flags);
int guest_fd_add(GuestFdTable *table, GuestFdResource resource, unsigned flags);
int guest_fd_close(GuestFdTable *table, int fd);
void guest_fd_close_on_exec(GuestFdTable *table);
int guest_fd_get_flags(const GuestFdTable *table, int fd);
int guest_fd_set_flags(GuestFdTable *table, int fd, unsigned flags);
int guest_fd_dup(GuestFdTable *table, int fd, int first, unsigned flags);
int guest_fd_dup_exact(GuestFdTable *table, int fd, int target, unsigned flags);

#endif
