// FUTEX_WAIT / FUTEX_WAKE against guest memory (core/event/futex.c); the PI commands and the robust
// list walk, whose words hold guest tids that the process table answers for.

#include "check.h"
#include "errno_map.h"
#include "core/event/futex.h"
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
    // FUTEX_LOCK_PI over the table alone is not interrupted: it times out. FUTEX_WAITERS stays,
    // as on Linux: the owner's unlock goes through the kernel and wakes nobody.
    words[2] = 77; // owned by thread 77
    int64_t deadline_ns = kernel_clock_realtime_ns() + 10000000;
    guest.timeout[0] = deadline_ns / 1000000000;
    guest.timeout[1] = deadline_ns % 1000000000;
    task.signal_mask = 0;
    CHECK_EQ(futex(&words[2], KERNEL_FUTEX_LOCK_PI, 0, guest.timeout), -LINUX_ETIMEDOUT);
    CHECK_EQ(words[2], 77u | KERNEL_FUTEX_WAITERS);
    kernel_current = NULL;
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
    CHECK_EQ(kernel_ptable_add_thread(&processes, OWNER, 9001), OTHER);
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
    kernel_futex_exit_robust_list(&pi_words, &memory, head, OTHER);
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

int main(void) {
    kernel_futex_init(&table);
    GuestRegion region = {.start = {(uintptr_t)&guest}, .size = sizeof(guest), .permissions = GUEST_READ | GUEST_WRITE};
    memory = (GuestMemory){.regions = &region, .region_count = 1, .page_size = 4096};

    // The value check happens before sleeping.
    words[0] = 5;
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
    check_pi();
    return check_result();
}
