#include "guest_futex.h"
#include "core/task/exec_hooks.h"
#include "core/event/futex.h"

static KernelFutexTable darwin_futex_table;
static pthread_once_t darwin_futex_once = PTHREAD_ONCE_INIT;

static void init_table_once(void) {
    kernel_futex_init(&darwin_futex_table);
}

static void ensure_initialized(void) {
    pthread_once(&darwin_futex_once, init_table_once);
}

void darwin_futex_reset_after_fork(void) {
    kernel_futex_reset_after_fork(&darwin_futex_table);
}

// The process lock a futex wait lets go of while it sleeps, and the memory whose code the engine
// runs (exec_host_block).
typedef struct {
    pthread_mutex_t *lock;
    const GuestMemory *memory;
} ProcessLock;

static void unlock_process_lock(void *ctx) {
    ProcessLock *held = ctx;
    exec_host_block(held->memory);
    pthread_mutex_unlock(held->lock);
}

static void lock_process_lock(void *ctx) {
    ProcessLock *held = ctx;
    pthread_mutex_lock(held->lock);
    exec_host_unblock(held->memory);
}

int darwin_futex_wake_word(const GuestMemory *memory, uint64_t address, int count) {
    ensure_initialized();
    return kernel_futex_wake_word(&darwin_futex_table, memory, address, count);
}

void darwin_futex_interrupt_all(void) {
    ensure_initialized();
    kernel_futex_interrupt_all(&darwin_futex_table);
}

void darwin_futex_interrupt_tid(uint32_t tid) {
    ensure_initialized();
    kernel_futex_interrupt_tid(&darwin_futex_table, tid);
}

void darwin_futex_exit_robust_list(const GuestMemory *memory, uint64_t head_addr, uint32_t tid) {
    ensure_initialized();
    KernelFutexWords words;
    kernel_futex_table_words(&words, &darwin_futex_table, NULL, 0);
    kernel_futex_exit_robust_list(&words, memory, head_addr, tid);
}

int64_t darwin_futex_tid(const GuestMemory *memory, pthread_mutex_t *lock, const uint64_t args[6], uint32_t tid) {
    ensure_initialized();
    ProcessLock held = {.lock = lock, .memory = memory};
    KernelFutexHooks hooks = {
        .unlock_before_sleep = lock ? unlock_process_lock : NULL,
        .lock_after_sleep    = lock ? lock_process_lock : NULL,
        .ctx                 = &held,
    };
    return kernel_futex_op_tid(&darwin_futex_table, memory, args, &hooks, tid);
}

int darwin_futex_wait_until(const GuestMemory *memory, pthread_mutex_t *lock, uint64_t address, uint32_t expected,
                            const KernelTimespec *deadline, uint32_t tid) {
    ensure_initialized();
    ProcessLock held = {.lock = lock, .memory = memory};
    const KernelFutexHooks hooks = {
        .unlock_before_sleep = lock ? unlock_process_lock : NULL,
        .lock_after_sleep    = lock ? lock_process_lock : NULL,
        .ctx                 = &held,
    };
    return kernel_futex_wait_private(&darwin_futex_table, memory, address, expected, deadline, &hooks, tid);
}
