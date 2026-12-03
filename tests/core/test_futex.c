// FUTEX_WAIT / FUTEX_WAKE against guest memory (core/futex.c).

#include "check.h"
#include "errno_map.h"
#include "futex.h"
#include "sys_signal.h"

#include <pthread.h>
#include <stdatomic.h>
#include <string.h>
#include <time.h>

enum { FUTEX_PRIVATE = 128 };

// Everything the "guest" passes by address lives inside the one mapped region.
static struct {
    _Alignas(64) uint32_t words[16];
    int64_t timeout[2];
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
    // FUTEX_LOCK_PI is not interrupted (Linux restarts it after the handler): it times out.
    words[2] = 77; // owned by thread 77
    int64_t deadline_ns = kernel_clock_realtime_ns() + 10000000;
    guest.timeout[0] = deadline_ns / 1000000000;
    guest.timeout[1] = deadline_ns % 1000000000;
    task.signal_mask = 0;
    CHECK_EQ(futex(&words[2], KERNEL_FUTEX_LOCK_PI, 0, guest.timeout), -LINUX_ETIMEDOUT);
    CHECK_EQ(words[2], 77u); // FUTEX_WAITERS is taken back when the last waiter leaves
    kernel_current = NULL;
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
    return check_result();
}
