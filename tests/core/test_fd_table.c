#include "core/fd/fd_table.h"
#include "core/event/kernel_lock.h"
#include "core/task/task.h"

#include <assert.h>
#include <pthread.h>
#include <stddef.h>
#include <stdlib.h>
#include <stdatomic.h>
#include <unistd.h>

static uintptr_t last_closed;
static int closes;     // atomic: the threads below close too
static int finalizers; // atomic

static void close_resource(GuestFdResource resource) {
    __atomic_store_n(&last_closed, resource.handle, __ATOMIC_RELAXED);
    __atomic_fetch_add(&closes, 1, __ATOMIC_RELAXED);
}

static void on_file_destroy(const GuestFileDescription *file) {
    const GuestFdResource *resource = guest_file_resource(file);
    assert(resource->close == close_resource);
    __atomic_fetch_add(&finalizers, 1, __ATOMIC_RELAXED);
}

static GuestFdResource resource(uintptr_t handle, void *metadata) {
    return (GuestFdResource){.handle = handle, .metadata = metadata, .close = close_resource};
}

// ---- Threads that hold the table for reading (fd_table.h, "Locking") ----------------------------
//
// Each adds a descriptor, uses (acquires) and dups its neighbour's, which the neighbour closes
// meanwhile, flags its own and closes both: every open file goes exactly once, and none is used
// after it went. An open file that is not KernelFileOps.concurrent is not closed beside them.
enum { THREADS = 4, ROUNDS = 20000 };

static const KernelFileOps concurrent_ops = {.concurrent = 1};
static GuestFdTable shared;

static void *churn(void *argument) {
    uintptr_t index = (uintptr_t)argument;
    for (int round = 0; round < ROUNDS; ++round) {
        GuestFdResource made = resource(index, NULL);
        made.ops = &concurrent_ops;
        int fd = guest_fd_add(&shared, made, 0);
        assert(fd >= 0);
        // Somebody's descriptor near it, which may be closed or replaced as this one uses it.
        int other = fd ^ 1;
        GuestFileDescription *file = guest_fd_acquire(&shared, other);
        if (file) {
            assert(guest_file_resource(file)->ops == &concurrent_ops);
            guest_file_release(file);
        }
        int copy = guest_fd_dup(&shared, other, 0, GUEST_FD_CLOEXEC);
        if (copy >= 0) {
            // Its own, which nobody else changes.
            assert(guest_fd_get_flags(&shared, copy) == GUEST_FD_CLOEXEC);
            assert(guest_fd_close_concurrent(&shared, copy) == 0);
        }
        assert(guest_fd_set_flags(&shared, fd, GUEST_FD_CLOEXEC) == 0);
        assert(guest_fd_close_concurrent(&shared, fd) == 0);
    }
    return NULL;
}

static void check_threads(void) {
    guest_fd_table_init(&shared);
    shared.on_file_destroy = on_file_destroy;
    int closes_before = closes, finalizers_before = finalizers;
    // One that is not concurrent stays where it is.
    assert(guest_fd_install(&shared, 900, resource(900, NULL), 0) == 900);
    assert(guest_fd_close_concurrent(&shared, 900) == 1 && guest_fd_get(&shared, 900));
    pthread_t threads[THREADS];
    for (uintptr_t i = 0; i < THREADS; ++i) assert(!pthread_create(&threads[i], NULL, churn, (void *)i));
    for (int i = 0; i < THREADS; ++i) pthread_join(threads[i], NULL);
    for (int fd = guest_fd_next(&shared, 0); fd >= 0; fd = guest_fd_next(&shared, fd + 1))
        assert(fd == 900);
    assert(guest_fd_close(&shared, 900) == 0);
    // Every file went once: as many closes and finalizers as files made.
    assert(closes - closes_before == THREADS * ROUNDS + 1);
    assert(finalizers - finalizers_before == THREADS * ROUNDS + 1);
}

// Binder installs rights while holding its own lock below KSYS_LOCK_FD.
// If contention on adoption drops the outer locks, another ioctl can enter
// and wait for Binder while the receiver tries to reacquire the file table.
typedef struct {
    KernelProcess process;
    GuestDescriptionFiles wrappers;
    _Atomic int entered;
} Adoption;

static void *receive_right(void *argument) {
    Adoption *a = argument;
    KernelTask task = {.process = &a->process};
    kernel_current = &task;
    kernel_lock_acquire(&task, KSYS_LOCK_FD);
    atomic_store(&a->entered, 1);
    guest_description_adopt_lock(&a->wrappers);
    guest_description_adopt_unlock(&a->wrappers);
    kernel_lock_release(&task);
    kernel_current = NULL;
    return NULL;
}

static void check_contended_adoption(void) {
    Adoption a = {0};
    kernel_locks_init(&a.process.locks);
    GuestFileDescription *entries[1] = {0};
    guest_description_files_init(&a.wrappers, entries, 1);
    guest_description_adopt_lock(&a.wrappers);
    pthread_t receiver;
    assert(!pthread_create(&receiver, NULL, receive_right, &a));
    while (!atomic_load(&a.entered)) usleep(1000);
    // Probe rather than block, so the broken lock order fails without hanging.
    int leaked = 0;
    for (int i = 0; i < 25; ++i) {
        if (kernel_rwlock_try_read_lock(&a.process.locks.files)) {
            kernel_rwlock_read_unlock(&a.process.locks.files);
            leaked = 1;
            break;
        }
        usleep(1000);
    }
    guest_description_adopt_unlock(&a.wrappers);
    pthread_join(receiver, NULL);
    guest_description_files_destroy(&a.wrappers);
    kernel_rwlock_destroy(&a.process.locks.mm);
    kernel_rwlock_destroy(&a.process.locks.files);
    kernel_mutex_destroy(&a.process.locks.signals);
    assert(!leaked);
}

int main(void) {
    check_contended_adoption();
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
    assert(!guest_file_nosigpipe(guest_fd_file(&files, 0)));
    guest_file_set_nosigpipe(guest_fd_file(&files, 0), 1);
    assert(guest_file_nosigpipe(guest_fd_file(&files, 0)) && guest_file_nosigpipe(guest_fd_file(&files, 1)));
    guest_file_set_nosigpipe(guest_fd_file(&files, 1), 0);
    assert(!guest_file_nosigpipe(guest_fd_file(&files, 0)));
    guest_fd_close_on_exec(&files);
    assert(!guest_fd_get(&files, 0) && !guest_fd_get(&files, 1));
    assert(guest_fd_get(&files, 5) && closes == 1 && finalizers == 1);

    GuestFileDescription *lease = guest_fd_acquire(&files, 5);
    assert(lease && guest_file_resource(lease)->metadata == &marker);
    assert(guest_fd_close(&files, 5) == 0 && guest_fd_close(&files, 5) == -9); // NOLINT(misc-redundant-expression): two calls
    assert(finalizers == 1 && closes == 1);
    assert(guest_fd_install(&files, 5, resource(2, NULL), 0) == 5);
    assert(guest_fd_file(&files, 5) != lease && guest_file_resource(lease)->handle == 0);
    guest_file_release(lease);
    assert(finalizers == 2 && closes == 2 && last_closed == 0 && guest_fd_get(&files, 5)->handle == 2);
    assert(guest_fd_close(&files, 5) == 0);

    // A new table holds Linux's default soft limit, 1024, in its first chunk.
    assert(guest_fd_soft_limit(&files) == GUEST_FD_DEFAULT_SOFT && guest_fd_table_end(&files) == GUEST_FD_CHUNK);
    for (int fd = 0; fd < GUEST_FD_DEFAULT_SOFT; ++fd)
        assert(guest_fd_add(&files, resource((uintptr_t)fd, NULL), 0) == fd);
    assert(guest_fd_add(&files, resource(GUEST_FD_DEFAULT_SOFT, NULL), 0) == -24);
    assert(last_closed == GUEST_FD_DEFAULT_SOFT);
    assert(guest_fd_dup(&files, 0, GUEST_FD_DEFAULT_SOFT - 1, 0) == -24);
    // The resource that found no descriptor was an open file already, which went as it failed.
    assert(finalizers == closes);
    // Raised, the table grows a chunk at a time as descriptors are added past the first.
    enum { RAISED = 3 * GUEST_FD_CHUNK + 5 };
    guest_fd_set_limit(&files, RAISED);
    for (int fd = GUEST_FD_DEFAULT_SOFT; fd < RAISED; ++fd)
        assert(guest_fd_add(&files, resource((uintptr_t)fd, NULL), 0) == fd);
    assert(guest_fd_table_end(&files) == 4 * GUEST_FD_CHUNK);
    assert(guest_fd_add(&files, resource(RAISED, NULL), 0) == -24);
    int seen = 0;
    for (int fd = guest_fd_next(&files, 0); fd >= 0; fd = guest_fd_next(&files, fd + 1), ++seen) assert(fd == seen);
    assert(seen == RAISED);
    // A fork's copy holds every chunk that has a descriptor.
    GuestFdTable *copy = calloc(1, sizeof(*copy));
    assert(copy && guest_fd_table_copy(&files, copy) == 0);
    assert(guest_fd_file(copy, RAISED - 1) && guest_fd_file(copy, RAISED - 1) == guest_fd_file(&files, RAISED - 1));
    assert(guest_fd_table_end(copy) == 4 * GUEST_FD_CHUNK && guest_fd_soft_limit(copy) == RAISED);
    guest_fd_table_close_all(copy);
    free(copy);
    // Lowered, descriptors above stay open but none is added there.
    guest_fd_set_limit(&files, GUEST_FD_DEFAULT_SOFT);
    assert(guest_fd_close(&files, 7) == 0 && guest_fd_close(&files, 2 * GUEST_FD_CHUNK) == 0);
    assert(guest_fd_add(&files, resource(7, NULL), 0) == 7);
    assert(guest_fd_add(&files, resource(GUEST_FD_LIMIT, NULL), 0) == -24);
    assert(guest_fd_get(&files, RAISED - 1));
    guest_fd_table_close_all(&files);
    assert(guest_fd_table_end(&files) <= GUEST_FD_CHUNK && !guest_fd_get(&files, RAISED - 1));
    assert(finalizers == closes);
    check_threads();
    return 0;
}
