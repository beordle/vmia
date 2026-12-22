#include "core/task/signal.h"
#include "core/linux_errno.h"
#include "core/types.h"

#include <string.h>

// ---- siginfo_t ----

// Which member of siginfo_t's union a signal's info is in, by its number and code.
typedef enum { SIGINFO_KILL, SIGINFO_CHILD, SIGINFO_FAULT, SIGINFO_TIMER, SIGINFO_QUEUE, SIGINFO_POLL, SIGINFO_SYS } SiginfoLayout;

enum { SIGILL_ = 4, SIGTRAP_ = 5, SIGBUS_ = 7, SIGFPE_ = 8, SIGSEGV_ = 11, SIGCHLD_ = 17, SIGSYS_ = 31 };

int32_t kernel_siginfo_poll_code(int signal, int32_t poll_code) {
    switch (signal) {
    case SIGILL_: case SIGTRAP_: case SIGBUS_: case SIGFPE_: case SIGSEGV_: case SIGCHLD_: case SIGSYS_:
        return LINUX_SI_SIGIO;
    default:
        return poll_code;
    }
}

static SiginfoLayout layout_of(int signo, int32_t code) {
    enum { SI_QUEUE_ = -1, SI_TIMER_ = -2, SI_MESGQ_ = -3 };
    if (code == LINUX_SI_SIGIO) return SIGINFO_POLL;
    int by_kernel = code > 0;
    if (by_kernel && signo == SIGSYS_) return SIGINFO_SYS;
    if (by_kernel && signo == SIGCHLD_) return SIGINFO_CHILD;
    if (by_kernel && (signo == SIGSEGV_ || signo == SIGBUS_ || signo == SIGILL_ || signo == SIGFPE_ || signo == SIGTRAP_))
        return SIGINFO_FAULT;
    // Any other signal the kernel sends with a POLL_* code is signal-driven I/O's (F_SETSIG).
    if (by_kernel && code <= LINUX_POLL_HUP) return SIGINFO_POLL;
    if (code == SI_TIMER_) return SIGINFO_TIMER;
    if (code == SI_QUEUE_ || code == SI_MESGQ_) return SIGINFO_QUEUE;
    return SIGINFO_KILL;
}

void kernel_siginfo_encode(const LinuxSignalfdSiginfo *in, LinuxSigInfo *out) {
    memset(out, 0, sizeof(*out));
    out->signo = (int32_t)in->ssi_signo;
    out->error = in->ssi_errno;
    out->code = in->ssi_code;
    switch (in->child_event ? SIGINFO_CHILD : layout_of((int)in->ssi_signo, in->ssi_code)) {
    case SIGINFO_CHILD:
        out->child.pid = (int32_t)in->ssi_pid;
        out->child.uid = in->ssi_uid;
        out->child.status = in->ssi_status;
        out->child.utime = (int64_t)in->ssi_utime;
        out->child.stime = (int64_t)in->ssi_stime;
        break;
    case SIGINFO_SYS:
        out->sigsys.address = in->ssi_call_addr;
        out->sigsys.nr = in->ssi_syscall;
        out->sigsys.arch = in->ssi_arch;
        break;
    case SIGINFO_FAULT: out->fault.address = in->ssi_addr; break;
    case SIGINFO_TIMER:
        out->timer.timer = (int32_t)in->ssi_tid;
        out->timer.overrun = (int32_t)in->ssi_overrun;
        out->timer.value = in->ssi_ptr;
        break;
    case SIGINFO_QUEUE:
        out->queue.pid = (int32_t)in->ssi_pid;
        out->queue.uid = in->ssi_uid;
        out->queue.value = in->ssi_ptr;
        break;
    case SIGINFO_POLL:
        out->poll.band = (int64_t)in->ssi_band;
        out->poll.fd = in->ssi_fd;
        break;
    case SIGINFO_KILL:
        out->kill.pid = (int32_t)in->ssi_pid;
        out->kill.uid = in->ssi_uid;
        break;
    }
}

void kernel_siginfo_to_compat32(const LinuxSigInfo *in, LinuxSigInfo32 *out, int child_event) {
    memset(out, 0, sizeof(*out));
    out->signo = in->signo;
    out->error = in->error;
    out->code = in->code;
    switch (child_event ? SIGINFO_CHILD : layout_of(in->signo, in->code)) {
    case SIGINFO_CHILD:
        out->child.pid = in->child.pid;
        out->child.uid = in->child.uid;
        out->child.status = in->child.status;
        out->child.utime = (int32_t)in->child.utime;
        out->child.stime = (int32_t)in->child.stime;
        break;
    case SIGINFO_SYS:
        out->sigsys.address = (uint32_t)in->sigsys.address;
        out->sigsys.nr = in->sigsys.nr;
        out->sigsys.arch = in->sigsys.arch;
        break;
    case SIGINFO_FAULT: out->fault.address = (uint32_t)in->fault.address; break;
    case SIGINFO_TIMER:
        out->timer.timer = in->timer.timer;
        out->timer.overrun = in->timer.overrun;
        out->timer.value = (uint32_t)in->timer.value;
        break;
    case SIGINFO_QUEUE:
        out->queue.pid = in->queue.pid;
        out->queue.uid = in->queue.uid;
        out->queue.value = (uint32_t)in->queue.value;
        break;
    case SIGINFO_POLL:
        out->poll.band = (int32_t)in->poll.band;
        out->poll.fd = in->poll.fd;
        break;
    case SIGINFO_KILL:
        out->kill.pid = in->kill.pid;
        out->kill.uid = in->kill.uid;
        break;
    }
}

void kernel_siginfo_from_compat32(const LinuxSigInfo32 *in, LinuxSigInfo *out, int child_event) {
    memset(out, 0, sizeof(*out));
    out->signo = in->signo;
    out->error = in->error;
    out->code = in->code;
    switch (child_event ? SIGINFO_CHILD : layout_of(in->signo, in->code)) {
    case SIGINFO_CHILD:
        out->child.pid = in->child.pid;
        out->child.uid = in->child.uid;
        out->child.status = in->child.status;
        out->child.utime = in->child.utime;
        out->child.stime = in->child.stime;
        break;
    case SIGINFO_SYS:
        out->sigsys.address = in->sigsys.address;
        out->sigsys.nr = in->sigsys.nr;
        out->sigsys.arch = in->sigsys.arch;
        break;
    case SIGINFO_FAULT: out->fault.address = in->fault.address; break;
    case SIGINFO_TIMER:
        out->timer.timer = in->timer.timer;
        out->timer.overrun = in->timer.overrun;
        out->timer.value = in->timer.value;
        break;
    case SIGINFO_QUEUE:
        out->queue.pid = in->queue.pid;
        out->queue.uid = in->queue.uid;
        out->queue.value = in->queue.value;
        break;
    case SIGINFO_POLL:
        out->poll.band = in->poll.band;
        out->poll.fd = in->poll.fd;
        break;
    case SIGINFO_KILL:
        out->kill.pid = in->kill.pid;
        out->kill.uid = in->kill.uid;
        break;
    }
}

void kernel_siginfo_decode(const LinuxSigInfo *in, LinuxSignalfdSiginfo *out, int child_event) {
    memset(out, 0, sizeof(*out));
    out->ssi_signo = (uint32_t)in->signo;
    out->ssi_errno = in->error;
    out->ssi_code = in->code;
    out->child_event = !!child_event;
    switch (child_event ? SIGINFO_CHILD : layout_of(in->signo, in->code)) {
    case SIGINFO_CHILD:
        out->ssi_pid = (uint32_t)in->child.pid;
        out->ssi_uid = in->child.uid;
        out->ssi_status = in->child.status;
        out->ssi_utime = (uint64_t)in->child.utime;
        out->ssi_stime = (uint64_t)in->child.stime;
        break;
    case SIGINFO_SYS:
        out->ssi_call_addr = in->sigsys.address;
        out->ssi_syscall = in->sigsys.nr;
        out->ssi_arch = in->sigsys.arch;
        break;
    case SIGINFO_FAULT: out->ssi_addr = in->fault.address; break;
    case SIGINFO_TIMER:
        out->ssi_tid = (uint32_t)in->timer.timer;
        out->ssi_overrun = (uint32_t)in->timer.overrun;
        out->ssi_ptr = in->timer.value;
        out->ssi_int = (int32_t)in->timer.value;
        break;
    case SIGINFO_QUEUE:
        out->ssi_pid = (uint32_t)in->queue.pid;
        out->ssi_uid = in->queue.uid;
        out->ssi_ptr = in->queue.value;
        out->ssi_int = (int32_t)in->queue.value;
        break;
    case SIGINFO_POLL:
        out->ssi_band = (uint32_t)in->poll.band;
        out->ssi_fd = in->poll.fd;
        break;
    case SIGINFO_KILL:
        out->ssi_pid = (uint32_t)in->kill.pid;
        out->ssi_uid = in->kill.uid;
        break;
    }
}

// ---- KernelSignalQueue ----

// An entry is free, then being written by the poster that claimed it, then pending until a taker
// frees it again. Posters only claim free entries, and takers only free pending ones, so a taker
// never sees a half-written siginfo and a poster never writes into one being read.
enum { ENTRY_FREE, ENTRY_WRITING, ENTRY_PENDING };

static int claim(KernelSignalEntry *entry) {
    uint32_t free_ = ENTRY_FREE;
    return atomic_compare_exchange_strong(&entry->state, &free_, ENTRY_WRITING);
}

static void publish(KernelSignalQueue *queue, KernelSignalEntry *entry, const LinuxSignalfdSiginfo *info,
                    _Atomic uint64_t *bits, uint64_t bit) {
    entry->info = *info;
    entry->order = atomic_fetch_add(&queue->order, 1);
    atomic_store(&entry->state, ENTRY_PENDING);
    atomic_fetch_or(bits, bit); // after the entry: a set bit may be early, never late
}

int kernel_signal_queue_post(KernelSignalQueue *queue, const LinuxSignalfdSiginfo *info) {
    unsigned signo = info->ssi_signo;
    uint64_t bit = UINT64_C(1) << (signo - 1);
    // Real-time signals of a number are taken in the order they were posted, wherever they are.
    if (claim(&queue->slot[signo - 1])) {
        publish(queue, &queue->slot[signo - 1], info, &queue->set, bit);
        return 1;
    }
    if (signo < KERNEL_SIGRTMIN) return 0;
    for (size_t index = 0; index < KERNEL_SIGNAL_QUEUE_EXTRA; ++index) {
        if (!claim(&queue->extra[index])) continue;
        publish(queue, &queue->extra[index], info, &queue->queued, bit);
        return 1;
    }
    return -1;
}

static int pending_entry(const KernelSignalEntry *entry, unsigned signo) {
    return atomic_load(&entry->state) == ENTRY_PENDING && entry->info.ssi_signo == signo;
}

// The oldest pending entry of `signo`: its slot's or a queued one. NULL when there is none.
//
// Posters go on while the entries are looked at, so one look can miss an entry posted behind it
// and find a later one ahead of it: a poster's signal into an entry already passed, then its next
// into one not yet reached. An entry numbered before the look began was pending before any later
// one of its poster was numbered, so the look saw it; when what it found was numbered after, it
// looks again.
static KernelSignalEntry *oldest(KernelSignalQueue *queue, unsigned signo) {
    for (;;) {
        uint64_t began = atomic_load(&queue->order);
        KernelSignalEntry *found = pending_entry(&queue->slot[signo - 1], signo) ? &queue->slot[signo - 1] : NULL;
        if (signo < KERNEL_SIGRTMIN) return found;
        for (size_t index = 0; index < KERNEL_SIGNAL_QUEUE_EXTRA; ++index) {
            KernelSignalEntry *entry = &queue->extra[index];
            if (pending_entry(entry, signo) && (!found || entry->order < found->order)) found = entry;
        }
        if (!found || found->order < began) return found;
    }
}

static int queued_entry(KernelSignalQueue *queue, unsigned signo) {
    for (size_t index = 0; index < KERNEL_SIGNAL_QUEUE_EXTRA; ++index)
        if (pending_entry(&queue->extra[index], signo)) return 1;
    return 0;
}

// Clears `signo`'s bits that no longer stand for a pending entry. A poster sets its bit after its
// entry is pending, so each bit is cleared first and then looked at again.
static void refresh(KernelSignalQueue *queue, unsigned signo) {
    uint64_t bit = UINT64_C(1) << (signo - 1);
    atomic_fetch_and(&queue->set, ~bit);
    if (pending_entry(&queue->slot[signo - 1], signo)) atomic_fetch_or(&queue->set, bit);
    if (!(atomic_load(&queue->queued) & bit)) return;
    atomic_fetch_and(&queue->queued, ~bit);
    if (queued_entry(queue, signo)) atomic_fetch_or(&queue->queued, bit);
}

int kernel_signal_queue_take(KernelSignalQueue *queue, uint64_t wanted, LinuxSignalfdSiginfo *out) {
    // Nearly always nothing is pending: a look without a turn (the bits read between two equal,
    // even turn counts are not in the middle of a taker's refresh; every access sequentially
    // consistent, which on x86-64 and arm64 loads cost nothing more).
    uint32_t turn = atomic_load(&queue->taking);
    if (!(turn & 1) && !(kernel_signal_queue_pending(queue) & wanted) && atomic_load(&queue->taking) == turn)
        return 0;
    uint32_t idle = turn & ~1u;
    while (!atomic_compare_exchange_weak(&queue->taking, &idle, idle | 1)) idle &= ~1u;
    int signal = 0;
    uint64_t ready;
    while (!signal && (ready = kernel_signal_queue_pending(queue) & wanted)) {
        unsigned signo = (unsigned)__builtin_ctzll(ready) + 1;
        KernelSignalEntry *entry = oldest(queue, signo);
        if (entry) {
            if (out) *out = entry->info;
            atomic_store(&entry->state, ENTRY_FREE);
            signal = (int)signo;
        }
        refresh(queue, signo);
    }
    atomic_store(&queue->taking, idle + 2);
    return signal;
}

// Writes only what holds something: a fork child clears its queues as it starts, and each page
// it writes is a copy of its parent's (a queue is some 14 KiB, nearly always empty).
void kernel_signal_queue_clear(KernelSignalQueue *queue) {
    atomic_store(&queue->set, 0);
    atomic_store(&queue->queued, 0);
    atomic_store(&queue->order, 0);
    atomic_store(&queue->taking, 0);
    for (size_t index = 0; index < 64; ++index)
        if (atomic_load(&queue->slot[index].state) != ENTRY_FREE) atomic_store(&queue->slot[index].state, ENTRY_FREE);
    for (size_t index = 0; index < KERNEL_SIGNAL_QUEUE_EXTRA; ++index)
        if (atomic_load(&queue->extra[index].state) != ENTRY_FREE) atomic_store(&queue->extra[index].state, ENTRY_FREE);
}

unsigned kernel_signal_queue_count(const KernelSignalQueue *queue) {
    if (!kernel_signal_queue_pending(queue)) return 0;
    unsigned count = 0;
    for (size_t index = 0; index < 64; ++index) count += atomic_load(&queue->slot[index].state) == ENTRY_PENDING;
    for (size_t index = 0; index < KERNEL_SIGNAL_QUEUE_EXTRA; ++index)
        count += atomic_load(&queue->extra[index].state) == ENTRY_PENDING;
    return count;
}

void kernel_signal_queue_each(const KernelSignalQueue *queue,
                              void (*each)(void *context, uint64_t order, const LinuxSignalfdSiginfo *info),
                              void *context) {
    for (size_t index = 0; index < 64; ++index)
        if (atomic_load(&queue->slot[index].state) == ENTRY_PENDING)
            each(context, queue->slot[index].order, &queue->slot[index].info);
    for (size_t index = 0; index < KERNEL_SIGNAL_QUEUE_EXTRA; ++index)
        if (atomic_load(&queue->extra[index].state) == ENTRY_PENDING)
            each(context, queue->extra[index].order, &queue->extra[index].info);
}

