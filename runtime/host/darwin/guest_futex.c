#include "guest_futex.h"
#include "core/event/kernel_lock.h"
#include "core/task/exec_hooks.h"
#include "core/event/futex.h"

void darwin_futex_share(KernelFutexTable *table, KernelFutexShared *shared) {
    kernel_futex_init(table);
    kernel_futex_share(table, shared);
}

void darwin_futex_reset_after_fork(KernelFutexTable *table) {
    kernel_futex_reset_after_fork(table);
}

int darwin_futex_wake_word(KernelFutexTable *table, const GuestMemory *memory, uint64_t address, int count) {
    return kernel_futex_wake_word(table, memory, address, count);
}

void darwin_futex_interrupt_tid(KernelFutexTable *table, uint32_t tid) {
    kernel_futex_interrupt_tid(table, tid);
}

void darwin_futex_exit_robust_list(KernelFutexTable *table, const GuestMemory *memory,
                                   uint64_t head_addr, uint32_t tid) {
    KernelFutexWords words;
    kernel_futex_table_words(&words, table, NULL, 0);
    kernel_futex_exit_robust_list(&words, memory, head_addr, tid, 8);
}

int64_t darwin_futex_tid(KernelFutexTable *table, const GuestMemory *memory, const uint64_t args[6], uint32_t tid) {
    return kernel_futex_op_tid(table, memory, args, &kernel_block_hooks, tid);
}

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

int darwin_futex_wait_until(KernelFutexTable *table, const GuestMemory *memory, pthread_mutex_t *lock,
                            uint64_t address, uint32_t expected, const KernelTimespec *deadline, uint32_t tid) {
    ProcessLock held = {.lock = lock, .memory = memory};
    const KernelFutexHooks hooks = {
        .unlock_before_sleep = lock ? unlock_process_lock : NULL,
        .lock_after_sleep    = lock ? lock_process_lock : NULL,
        .ctx                 = &held,
    };
    return kernel_futex_wait_private(table, memory, address, expected, deadline, &hooks, tid);
}
