// FUTEX_WAIT / FUTEX_WAKE against guest memory (core/event/futex.c), sleeping and parked
// (core/event/park.h); the PI commands and the robust list walk, whose words hold guest tids that
// the process table answers for.

#include "check.h"
#include "linux_errno.h"
#include "core/event/futex.h"
#include "core/event/park.h"
#include "core/instance/process_table.h"
#include "core/task/sys_signal.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

enum { FUTEX_PRIVATE = 128 };

// Everything the "guest" passes by address lives inside the one mapped region.
static struct {
    _Alignas(64) uint32_t words[16];
    int64_t timeout[2];
    // A robust_list_head and two entries, each followed by its mutex's word.
    struct { uint64_t next; int64_t offset; uint64_t pending; } head;
    struct { uint64_t next; uint32_t word; } entries[3];
} guest;
#define words guest.words
static KernelFutexTable table;
static GuestMemory memory;
static _Atomic int waiting;

static int64_t futex(uint32_t *word, int op, uint32_t value, const int64_t *timeout) {
    uint64_t args[6] = {(uintptr_t)word, (uint64_t)(op | FUTEX_PRIVATE), value, (uintptr_t)timeout, 0, 0};
    return kernel_futex_op_tid(&table, &memory, args, NULL, 1);
}

static void *waiter(void *arg) {
    (void)arg;
    atomic_store(&waiting, 1);
    int64_t result;
    // Loop over spurious returns the way libc does; the word changes to 1 before the wake.
    while ((result = futex(&words[0], KERNEL_FUTEX_WAIT, 0, NULL)) == 0 && !__atomic_load_n(&words[0], __ATOMIC_SEQ_CST)) {}
    return (void *)(intptr_t)result;
}

static void *requeued_waiter(void *arg) {
    (void)arg;
    atomic_store(&waiting, 3);
    return (void *)(intptr_t)futex(&words[3], KERNEL_FUTEX_WAIT, 0, NULL);
}

// A waiter requeued to another word wakes from a wake on that word.
static void check_requeue(void) {
    pthread_t thread;
    pthread_create(&thread, NULL, requeued_waiter, NULL);
    while (atomic_load(&waiting) != 3) {}
    while (!kernel_futex_has_waiter_in_range(&table, (uintptr_t)&words[3], 4)) {}
    uint64_t args[6] = {(uintptr_t)&words[3], KERNEL_FUTEX_CMP_REQUEUE | FUTEX_PRIVATE, 0, 1, (uintptr_t)&words[9], 0};
    CHECK_EQ(kernel_futex_op_tid(&table, &memory, args, NULL, 1), 1);
    CHECK(kernel_futex_has_waiter_in_range(&table, (uintptr_t)&words[9], 4));
    CHECK_EQ(futex(&words[9], KERNEL_FUTEX_WAKE, 1, NULL), 1);
    void *result;
    pthread_join(thread, &result);
    CHECK_EQ((intptr_t)result, 0);
}

static KernelProcess process;
static KernelTask task = {.process = &process};

// A mismatch can finish before the bucket lock. A match or a request
// needing validation must still go through normal dispatch.
static void check_fast_wait(void) {
    process.memory = &memory;
    kernel_locks_init(&process.locks);
    uint64_t args[6] = {(uintptr_t)&words[0], KERNEL_FUTEX_WAIT | FUTEX_PRIVATE, 4};
    int64_t value = 0;
    CHECK(kernel_futex_try_mismatch(&table, &task, args, &value));
    CHECK_EQ(value, -LINUX_EAGAIN);
    CHECK_EQ(task.locks_held, 0);
    args[2] = words[0];
    CHECK(!kernel_futex_try_mismatch(&table, &task, args, &value));
    args[2] = 4;
    args[3] = (uintptr_t)guest.timeout;
    CHECK(!kernel_futex_try_mismatch(&table, &task, args, &value));
    args[3] = 0;
    args[1] = KERNEL_FUTEX_WAIT;
    CHECK(!kernel_futex_try_mismatch(&table, &task, args, &value));
    args[1] = KERNEL_FUTEX_WAIT_BITSET | FUTEX_PRIVATE;
    CHECK(!kernel_futex_try_mismatch(&table, &task, args, &value));
    args[5] = 1;
    CHECK(kernel_futex_try_mismatch(&table, &task, args, &value));
    kernel_lock_acquire(&task, KSYS_LOCK_MM_READ);
    CHECK(!kernel_futex_try_mismatch(&table, &task, args, &value));
    CHECK_EQ(task.locks_held, KERNEL_HELD_MM_READ);
    kernel_lock_release(&task);
    args[0] = (uintptr_t)(&guest + 1);
    CHECK(!kernel_futex_try_mismatch(&table, &task, args, &value));
    CHECK_EQ(task.locks_held, 0);
}

// Waits on words[1] as the guest thread `task`, which a signal interrupts.
static void *interruptible_waiter(void *arg) {
    (void)arg;
    kernel_current = &task;
    atomic_store(&waiting, 2);
    int64_t result = futex(&words[1], KERNEL_FUTEX_WAIT, 0, NULL);
    kernel_current = NULL;
    return (void *)(intptr_t)result;
}

static void post_signal(int signal) {
    kernel_signal_queue_post(&task.pending, &(LinuxSignalfdSiginfo){.ssi_signo = (uint32_t)signal, .ssi_code = LINUX_SI_TKILL});
}

// A signal the thread can take ends FUTEX_WAIT with EINTR; one it blocks does not.
static void check_interruptible(void) {
    words[1] = 0;
    pthread_t thread;
    pthread_create(&thread, NULL, interruptible_waiter, NULL);
    while (atomic_load(&waiting) != 2) {}
    while (!kernel_futex_has_waiter_in_range(&table, (uintptr_t)&words[1], 4)) {}
    post_signal(10);
    kernel_task_interrupt(&task); // as a host does after posting from another thread
    void *result;
    pthread_join(thread, &result);
    CHECK_EQ((intptr_t)result, -LINUX_EINTR);
    CHECK(!kernel_futex_has_waiter_in_range(&table, (uintptr_t)&words[1], 4));

    // The signal is still pending: the next wait ends at once, before sleeping.
    kernel_current = &task;
    CHECK_EQ(futex(&words[1], KERNEL_FUTEX_WAIT, 0, NULL), -LINUX_EINTR);
    // Blocked, it lets a timed wait run to its timeout.
    task.signal_mask = UINT64_C(1) << 9;
    guest.timeout[0] = 0;
    guest.timeout[1] = 10000000;
    CHECK_EQ(futex(&words[1], KERNEL_FUTEX_WAIT, 0, guest.timeout), -LINUX_ETIMEDOUT);
    // FUTEX_LOCK_PI with the signal blocked times out. FUTEX_WAITERS stays, as on Linux: the
    // owner's unlock goes through the kernel and wakes nobody.
    words[2] = 77; // owned by thread 77
    int64_t deadline_ns = kernel_clock_realtime_ns() + 10000000;
    guest.timeout[0] = deadline_ns / 1000000000;
    guest.timeout[1] = deadline_ns % 1000000000;
    CHECK_EQ(futex(&words[2], KERNEL_FUTEX_LOCK_PI, 0, guest.timeout), -LINUX_ETIMEDOUT);
    CHECK_EQ(words[2], 77u | KERNEL_FUTEX_WAITERS);
    // One it can take ends the wait, and the call starts again after the handler, as Linux's
    // futex_lock_pi does (ERESTARTNOINTR): the lock is never given up on for a signal.
    deadline_ns = kernel_clock_realtime_ns() + 10000000;
    guest.timeout[0] = deadline_ns / 1000000000;
    guest.timeout[1] = deadline_ns % 1000000000;
    task.signal_mask = 0;
    CHECK_EQ(futex(&words[2], KERNEL_FUTEX_LOCK_PI, 0, guest.timeout), -LINUX_ERESTARTNOINTR);
    CHECK_EQ(words[2], 77u | KERNEL_FUTEX_WAITERS);
    kernel_current = NULL;
}

// ---- Parked waits --------------------------------------------------------------------------------

static KernelProcess parked_process;
static KernelTask parked_task = {.process = &parked_process};
static _Atomic int parks;

// A wait as the dispatcher runs it where it may park (core/syscall.c, run_call): it waits for the
// park and runs the call again until it returns something else.
static int64_t parked_futex(uint32_t *word, int op, uint32_t value, const int64_t *timeout) {
    int was_open = kernel_park_open(&parked_task);
    int64_t result = futex(word, op, value, timeout);
    while (result == KERNEL_PARK) {
        atomic_fetch_add(&parks, 1);
        kernel_park_wait(&parked_task);
        kernel_park_settle(&parked_task);
        result = futex(word, op, value, timeout);
    }
    kernel_park_close(&parked_task, was_open);
    kernel_park_done(&parked_task);
    return result;
}

static void *parked_waiter(void *arg) {
    uint32_t *word = arg;
    kernel_current = &parked_task;
    int64_t result = parked_futex(word, KERNEL_FUTEX_WAIT, 0, NULL);
    kernel_current = NULL;
    return (void *)(intptr_t)result;
}

static int64_t parked_in(uint32_t *word) {
    pthread_t thread;
    atomic_store(&parks, 0);
    pthread_create(&thread, NULL, parked_waiter, word);
    while (!kernel_futex_has_waiter_in_range(&table, (uintptr_t)word, 4) || !atomic_load(&parks)) {}
    return (int64_t)(uintptr_t)thread;
}

static int64_t joined(int64_t thread) {
    void *result;
    pthread_join((pthread_t)(uintptr_t)thread, &result);
    return (intptr_t)result;
}

// A parked wait that runs again looks at its waiter, not at the word: a wake that leaves the word as
// it was still ends it (looking at the word again would wait on and lose the wake). A requeued one
// wakes from the other word, a signal ends one with EINTR, and its timeout stays the one it began
// with.
static void check_parked(void) {
    words[4] = 0;
    int64_t thread = parked_in(&words[4]);
    CHECK_EQ(futex(&words[4], KERNEL_FUTEX_WAKE, 1, NULL), 1);
    CHECK_EQ(joined(thread), 0);
    CHECK(!kernel_futex_has_waiter_in_range(&table, (uintptr_t)&guest, sizeof(guest)));

    words[5] = 0;
    thread = parked_in(&words[5]);
    uint64_t args[6] = {(uintptr_t)&words[5], KERNEL_FUTEX_CMP_REQUEUE | FUTEX_PRIVATE, 0, 1, (uintptr_t)&words[10], 0};
    CHECK_EQ(kernel_futex_op_tid(&table, &memory, args, NULL, 1), 1);
    CHECK_EQ(futex(&words[10], KERNEL_FUTEX_WAKE, 1, NULL), 1);
    CHECK_EQ(joined(thread), 0);

    words[4] = 0;
    thread = parked_in(&words[4]);
    kernel_signal_queue_post(&parked_task.pending,
                             &(LinuxSignalfdSiginfo){.ssi_signo = 10, .ssi_code = LINUX_SI_TKILL});
    kernel_task_interrupt(&parked_task);
    CHECK_EQ(joined(thread), -LINUX_EINTR);
    CHECK(!kernel_futex_has_waiter_in_range(&table, (uintptr_t)&guest, sizeof(guest)));
    LinuxSignalfdSiginfo taken;
    kernel_signal_queue_take(&parked_task.pending, UINT64_MAX, &taken);

    // A timed one times out when it should.
    kernel_current = &parked_task;
    guest.timeout[0] = 0;
    guest.timeout[1] = 50000000;
    int64_t start = kernel_clock_monotonic_ns();
    CHECK_EQ(parked_futex(&words[4], KERNEL_FUTEX_WAIT, 0, guest.timeout), -LINUX_ETIMEDOUT);
    int64_t waited = kernel_clock_monotonic_ns() - start;
    CHECK(waited >= 50000000 && waited < 500000000);
    kernel_current = NULL;
    kernel_park_release(&parked_task);
}

// ---- PI futexes and robust lists over a process table --------------------------------------------

enum { OWNER = 1, OTHER = 2, NOBODY = 55, LOCK_PI = KERNEL_FUTEX_LOCK_PI | FUTEX_PRIVATE };

static KernelProcessTable processes;
static KernelFutexWords pi_words;
static KernelProcess pi_process;
static KernelTask pi_task = {.process = &pi_process};

static int64_t pi(uint32_t *word, int op, uint32_t tid, uint64_t value) {
    uint64_t args[6] = {(uintptr_t)word, (uint64_t)(op | FUTEX_PRIVATE), value, 0, 0, 0};
    pi_task.tid = (int32_t)tid;
    return kernel_futex_pi(&pi_words, &pi_task, &memory, args, tid, &processes);
}

static void *contender(void *arg) {
    (void)arg;
    atomic_store(&waiting, 4);
    KernelTask task = {.process = &pi_process, .tid = OTHER};
    uint64_t args[6] = {(uintptr_t)&words[4], LOCK_PI};
    return (void *)(intptr_t)kernel_futex_pi(&pi_words, &task, &memory, args, OTHER, &processes);
}

// The owner tids are the guest's: the table says which threads exist.
static void check_pi(void) {
    KernelPidTable *records = calloc(1, sizeof(*records));
    kernel_ptable_format(records);
    kernel_ptable_attach(&processes, records, NULL, NULL);
    CHECK_EQ(kernel_ptable_add_process(&processes, 0, 0, 17, 9000, 9000, "pi"), OWNER);
    CHECK_EQ(kernel_ptable_add_thread(&processes, OWNER, 0, 9001), OTHER);
    kernel_futex_table_words(&pi_words, &table, NULL, 0);
    CHECK(kernel_futex_is_pi(KERNEL_FUTEX_UNLOCK_PI | FUTEX_PRIVATE));
    CHECK(!kernel_futex_is_pi(KERNEL_FUTEX_WAIT));

    words[4] = 0;
    CHECK_EQ(pi(&words[4], KERNEL_FUTEX_LOCK_PI, OWNER, 0), 0);
    CHECK_EQ(words[4], (uint32_t)OWNER);
    CHECK_EQ(pi(&words[4], KERNEL_FUTEX_LOCK_PI, OWNER, 0), -LINUX_EDEADLK);
    CHECK_EQ(pi(&words[4], KERNEL_FUTEX_TRYLOCK_PI, OTHER, 0), -LINUX_EAGAIN);
    CHECK_EQ(pi(&words[4], KERNEL_FUTEX_UNLOCK_PI, OTHER, 0), -LINUX_EPERM);
    // A word that names no thread of the instance: ESRCH, whatever the host's threads are.
    words[5] = NOBODY;
    CHECK_EQ(pi(&words[5], KERNEL_FUTEX_LOCK_PI, OWNER, 0), -LINUX_ESRCH);
    CHECK_EQ(pi(&words[5], KERNEL_FUTEX_TRYLOCK_PI, OWNER, 0), -LINUX_ESRCH);

    // Contended: the waiter sleeps with FUTEX_WAITERS set and takes the lock at the unlock.
    pthread_t thread;
    pthread_create(&thread, NULL, contender, NULL);
    while (atomic_load(&waiting) != 4) {}
    while (!kernel_futex_has_waiter_in_range(&table, (uintptr_t)&words[4], 4)) {}
    CHECK_EQ(words[4], OWNER | KERNEL_FUTEX_WAITERS);
    CHECK_EQ(pi(&words[4], KERNEL_FUTEX_UNLOCK_PI, OWNER, 0), 0);
    void *result;
    pthread_join(thread, &result);
    CHECK_EQ((intptr_t)result, 0);
    CHECK_EQ(words[4] & KERNEL_FUTEX_TID_MASK, (uint32_t)OTHER);

    // OTHER ends holding a PI mutex and a plain one, and was taking a third (list_op_pending):
    // each word it owns gets FUTEX_OWNER_DIED; a word another thread owns is left alone.
    uint64_t head = (uintptr_t)&guest.head;
    int64_t offset = (int64_t)offsetof(__typeof__(guest.entries[0]), word);
    guest.entries[0] = (__typeof__(guest.entries[0])){.next = ((uintptr_t)&guest.entries[1]) | 1, .word = OTHER};
    guest.entries[1] = (__typeof__(guest.entries[1])){.next = head, .word = OTHER | KERNEL_FUTEX_WAITERS};
    guest.entries[2] = (__typeof__(guest.entries[2])){.word = OWNER};
    guest.head = (__typeof__(guest.head)){.next = (uintptr_t)&guest.entries[0], .offset = offset,
                                          .pending = (uintptr_t)&guest.entries[2]};
    kernel_futex_exit_robust_list(&pi_words, &memory, head, OTHER, 8);
    CHECK_EQ(guest.entries[0].word, KERNEL_FUTEX_OWNER_DIED);
    CHECK_EQ(guest.entries[1].word, KERNEL_FUTEX_OWNER_DIED | KERNEL_FUTEX_WAITERS);
    CHECK_EQ(guest.entries[2].word, (uint32_t)OWNER);
    // The next owner takes a PI mutex with the bit kept: libc reports EOWNERDEAD.
    guest.entries[1].word = KERNEL_FUTEX_OWNER_DIED;
    CHECK_EQ(pi(&guest.entries[1].word, KERNEL_FUTEX_LOCK_PI, OWNER, 0), 0);
    CHECK_EQ(guest.entries[1].word, OWNER | KERNEL_FUTEX_OWNER_DIED);

    // The table keeps each thread's list head; a thread that never was has none to set.
    CHECK_EQ(kernel_ptable_set_robust_list(&processes, OTHER, head), 0);
    CHECK_EQ(kernel_ptable_set_robust_list(&processes, NOBODY, head), -LINUX_ESRCH);
    KernelPidRecord record;
    CHECK_EQ(kernel_ptable_get(&processes, OTHER, &record), 0);
    CHECK_EQ(record.robust_list, head);
    // Once OTHER has left the table, a word it still names is an owner that is gone.
    kernel_ptable_remove_thread(&processes, OTHER);
    words[6] = OTHER;
    CHECK_EQ(pi(&words[6], KERNEL_FUTEX_LOCK_PI, OWNER, 0), -LINUX_ESRCH);
    free(records);
}

static void check_pi_parked(void) {
    // Contended FUTEX_LOCK_PI where the thread may park (M:1, a wasm host) returns KERNEL_PARK
    // instead of sleeping on a host condvar, and takes the lock when it runs again after
    // FUTEX_UNLOCK_PI, as the dispatcher runs it (parked_futex).
    enum { OWNER = 41, WAITER = 42 };
    words[7] = OWNER;
    kernel_current = &parked_task;
    int was_open = kernel_park_open(&parked_task);
    uint64_t lock_args[6] = {(uintptr_t)&words[7], KERNEL_FUTEX_LOCK_PI | FUTEX_PRIVATE, 0, 0, 0, 0};
    CHECK_EQ(kernel_futex_op_tid(&table, &memory, lock_args, NULL, WAITER), KERNEL_PARK);
    CHECK((words[7] & KERNEL_FUTEX_WAITERS) != 0);
    CHECK(kernel_futex_has_waiter_in_range(&table, (uintptr_t)&words[7], 4));

    // The owner unlocks it, which wakes the parked waiter.
    uint64_t unlock_args[6] = {(uintptr_t)&words[7], KERNEL_FUTEX_UNLOCK_PI | FUTEX_PRIVATE, 0, 0, 0, 0};
    kernel_current = NULL;
    CHECK_EQ(kernel_futex_op_tid(&table, &memory, unlock_args, NULL, OWNER), 0);
    CHECK_EQ(words[7], 0u);

    // The waiter's call runs again: it takes the lock, and the park's end drops its waiter.
    kernel_current = &parked_task;
    kernel_park_wait(&parked_task);
    kernel_park_settle(&parked_task);
    CHECK_EQ(kernel_futex_op_tid(&table, &memory, lock_args, NULL, WAITER), 0);
    CHECK_EQ(words[7], (uint32_t)WAITER);
    kernel_park_close(&parked_task, was_open);
    kernel_park_done(&parked_task);
    kernel_current = NULL;
    CHECK(!kernel_futex_has_waiter_in_range(&table, (uintptr_t)&words[7], 4));
}

int main(void) {
    kernel_futex_init(&table);
    GuestRegion region = {.start = {(uintptr_t)&guest}, .size = sizeof(guest), .permissions = GUEST_READ | GUEST_WRITE};
    memory = (GuestMemory){.regions = &region, .region_count = 1, .page_size = 4096};

    // The value check happens before sleeping.
    words[0] = 5;
    check_fast_wait();
    CHECK_EQ(futex(&words[0], KERNEL_FUTEX_WAIT, 4, NULL), -LINUX_EAGAIN);
    // Unaligned or unmapped addresses fault.
    CHECK_EQ(futex((uint32_t *)((char *)&words[0] + 1), KERNEL_FUTEX_WAIT, 0, NULL), -LINUX_EINVAL);
    CHECK_EQ(futex((uint32_t *)(&guest + 1), KERNEL_FUTEX_WAIT, 0, NULL), -LINUX_EFAULT);

    // A relative timeout expires.
    guest.timeout[0] = 0;
    guest.timeout[1] = 30000000;
    int64_t start = kernel_clock_monotonic_ns();
    CHECK_EQ(futex(&words[0], KERNEL_FUTEX_WAIT, 5, guest.timeout), -LINUX_ETIMEDOUT);
    CHECK(kernel_clock_monotonic_ns() - start >= 30000000);
    guest.timeout[1] = 1000000000;
    CHECK_EQ(futex(&words[0], KERNEL_FUTEX_WAIT, 5, guest.timeout), -LINUX_EINVAL);
    // A timeout outside guest memory faults.
    int64_t outside[2] = {0, 1};
    CHECK_EQ(futex(&words[0], KERNEL_FUTEX_WAIT, 5, outside), -LINUX_EFAULT);

    // Wake with nobody waiting wakes nobody.
    CHECK_EQ(futex(&words[0], KERNEL_FUTEX_WAKE, 1, NULL), 0);

    // A wake reaches a sleeping waiter.
    words[0] = 0;
    pthread_t thread;
    pthread_create(&thread, NULL, waiter, NULL);
    while (!atomic_load(&waiting)) {}
    while (!kernel_futex_has_waiter_in_range(&table, (uintptr_t)&words[0], 4)) {}
    __atomic_store_n(&words[0], 1, __ATOMIC_SEQ_CST);
    CHECK_EQ(futex(&words[0], KERNEL_FUTEX_WAKE, 1, NULL), 1);
    void *result;
    pthread_join(thread, &result);
    CHECK_EQ((intptr_t)result, 0);
    CHECK(!kernel_futex_has_waiter_in_range(&table, (uintptr_t)&guest, sizeof(guest)));

    check_requeue();
    check_interruptible();
    check_parked();
    check_pi();
    check_pi_parked();
    return check_result();
}
