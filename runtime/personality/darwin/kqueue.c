// Darwin kqueue/kevent, poll, and select implementation on top of core/event and core/fd.
// Split from personality/darwin/syscall.c (shared internal helpers in personality/darwin/internal.h).

#include "personality/darwin/internal.h"
#include "personality/darwin/workqueue.h"
#include "personality/darwin/ptable.h"
#include "core/linux_errno.h"
#include "core/event/epoll.h"
#include "core/event/waiter.h"
#include "core/fd/sys_file.h"
#include "core/instance/process_table.h"
#include "core/task/clock.h"
#include "core/task/sys_cred.h"
#include "core/task/sys_signal.h"
#include "core/task/task.h"

#include <stddef.h>
#include <stdlib.h>
#include <string.h>

typedef struct DarwinKeventWait {
    struct DarwinKeventWait *next;
    int kq;
    KernelThreadBlocker *blocker;
    const GuestPollFd *fds;
    size_t count;
} DarwinKeventWait;

uint16_t kevent_ident_bucket(uint64_t ident) {
    return (uint16_t)(((ident * 2654435761ULL) >> 24) & 255u);
}

static inline int kevent_is_virtual_filter(int16_t filter) {
    return filter == -5 /* EVFILT_PROC */ || filter == -7 /* EVFILT_TIMER */ ||
           filter == -8 /* EVFILT_MACHPORT */ || filter == -10 /* EVFILT_USER */;
}

static inline void kevent_shrink_high(DarwinAbiState *state) {
    while (state->kevent_high > 0 && !state->kevents[state->kevent_high - 1].active)
        --state->kevent_high;
}

static inline void kevent_unlink_ident(DarwinAbiState *state, size_t slot) {
    uint16_t b1 = state->kevents[slot].ident_bucket;
    if (!b1) return;
    uint16_t target = (uint16_t)(slot + 1);
    uint16_t *pp = &state->kevent_ident_head[b1 - 1];
    while (*pp) {
        if (*pp == target) {
            *pp = state->kevents[slot].ident_next;
            break;
        }
        pp = &state->kevents[*pp - 1].ident_next;
    }
    state->kevents[slot].ident_bucket = 0;
    state->kevents[slot].ident_next = 0;
}

void kevent_deactivate(DarwinAbiState *state, size_t slot) {
    if (!state->kevents[slot].active) return;
    kevent_unlink_ident(state, slot);
    if (kevent_is_virtual_filter(state->kevents[slot].filter)) {
        uint16_t prev = state->kevents[slot].virt_prev;
        uint16_t next = state->kevents[slot].virt_next;
        if (prev) state->kevents[prev - 1].virt_next = next;
        else if (state->kevent_virtual_head == (uint16_t)(slot + 1)) state->kevent_virtual_head = next;
        if (next) state->kevents[next - 1].virt_prev = prev;
        state->kevents[slot].virt_prev = 0;
        state->kevents[slot].virt_next = 0;
        if (state->kevent_virtual_count) --state->kevent_virtual_count;
    } else if (state->kevent_fd_count) {
        --state->kevent_fd_count;
    }
    state->kevents[slot].active = 0;
    if (slot < state->kevent_free_hint) state->kevent_free_hint = (uint16_t)slot;
    kevent_shrink_high(state);
}

static inline void kevent_mark_active(DarwinAbiState *state, size_t slot) {
    if (!state->kevents[slot].active) {
        if (state->kevents[slot].filter == -5 /* DARWIN_EVFILT_PROC */)
            __atomic_add_fetch(&state->kevent_proc_count, 1, __ATOMIC_RELAXED);
        if (kevent_is_virtual_filter(state->kevents[slot].filter)) {
            uint16_t old_head = state->kevent_virtual_head;
            state->kevents[slot].virt_prev = 0;
            state->kevents[slot].virt_next = old_head;
            if (old_head) state->kevents[old_head - 1].virt_prev = (uint16_t)(slot + 1);
            state->kevent_virtual_head = (uint16_t)(slot + 1);
            ++state->kevent_virtual_count;
        } else {
            ++state->kevent_fd_count;
        }
        state->kevents[slot].active = 1;
        uint16_t b = kevent_ident_bucket(state->kevents[slot].ident);
        state->kevents[slot].ident_next = state->kevent_ident_head[b];
        state->kevents[slot].ident_bucket = (uint16_t)(b + 1);
        state->kevent_ident_head[b] = (uint16_t)(slot + 1);
        if (slot + 1 > state->kevent_high) state->kevent_high = (uint16_t)(slot + 1);
    }
}

static inline size_t kevent_alloc_slot(DarwinAbiState *state) {
    const size_t cap = sizeof(state->kevents) / sizeof(state->kevents[0]);
    size_t hi = state->kevent_high;
    size_t hint = state->kevent_free_hint;
    if (hint > hi) hint = hi;
    for (size_t s = hint; s < hi; ++s) {
        if (!state->kevents[s].active) {
            state->kevent_free_hint = (uint16_t)(s + 1);
            return s;
        }
    }
    if (hi < cap) {
        state->kevent_free_hint = (uint16_t)(hi + 1);
        return hi;
    }
    for (size_t s = 0; s < hint; ++s) {
        if (!state->kevents[s].active) {
            state->kevent_free_hint = (uint16_t)(s + 1);
            return s;
        }
    }
    return cap;
}


static void kevent_unlink_wait(DarwinAbiState *state, DarwinKeventWait *wait) {
    DarwinKeventWait **entry = &state->kevent_waiters;
    while (*entry && *entry != wait) entry = &(*entry)->next;
    if (*entry) *entry = wait->next;
}

static void darwin_kevent_wake_virtual_only(DarwinAbiState *state, int kq) {
    for (DarwinKeventWait *w = state->kevent_waiters; w; w = w->next) {
        if (!w->fds) {
            if (kq < 0 || w->kq == kq) kernel_blocker_signal(w->blocker, 0);
        } else if (kq >= 0) {
            for (size_t i = 0; i < w->count; ++i) {
                if (w->fds[i].fd == kq && (w->fds[i].events & (GUEST_EVENT_IN | GUEST_EVENT_RDNORM))) {
                    kernel_blocker_signal(w->blocker, 0);
                    break;
                }
            }
        }
    }
}

static void darwin_kevent_wake_process(KernelProcess *process, int kq) {
    DarwinAbiState *state = kernel_darwin_state(process);
    __atomic_add_fetch(&state->kevent_epoch, 1, __ATOMIC_RELEASE);
    darwin_kevent_wake_virtual_only(state, kq);
    if (__atomic_load_n(&state->kevent_epoll_waiters, __ATOMIC_ACQUIRE) > 0) {
        const GuestFdEventOps *events = process->host ? process->host->events : NULL;
        GuestFdTable *files = process->files ? process->files->table : NULL;
        if (events && events->wake) events->wake(files, kq);
    }
}

void darwin_kevent_wake_all(DarwinAbiState *state, int kq) {
    darwin_kevent_wake_process(state->process, kq);
}

void darwin_kevent_wake_machport(DarwinAbiState *state, const DarwinPort *port) {
    if (!state->kevent_virtual_count ||
        (!state->kevent_waiters && !__atomic_load_n(&state->kevent_epoll_waiters, __ATOMIC_ACQUIRE)))
        return;
    if (!port->sets) {
        for (uint16_t cur = state->kevent_ident_head[kevent_ident_bucket(port->name)]; cur;
             cur = state->kevents[cur - 1].ident_next) {
            size_t s = (size_t)(cur - 1);
            if (!state->kevents[s].active || state->kevents[s].filter != -8 /* EVFILT_MACHPORT */ ||
                (state->kevents[s].flags & 0x0008 /* EV_DISABLE */) ||
                (uint32_t)state->kevents[s].ident != port->name)
                continue;
            darwin_kevent_wake_all(state, state->kevents[s].kq);
        }
        return;
    }
    for (uint16_t cur = state->kevent_virtual_head; cur; cur = state->kevents[cur - 1].virt_next) {
        size_t s = (size_t)(cur - 1);
        if (!state->kevents[s].active || state->kevents[s].filter != -8 /* EVFILT_MACHPORT */ ||
            (state->kevents[s].flags & 0x0008 /* EV_DISABLE */))
            continue;
        uint32_t ident = (uint32_t)state->kevents[s].ident;
        int match = (ident == port->name);
        if (!match && port->sets) {
            DarwinPort *set = darwin_port(state, ident);
            if (set && set->kind == DARWIN_PORT_SET && set->members &&
                (set->members[port->slot / 64] & (UINT64_C(1) << (port->slot % 64))))
                match = 1;
        }
        if (match) darwin_kevent_wake_all(state, state->kevents[s].kq);
    }
}

static int kevent_watch_process(KernelTask *task, uint64_t pid, uint32_t notes, unsigned previous) {
    KernelProcessTable *table = kernel_cred_table(task->process);
    KernelPidRecord record;
    KernelDarwinRecord record_darwin;
    if (!table || pid > INT32_MAX ||
        kernel_ptable_darwin_pidinfo(table, task->process->pid, (int32_t)pid, 1, NULL, &record, &record_darwin))
        return -LINUX_ESRCH;
    return kernel_darwin_proc_watch(task, pid, notes, previous);
}

static void kevent_remove(KernelProcess *process, size_t slot) {
    DarwinAbiState *state = kernel_darwin_state(process);
    if (state->kevents[slot].active && state->kevents[slot].filter == DARWIN_EVFILT_PROC) {
        if (state->kevent_proc_count) __atomic_sub_fetch(&state->kevent_proc_count, 1, __ATOMIC_RELAXED);
        kernel_ptable_unwatch(kernel_cred_table(process), process->pid, state->kevents[slot].process_watch);
    }
    kevent_deactivate(state, slot);
}

// The lifecycle relay holds the same ABI lock as the scan and waiter insertion.
// A ready bit is only a hint. The reader checks ownership under the table lock.
void kernel_darwin_kevent_proc_ready(KernelProcess *process) {
    DarwinAbiState *state = kernel_darwin_state(process);
    if (!state->kevent_waiters && !__atomic_load_n(&state->kevent_epoll_waiters, __ATOMIC_ACQUIRE)) return;
    for (uint16_t cur = state->kevent_virtual_head; cur; cur = state->kevents[cur - 1].virt_next) {
        size_t s = (size_t)(cur - 1);
        if (state->kevents[s].active && state->kevents[s].filter == DARWIN_EVFILT_PROC &&
            kernel_ptable_watch_ready(kernel_cred_table(process), state->kevents[s].process_watch))
            darwin_kevent_wake_process(process, state->kevents[s].kq);
    }
}

void kernel_darwin_kevent_proc_reset(KernelProcess *process) {
    DarwinAbiState *state = kernel_darwin_state(process);
    for (uint16_t cur = state->kevent_virtual_head; cur;) {
        size_t s = (size_t)(cur - 1);
        cur = state->kevents[s].virt_next;
        if (state->kevents[s].active && state->kevents[s].filter == DARWIN_EVFILT_PROC)
            kevent_remove(process, s);
    }
}

// A kqueue registration belongs to the descriptor. The underlying epoll watch
// can outlive it through a dup or an inherited file. Remove it while control()
// can still resolve the old descriptor, before close or dup2 changes the table.
void darwin_kevent_detach(KernelTask *task, int fd, const uint64_t *guard) {
    KernelProcess *process = task->process;
    DarwinAbiState *state = kernel_darwin_state(process);
    GuestFdTable *files = kernel_process_fds(process);
    if (!files || !state->abi_lock_ready) return;
    // Fast-exit without taking the global Darwin ABI lock for the 99% of fds never involved in kqueue.
    const GuestFileDescription *probe = guest_fd_file(files, fd);
    unsigned obs = guest_file_observer_flags(probe);
    if (!obs) return;
    const GuestFdEventOps *events = process->host ? process->host->events : NULL;
    kernel_darwin_abi_lock(process);
    const GuestFileDescription *file = guest_fd_file(files, fd);
    unsigned flags = guest_file_guard_flags(file);
    if (file && (guard ? flags && guest_file_guard(file) == *guard : !(flags & GUEST_FD_GUARD_CLOSE))) {
        int cleared = 0;
        if (obs & GUEST_FILE_OBSERVER_OWNER) {
            for (size_t s = 0; s < state->kevent_high; ++s) {
                if (!state->kevents[s].active) continue;
                int kq = state->kevents[s].kq;
                int filter = state->kevents[s].filter;
                if (kq == fd) {
                    kevent_remove(process, s);
                    cleared = 1;
                } else if ((filter == DARWIN_EVFILT_READ || filter == DARWIN_EVFILT_WRITE || filter == DARWIN_EVFILT_SOCK) &&
                           state->kevents[s].ident == (uint64_t)fd) {
                    if (events && events->control)
                        (void)events->control(files, kq, GUEST_EVENT_DEL, fd, (GuestFdEvent){0});
                    kevent_deactivate(state, s);
                }
            }
        } else {
            // Watched target fd (not a kqueue fd): O(1) lookup via kevent_ident_head hash chain.
            uint64_t fd_ident = (uint64_t)(uint32_t)fd;
            uint16_t cur = state->kevent_ident_head[kevent_ident_bucket(fd_ident)];
            while (cur) {
                size_t s = (size_t)(cur - 1);
                cur = state->kevents[s].ident_next;
                if (!state->kevents[s].active || state->kevents[s].ident != fd_ident) continue;
                int filter = state->kevents[s].filter;
                if (filter == DARWIN_EVFILT_READ || filter == DARWIN_EVFILT_WRITE || filter == DARWIN_EVFILT_SOCK) {
                    if (events && events->control)
                        (void)events->control(files, state->kevents[s].kq, GUEST_EVENT_DEL, fd, (GuestFdEvent){0});
                    kevent_deactivate(state, s);
                }
            }
        }
        if (cleared) darwin_kevent_wake_process(process, fd);
    }
    kernel_darwin_abi_unlock(process);
}

// kevent enters without the BSD syscall locks. A sibling's mmap or
// mprotect can replace the region table even for an unrelated address.
// Keep validation and copying together, outside the ABI lock. Never hold
// mm over event control or a wait: the result buffer may change meanwhile.
static int kevent_copy_in(KernelTask *task, uint64_t address, void *out, size_t size) {
    kernel_lock_acquire(task, KSYS_LOCK_MM_READ);
    int error = guest_copy_in(task->process->memory, address, out, size);
    kernel_lock_release(task);
    return error;
}

static inline int kevent_matches_kq(const DarwinAbiState *state, size_t s, int kq, uintptr_t kq_file) {
    return (kq_file && state->kevents[s].kq_file) ? (state->kevents[s].kq_file == kq_file)
                                                  : (state->kevents[s].kq == kq);
}

static int64_t kevent_sync_fd_epoll(DarwinAbiState *state, const GuestFdEventOps *events,
                                    GuestFdTable *files, int kq, uintptr_t kq_file, int fd) {
    enum { EV_DISABLE = 0x0008, EV_CLEAR = 0x0020 };
    uint32_t eflags = 0;
    uint32_t max_gen = 0;
    int count = 0, all_clear = 1;
    uint64_t fd_ident = (uint64_t)(uint32_t)fd;
    for (uint16_t cur = state->kevent_ident_head[kevent_ident_bucket(fd_ident)]; cur;
         cur = state->kevents[cur - 1].ident_next) {
        size_t s = (size_t)(cur - 1);
        if (!state->kevents[s].active || !kevent_matches_kq(state, s, kq, kq_file) ||
            state->kevents[s].ident != fd_ident ||
            (state->kevents[s].flags & EV_DISABLE))
            continue;
        int16_t f = state->kevents[s].filter;
        if (f == DARWIN_EVFILT_READ) eflags |= GUEST_EVENT_IN | GUEST_EVENT_RDHUP;
        else if (f == DARWIN_EVFILT_WRITE) eflags |= GUEST_EVENT_OUT | GUEST_EVENT_RDHUP;
        else if (f == DARWIN_EVFILT_SOCK) eflags |= GUEST_EVENT_OUT | GUEST_EVENT_RDHUP | GUEST_EVENT_ERR;
        else continue;
        if (!(state->kevents[s].flags & EV_CLEAR)) all_clear = 0;
        if (state->kevents[s].fd_generation > max_gen) max_gen = state->kevents[s].fd_generation;
        ++count;
    }
    if (!count) {
        int64_t r = events->control(files, kq, GUEST_EVENT_DEL, fd, (GuestFdEvent){0});
        return r == -LINUX_ENOENT ? 0 : r;
    }
    if (all_clear) eflags |= GUEST_EVENT_EDGE;
    GuestFdEvent event = {.flags = eflags, .data = ((uint64_t)max_gen << 32) | (uint32_t)fd};
    int64_t r = events->control(files, kq, GUEST_EVENT_ADD, fd, event);
    if (r == -LINUX_EEXIST) r = events->control(files, kq, GUEST_EVENT_MOD, fd, event);
    return r;
}

typedef struct {
    uint64_t ident;
    int16_t filter;
    uint16_t flags;
    uint32_t fflags;
    int64_t data;
    uint64_t udata;
} DarwinKevent32;

typedef struct {
    uint64_t ident;
    int16_t filter;
    uint16_t flags;
    uint32_t fflags;
    int64_t data;
    uint64_t udata;
    uint64_t ext[2];
} DarwinKevent64;
_Static_assert(sizeof(DarwinKevent32) == 32 && sizeof(DarwinKevent64) == 48, "Darwin kevent ABI");

static int kevent_copy_in_batch(KernelTask *task, uint64_t address, DarwinKevent64 *out,
                                size_t count, int is_64) {
    if (!count) return 0;
    if (is_64) {
        kernel_lock_acquire(task, KSYS_LOCK_MM_READ);
        int error = guest_copy_in(task->process->memory, address, out, count * sizeof(DarwinKevent64));
        kernel_lock_release(task);
        return error;
    }
    DarwinKevent32 raw32[64];
    kernel_lock_acquire(task, KSYS_LOCK_MM_READ);
    int error = guest_copy_in(task->process->memory, address, raw32, count * sizeof(DarwinKevent32));
    kernel_lock_release(task);
    if (error) return error;
    for (size_t i = 0; i < count; ++i) {
        out[i] = (DarwinKevent64){
            .ident = raw32[i].ident, .filter = raw32[i].filter, .flags = raw32[i].flags,
            .fflags = raw32[i].fflags, .data = raw32[i].data, .udata = raw32[i].udata,
        };
    }
    return 0;
}

static int kevent_copy_out_batch(KernelTask *task, uint64_t address, const DarwinKevent64 *events,
                                 size_t count, int is_64) {
    if (!count) return 0;
    if (is_64) {
        kernel_lock_acquire(task, KSYS_LOCK_MM_READ);
        int error = guest_copy_out(task->process->memory, address, events, count * sizeof(DarwinKevent64));
        kernel_lock_release(task);
        return error;
    }
    DarwinKevent32 raw32[64];
    size_t done = 0;
    int error = 0;
    kernel_lock_acquire(task, KSYS_LOCK_MM_READ);
    while (done < count) {
        size_t n = count - done;
        if (n > 64) n = 64;
        for (size_t i = 0; i < n; ++i) {
            raw32[i].ident = events[done + i].ident;
            raw32[i].filter = events[done + i].filter;
            raw32[i].flags = events[done + i].flags;
            raw32[i].fflags = events[done + i].fflags;
            raw32[i].data = events[done + i].data;
            raw32[i].udata = events[done + i].udata;
        }
        if (guest_copy_out(task->process->memory, address + done * sizeof(DarwinKevent32),
                           raw32, n * sizeof(DarwinKevent32))) {
            error = -LINUX_EFAULT;
            break;
        }
        done += n;
    }
    kernel_lock_release(task);
    return error;
}

static inline size_t kevent_find_slot(const DarwinAbiState *state, int kq, uintptr_t kq_file,
                                      uint64_t ident, int16_t filter) {
    const size_t cap = sizeof(state->kevents) / sizeof(state->kevents[0]);
    for (uint16_t cur = state->kevent_ident_head[kevent_ident_bucket(ident)]; cur;
         cur = state->kevents[cur - 1].ident_next) {
        size_t s = (size_t)(cur - 1);
        if (state->kevents[s].active && kevent_matches_kq(state, s, kq, kq_file) &&
            state->kevents[s].ident == ident && state->kevents[s].filter == filter)
            return s;
    }
    return cap;
}

int64_t darwin_kevent(KernelTask *task, const DarwinHost *darwin, const uint64_t args[8], int is_64) {
    enum {
        EV_ADD = 0x0001, EV_DELETE = 0x0002, EV_ENABLE = 0x0004, EV_DISABLE = 0x0008,
        EV_ONESHOT = 0x0010, EV_CLEAR = 0x0020, EV_RECEIPT = 0x0040, EV_DISPATCH = 0x0080,
        EV_ERROR = 0x4000, EV_EOF = 0x8000,
        EVFILT_READ = DARWIN_EVFILT_READ, EVFILT_WRITE = DARWIN_EVFILT_WRITE, EVFILT_VNODE = -4, EVFILT_PROC = DARWIN_EVFILT_PROC,
        EVFILT_SIGNAL = -6, EVFILT_TIMER = -7, EVFILT_MACHPORT = -8, EVFILT_FS = -9, EVFILT_USER = -10,
        EVFILT_VM = -12, EVFILT_SOCK = DARWIN_EVFILT_SOCK, EVFILT_MEMORYSTATUS = -14,
        NOTE_SOCK_CONNRESET = 0x0001u, NOTE_SOCK_READCLOSED = 0x0002u, NOTE_SOCK_WRITECLOSED = 0x0004u,
        NOTE_SOCK_CONNECTED = 0x0800u, NOTE_SOCK_DISCONNECTED = 0x1000u,
        KEVENT_FLAG_IMMEDIATE = 0x0001,
        NOTE_TRIGGER = 0x01000000u,
        NOTE_SECONDS = 0x00000001u, NOTE_USECONDS = 0x00000002u,
        NOTE_NSECONDS = 0x00000004u, NOTE_ABSOLUTE = 0x00000008u,
        NOTE_MACH_CONTINUOUS_TIME = 0x00000080u, NOTE_MACHTIME = 0x00000100u,
    };

    DarwinAbiState *state = kernel_darwin_state(task->process);
    const int kq = (int)args[0];
    const uint64_t changelist = args[1];
    const int nchanges = (int)args[2];
    const uint64_t eventlist = args[3];
    const int nevents = (int)args[4];
    const uint32_t kflags = is_64 ? (uint32_t)args[5] : 0;
    const uint64_t timeout_addr = is_64 ? args[6] : args[5];
    const size_t entry_size = is_64 ? sizeof(DarwinKevent64) : sizeof(DarwinKevent32);

    const GuestFdEventOps *events = task->process->host ? task->process->host->events : NULL;
    if (!events || !events->control || !events->wait) return -LINUX_ENOSYS;
    GuestFdTable *files = kernel_process_fds(task->process);
    GuestFileDescription *kq_desc = guest_fd_file(files, kq);
    if (!kq_desc) return -LINUX_EBADF;
    const uintptr_t kq_file = (uintptr_t)kq_desc;
    if (nchanges < 0 || nevents < 0) return -LINUX_EINVAL;
    if ((nchanges && !changelist) || (nevents && !eventlist)) return -LINUX_EFAULT;

    const size_t kevent_cap = sizeof(state->kevents) / sizeof(state->kevents[0]);
    int out_count = 0;
    for (int base = 0; base < nchanges; ) {
        int chunk_n = nchanges - base;
        if (chunk_n > 64) chunk_n = 64;
        DarwinKevent64 changes[64];
        if (kevent_copy_in_batch(task, changelist + (uint64_t)base * entry_size, changes, (size_t)chunk_n, is_64))
            return -LINUX_EFAULT;
        DarwinKevent64 receipts[64];
        size_t receipt_n = 0;
        int receipt_base = out_count;
        int fatal_err = 0;

        kernel_darwin_abi_lock(task->process);
        for (int c = 0; c < chunk_n; ++c) {
            DarwinKevent64 ev = changes[c];
            int err = 0;
            if (ev.filter == EVFILT_READ || ev.filter == EVFILT_WRITE || ev.filter == EVFILT_SOCK) {
                int fd = (int)ev.ident;
                size_t slot = kevent_find_slot(state, kq, kq_file, ev.ident, ev.filter);
                if (!guest_fd_file(files, fd)) {
                    err = LINUX_EBADF;
                } else if (ev.flags & EV_DELETE) {
                    if (slot == kevent_cap) err = LINUX_ENOENT;
                    else {
                        kevent_deactivate(state, slot);
                        int64_t r = kevent_sync_fd_epoll(state, events, files, kq, kq_file, fd);
                        if (r < 0) err = (int)-r;
                    }
                } else if (ev.flags & (EV_ADD | EV_ENABLE)) {
                    if (slot == kevent_cap) slot = kevent_alloc_slot(state);
                    if (slot == kevent_cap) err = LINUX_ENOMEM;
                    else {
                        uint8_t was_active = (uint8_t)state->kevents[slot].active;
                        uint16_t prev_flags = state->kevents[slot].flags;
                        uint32_t prev_fflags = state->kevents[slot].fflags;
                        uint64_t prev_udata = state->kevents[slot].udata;
                        uint32_t prev_gen = state->kevents[slot].fd_generation;
                        state->kevents[slot].kq = kq;
                        state->kevents[slot].kq_file = kq_file;
                        state->kevents[slot].filter = ev.filter;
                        state->kevents[slot].ident = ev.ident;
                        kevent_mark_active(state, slot);
                        guest_file_mark_observer(guest_fd_file(files, kq), GUEST_FILE_OBSERVER_OWNER);
                        guest_file_mark_observer(guest_fd_file(files, (int)ev.ident), GUEST_FILE_OBSERVER_TARGET);
                        state->kevents[slot].flags = (uint16_t)(ev.flags & (EV_CLEAR | EV_ONESHOT | EV_DISPATCH));
                        state->kevents[slot].fflags = ev.filter == EVFILT_SOCK ? ev.fflags : 0;
                        state->kevents[slot].udata = ev.udata;
                        state->kevents[slot].fd_generation = prev_gen + 1;
                        int64_t r = kevent_sync_fd_epoll(state, events, files, kq, kq_file, fd);
                        if (r < 0) {
                            err = (int)-r;
                            if (!was_active) {
                                kevent_deactivate(state, slot);
                            } else {
                                state->kevents[slot].flags = prev_flags;
                                state->kevents[slot].fflags = prev_fflags;
                                state->kevents[slot].udata = prev_udata;
                                state->kevents[slot].fd_generation = prev_gen;
                            }
                        } else {
                            // Wake any thread sleeping in the virtual-only (has_virtual && !has_fd)
                            // kevent wait path; epoll waiters are already notified by kevent_sync_fd_epoll.
                            darwin_kevent_wake_virtual_only(state, -1);
                        }
                    }
                } else if ((ev.flags & EV_DISABLE) && slot < kevent_cap) {
                    state->kevents[slot].flags |= EV_DISABLE;
                    (void)kevent_sync_fd_epoll(state, events, files, kq, kq_file, fd);
                }
            } else if (ev.filter == EVFILT_MACHPORT || ev.filter == EVFILT_USER ||
                       ev.filter == EVFILT_TIMER || ev.filter == EVFILT_PROC) {
                size_t slot = kevent_find_slot(state, kq, kq_file, ev.ident, ev.filter);
                if (ev.flags & EV_DELETE) {
                    if (slot < kevent_cap) kevent_remove(task->process, slot);
                    else err = LINUX_ENOENT;
                } else {
                    if (ev.flags & EV_ADD) {
                        if (ev.filter == EVFILT_MACHPORT) {
                            DarwinPort *p = darwin_port(state, (uint32_t)ev.ident);
                            if (!p || (p->kind != DARWIN_PORT_RECEIVE && p->kind != DARWIN_PORT_SET))
                                err = LINUX_ENOENT;
                        }
                        if (slot == kevent_cap) slot = kevent_alloc_slot(state);
                        if (!err && slot == kevent_cap) err = LINUX_ENOMEM;
                        if (!err && ev.filter == EVFILT_PROC) {
                            unsigned previous = state->kevents[slot].active ? state->kevents[slot].process_watch : 0;
                            int watch = kevent_watch_process(task, ev.ident, ev.fflags, previous);
                            if (watch < 0) err = -watch;
                            else {
                                state->kevents[slot].process_watch = (unsigned)watch;
                                ev.flags = (ev.flags & ~EV_RECEIPT) | EV_CLEAR;
                                darwin_kevent_wake_process(task->process, kq);
                            }
                        }
                        if (!err) {
                            state->kevents[slot].kq = kq;
                            state->kevents[slot].kq_file = kq_file;
                            state->kevents[slot].filter = ev.filter;
                            state->kevents[slot].ident = ev.ident;
                            kevent_mark_active(state, slot);
                            guest_file_mark_observer(guest_fd_file(files, kq), GUEST_FILE_OBSERVER_OWNER);
                            state->kevents[slot].flags = (uint16_t)(ev.flags & ~(EV_ADD | EV_DELETE | EV_ENABLE));
                            state->kevents[slot].fflags = ev.fflags;
                            state->kevents[slot].udata = ev.udata;
                            state->kevents[slot].ext[0] = ev.ext[0];
                            state->kevents[slot].ext[1] = ev.ext[1];
                            if (ev.filter == EVFILT_USER) {
                                state->kevents[slot].triggered = (ev.fflags & NOTE_TRIGGER) ? 1 : 0;
                                if (state->kevents[slot].triggered) darwin_kevent_wake_process(task->process, kq);
                            }
                            if (ev.filter == EVFILT_TIMER) {
                                int64_t now = kernel_clock_monotonic_ns();
                                int64_t period_ns = 0, target_deadline;
                                if (ev.fflags & NOTE_MACHTIME) {
                                    uint32_t tb[2] = {1, 1};
                                    if (darwin && darwin->timebase) darwin->timebase(tb);
                                    if (!tb[1]) tb[1] = 1;
                                    uint64_t ticks = ev.data > 0 ? (uint64_t)ev.data : 0;
                                    if (ev.fflags & NOTE_ABSOLUTE) {
                                        uint64_t cur = (ev.fflags & NOTE_MACH_CONTINUOUS_TIME)
                                            ? (darwin && darwin->continuous_ticks ? darwin->continuous_ticks() : 0)
                                            : (darwin && darwin->absolute_ticks ? darwin->absolute_ticks() : 0);
                                        if (ticks <= cur) {
                                            target_deadline = now;
                                        } else {
                                            __uint128_t diff_ns = ((__uint128_t)(ticks - cur) * tb[0]) / tb[1];
                                            target_deadline = diff_ns > (uint64_t)(INT64_MAX - now)
                                                ? INT64_MAX : now + (int64_t)diff_ns;
                                        }
                                    } else {
                                        __uint128_t ns128 = ((__uint128_t)ticks * tb[0]) / tb[1];
                                        int64_t ns = ns128 > (uint64_t)INT64_MAX ? INT64_MAX : (int64_t)ns128;
                                        period_ns = ns;
                                        target_deadline = ns > INT64_MAX - now ? INT64_MAX : now + ns;
                                    }
                                } else {
                                    int64_t mult = (ev.fflags & NOTE_SECONDS) ? 1000000000LL :
                                                   (ev.fflags & NOTE_USECONDS) ? 1000LL :
                                                   (ev.fflags & NOTE_NSECONDS) ? 1LL : 1000000LL;
                                    int64_t val = ev.data > 0 ? ev.data : 0;
                                    int64_t ns = (val > INT64_MAX / mult) ? INT64_MAX : val * mult;
                                    if (ev.fflags & NOTE_ABSOLUTE) {
                                        if (ev.fflags & NOTE_MACH_CONTINUOUS_TIME) {
                                            target_deadline = ns;
                                        } else {
                                            int64_t rt = kernel_clock_realtime_ns();
                                            int64_t diff = ns > rt ? ns - rt : 0;
                                            target_deadline = diff > INT64_MAX - now ? INT64_MAX : now + diff;
                                        }
                                    } else {
                                        period_ns = ns;
                                        target_deadline = ns > INT64_MAX - now ? INT64_MAX : now + ns;
                                    }
                                }
                                state->kevents[slot].period_ns = period_ns;
                                state->kevents[slot].deadline_ns = target_deadline;
                                if (nevents == 0) darwin_kevent_wake_process(task->process, kq);
                            }
                        }
                    } else if (slot < kevent_cap) {
                        if (ev.flags & EV_ENABLE) {
                            state->kevents[slot].flags &= (uint16_t)~EV_DISABLE;
                            darwin_kevent_wake_process(task->process, kq);
                        }
                        if (ev.flags & EV_DISABLE) state->kevents[slot].flags |= EV_DISABLE;
                        if (ev.filter == EVFILT_USER && (ev.fflags & NOTE_TRIGGER)) {
                            state->kevents[slot].triggered = 1;
                            darwin_kevent_wake_process(task->process, kq);
                        }
                    }
                }
            } else if (ev.filter != EVFILT_VNODE && ev.filter != EVFILT_SIGNAL &&
                       ev.filter != EVFILT_FS && ev.filter != EVFILT_VM &&
                       ev.filter != EVFILT_MEMORYSTATUS) {
                err = LINUX_EINVAL;
            }
            if ((ev.flags & EV_RECEIPT) || err) {
                if (nevents > 0 && out_count < nevents) {
                    receipts[receipt_n++] = (DarwinKevent64){
                        .ident = ev.ident, .filter = ev.filter, .flags = EV_ERROR,
                        .data = err ? darwin_abi_errno(err) : 0, .udata = ev.udata,
                    };
                    ++out_count;
                } else if (err) {
                    fatal_err = -err;
                    break;
                }
            }
        }
        kernel_darwin_abi_unlock(task->process);

        if (receipt_n > 0) {
            if (kevent_copy_out_batch(task, eventlist + (uint64_t)receipt_base * entry_size,
                                      receipts, receipt_n, is_64))
                return -LINUX_EFAULT;
        }
        if (fatal_err) return fatal_err;
        base += chunk_n;
    }
    if (out_count > 0 || nevents == 0) return out_count;

    int64_t deadline_ns = -1;
    if (kflags & KEVENT_FLAG_IMMEDIATE) {
        deadline_ns = 0;
    } else if (timeout_addr) {
        struct { int64_t tv_sec, tv_nsec; } ts;
        if (kevent_copy_in(task, timeout_addr, &ts, sizeof(ts))) return -LINUX_EFAULT;
        if (ts.tv_sec < 0 || ts.tv_nsec < 0 || ts.tv_nsec >= 1000000000LL) return -LINUX_EINVAL;
        deadline_ns = (ts.tv_sec == 0 && ts.tv_nsec == 0) ? 0 :
                      kernel_clock_monotonic_ns() + ts.tv_sec * 1000000000LL + ts.tv_nsec;
    }

    size_t cap = (size_t)nevents > 64 ? 64 : (size_t)nevents;
    GuestFdEvent ready[64];
    DarwinKevent64 virt_out[64];
    for (;;) {
        int has_virtual = 0, has_fd = 0;
        int64_t earliest_timer = -1;
        size_t virt_count = 0;
        int64_t now_ns = 0;
        int polled_mach = 0;
        kernel_darwin_abi_lock(task->process);
        if (state->kevent_virtual_count > 0) {
            for (uint16_t cur = state->kevent_virtual_head; cur && virt_count < cap;) {
                size_t s = (size_t)(cur - 1);
                cur = state->kevents[s].virt_next;
                if (!state->kevents[s].active || !kevent_matches_kq(state, s, kq, kq_file) ||
                    (state->kevents[s].flags & EV_DISABLE)) continue;
                has_virtual = 1;
                int16_t flt = state->kevents[s].filter;
                if (flt == EVFILT_PROC) {
                    KernelProcessTable *table = kernel_cred_table(task->process);
                    unsigned watch = state->kevents[s].process_watch;
                    KernelProcessLifecycle pending;
                    if (!kernel_ptable_watch_ready(table, watch) ||
                        kernel_ptable_process_events(table, task->process->pid, watch, &pending)) continue;
                    DarwinKevent event = {.fflags = state->kevents[s].fflags, .flags = state->kevents[s].flags};
                    kernel_darwin_proc_event(&pending, &event);
                    if (pending.events)
                        virt_out[virt_count++] = (DarwinKevent64){
                            .ident = state->kevents[s].ident, .filter = EVFILT_PROC, .flags = event.flags,
                            .fflags = event.fflags, .data = event.data, .udata = state->kevents[s].udata,
                        };
                    if (pending.ended || (event.flags & EV_ONESHOT)) kevent_remove(task->process, s);
                    else {
                        kernel_ptable_ack_process_events(table, task->process->pid, watch, pending.revision);
                        if (event.flags & EV_DISPATCH) state->kevents[s].flags |= EV_DISABLE;
                    }
                } else if (flt == EVFILT_MACHPORT) {
                    if (!polled_mach) {
                        polled_mach = 1;
                        kernel_darwin_poll_mach(task, darwin);
                        if (!state->kevents[s].active || !kevent_matches_kq(state, s, kq, kq_file) ||
                            (state->kevents[s].flags & EV_DISABLE)) continue;
                    }
                    DarwinPort *port = darwin_port(state, (uint32_t)state->kevents[s].ident);
                    DarwinPort *ready_p = (port && (port->kind == DARWIN_PORT_RECEIVE || port->kind == DARWIN_PORT_SET))
                                          ? darwin_mach_ready_port(state, port) : NULL;
                    if (ready_p) {
                        DarwinKevent64 out = {
                            .ident = state->kevents[s].ident, .filter = EVFILT_MACHPORT,
                            .flags = state->kevents[s].flags, .udata = state->kevents[s].udata,
                        };
                        if ((state->kevents[s].fflags & MACH_RECEIVE) &&
                            state->kevents[s].ext[0] && state->kevents[s].ext[1]) {
                            uint32_t msg_size = 0;
                            int rc = kernel_darwin_receive_message(task, darwin, ready_p,
                                        state->kevents[s].ext[0], (uint32_t)state->kevents[s].ext[1],
                                        state->kevents[s].fflags, &msg_size);
                            out.fflags = (uint32_t)rc;
                            out.data = (int64_t)msg_size;
                            out.ext[0] = state->kevents[s].ext[0];
                            out.ext[1] = msg_size;
                        } else {
                            out.data = (int64_t)ready_p->name;
                        }
                        if (state->kevents[s].flags & EV_ONESHOT) kevent_deactivate(state, s);
                        else if (state->kevents[s].flags & EV_DISPATCH) state->kevents[s].flags |= EV_DISABLE;
                        virt_out[virt_count++] = out;
                    }
                } else if (flt == EVFILT_USER) {
                    if (state->kevents[s].triggered) {
                        DarwinKevent64 out = {
                            .ident = state->kevents[s].ident, .filter = EVFILT_USER,
                            .flags = state->kevents[s].flags, .udata = state->kevents[s].udata,
                        };
                        state->kevents[s].triggered = 0;
                        if (state->kevents[s].flags & EV_ONESHOT) kevent_deactivate(state, s);
                        else if (state->kevents[s].flags & EV_DISPATCH) state->kevents[s].flags |= EV_DISABLE;
                        virt_out[virt_count++] = out;
                    }
                } else if (flt == EVFILT_TIMER) {
                    if (!now_ns) now_ns = kernel_clock_monotonic_ns();
                    if (now_ns >= state->kevents[s].deadline_ns) {
                        DarwinKevent64 out = {
                            .ident = state->kevents[s].ident, .filter = EVFILT_TIMER,
                            .flags = state->kevents[s].flags, .data = 1, .udata = state->kevents[s].udata,
                        };
                        if (state->kevents[s].flags & EV_ONESHOT) {
                            kevent_deactivate(state, s);
                        } else {
                            if (state->kevents[s].flags & EV_DISPATCH) state->kevents[s].flags |= EV_DISABLE;
                            int64_t p = state->kevents[s].period_ns > 0 ? state->kevents[s].period_ns : 1000000LL;
                            state->kevents[s].deadline_ns = p > INT64_MAX - now_ns ? INT64_MAX : now_ns + p;
                        }
                        virt_out[virt_count++] = out;
                    } else if (earliest_timer < 0 || state->kevents[s].deadline_ns < earliest_timer) {
                        earliest_timer = state->kevents[s].deadline_ns;
                    }
                }
            }
        }
        if (virt_count > 0) {
            kernel_darwin_abi_unlock(task->process);
            return kevent_copy_out_batch(task, eventlist, virt_out, virt_count, is_64)
                       ? -LINUX_EFAULT : (int64_t)virt_count;
        }
        if (has_virtual && state->kevent_fd_count > 0) {
            for (size_t s = 0; s < state->kevent_high; ++s) {
                if (!state->kevents[s].active || !kevent_matches_kq(state, s, kq, kq_file) ||
                    (state->kevents[s].flags & EV_DISABLE)) continue;
                if (!kevent_is_virtual_filter(state->kevents[s].filter)) {
                    has_fd = 1;
                    break;
                }
            }
        }
        if (has_virtual && !has_fd) {
            if (deadline_ns == 0 || (deadline_ns > 0 && kernel_clock_monotonic_ns() >= deadline_ns)) {
                kernel_darwin_abi_unlock(task->process);
                return 0;
            }
            if (atomic_load_explicit(&task->process->freezing, memory_order_acquire) || task->exiting) {
                kernel_darwin_abi_unlock(task->process);
                return -LINUX_EINTR;
            }
            int64_t sleep_at = deadline_ns;
            if (earliest_timer >= 0 && (sleep_at < 0 || earliest_timer < sleep_at)) sleep_at = earliest_timer;
            KernelThreadBlocker *kblocker = darwin_task_blocker(task);
            if (!kblocker) {
                kernel_darwin_abi_unlock(task->process);
                return -LINUX_ENOMEM;
            }
            DarwinKeventWait kwait = {.next = state->kevent_waiters, .kq = kq, .blocker = kblocker};
            state->kevent_waiters = &kwait;
            kernel_darwin_abi_unlock(task->process);
            int woke = kernel_blocker_wait_interruptible(kblocker, sleep_at);
            kernel_darwin_abi_lock(task->process);
            kevent_unlink_wait(state, &kwait);
            kernel_darwin_abi_unlock(task->process);
            if (woke && woke != -LINUX_ETIMEDOUT) return -LINUX_EINTR;
            continue;
        }
        uint32_t seen_epoch = __atomic_load_n(&state->kevent_epoch, __ATOMIC_ACQUIRE);
        __atomic_add_fetch(&state->kevent_epoll_waiters, 1, __ATOMIC_RELEASE);
        kernel_darwin_abi_unlock(task->process);
        int64_t slice_deadline = deadline_ns;
        if (has_virtual && deadline_ns != 0) {
            int64_t poll_at = (now_ns ? now_ns : kernel_clock_monotonic_ns()) + 100000000LL; // 100ms mixed FD+virtual fallback
            if (earliest_timer >= 0 && earliest_timer < poll_at) poll_at = earliest_timer;
            if (slice_deadline < 0 || poll_at < slice_deadline) slice_deadline = poll_at;
        }
        const GuestFdEventOps *wait_events = task->process->host ? task->process->host->events : NULL;
        GuestFdTable *fd_table = task->process->files ? task->process->files->table : NULL;
        if (!wait_events || !wait_events->wait || !fd_table || task->exiting ||
            atomic_load_explicit(&task->process->freezing, memory_order_acquire)) {
            __atomic_sub_fetch(&state->kevent_epoll_waiters, 1, __ATOMIC_RELEASE);
            return -LINUX_EINTR;
        }
        int64_t n = wait_events->wait_gen
                  ? wait_events->wait_gen(fd_table, kq, ready, cap, slice_deadline, &state->kevent_epoch, seen_epoch)
                  : wait_events->wait(fd_table, kq, ready, cap, slice_deadline);
        __atomic_sub_fetch(&state->kevent_epoll_waiters, 1, __ATOMIC_RELEASE);
        if (n < 0) return n;
        if (atomic_load_explicit(&task->process->freezing, memory_order_acquire) || task->exiting)
            return -LINUX_EINTR;
        if (n > 0) {
            size_t delivered = 0;
            kernel_darwin_abi_lock(task->process);
            for (int64_t i = 0; i < n && delivered < cap; ++i) {
                uint32_t fd_u32 = (uint32_t)ready[i].data;
                uint64_t fd_ident = (uint64_t)fd_u32;
                int need_resync = 0;
                uint16_t cur = state->kevent_ident_head[kevent_ident_bucket(fd_ident)];
                while (cur && delivered < cap) {
                    size_t s = (size_t)(cur - 1);
                    cur = state->kevents[s].ident_next;
                    if (!state->kevents[s].active || !kevent_matches_kq(state, s, kq, kq_file) ||
                        state->kevents[s].ident != fd_ident ||
                        (state->kevents[s].flags & EV_DISABLE))
                        continue;
                    int16_t filter = state->kevents[s].filter;
                    uint32_t fired = 0;
                    if (filter == EVFILT_READ) {
                        if (!(ready[i].flags & (GUEST_EVENT_IN | GUEST_EVENT_RDHUP | GUEST_EVENT_HUP | GUEST_EVENT_ERR)))
                            continue;
                    } else if (filter == EVFILT_WRITE) {
                        if (!(ready[i].flags & (GUEST_EVENT_OUT | GUEST_EVENT_HUP | GUEST_EVENT_ERR)))
                            continue;
                    } else if (filter == EVFILT_SOCK) {
                        uint32_t sock_notes = state->kevents[s].fflags;
                        if ((ready[i].flags & GUEST_EVENT_OUT) &&
                            !(ready[i].flags & (GUEST_EVENT_HUP | GUEST_EVENT_RDHUP | GUEST_EVENT_ERR)))
                            fired |= sock_notes & NOTE_SOCK_CONNECTED;
                        if (ready[i].flags & GUEST_EVENT_ERR) fired |= sock_notes & NOTE_SOCK_CONNRESET;
                        if ((ready[i].flags & (GUEST_EVENT_HUP | GUEST_EVENT_RDHUP)) &&
                            !(sock_notes & NOTE_SOCK_CONNECTED))
                            fired |= sock_notes & (NOTE_SOCK_DISCONNECTED | NOTE_SOCK_READCLOSED | NOTE_SOCK_WRITECLOSED);
                        if (!fired) continue;
                        state->kevents[s].fflags &= ~(fired & NOTE_SOCK_CONNECTED);
                    } else {
                        continue;
                    }
                    DarwinKevent64 out = {.ident = state->kevents[s].ident, .filter = filter,
                                          .fflags = fired, .udata = state->kevents[s].udata};
                    if (ready[i].flags & (GUEST_EVENT_HUP | GUEST_EVENT_RDHUP)) out.flags |= EV_EOF;
                    virt_out[delivered++] = out;
                    if (state->kevents[s].flags & EV_ONESHOT) {
                        kevent_deactivate(state, s);
                        need_resync = 1;
                    } else if (state->kevents[s].flags & EV_DISPATCH) {
                        state->kevents[s].flags |= EV_DISABLE;
                        need_resync = 1;
                    }
                }
                if (need_resync) (void)kevent_sync_fd_epoll(state, wait_events, fd_table, kq, kq_file, (int)fd_u32);
            }
            kernel_darwin_abi_unlock(task->process);
            if (delivered) {
                return kevent_copy_out_batch(task, eventlist, virt_out, delivered, is_64)
                           ? -LINUX_EFAULT : (int64_t)delivered;
            }
            if (deadline_ns < 0 || kernel_clock_monotonic_ns() < deadline_ns) continue;
        }
        if (__atomic_load_n(&state->kevent_epoch, __ATOMIC_ACQUIRE) != seen_epoch &&
            (deadline_ns < 0 || kernel_clock_monotonic_ns() < deadline_ns))
            continue;
        if (!has_virtual || deadline_ns == 0 || (deadline_ns > 0 && kernel_clock_monotonic_ns() >= deadline_ns))
            return 0;
    }
}

// Darwin run loops poll a kqueue descriptor before draining it with kevent.
// Descriptor filters already participate through epoll. Process exit and
// user notifications live in the ABI state and must remain pending here.
typedef struct {
    KernelProcess *process;
    DarwinKeventWait wait;
} DarwinPoll;

static size_t darwin_poll_scan(void *context, GuestPollFd *fds, size_t count, KernelThreadBlocker *blocker) {
    enum { EV_DISABLE = 0x0008, EVFILT_USER = -10 };
    DarwinPoll *poll = context;
    KernelProcess *process = poll->process;
    DarwinAbiState *state = kernel_darwin_state(process);
    size_t added = 0;
    kernel_darwin_abi_lock(process);
    if (state->kevent_virtual_count) {
        for (uint16_t cur = state->kevent_virtual_head; cur; cur = state->kevents[cur - 1].virt_next) {
            size_t s = (size_t)(cur - 1);
            if (!state->kevents[s].active || (state->kevents[s].flags & EV_DISABLE)) continue;
            if (state->kevents[s].filter == DARWIN_EVFILT_PROC) {
                KernelProcessTable *table = kernel_cred_table(process);
                unsigned watch = state->kevents[s].process_watch;
                KernelProcessLifecycle pending;
                if (!kernel_ptable_watch_ready(table, watch) ||
                    kernel_ptable_process_events(table, process->pid, watch, &pending) || !pending.events) continue;
            } else if (state->kevents[s].filter != EVFILT_USER || !state->kevents[s].triggered) continue;
            for (size_t i = 0; i < count; ++i) {
                if (fds[i].fd != state->kevents[s].kq || fds[i].fd < 0) continue;
                uint16_t events = fds[i].events & (GUEST_EVENT_IN | GUEST_EVENT_RDNORM);
                if (!events || (fds[i].revents & 0x20 /* POLLNVAL */)) continue;
                if (!fds[i].revents) ++added;
                fds[i].revents |= events;
            }
        }
    }
    if (blocker) {
        poll->wait = (DarwinKeventWait){.next = state->kevent_waiters, .fds = fds, .count = count,
                                       .blocker = blocker};
        state->kevent_waiters = &poll->wait;
    }
    kernel_darwin_abi_unlock(process);
    return added;
}

static void darwin_poll_disarm(void *context) {
    DarwinPoll *poll = context;
    kernel_darwin_abi_lock(poll->process);
    kevent_unlink_wait(kernel_darwin_state(poll->process), &poll->wait);
    kernel_darwin_abi_unlock(poll->process);
}

int64_t darwin_poll(KernelTask *task, const uint64_t args[8]) {
    const int timeout_ms = (int)args[2];
    const GuestFdEventOps *events = task->process->host ? task->process->host->events : NULL;
    int64_t rem = timeout_ms < 0 ? -1 : (int64_t)timeout_ms * 1000000LL;
    DarwinPoll poll = {.process = task->process};
    GuestPollSource source = {.context = &poll, .scan = darwin_poll_scan, .disarm = darwin_poll_disarm};
    return kernel_guest_poll(task->process->memory, events, kernel_process_fds(task->process),
                             args[0], (uint32_t)args[1], &rem, &source);
}

// Shadow supplies the guest registers at the return safe point, not during
// dispatch. Keep the temporary mask until then so a signal that interrupted
// the wait can actually run, with the original mask in its return frame.
void darwin_wait_mask_end(KernelTask *task, int64_t result) {
    if (result == -LINUX_EINTR && kernel_signal_delivers(task->process)) return;
    kernel_signal_wait_mask_end(task, result);
}

int64_t darwin_select(KernelTask *task, const uint64_t args[8], int is_pselect) {
    const GuestMemory *memory = task->process->memory;
    const GuestFdEventOps *events = task->process->host ? task->process->host->events : NULL;
    const int nfds = (int)args[0];
    const uint64_t taddr = args[4], sigaddr = is_pselect ? args[5] : 0;
    if (!events || !events->poll) return -LINUX_ENOSYS;
    if (nfds < 0 || nfds > 1024) return -LINUX_EINVAL;
    int64_t rem = -1;
    if (taddr) {
        if (is_pselect) {
            struct { int64_t sec, nsec; } ts;
            if (guest_copy_in(memory, taddr, &ts, sizeof(ts))) return -LINUX_EFAULT;
            if (ts.sec < 0 || ts.nsec < 0 || ts.nsec >= 1000000000LL) return -LINUX_EINVAL;
            rem = ts.sec * 1000000000LL + ts.nsec;
        } else {
            struct { int64_t sec; int32_t usec; int32_t pad; } tv;
            if (guest_copy_in(memory, taddr, &tv, sizeof(tv))) return -LINUX_EFAULT;
            if (tv.sec < 0 || tv.usec < 0 || tv.usec >= 1000000) return -LINUX_EINVAL;
            rem = tv.sec * 1000000000LL + (int64_t)tv.usec * 1000LL;
        }
    }
    if (sigaddr) {
        uint32_t dmask = 0;
        if (guest_copy_in(memory, sigaddr, &dmask, sizeof(dmask))) return -LINUX_EFAULT;
        kernel_signal_wait_mask_begin(task, kernel_darwin_signal_mask(dmask, 0));
    }
    DarwinPoll poll = {.process = task->process};
    GuestPollSource source = {.context = &poll, .scan = darwin_poll_scan, .disarm = darwin_poll_disarm};
    const size_t bytes = ((size_t)nfds + 7u) / 8u;
    int64_t ret = kernel_guest_select(memory, events, kernel_process_fds(task->process),
                                      nfds, args[1], args[2], args[3], bytes, &rem, &source);
    if (sigaddr) darwin_wait_mask_end(task, ret);
    return ret;
}


