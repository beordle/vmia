#ifndef ELF_RUNTIME_SIGNAL_H
#define ELF_RUNTIME_SIGNAL_H

#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>

#include "abi_wire.h"
#include "fd_table.h"
#include "waiter.h"

enum {
    KERNEL_SROP_MAX_DEPTH   = 16,
    LINUX_SI_USER           = 0,
    LINUX_SI_TKILL          = -6,
    LINUX_SS_ONSTACK        = 1,
    LINUX_SS_DISABLE        = 2,
    LINUX_SA_NOCLDSTOP      = 0x00000001u,
    LINUX_SA_NOCLDWAIT      = 0x00000002u,
    LINUX_SA_SIGINFO        = 0x00000004u,
    LINUX_SA_RESTORER       = 0x04000000u,
    LINUX_SA_ONSTACK        = 0x08000000u,
    LINUX_SA_RESTART        = 0x10000000u,
    LINUX_SA_NODEFER        = 0x40000000u,
    LINUX_SA_RESETHAND      = 0x80000000u,
    LINUX_MINSIGSTKSZ_ARM64 = 5120,
    LINUX_MINSIGSTKSZ_X64   = 2048,
};

// struct sigaction as rt_sigaction reads it on every 64-bit architecture.
typedef struct {
    uint64_t handler, flags, restorer, mask;
} LinuxSigAction;

// siginfo_t as a signal handler receives it, the same on every 64-bit architecture: the fields
// that every signal has, then a union whose member depends on the signal and its code.
typedef struct {
    int32_t signo, error, code, padding;
    union {
        struct { int32_t pid; uint32_t uid; } kill;
        struct { int32_t pid; uint32_t uid; int32_t status, padding; int64_t utime, stime; } child;
        struct { int32_t pid; uint32_t uid; uint64_t value; } queue;
        struct { int32_t timer; int32_t overrun; uint64_t value; } timer;
        struct { uint64_t address; } fault;
        unsigned char bytes[112];
    };
} LinuxSigInfo;
_Static_assert(sizeof(LinuxSigInfo) == 128, "Linux siginfo_t");

// The siginfo_t of a queued signal, from the record the queues keep (signalfd's layout).
void kernel_siginfo_encode(const LinuxSignalfdSiginfo *in, LinuxSigInfo *out);

typedef struct {
    uint64_t ss_sp;
    int32_t  ss_flags;
    int32_t  _pad;
    uint64_t ss_size;
} LinuxStackT;
_Static_assert(sizeof(LinuxStackT) == 24, "Linux 64-bit stack_t ABI");

typedef struct {
    uint64_t frames[KERNEL_SROP_MAX_DEPTH];
    uint64_t cookies[KERNEL_SROP_MAX_DEPTH];
    unsigned depth;
} KernelSropCookieStack;

uint64_t kernel_srop_push(KernelSropCookieStack *stack, uint64_t frame_addr, uint64_t random_cookie);
int kernel_srop_verify_and_pop(KernelSropCookieStack *stack, uint64_t frame_addr, uint64_t cookie);
void kernel_srop_reset(KernelSropCookieStack *stack);

// Pending signals, one of each number with the siginfo it was sent with: a signal sent while one
// of its number is pending is merged into it (Linux does so for the standard signals, 1..31; it
// queues real-time ones, which this does not yet). Lock-free, so that host signal handlers can
// post: any number of threads may post and take at once.
typedef struct {
    _Atomic uint64_t set;     // the signals pending: their info is complete
    _Atomic uint64_t claimed; // the slots in use: pending, or being posted or taken
    LinuxSignalfdSiginfo info[64];
} KernelSignalQueue;

static inline uint64_t kernel_signal_queue_pending(const KernelSignalQueue *queue) {
    return atomic_load_explicit(&queue->set, memory_order_acquire);
}
// Makes info->ssi_signo (1..64) pending. Returns 1, or 0 when it already was. Async-signal-safe.
int kernel_signal_queue_post(KernelSignalQueue *queue, const LinuxSignalfdSiginfo *info);
// Takes the lowest-numbered pending signal in `wanted`, with its info. Returns it, or 0.
int kernel_signal_queue_take(KernelSignalQueue *queue, uint64_t wanted, LinuxSignalfdSiginfo *out);
// Drops every pending signal. Only while nothing posts or takes (fork, setup).
void kernel_signal_queue_clear(KernelSignalQueue *queue);

typedef struct KernelSignalfd KernelSignalfd;

typedef struct KernelSignalState {
    KernelMutex lock;
    KernelCond changed;
    KernelSignalQueue pending;
    KernelSignalfd *signalfds;
} KernelSignalState;

void kernel_signal_state_init(KernelSignalState *state);
void kernel_signal_state_destroy(KernelSignalState *state);
void kernel_signal_state_reset_after_fork(KernelSignalState *state);

static inline uint64_t kernel_signal_pending_hint(const KernelSignalState *state) {
    return kernel_signal_queue_pending(&state->pending);
}

// Queue signal `signo` (1..64) into `state`, waking any matching signalfds.
int kernel_signal_queue(KernelSignalState *state, int signo, uint32_t pid, uint32_t uid, int32_t code);

// Dequeue the lowest-numbered pending signal not in `blocked_mask`. Returns 1..64 or 0 if none.
int kernel_signal_dequeue_masked(KernelSignalState *state, uint64_t blocked_mask, LinuxSignalfdSiginfo *out);

// Dequeue the lowest-numbered pending signal present in `wanted_mask`. Returns 1..64 or 0 if none.
int kernel_signal_dequeue_set(KernelSignalState *state, uint64_t wanted_mask, LinuxSignalfdSiginfo *out);

// Wake threads sleeping on `state->changed` (e.g., sigtimedwait/sigsuspend).
void kernel_signal_notify_waiters(KernelSignalState *state);

// Clear all pending signals (e.g., on execve/fork).
void kernel_signal_clear_all(KernelSignalState *state);

// signalfd4(old_fd, mask, flags) core implementation.
int64_t kernel_signalfd_op(GuestFdTable *files, KernelSignalState *state,
                           int old_fd, uint64_t mask, unsigned flags);

int kernel_signalfd_is_resource(GuestFdResource res);
#ifndef _WIN32
int kernel_signalfd_notify_fd(GuestFdResource res);
#endif

#endif
