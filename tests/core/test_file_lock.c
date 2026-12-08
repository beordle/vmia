// Advisory locks that core/ keeps (core/fd/file_lock.h): conflicts between open file descriptions,
// F_GETLK's report, waiting until a release, and a signal ending the wait.

#include "check.h"
#include "linux_errno.h"
#include "core/fd/file_lock.h"
#include "core/task/sys_signal.h"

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

// ---- Lock sets ------------------------------------------------------------------------------------

enum { SET_CAPACITY = 8 };
static KernelLockRecord set[SET_CAPACITY];
static size_t set_count;

static int set_lock(KernelLockKind kind, uint64_t owner, KernelLockMode mode, int type, int64_t start, int64_t end,
                    KernelLockRecord *conflict) {
    KernelLockRecord request = {.file = file, .owner = owner, .start = start, .end = end,
                                .pid = kind == KERNEL_LOCK_POSIX ? (int32_t)owner : -1, .kind = (uint8_t)kind};
    int changed;
    return kernel_lock_set_try(set, &set_count, SET_CAPACITY, mode, type, &request, conflict, &changed);
}

// Whether `owner`'s POSIX locks are exactly the `count` ranges (start, end, write) given.
static int holds(uint64_t owner, size_t count, const int64_t (*ranges)[3]) {
    size_t found = 0;
    for (size_t index = 0; index < set_count; ++index) {
        if (set[index].owner != owner || set[index].kind != KERNEL_LOCK_POSIX) continue;
        int listed = 0;
        for (size_t at = 0; at < count; ++at)
            listed |= set[index].start == ranges[at][0] && set[index].end == ranges[at][1] &&
                      set[index].write == ranges[at][2];
        if (!listed) return 0;
        ++found;
    }
    return found == count;
}

static void check_lock_sets(void) {
    // A process's POSIX locks merge where they touch, split where unlocked, and convert in place.
    CHECK_EQ(set_lock(KERNEL_LOCK_POSIX, 7, KERNEL_LOCK_TRY, LINUX_F_RDLCK, 0, 9, NULL), 0);
    CHECK_EQ(set_lock(KERNEL_LOCK_POSIX, 7, KERNEL_LOCK_TRY, LINUX_F_RDLCK, 10, 19, NULL), 0);
    CHECK(holds(7, 1, (const int64_t[][3]){{0, 19, 0}}));
    CHECK_EQ(set_lock(KERNEL_LOCK_POSIX, 7, KERNEL_LOCK_TRY, LINUX_F_WRLCK, 5, 7, NULL), 0);
    CHECK(holds(7, 3, (const int64_t[][3]){{0, 4, 0}, {5, 7, 1}, {8, 19, 0}}));
    CHECK_EQ(set_lock(KERNEL_LOCK_POSIX, 7, KERNEL_LOCK_TRY, LINUX_F_RDLCK, 5, 7, NULL), 0);
    CHECK(holds(7, 1, (const int64_t[][3]){{0, 19, 0}}));
    CHECK_EQ(set_lock(KERNEL_LOCK_POSIX, 7, KERNEL_LOCK_TRY, LINUX_F_UNLCK, 4, 5, NULL), 0);
    CHECK(holds(7, 2, (const int64_t[][3]){{0, 3, 0}, {6, 19, 0}}));
    // A lock inside one of the same type changes nothing.
    CHECK_EQ(set_lock(KERNEL_LOCK_POSIX, 7, KERNEL_LOCK_TRY, LINUX_F_RDLCK, 7, 8, NULL), 0);
    CHECK(holds(7, 2, (const int64_t[][3]){{0, 3, 0}, {6, 19, 0}}));

    // Another process is refused, and F_GETLK reports the holder's range and pid.
    KernelLockRecord conflict;
    CHECK_EQ(set_lock(KERNEL_LOCK_POSIX, 9, KERNEL_LOCK_TEST, LINUX_F_WRLCK, 10, 10, &conflict), -LINUX_EAGAIN);
    LinuxFlock answer = {.type = LINUX_F_WRLCK, .whence = 1};
    kernel_lock_report(&answer, &conflict);
    CHECK_EQ(answer.type, LINUX_F_RDLCK);
    CHECK_EQ(answer.whence, 0);
    CHECK_EQ(answer.start, 6);
    CHECK_EQ(answer.len, 14);
    CHECK_EQ(answer.pid, 7);
    CHECK_EQ(set_lock(KERNEL_LOCK_POSIX, 9, KERNEL_LOCK_TRY, LINUX_F_RDLCK, 10, 10, NULL), 0);
    CHECK_EQ(set_lock(KERNEL_LOCK_POSIX, 9, KERNEL_LOCK_TEST, LINUX_F_WRLCK, 4, 5, NULL), 0);
    // The process's OFD locks are another owner than the process.
    CHECK_EQ(set_lock(KERNEL_LOCK_OFD, 7, KERNEL_LOCK_TRY, LINUX_F_WRLCK, 0, 0, NULL), -LINUX_EAGAIN);
    // flock's locks are apart from fcntl's; the whole file, to the end however long.
    CHECK_EQ(set_lock(KERNEL_LOCK_FLOCK, 3, KERNEL_LOCK_TRY, LINUX_F_WRLCK, 0, INT64_MAX, NULL), 0);
    CHECK_EQ(set_lock(KERNEL_LOCK_FLOCK, 4, KERNEL_LOCK_TRY, LINUX_F_RDLCK, 0, INT64_MAX, &conflict), -LINUX_EAGAIN);
    kernel_lock_report(&answer, &conflict);
    CHECK_EQ(answer.len, 0);
    CHECK_EQ(answer.pid, -1);

    // A full set refuses what needs room, and still unlocks what needs none.
    CHECK_EQ(set_count, 4);
    for (int64_t at = 100; set_count < SET_CAPACITY; at += 10)
        CHECK_EQ(set_lock(KERNEL_LOCK_POSIX, 9, KERNEL_LOCK_TRY, LINUX_F_WRLCK, at, at, NULL), 0);
    CHECK_EQ(set_lock(KERNEL_LOCK_POSIX, 9, KERNEL_LOCK_TRY, LINUX_F_WRLCK, 500, 500, NULL), -LINUX_ENOLCK);
    CHECK_EQ(set_lock(KERNEL_LOCK_POSIX, 7, KERNEL_LOCK_TRY, LINUX_F_UNLCK, 0, 3, NULL), 0);

    // An owner's locks go at once.
    CHECK(kernel_lock_set_drop(set, &set_count, 1, 9));
    CHECK(!kernel_lock_set_drop(set, &set_count, 1, 9));
    CHECK(!kernel_lock_set_drop(set, &set_count, 1, 3)); // 3's lock is a flock lock
    CHECK(holds(7, 1, (const int64_t[][3]){{6, 19, 0}}));
    CHECK_EQ(set_count, 2);

    // The bytes a struct flock names.
    int64_t start, end;
    CHECK_EQ(kernel_lock_range(&(LinuxFlock){.start = 5, .len = -5}, 10, &start, &end), 0);
    CHECK_EQ(start, 10);
    CHECK_EQ(end, 14);
    CHECK_EQ(kernel_lock_range(&(LinuxFlock){.start = -1}, 0, &start, &end), -LINUX_EINVAL);
    CHECK_EQ(kernel_lock_range(&(LinuxFlock){.start = -1, .len = INT64_MIN}, 0, &start, &end), -LINUX_EINVAL);
    CHECK_EQ(kernel_lock_range(&(LinuxFlock){.start = INT64_MAX, .len = 1}, 0, &start, &end), 0);
    CHECK_EQ(start, INT64_MAX);
    CHECK_EQ(end, INT64_MAX);
    CHECK_EQ(kernel_lock_range(&(LinuxFlock){.start = INT64_MAX, .len = 2}, 0, &start, &end), -LINUX_EOVERFLOW);
}

int main(void) {
    check_lock_sets();

    // Read locks share; a write lock conflicts with either, on overlapping bytes only.
    CHECK_EQ(lock(&first, KERNEL_LOCK_TRY, LINUX_F_RDLCK, 0, 99), 0);
    CHECK_EQ(lock(&second, KERNEL_LOCK_TRY, LINUX_F_RDLCK, 50, 149), 0);
    CHECK_EQ(lock(&second, KERNEL_LOCK_TRY, LINUX_F_WRLCK, 50, 149), -LINUX_EAGAIN);
    CHECK_EQ(lock(&second, KERNEL_LOCK_TRY, LINUX_F_WRLCK, 100, 149), 0);
    // The owner's own locks never conflict, and a new lock replaces its own over the range.
    CHECK_EQ(lock(&first, KERNEL_LOCK_TRY, LINUX_F_WRLCK, 0, 49), 0);

    // F_GETLK reports the conflicting lock, or none.
    int type = LINUX_F_WRLCK;
    int64_t start = 60, end = 69;
    CHECK_EQ(kernel_file_lock(file, &second, 0, KERNEL_LOCK_TEST, &type, &start, &end, NULL), 0);
    CHECK_EQ(type, LINUX_F_RDLCK);
    CHECK_EQ(start, 50); // what is left of first's read lock after its write lock took [0, 49]
    CHECK_EQ(end, 99);
    type = LINUX_F_RDLCK, start = 0, end = 9;
    CHECK_EQ(kernel_file_lock(file, &second, 0, KERNEL_LOCK_TEST, &type, &start, &end, NULL), 0);
    CHECK_EQ(type, LINUX_F_WRLCK);
    type = LINUX_F_WRLCK, start = 200, end = INT64_MAX;
    CHECK_EQ(kernel_file_lock(file, &second, 0, KERNEL_LOCK_TEST, &type, &start, &end, NULL), 0);
    CHECK_EQ(type, LINUX_F_UNLCK);
    // The process's own POSIX locks (no owner) see the descriptions' locks.
    CHECK_EQ(lock(NULL, KERNEL_LOCK_TRY, LINUX_F_WRLCK, 0, 9), -LINUX_EAGAIN);
    // Another file is another matter.
    type = LINUX_F_WRLCK, start = 0, end = INT64_MAX;
    CHECK_EQ(kernel_file_lock(other_file, &second, 0, KERNEL_LOCK_TEST, &type, &start, &end, NULL), 0);
    CHECK_EQ(type, LINUX_F_UNLCK);

    // Unlocking the middle of a lock splits it.
    CHECK_EQ(lock(&first, KERNEL_LOCK_TRY, LINUX_F_UNLCK, 20, 29), 0);
    CHECK_EQ(lock(&second, KERNEL_LOCK_TRY, LINUX_F_WRLCK, 20, 29), 0);
    CHECK_EQ(lock(&second, KERNEL_LOCK_TRY, LINUX_F_WRLCK, 10, 19), -LINUX_EAGAIN);
    CHECK_EQ(lock(&second, KERNEL_LOCK_TRY, LINUX_F_WRLCK, 30, 39), -LINUX_EAGAIN);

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
