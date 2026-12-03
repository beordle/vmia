// Advisory locks that core/ keeps (core/file_lock.h): conflicts between open file descriptions,
// F_GETLK's report, waiting until a release, and a signal ending the wait.

#include "check.h"
#include "errno_map.h"
#include "file_lock.h"
#include "sys_signal.h"

#include <pthread.h>
#include <stdatomic.h>
#include <time.h>

static const KernelFileId file = {1, 2};
static const KernelFileId other_file = {1, 3};
// Two open file descriptions: only their addresses matter.
static const char first, second;

static int lock(const void *owner, KernelLockMode mode, int type, int64_t start, int64_t end) {
    return kernel_file_lock(file, owner, 0, mode, &type, &start, &end, NULL);
}

static int flock_(const void *owner, KernelLockMode mode, int type) {
    int64_t start = 0, end = INT64_MAX;
    return kernel_file_lock(file, owner, 1, mode, &type, &start, &end, NULL);
}

static void sleep_ms(int ms) {
    struct timespec ts = {.tv_sec = 0, .tv_nsec = (long)ms * 1000000};
    nanosleep(&ts, NULL);
}

static _Atomic int stage;

static void *release_later(void *arg) {
    (void)arg;
    sleep_ms(20);
    atomic_store(&stage, 1);
    kernel_file_locks_release(&first);
    return NULL;
}

static KernelProcess process;
static KernelTask task = {.process = &process};

static void *interrupt_later(void *arg) {
    (void)arg;
    sleep_ms(20);
    kernel_signal_queue_post(&task.pending, &(LinuxSignalfdSiginfo){.ssi_signo = 10, .ssi_code = LINUX_SI_TKILL});
    kernel_task_interrupt(&task);
    return NULL;
}

int main(void) {
    // Read locks share; a write lock conflicts with either, on overlapping bytes only.
    CHECK_EQ(lock(&first, KERNEL_LOCK_TRY, LINUX_F_RDLCK, 0, 100), 0);
    CHECK_EQ(lock(&second, KERNEL_LOCK_TRY, LINUX_F_RDLCK, 50, 150), 0);
    CHECK_EQ(lock(&second, KERNEL_LOCK_TRY, LINUX_F_WRLCK, 50, 150), -LINUX_EAGAIN);
    CHECK_EQ(lock(&second, KERNEL_LOCK_TRY, LINUX_F_WRLCK, 100, 150), 0);
    // The owner's own locks never conflict, and a new lock replaces its own over the range.
    CHECK_EQ(lock(&first, KERNEL_LOCK_TRY, LINUX_F_WRLCK, 0, 50), 0);

    // F_GETLK reports the conflicting lock, or none.
    int type = LINUX_F_WRLCK;
    int64_t start = 60, end = 70;
    CHECK_EQ(kernel_file_lock(file, &second, 0, KERNEL_LOCK_TEST, &type, &start, &end, NULL), 0);
    CHECK_EQ(type, LINUX_F_RDLCK);
    CHECK_EQ(start, 50); // what is left of first's read lock after its write lock took [0, 50)
    CHECK_EQ(end, 100);
    type = LINUX_F_RDLCK, start = 0, end = 10;
    CHECK_EQ(kernel_file_lock(file, &second, 0, KERNEL_LOCK_TEST, &type, &start, &end, NULL), 0);
    CHECK_EQ(type, LINUX_F_WRLCK);
    type = LINUX_F_WRLCK, start = 200, end = INT64_MAX;
    CHECK_EQ(kernel_file_lock(file, &second, 0, KERNEL_LOCK_TEST, &type, &start, &end, NULL), 0);
    CHECK_EQ(type, LINUX_F_UNLCK);
    // The process's own POSIX locks (no owner) see the descriptions' locks.
    CHECK_EQ(lock(NULL, KERNEL_LOCK_TRY, LINUX_F_WRLCK, 0, 10), -LINUX_EAGAIN);
    // Another file is another matter.
    type = LINUX_F_WRLCK, start = 0, end = INT64_MAX;
    CHECK_EQ(kernel_file_lock(other_file, &second, 0, KERNEL_LOCK_TEST, &type, &start, &end, NULL), 0);
    CHECK_EQ(type, LINUX_F_UNLCK);

    // Unlocking the middle of a lock splits it.
    CHECK_EQ(lock(&first, KERNEL_LOCK_TRY, LINUX_F_UNLCK, 20, 30), 0);
    CHECK_EQ(lock(&second, KERNEL_LOCK_TRY, LINUX_F_WRLCK, 20, 30), 0);
    CHECK_EQ(lock(&second, KERNEL_LOCK_TRY, LINUX_F_WRLCK, 10, 20), -LINUX_EAGAIN);
    CHECK_EQ(lock(&second, KERNEL_LOCK_TRY, LINUX_F_WRLCK, 30, 40), -LINUX_EAGAIN);

    // flock's locks are apart from fcntl's, and conflict between descriptions.
    CHECK_EQ(flock_(&first, KERNEL_LOCK_TRY, LINUX_F_WRLCK), 0);
    CHECK_EQ(flock_(&second, KERNEL_LOCK_TRY, LINUX_F_RDLCK), -LINUX_EAGAIN);

    // A wait ends when the holder goes away (its description is destroyed).
    pthread_t thread;
    pthread_create(&thread, NULL, release_later, NULL);
    CHECK_EQ(flock_(&second, KERNEL_LOCK_WAIT, LINUX_F_WRLCK), 0);
    CHECK_EQ(atomic_load(&stage), 1);
    pthread_join(thread, NULL);
    CHECK_EQ(lock(&second, KERNEL_LOCK_TRY, LINUX_F_WRLCK, 0, INT64_MAX), 0); // first's record locks went too

    // A signal the waiting thread can take ends the wait with EINTR.
    kernel_current = &task;
    pthread_create(&thread, NULL, interrupt_later, NULL);
    CHECK_EQ(flock_(&first, KERNEL_LOCK_WAIT, LINUX_F_RDLCK), -LINUX_EINTR);
    pthread_join(thread, NULL);
    kernel_current = NULL;

    kernel_file_locks_release(&second);
    CHECK_EQ(flock_(&first, KERNEL_LOCK_TRY, LINUX_F_WRLCK), 0);
    kernel_file_locks_release(&first);
    return check_result();
}
