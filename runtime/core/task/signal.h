#ifndef ELF_RUNTIME_SIGNAL_H
#define ELF_RUNTIME_SIGNAL_H

#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>

#include "core/abi_wire.h"

enum {
    LINUX_SI_USER           = 0,
    LINUX_SI_KERNEL         = 0x80,
    LINUX_SI_TIMER          = -2,
    LINUX_SI_SIGIO          = -5,
    LINUX_SI_TKILL          = -6,
    // si_code of signal-driven I/O (F_SETSIG): what became of the file.
    LINUX_POLL_IN           = 1,
    LINUX_POLL_OUT          = 2,
    LINUX_POLL_MSG          = 3,
    LINUX_POLL_ERR          = 4,
    LINUX_POLL_PRI          = 5,
    LINUX_POLL_HUP          = 6,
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
        struct { uint64_t address; int32_t nr; uint32_t arch; } sigsys;
        struct { int64_t band; int32_t fd; } poll; // signal-driven I/O (core/fd/fasync.h)
        unsigned char bytes[112];
    };
} LinuxSigInfo;
_Static_assert(sizeof(LinuxSigInfo) == 128, "Linux siginfo_t");

// The siginfo_t of a queued signal, from the record the queues keep (signalfd's layout).
void kernel_siginfo_encode(const LinuxSignalfdSiginfo *in, LinuxSigInfo *out);
// Decodes siginfo_t. A trusted sender can identify child payloads on signals other than SIGCHLD.
void kernel_siginfo_decode(const LinuxSigInfo *in, LinuxSignalfdSiginfo *out, int child_event);
// A 32-bit program's siginfo_t (Linux's compat_siginfo_t, the same for IA-32 and AArch32): the union
// at byte 12, its pointers, longs and clock_t 32 bits wide (refactor/57-ia32.md, 58-aarch32.md).
typedef struct {
    int32_t signo, error, code;
    union {
        struct { int32_t pid; uint32_t uid; } kill;
        struct { int32_t pid; uint32_t uid; int32_t status, utime, stime; } child;
        struct { int32_t pid; uint32_t uid; uint32_t value; } queue;
        struct { int32_t timer; int32_t overrun; uint32_t value; } timer;
        struct { uint32_t address; } fault;
        struct { uint32_t address; int32_t nr; uint32_t arch; } sigsys;
        struct { int32_t band; int32_t fd; } poll;
        unsigned char bytes[116];
    };
} LinuxSigInfo32;
_Static_assert(sizeof(LinuxSigInfo32) == 128, "Linux compat_siginfo_t");
// The same siginfo_t in compat_siginfo_t's layout, and back (the member by the signal and code, as above).
void kernel_siginfo_to_compat(const LinuxSigInfo *in, LinuxSigInfo32 *out, int child_event);
void kernel_siginfo_from_compat(const LinuxSigInfo32 *in, LinuxSigInfo *out, int child_event);
// The code to use for an I/O event when the chosen signal has its own positive codes.
int32_t kernel_siginfo_poll_code(int signal, int32_t poll_code);

typedef struct {
    uint64_t ss_sp;
    int32_t  ss_flags;
    int32_t  _pad;
    uint64_t ss_size;
} LinuxStackT;
_Static_assert(sizeof(LinuxStackT) == 24, "Linux 64-bit stack_t ABI");


enum {
    KERNEL_SIGRTMIN = 32,              // the first real-time signal
    KERNEL_SIGNAL_QUEUE_EXTRA = 32,    // real-time signals a queue holds beyond one of each number
};

// One signal in a KernelSignalQueue, with the siginfo it was sent with.
typedef struct {
    _Atomic uint32_t state;  // free, being written, or pending
    uint64_t order;          // when it was posted: the older of a number goes first
    LinuxSignalfdSiginfo info;
} KernelSignalEntry;

// Pending signals, as Linux keeps them: a standard signal (1..31) sent while one of its number is
// pending is merged into it, and real-time ones queue, each with its siginfo, the older of a
// number first. Posting is lock-free and async-signal-safe, so that host signal handlers can
// post; takers take turns among themselves (never in a signal handler).
typedef struct {
    // The signals pending, by bit: in `slot` (set), or queued in `extra` (queued). A bit may stay
    // set a moment after its signal is taken, never clear while it is pending, except for a
    // moment inside a taker's turn.
    _Atomic uint64_t set, queued;
    _Atomic uint64_t order;
    // Odd while a taker has its turn; each turn adds two. A taker that finds nothing it wants
    // pending, with no turn begun or ended meanwhile, returns without a turn.
    _Atomic uint32_t taking;
    KernelSignalEntry slot[64];                         // by signal number minus one
    KernelSignalEntry extra[KERNEL_SIGNAL_QUEUE_EXTRA]; // real-time signals behind their slot's
} KernelSignalQueue;

static inline uint64_t kernel_signal_queue_pending(const KernelSignalQueue *queue) {
    return atomic_load(&queue->set) | atomic_load(&queue->queued);
}
// Makes info->ssi_signo (1..64) pending. Returns 1; 0 when a standard signal of its number was
// pending already, and it merged into it; or -1 when a real-time signal finds no room.
// Async-signal-safe.
int kernel_signal_queue_post(KernelSignalQueue *queue, const LinuxSignalfdSiginfo *info);
// Takes the lowest-numbered pending signal in `wanted` (the oldest of its number), with its info.
// Returns it, or 0.
int kernel_signal_queue_take(KernelSignalQueue *queue, uint64_t wanted, LinuxSignalfdSiginfo *out);
// Drops every pending signal. Only while nothing posts or takes (fork, setup).
void kernel_signal_queue_clear(KernelSignalQueue *queue);
// How many signals are pending, each queued one counted: what Linux's sigqueue count for the
// queue is. A look, without a turn: a signal posted or taken meanwhile may or may not be counted.
unsigned kernel_signal_queue_count(const KernelSignalQueue *queue);
// Calls `each` for every pending signal, with when it was posted (smaller is older) and its info,
// in no particular order. Only while nothing posts or takes (a snapshot).
void kernel_signal_queue_each(const KernelSignalQueue *queue,
                              void (*each)(void *context, uint64_t order, const LinuxSignalfdSiginfo *info),
                              void *context);

#endif
