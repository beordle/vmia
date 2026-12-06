#include "core/fd/fd_table.h"

#include <assert.h>
#include <stddef.h>

static uintptr_t last_closed;
static int closes;
static int finalizers;

static void close_resource(GuestFdResource resource) {
    last_closed = resource.handle;
    ++closes;
}

static void on_file_destroy(const GuestFileDescription *file) {
    const GuestFdResource *resource = guest_file_resource(file);
    assert(resource->close == close_resource);
    ++finalizers;
}

static GuestFdResource resource(uintptr_t handle, void *metadata) {
    return (GuestFdResource){.handle = handle, .metadata = metadata, .close = close_resource};
}

int main(void) {
    GuestFdTable files;
    guest_fd_table_init(&files);
    files.on_file_destroy = on_file_destroy;
    assert(guest_fd_get_flags(&files, 0) == -9);
    assert(guest_fd_dup(&files, -1, 0, 0) == -9);

    int marker;
    assert(guest_fd_install(&files, 0, resource(0, &marker), GUEST_FD_CLOEXEC) == 0);
    assert(guest_fd_add(&files, resource(1, NULL), 0) == 1);
    assert(guest_fd_dup(&files, 0, 5, 0) == 5);
    assert(guest_fd_get(&files, 5) == guest_fd_get(&files, 0));
    assert(guest_fd_get(&files, 5)->metadata == &marker && guest_fd_get(&files, 5)->handle == 0);
    assert(guest_fd_get_flags(&files, 5) == 0 && guest_fd_get_flags(&files, 0) == GUEST_FD_CLOEXEC);
    GuestFdTable private_files;
    guest_fd_table_init(&private_files);
    files.shared_owner_pid = files.posix_lock_pid = 13;
    guest_fd_table_copy(&files, &private_files);
    assert(guest_fd_lock_owner(&files, 17) == 13);
    assert(guest_fd_lock_owner(&private_files, 17) == 17 && !private_files.posix_lock_pid);
    assert(guest_fd_file(&private_files, 0) == guest_fd_file(&files, 0));
    guest_fd_close_on_exec(&private_files);
    assert(!guest_fd_get(&private_files, 0) && guest_fd_get(&files, 0));
    guest_fd_table_close_all(&private_files);
    guest_fd_table_after_fork(&files);
    assert(guest_fd_dup_exact(&files, 0, 0, 0) == -22);
    assert(guest_fd_dup_exact(&files, 0, 1, 2) == -22);
    assert(guest_fd_get(&files, 1)->handle == 1 && !closes);

    assert(guest_fd_dup_exact(&files, 0, 1, GUEST_FD_CLOEXEC) == 1);
    assert(closes == 1 && last_closed == 1 && finalizers == 1);
    assert(guest_fd_dup_exact(&files, 0, 1, GUEST_FD_CLOEXEC) == 1);
    assert(guest_fd_get(&files, 1) == guest_fd_get(&files, 0) && closes == 1);
    guest_fd_close_on_exec(&files);
    assert(!guest_fd_get(&files, 0) && !guest_fd_get(&files, 1));
    assert(guest_fd_get(&files, 5) && closes == 1 && finalizers == 1);

    GuestFileDescription *lease = guest_fd_acquire(&files, 5);
    assert(lease && guest_file_resource(lease)->metadata == &marker);
    assert(guest_fd_close(&files, 5) == 0 && guest_fd_close(&files, 5) == -9);
    assert(finalizers == 1 && closes == 1);
    assert(guest_fd_install(&files, 5, resource(2, NULL), 0) == 5);
    assert(guest_fd_file(&files, 5) != lease && guest_file_resource(lease)->handle == 0);
    guest_file_release(lease);
    assert(finalizers == 2 && closes == 2 && last_closed == 0 && guest_fd_get(&files, 5)->handle == 2);
    assert(guest_fd_close(&files, 5) == 0);

    for (int fd = 0; fd < GUEST_FD_LIMIT; ++fd)
        assert(guest_fd_add(&files, resource((uintptr_t)fd, NULL), 0) == fd);
    assert(guest_fd_add(&files, resource(GUEST_FD_LIMIT, NULL), 0) == -24);
    assert(last_closed == GUEST_FD_LIMIT);
    assert(guest_fd_dup(&files, 0, GUEST_FD_LIMIT - 1, 0) == -24);
    assert(finalizers == closes - 1);
    for (int fd = 0; fd < GUEST_FD_LIMIT; ++fd) assert(guest_fd_close(&files, fd) == 0);
    assert(finalizers == closes - 1);
    return 0;
}
