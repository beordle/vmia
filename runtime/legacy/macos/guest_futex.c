#include "guest_futex.h"
#include "session.h"
#include "../perf/darwin/perf.h"
#include "guest_code.h"
#include "../core/futex.h"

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

static void unlock_process_lock(void *ctx) {
    pthread_mutex_t *lock = ctx;
    guest_code_host_block();
    perf_process_unlock(lock);
}

static void lock_process_lock(void *ctx) {
    pthread_mutex_t *lock = ctx;
    perf_process_lock(lock);
    guest_code_host_unblock();
}

int darwin_futex_wake(uint64_t address, int count, unsigned private_key, uint32_t mask) {
    ensure_initialized();
    return kernel_futex_wake(&darwin_futex_table, address, count, private_key, mask);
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
    kernel_futex_exit_robust_list(&darwin_futex_table, memory, head_addr, tid);
}

int64_t darwin_futex_tid(const GuestMemory *memory, pthread_mutex_t *lock, const uint64_t args[6], uint32_t tid) {
    ensure_initialized();
    KernelFutexHooks hooks = {
        .unlock_before_sleep = lock ? unlock_process_lock : NULL,
        .lock_after_sleep    = lock ? lock_process_lock : NULL,
        .ctx                 = lock,
    };
    if (darwin_session) return darwin_session_futex_io(memory, args, &hooks);
    return kernel_futex_op_tid(&darwin_futex_table, memory, args, &hooks, tid);
}

int64_t darwin_futex(const GuestMemory *memory, pthread_mutex_t *lock, const uint64_t args[6]) {
    return darwin_futex_tid(memory, lock, args, 0);
}
