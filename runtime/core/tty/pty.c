// The instance's pseudo-terminals (core/tty/pty.h, refactor/39-terminals.md).

#include "core/tty/pty.h"

#include "core/event/park.h"
#include "core/fd/fasync.h"
#include "core/fd/fd_events.h"
#include "core/fd/shared_status.h"
#include "core/instance/instance.h"
#include "core/linux_errno.h"
#include "core/snapshot/snapshot.h"
#include "core/task/clock.h"
#include "core/task/signal.h"
#include "core/task/sys_cred.h"
#include "core/task/sys_process.h"
#include "core/task/task.h"
#include "core/types.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { SIGNAL_HUP = 1, SIGNAL_CONT = 18, SIGNAL_WINCH = 28 };
enum { SETFL_FLAGS = KOPEN_NONBLOCK | KOPEN_APPEND | KOPEN_FASYNC };
enum { PTMX_INO = 109, PTS_INO_BASE = 0x1000 };
enum { TCIFLUSH = 0, TCOFLUSH = 1, TCIOFLUSH = 2, TCOOFF = 0, TCOON = 1 };

// This process's file of an end: the description's object, and the terminal it is an end of.
typedef struct {
    struct Instance *instance;
    KernelObjectId id;
    uint32_t end_slot; // 1-based slot in KernelPtyArea.ends (cached at open/adopt)
    uint32_t index; // the terminal's
    int master;
    int host_pinned; // process-independent hold (kernel_pty_console): released in pty_close
    KernelWakeWatch watch;
    GuestFileDescription *wrapper;
} PtyFile;

static const KernelFileOps pty_ops;

static KernelPtyArea *area_of(struct Instance *instance) { return instance->ptys; }
static void lock(struct Instance *instance) { kernel_ptable_lock_word(instance->processes, &instance->ptys->lock); }
static void unlock(struct Instance *instance) { kernel_ptable_unlock_word(&instance->ptys->lock); }

static KernelPty *pty_of(const PtyFile *file) { return &area_of(file->instance)->ptys[file->index]; }
static KernelPtyEnd *end_of(const PtyFile *file) { return &area_of(file->instance)->ends[file->end_slot - 1u]; }

uint32_t kernel_pty_id(uint32_t number) {
    return (number & 0xff) | ((uint32_t)KERNEL_PTS_MAJOR << 8) | ((number & ~0xffu) << 12);
}

int kernel_pty_number(uint32_t id, uint32_t *number) {
    if (((id >> 8) & 0xfff) != KERNEL_PTS_MAJOR) return 0;
    *number = (id & 0xff) | ((id >> 12) & ~0xffu);
    return *number < KERNEL_PTYS;
}

static void arm(PtyFile *file) { kernel_wake_arm(file->instance->wake, &pty_of(file)->changed); }

static void changed(struct Instance *instance, uint32_t index, uint32_t events) {
    kernel_wake_notify(instance->wake, &instance->ptys->ptys[index].changed, events);
}

static void send_signals(struct Instance *instance, uint32_t index, uint32_t signals) {
    for (int signal = 1; signals; ++signal, signals >>= 1)
        if (signals & 1) kernel_ptable_signal_foreground(instance->processes, kernel_pty_id(index), signal);
}

// Signal-driven I/O (core/fd/fasync.h): each end of terminal `index` on the `master` side with
// O_ASYNC and an owner gets its signal, with si_code `code` (LINUX_POLL_IN or LINUX_POLL_OUT).
static void notify_async(struct Instance *instance, uint32_t index, int master, int32_t code) {
    GuestFileAsync recipients[8];
    size_t count = 0;
    KernelPtyArea *area = area_of(instance);
    lock(instance);
    if (area->ptys[index].asyncs) {
        KERNEL_SLOT_POOL_FOR_EACH(area, end_pool, slot) {
            if (count == sizeof(recipients) / sizeof(*recipients)) break;
            const KernelPtyEnd *end = &area->ends[slot - 1u];
            if (end->pty == index + 1 && end->master == master && end->async.async && end->async.owner &&
                kernel_object_live(instance->objects, end->id))
                recipients[count++] = end->async;
        }
    }
    unlock(instance);
    if (!count) return;
    uint32_t band = code == LINUX_POLL_IN ? GUEST_EVENT_IN | GUEST_EVENT_RDNORM
                                          : GUEST_EVENT_OUT | GUEST_EVENT_WRNORM | GUEST_EVENT_WRBAND;
    kernel_fasync_notify(instance->processes, recipients, count, code, band);
}

// ---- Reaping -----------------------------------------------------------------------------------

// Under the lock: reap a single dead PTY end slot in O(1).
static uint64_t reap_end_locked(struct Instance *instance, KernelPtyArea *area, uint32_t slot, uint64_t *hangups) {
    KernelPtyEnd *end = &area->ends[slot - 1u];
    if (!end->pty || kernel_object_live(instance->objects, end->id)) return 0;
    uint32_t number = end->pty - 1u;
    KernelPty *pty = &area->ptys[number];
    if (end->async.async && pty->asyncs) --pty->asyncs;
    if (end->master) {
        pty->master_closed = 1;
        kernel_tty_flush(&pty->line, 1, 1);
        *hangups |= UINT64_C(1) << number;
    } else if (pty->replicas) {
        --pty->replicas;
    }
    *end = (KernelPtyEnd){0};
    KERNEL_SLOT_POOL_FREE(area, end_pool, slot);
    if (pty->master_closed && !pty->replicas) pty->used = 0; // its number is free
    return UINT64_C(1) << number;
}

// Under the lock: the ends whose description is gone let go of their terminals. Returns the
// terminals that changed (a bit each) and, in *hangups, those whose master went.
static uint64_t reap_locked(struct Instance *instance, uint64_t *hangups) {
    KernelPtyArea *area = area_of(instance);
    uint64_t touched = 0;
    *hangups = 0;
    KERNEL_SLOT_POOL_FOR_EACH(area, end_pool, slot) {
        touched |= reap_end_locked(instance, area, slot, hangups);
    }
    return touched;
}

static void after_reap(struct Instance *instance, uint64_t touched, uint64_t hangups) {
    uint64_t pending = touched | hangups;
    while (pending) {
        uint32_t number = (uint32_t)__builtin_ctzll(pending);
        uint64_t bit = UINT64_C(1) << number;
        pending &= pending - 1u;
        if (hangups & bit) kernel_ptable_hangup_session(instance->processes, kernel_pty_id(number));
        // No signal-driven I/O for a close or a hangup, as Linux's pty_close and tty_vhangup send none.
        if (touched & bit)
            changed(instance, number, GUEST_EVENT_IN | GUEST_EVENT_OUT | GUEST_EVENT_HUP | GUEST_EVENT_ERR);
    }
}

void kernel_pty_reap(struct Instance *instance) {
    if (!instance || !instance->ptys ||
        !__atomic_load_n(&instance->ptys->end_pool.active, __ATOMIC_ACQUIRE))
        return;
    uint64_t hangups;
    lock(instance);
    uint64_t touched = reap_locked(instance, &hangups);
    unlock(instance);
    after_reap(instance, touched, hangups);
}

// ---- Reading and writing ------------------------------------------------------------------------

// The monotonic time a read that waits for VTIME ends: the same each time the read runs again
// after a park (kernel_park_timeout).
static int64_t read_deadline(unsigned tenths) {
    KernelTask *task = kernel_current;
    return task && tenths ? kernel_park_timeout(task, (int64_t)tenths * 100000000) : -1;
}

static int64_t pty_read(void *object, void *buffer, size_t count, unsigned flags) {
    (void)flags;
    PtyFile *file = object;
    struct Instance *instance = file->instance;
    if ((end_of(file)->flags & KOPEN_ACCMODE) == KOPEN_WRONLY) return -LINUX_EBADF;
    lock(instance);
    KernelPty *pty = pty_of(file);
    int64_t result;
    uint32_t wake = 0;
    if (file->master) {
        if (!count) result = 0;
        else if (pty->packet) {
            uint8_t *out = buffer;
            size_t taken = count > 1 ? kernel_tty_take_output(&pty->line, out + 1, count - 1) : 0;
            if (taken > 0) {
                out[0] = 0; // TIOCPKT_DATA
                result = (int64_t)(1 + taken);
                wake = GUEST_EVENT_OUT;
            } else if (pty->replica_opened && !pty->replicas) result = -LINUX_EIO;
            else result = -LINUX_EAGAIN;
        } else {
            result = (int64_t)kernel_tty_take_output(&pty->line, buffer, count);
            if (result > 0) wake = GUEST_EVENT_OUT;
            // Once the replica is gone, and what it wrote is read: EIO, as Linux's master.
            else if (pty->replica_opened && !pty->replicas) result = -LINUX_EIO;
            else result = -LINUX_EAGAIN;
        }
    } else if (pty->master_closed) {
        result = 0; // hung up
    } else {
        unsigned tenths = kernel_tty_read_timeout(&pty->line);
        int64_t deadline = read_deadline(tenths);
        int timed_out = deadline >= 0 && kernel_clock_monotonic_ns() >= deadline;
        result = count ? kernel_tty_read(&pty->line, buffer, count, timed_out) : 0;
        if (result > 0) wake = GUEST_EVENT_OUT; // room for the master's writes
    }
    if (result == -LINUX_EAGAIN) arm(file);
    unlock(instance);
    if (wake) {
        changed(instance, file->index, wake);
        notify_async(instance, file->index, !file->master, LINUX_POLL_OUT); // room for the other end
    }
    return result;
}

static int64_t pty_next_deadline(void *object, uint32_t interest) {
    (void)interest;
    PtyFile *file = object;
    if (file->master) return -1;
    lock(file->instance);
    unsigned tenths = kernel_tty_read_timeout(&pty_of(file)->line);
    unlock(file->instance);
    return read_deadline(tenths);
}

static int64_t pty_write(void *object, const void *buffer, size_t count, unsigned flags) {
    (void)flags;
    PtyFile *file = object;
    struct Instance *instance = file->instance;
    if ((end_of(file)->flags & KOPEN_ACCMODE) == KOPEN_RDONLY) return -LINUX_EBADF;
    if (!count) return 0;
    lock(instance);
    KernelPty *pty = pty_of(file);
    int64_t result;
    KernelTtyEffects effects = {0};
    uint32_t wake = 0;
    if (file->master) {
        // What is typed: the line discipline takes it, and may echo, signal, or end a line.
        result = (int64_t)kernel_tty_receive(&pty->line, buffer, count, &effects);
        wake = (effects.readable ? GUEST_EVENT_IN : 0) | (effects.output ? GUEST_EVENT_IN | GUEST_EVENT_OUT : 0);
        if (!result) result = -LINUX_EAGAIN;
    } else if (pty->master_closed) {
        result = -LINUX_EIO;
    } else {
        result = (int64_t)kernel_tty_write(&pty->line, buffer, count);
        if (result) wake = GUEST_EVENT_IN;
        else result = -LINUX_EAGAIN;
    }
    if (result == -LINUX_EAGAIN) arm(file);
    unlock(instance);
    if (effects.signals) send_signals(instance, file->index, effects.signals);
    if (wake || effects.signals) changed(instance, file->index, wake | GUEST_EVENT_IN | GUEST_EVENT_OUT);
    // Something to read at the other end: what was typed, for the replica; output, for the master.
    if (file->master ? effects.readable : result > 0) notify_async(instance, file->index, !file->master, LINUX_POLL_IN);
    if (file->master && effects.output) notify_async(instance, file->index, 1, LINUX_POLL_IN); // the echo
    return result;
}

static uint32_t pty_poll(void *object) {
    PtyFile *file = object;
    struct Instance *instance = file->instance;
    arm(file);
    lock(instance);
    const KernelPty *pty = pty_of(file);
    uint32_t mask = 0;
    if (file->master) {
        if (kernel_tty_output_pending(&pty->line)) mask |= GUEST_EVENT_IN;
        if (kernel_tty_input_room(&pty->line)) mask |= GUEST_EVENT_OUT;
        if (pty->replica_opened && !pty->replicas) mask |= GUEST_EVENT_HUP;
    } else if (pty->master_closed) {
        mask = GUEST_EVENT_IN | GUEST_EVENT_OUT | GUEST_EVENT_ERR | GUEST_EVENT_HUP;
    } else {
        if (kernel_tty_readable(&pty->line)) mask |= GUEST_EVENT_IN;
        if (kernel_tty_write_room(&pty->line)) mask |= GUEST_EVENT_OUT;
    }
    unlock(instance);
    return guest_poll_with_normal(mask);
}

static KernelWaiterQueue *pty_wait_queue(void *object, int for_write) {
    (void)for_write;
    return &((PtyFile *)object)->watch.queue;
}

// ---- ioctl -------------------------------------------------------------------------------------

static int64_t pty_ioctl(void *object, uint32_t request, void *argument) {
    PtyFile *file = object;
    struct Instance *instance = file->instance;
    // The argument: a value (uint64_t) for TCFLSH, TCXONC and the breaks, an int for TIOCSPTLCK
    // and TIOCSETD, else a structure the request names (core/fd/sys_file.c, sys_ioctl).
    uint32_t value32 = 0;
    uint64_t value = 0;
    if (request == KERNEL_TCFLSH || request == KERNEL_TCXONC) memcpy(&value, argument, sizeof(value));
    if (request == KERNEL_TIOCSPTLCK || request == KERNEL_TIOCSETD || request == KERNEL_TIOCPKT)
        memcpy(&value32, argument, sizeof(value32));
    lock(instance);
    KernelPty *pty = pty_of(file);
    int64_t result = 0;
    uint32_t signals = 0, wake = 0;
    if (!file->master && pty->master_closed) {
        unlock(instance);
        return -LINUX_EIO; // hung up
    }
    KernelTtyLine *line = &pty->line;
    switch (request) {
    case KERNEL_TCGETS:
        memcpy(argument, &line->termios, sizeof(line->termios));
        break;
    case KERNEL_TCGETS2: {
        KernelTermios2 termios2;
        kernel_tty_termios2(line, &termios2);
        memcpy(argument, &termios2, sizeof(termios2));
        break;
    }
    case KERNEL_TCSETS: case KERNEL_TCSETSW: case KERNEL_TCSETSF:
    case KERNEL_TCSETS2: case KERNEL_TCSETSW2: case KERNEL_TCSETSF2: {
        int two = request == KERNEL_TCSETS2 || request == KERNEL_TCSETSW2 || request == KERNEL_TCSETSF2;
        KernelTermios2 termios = {.ispeed = line->ispeed, .ospeed = line->ospeed};
        memcpy(&termios, argument, two ? sizeof(termios) : sizeof(termios.termios));
        if (request == KERNEL_TCSETSF || request == KERNEL_TCSETSF2) kernel_tty_flush(line, 1, 0);
        kernel_tty_set_termios2(line, &termios);
        wake = GUEST_EVENT_IN | GUEST_EVENT_OUT;
        break;
    }
    case KERNEL_TIOCGWINSZ:
        memcpy(argument, &line->size, sizeof(line->size));
        break;
    case KERNEL_TIOCSWINSZ: {
        KernelWinsize size;
        memcpy(&size, argument, sizeof(size));
        if (memcmp(&size, &line->size, sizeof(size))) {
            line->size = size;
            signals = 1u << (SIGNAL_WINCH - 1);
        }
        break;
    }
    case KERNEL_FIONREAD:
        value32 = file->master ? kernel_tty_output_pending(line) : kernel_tty_input_pending(line);
        memcpy(argument, &value32, sizeof(value32));
        break;
    case KERNEL_TIOCOUTQ:
        value32 = file->master ? 0 : kernel_tty_output_pending(line);
        memcpy(argument, &value32, sizeof(value32));
        break;
    case KERNEL_TCFLSH:
        if (value > TCIOFLUSH) {
            result = -LINUX_EINVAL;
            break;
        }
        // The master's input is the replica's output, and the other way round.
        kernel_tty_flush(line, file->master ? value != TCIFLUSH : value != TCOFLUSH,
                         file->master ? value != TCOFLUSH : value != TCIFLUSH);
        wake = GUEST_EVENT_OUT;
        break;
    case KERNEL_TCXONC:
        if (value == TCOOFF || value == TCOON) kernel_tty_stop(line, value == TCOOFF);
        else if (value > 3) result = -LINUX_EINVAL;
        wake = GUEST_EVENT_OUT;
        break;
    case KERNEL_TCSBRK: case KERNEL_TCSBRKP: case KERNEL_TIOCSBRK: case KERNEL_TIOCCBRK:
    case KERNEL_TIOCEXCL: case KERNEL_TIOCNXCL:
        break; // nothing waits to be sent: a write is in the master's buffer once it returns
    case KERNEL_TIOCGETD:
        value32 = 0; // N_TTY
        memcpy(argument, &value32, sizeof(value32));
        break;
    case KERNEL_TIOCSETD:
        if (value32) result = -LINUX_EINVAL;
        break;
    case KERNEL_TIOCGPTN:
        if (!file->master) result = -LINUX_ENOTTY;
        else memcpy(argument, &file->index, sizeof(file->index));
        break;
    case KERNEL_TIOCSPTLCK:
        if (!file->master) result = -LINUX_ENOTTY;
        else pty->locked = value32 != 0;
        break;
    case KERNEL_TIOCGPTLCK:
        if (!file->master) result = -LINUX_ENOTTY;
        else {
            value32 = pty->locked;
            memcpy(argument, &value32, sizeof(value32));
        }
        break;
    case KERNEL_TIOCPKT:
        if (!file->master) result = -LINUX_ENOTTY;
        else pty->packet = value32 != 0;
        break;
    case KERNEL_TIOCGPKT:
        if (!file->master) result = -LINUX_ENOTTY;
        else {
            value32 = pty->packet;
            memcpy(argument, &value32, sizeof(value32));
        }
        break;
    default:
        result = -LINUX_ENOTTY;
    }
    unlock(instance);
    if (signals) send_signals(instance, file->index, signals);
    if (wake) changed(instance, file->index, wake);
    return result;
}

static uint32_t pty_terminal(void *object, int *master) {
    PtyFile *file = object;
    *master = file->master;
    return kernel_pty_id(file->index);
}

// ---- The file ------------------------------------------------------------------------------------

static int pty_get_flags(void *object) {
    PtyFile *file = object;
    lock(file->instance);
    int flags = (int)end_of(file)->flags;
    unlock(file->instance);
    return flags;
}

static int pty_set_flags(void *object, unsigned flags) {
    PtyFile *file = object;
    lock(file->instance);
    KernelPtyEnd *end = end_of(file);
    end->flags = (end->flags & ~SETFL_FLAGS) | (flags & SETFL_FLAGS);
    unlock(file->instance);
    return 0;
}

void kernel_ptmx_stat(KernelStat *out) {
    memset(out, 0, sizeof(*out));
    out->ino = PTMX_INO;
    out->mode = 0020666u;
    out->nlink = 1;
    out->rdev_major = KERNEL_PTMX_MAJOR;
    out->rdev_minor = KERNEL_PTMX_MINOR;
    out->rdev = ((uint64_t)out->rdev_major << 8) | out->rdev_minor;
    out->blksize = 1024;
}

static void replica_stat(const KernelPty *pty, uint32_t number, KernelStat *out) {
    memset(out, 0, sizeof(*out));
    out->ino = PTS_INO_BASE + number;
    out->mode = 0020620u;
    out->nlink = 1;
    out->uid = pty->uid;
    out->gid = pty->gid;
    out->rdev_major = KERNEL_PTS_MAJOR;
    out->rdev_minor = number;
    out->rdev = kernel_pty_id(number);
    out->blksize = 1024;
}

static int pty_stat(void *object, KernelStat *out) {
    PtyFile *file = object;
    if (file->master) {
        kernel_ptmx_stat(out);
        return 0;
    }
    lock(file->instance);
    replica_stat(pty_of(file), file->index, out);
    unlock(file->instance);
    return 0;
}

static int pty_fork_prepare(void *object, int32_t child, int undo) {
    PtyFile *file = object;
    return kernel_object_hold(file->instance->objects, file->id, child, undo);
}

static void pty_description_created(void *object, GuestFileDescription *wrapper) {
    PtyFile *file = object;
    file->wrapper = wrapper;
    if (file->instance->description_files)
        guest_description_publish(file->instance->description_files, file->id.index, wrapper);
}

// The description is the instance's from the start (KernelFileOps.share, KERNEL_REMADE_BY_PTY).
static int pty_share(void *object, int create, KernelObjectId *id, uint64_t *identity) {
    (void)create;
    *id = ((PtyFile *)object)->id;
    *identity = 0;
    return 1;
}

static void pty_close(void *object) {
    PtyFile *file = object;
    struct Instance *instance = file->instance;
    kernel_wake_unwatch(instance->wake, &file->watch);
    if (file->host_pinned) kernel_object_inflight_drop(instance->objects, file->id);
    uint32_t slot = file->end_slot;
    KernelObjectId id = file->id;
    guest_description_put(file->wrapper ? instance->description_files : NULL, instance->objects, id, file->wrapper);
    if (instance->ptys && slot && slot <= KERNEL_PTY_ENDS && !kernel_object_live(instance->objects, id)) {
        uint64_t hangups = 0;
        lock(instance);
        KernelPtyArea *area = area_of(instance);
        uint64_t touched = kernel_object_same(area->ends[slot - 1u].id, id)
                               ? reap_end_locked(instance, area, slot, &hangups)
                               : 0;
        unlock(instance);
        if (touched || hangups) after_reap(instance, touched, hangups);
    }
    free(file);
}

static int pty_describe_name(void *object, char *out, size_t cap);
static int pty_snapshot(void *object, SnapshotWriter *out);

static void pty_async_state(void *object, GuestFileAsync *state, unsigned fields) {
    PtyFile *file = object;
    lock(file->instance);
    KernelPtyEnd *end = end_of(file);
    KernelPty *pty = pty_of(file);
    int was = end->async.async != 0;
    kernel_fasync_update(&end->async, state, fields);
    int now = end->async.async != 0;
    if (now && !was) ++pty->asyncs;
    else if (was && !now && pty->asyncs) --pty->asyncs;
    *state = end->async;
    unlock(file->instance);
}

static const KernelFileOps pty_ops = {
    // Under the instance's terminal lock: threads of a process use one end at once.
    .scope = KSCOPE_INSTANCE,
    .concurrent = 1,
    .read = pty_read,
    .write = pty_write,
    .ioctl = pty_ioctl,
    .terminal = pty_terminal,
    .poll_mask = pty_poll,
    .wait_queue = pty_wait_queue,
    .next_deadline_ns = pty_next_deadline,
    .get_flags = pty_get_flags,
    .set_flags = pty_set_flags,
    .async_state = pty_async_state,
    .stat = pty_stat,
    .describe = pty_describe_name,
    .description_created = pty_description_created,
    .fork_prepare = pty_fork_prepare,
    .share = pty_share,
    .remade_by = KERNEL_REMADE_BY_PTY,
    .snapshot = pty_snapshot,
    .close = pty_close,
};

static int pty_describe_name(void *object, char *out, size_t cap) {
    return kernel_pty_describe(&(GuestFdResource){.metadata = object, .ops = &pty_ops}, out, cap);
}

int kernel_pty_describe(const GuestFdResource *resource, char *out, size_t cap) {
    if (resource->ops != &pty_ops) return -LINUX_ENOENT;
    const PtyFile *file = resource->metadata;
    char name[32];
    int length = file->master ? (int)strlen(strcpy(name, "/ptmx"))
                              : snprintf(name, sizeof(name), "/pts/%u", (unsigned)file->index);
    if ((size_t)length + 1 > cap) return -LINUX_ENAMETOOLONG;
    memcpy(out, name, (size_t)length + 1);
    return 0;
}

int kernel_pty_file(const GuestFdResource *resource) {
    if (!resource || resource->ops != &pty_ops) return 0;
    return ((const PtyFile *)resource->metadata)->master ? 2 : 1;
}

// ---- Opening ------------------------------------------------------------------------------------

static GuestFdResource bind_file(PtyFile *file, struct Instance *instance, KernelObjectId id, uint32_t end_slot,
                                 uint32_t index, int master) {
    *file = (PtyFile){.instance = instance, .id = id, .end_slot = end_slot, .index = index, .master = master};
    kernel_wake_watch(instance->wake, &file->watch, &instance->ptys->ptys[index].changed);
    return (GuestFdResource){.metadata = file, .ops = &pty_ops, .kind = GUEST_FILE_KERNEL};
}

static uint32_t install_end(struct Instance *instance, KernelObjectId id, uint32_t index, int master, uint64_t kflags) {
    KernelPtyArea *area = area_of(instance);
    uint32_t slot = KERNEL_SLOT_POOL_ALLOC(area, end_pool, KERNEL_PTY_ENDS);
    if (!slot) return 0;
    area->ends[slot - 1u] = (KernelPtyEnd){.id = id, .pty = (uint16_t)(index + 1), .master = (uint8_t)master,
                                           .flags = (uint32_t)(kflags & (KOPEN_ACCMODE | SETFL_FLAGS)) |
                                                    KOPEN_LARGEFILE};
    kernel_object_set_slot(instance->objects, id, slot);
    return slot;
}

// An end's object and file, before the terminal is chosen.
static int new_end(struct Instance *instance, uint64_t kflags, KernelObjectId *id, PtyFile **file) {
    if (!instance || !instance->ptys || !instance->objects) return -LINUX_ENODEV;
    if ((kflags & KOPEN_ACCMODE) == KOPEN_ACCMODE) return -LINUX_EINVAL;
    *file = calloc(1, sizeof(**file));
    if (!*file) return -LINUX_ENOMEM;
    const KernelObjectKey key = {.kind = KERNEL_OBJECT_PTY_END};
    int error = kernel_object_get(instance->objects, &key, id);
    if (error) {
        free(*file);
        return error;
    }
    return 0;
}

int kernel_pty_open_master(struct Instance *instance, uint64_t kflags, GuestFdResource *out) {
    if (kflags & KOPEN_PATH) return -LINUX_EOPNOTSUPP;
    KernelObjectId id;
    PtyFile *file;
    int error = new_end(instance, kflags, &id, &file);
    if (error) return error;
    const KernelCredentials *cred = kernel_cred_current();
    KernelPtyArea *area = area_of(instance);
    uint64_t touched, hangups;
    lock(instance);
    touched = reap_locked(instance, &hangups);
    uint32_t index = 0;
    while (index < KERNEL_PTYS && area->ptys[index].used) ++index;
    uint32_t end_slot = 0;
    if (index < KERNEL_PTYS) {
        end_slot = install_end(instance, id, index, 1, kflags);
        if (end_slot) {
            KernelPty *pty = &area->ptys[index];
            pty->used = 1;
            pty->locked = 1;
            pty->packet = 0;
            pty->master_closed = pty->replica_opened = 0;
            pty->replicas = pty->asyncs = 0;
            pty->uid = cred ? cred->fsuid : 0;
            pty->gid = KERNEL_TTY_GID;
            kernel_tty_line_init(&pty->line);
        }
    }
    unlock(instance);
    after_reap(instance, touched, hangups);
    if (index == KERNEL_PTYS || !end_slot) {
        kernel_object_put(instance->objects, id);
        free(file);
        return index == KERNEL_PTYS ? -LINUX_ENOSPC : -LINUX_ENFILE;
    }
    *out = bind_file(file, instance, id, end_slot, index, 1);
    return 0;
}

int kernel_pty_open_replica(struct Instance *instance, uint32_t number, uint64_t kflags, GuestFdResource *out) {
    if (number >= KERNEL_PTYS) return -LINUX_ENOENT;
    if (kflags & KOPEN_PATH) return -LINUX_EOPNOTSUPP;
    KernelObjectId id;
    PtyFile *file;
    int error = new_end(instance, kflags, &id, &file);
    if (error) return error;
    KernelPtyArea *area = area_of(instance);
    uint32_t end_slot = 0;
    uint64_t touched = 0, hangups = 0;
    lock(instance);
    touched = reap_locked(instance, &hangups);
    KernelPty *pty = &area->ptys[number];
    error = !pty->used || pty->master_closed ? -LINUX_ENOENT : pty->locked ? -LINUX_EIO : 0;
    if (!error) {
        end_slot = install_end(instance, id, number, 0, kflags);
        if (end_slot) {
            ++pty->replicas;
            pty->replica_opened = 1;
        } else {
            error = -LINUX_ENFILE;
        }
    }
    unlock(instance);
    after_reap(instance, touched, hangups);
    if (error) {
        kernel_object_put(instance->objects, id);
        free(file);
        return error;
    }
    *out = bind_file(file, instance, id, end_slot, number, 0);
    changed(instance, number, GUEST_EVENT_OUT);
    return 0;
}

int kernel_pty_open_peer(const GuestFdResource *master, uint64_t kflags, GuestFdTable *table) {
    if (kernel_pty_file(master) != 2) return -LINUX_ENOTTY;
    if (kflags & ~(uint64_t)(KOPEN_ACCMODE | KOPEN_NOCTTY | KOPEN_NONBLOCK | KOPEN_CLOEXEC)) return -LINUX_EINVAL;
    const PtyFile *file = master->metadata;
    GuestFdResource replica;
    int error = kernel_pty_open_replica(file->instance, file->index, kflags, &replica);
    if (error) return error == -LINUX_ENOENT ? -LINUX_EIO : error;
    if (!(kflags & KOPEN_NOCTTY) && kernel_current) kernel_terminal_opened(kernel_current, &replica);
    return guest_fd_add(table, replica, kflags & KOPEN_CLOEXEC ? GUEST_FD_CLOEXEC : 0);
}

int kernel_pty_resize(const GuestFdResource *master, unsigned cols, unsigned rows) {
    if (kernel_pty_file(master) != 2) return -LINUX_ENOTTY;
    if (!cols || !rows || cols > UINT16_MAX || rows > UINT16_MAX) return -LINUX_EINVAL;
    KernelWinsize size = {.rows = (uint16_t)rows, .cols = (uint16_t)cols};
    return (int)master->ops->ioctl(master->metadata, KERNEL_TIOCSWINSZ, &size);
}

int kernel_pty_console_attached(const GuestFdResource *master, unsigned cols, unsigned rows) {
    if (kernel_pty_file(master) != 2) return -LINUX_ENOTTY;
    if (cols > UINT16_MAX || rows > UINT16_MAX) return -LINUX_EINVAL;
    const PtyFile *file = master->metadata;
    struct Instance *instance = file->instance;
    lock(instance);
    KernelTtyLine *line = &pty_of(file)->line;
    if (cols && rows) line->size = (KernelWinsize){.rows = (uint16_t)rows, .cols = (uint16_t)cols};
    unlock(instance);
    send_signals(instance, file->index, 1u << (SIGNAL_WINCH - 1));
    return 0;
}

// A resource as an open file description of its own, the caller's reference.
static GuestFileDescription *description(GuestFdResource resource) {
    GuestFdTable scratch;
    guest_fd_table_init(&scratch);
    int fd = guest_fd_add(&scratch, resource, 0);
    GuestFileDescription *file = fd < 0 ? NULL : guest_fd_acquire(&scratch, fd);
    guest_fd_table_close_all(&scratch);
    return file;
}

int kernel_pty_console(struct KernelTask *task, GuestFdTable *table, unsigned cols, unsigned rows,
                       GuestFileDescription **master) {
    struct Instance *instance = task && task->process ? task->process->instance : NULL;
    GuestFdResource resource;
    int error = kernel_pty_open_master(instance, KOPEN_RDWR | KOPEN_NONBLOCK, &resource);
    if (error) return error;
    GuestFileDescription *own = description(resource);
    if (!own) return -LINUX_ENOMEM;
    const GuestFdResource *opened = guest_file_resource(own);
    PtyFile *file = opened->metadata;
    // The console master belongs to the host embedder, not to the guest process: hold a
    // process-independent reference so guest exit (kernel_objects_process_gone) does not reap
    // and flush unread output before the host drains and releases `master`.
    if (kernel_object_inflight_take(instance->objects, file->id)) {
        guest_file_release(own);
        return -LINUX_ENOMEM;
    }
    file->host_pinned = 1;
    lock(instance);
    pty_of(file)->locked = 0;
    unlock(instance);
    error = kernel_pty_resize(opened, cols ? cols : 80, rows ? rows : 24);
    GuestFdResource replica_resource;
    if (!error) error = kernel_pty_open_replica(instance, file->index, KOPEN_RDWR, &replica_resource);
    GuestFileDescription *replica = error ? NULL : description(replica_resource);
    if (!error && !replica) error = -LINUX_ENOMEM;
    for (int fd = 0; !error && fd < 3; ++fd) {
        guest_file_retain(replica);
        int installed = guest_fd_install_file(table, fd, replica, 0);
        if (installed < 0) error = installed;
    }
    if (!error && !kernel_terminal_inherit(task, guest_file_resource(replica))) error = -LINUX_ENOTTY;
    if (replica) guest_file_release(replica);
    if (error) {
        guest_file_release(own);
        return error;
    }
    *master = own;
    return 0;
}

int kernel_pty_adopt(struct Instance *instance, KernelObjectId id, GuestFdResource *out) {
    if (!instance || !instance->ptys || !id.index || id.index >= KERNEL_OBJECTS ||
        !kernel_object_held(instance->objects, id, instance->processes->self))
        return -LINUX_ESTALE;
    lock(instance);
    uint32_t slot = kernel_object_slot(instance->objects, id);
    const KernelPtyEnd *end = slot && slot <= KERNEL_PTY_ENDS ? &area_of(instance)->ends[slot - 1u] : NULL;
    int same = end && end->pty && kernel_object_same(end->id, id);
    uint32_t index = same ? end->pty - 1u : 0;
    int master = same && end->master;
    unlock(instance);
    if (!same) return -LINUX_ESTALE;
    PtyFile *file = calloc(1, sizeof(*file));
    if (!file) return -LINUX_ENOMEM;
    *out = bind_file(file, instance, id, slot, index, master);
    return 0;
}

// ---- devpts ------------------------------------------------------------------------------------

size_t kernel_pty_list(struct Instance *instance, uint32_t *numbers, size_t capacity) {
    if (!instance || !instance->ptys) return 0;
    size_t count = 0;
    lock(instance);
    for (uint32_t number = 0; number < KERNEL_PTYS; ++number) {
        const KernelPty *pty = &area_of(instance)->ptys[number];
        if (!pty->used || pty->master_closed) continue;
        if (count < capacity) numbers[count] = number;
        ++count;
    }
    unlock(instance);
    return count;
}

int kernel_pty_stat(struct Instance *instance, uint32_t number, KernelStat *out) {
    if (!instance || !instance->ptys || number >= KERNEL_PTYS) return -LINUX_ENOENT;
    lock(instance);
    const KernelPty *pty = &area_of(instance)->ptys[number];
    int error = pty->used && !pty->master_closed ? 0 : -LINUX_ENOENT;
    if (!error) replica_stat(pty, number, out);
    unlock(instance);
    return error;
}

// ---- Snapshot and restore -----------------------------------------------------------------------

// The record's versions: 1 keeps the line's speeds (termios2's c_ispeed and c_ospeed).
enum { PTY_SNAPSHOT_SPEEDS = 1 };

static uint64_t pty_snapshot_key(uint32_t number) {
    return (UINT64_C(0x50545900) << 32) | (uint64_t)number;
}

static int pty_snapshot(void *object, SnapshotWriter *out) {
    PtyFile *file = object;
    struct Instance *instance = file->instance;
    lock(instance);
    const KernelPty *pty = pty_of(file);
    const KernelPtyEnd *end = end_of(file);
    const KernelTtyLine *line = &pty->line;
    const GuestFileAsync *async = &end->async;
    int has_async = kernel_fasync_set_up(async);

    snapshot_put_u32(out, KERNEL_SNAPSHOT_KIND(KERNEL_SNAPSHOT_FILE_PTY, PTY_SNAPSHOT_SPEEDS));
    snapshot_put_u32(out, file->index);
    snapshot_put_u8(out, (uint8_t)(file->master ? 1 : 0));
    snapshot_put_u32(out, end->flags);
    snapshot_put_u8(out, (uint8_t)(has_async ? 1 : 0));
    if (has_async) {
        uint8_t record[KERNEL_FASYNC_RECORD];
        kernel_fasync_encode(async, record);
        snapshot_put_bytes(out, record, sizeof(record));
    }
    snapshot_put_u8(out, pty->locked);
    snapshot_put_u8(out, pty->master_closed);
    snapshot_put_u8(out, pty->replica_opened);
    snapshot_put_u32(out, pty->uid);
    snapshot_put_u32(out, pty->gid);

    // KernelTermios
    snapshot_put_u32(out, line->termios.iflag);
    snapshot_put_u32(out, line->termios.oflag);
    snapshot_put_u32(out, line->termios.cflag);
    snapshot_put_u32(out, line->termios.lflag);
    snapshot_put_u8(out, line->termios.line);
    snapshot_put_bytes(out, line->termios.cc, sizeof(line->termios.cc));
    snapshot_put_u32(out, line->ispeed);
    snapshot_put_u32(out, line->ospeed);

    // KernelWinsize
    snapshot_put_u16(out, line->size.rows);
    snapshot_put_u16(out, line->size.cols);
    snapshot_put_u16(out, line->size.xpixel);
    snapshot_put_u16(out, line->size.ypixel);

    // Line discipline counters and ring buffers
    snapshot_put_u32(out, line->read_tail);
    snapshot_put_u32(out, line->canon_head);
    snapshot_put_u32(out, line->read_head);
    snapshot_put_u32(out, line->output_tail);
    snapshot_put_u32(out, line->output_head);
    snapshot_put_u32(out, line->column);
    snapshot_put_u32(out, line->canon_column);
    snapshot_put_u8(out, line->literal);
    snapshot_put_u8(out, line->stopped);

    uint32_t in_len = line->read_head - line->read_tail;
    if (in_len > KERNEL_TTY_INPUT) in_len = KERNEL_TTY_INPUT;
    snapshot_put_u32(out, in_len);
    if (in_len) {
        uint32_t start = line->read_tail % KERNEL_TTY_INPUT;
        uint32_t first = KERNEL_TTY_INPUT - start;
        if (first > in_len) first = in_len;
        snapshot_put_bytes(out, line->input + start, first);
        if (in_len > first) snapshot_put_bytes(out, line->input, in_len - first);
        snapshot_put_bytes(out, line->delimiters, sizeof(line->delimiters));
        snapshot_put_bytes(out, line->eofs, sizeof(line->eofs));
    }

    uint32_t out_len = line->output_head - line->output_tail;
    if (out_len > KERNEL_TTY_OUTPUT) out_len = KERNEL_TTY_OUTPUT;
    snapshot_put_u32(out, out_len);
    if (out_len) {
        uint32_t start = line->output_tail % KERNEL_TTY_OUTPUT;
        uint32_t first = KERNEL_TTY_OUTPUT - start;
        if (first > out_len) first = out_len;
        snapshot_put_bytes(out, line->output + start, first);
        if (out_len > first) snapshot_put_bytes(out, line->output, out_len - first);
    }

    unlock(instance);
    return out->error;
}

typedef struct {
    uint32_t index;
    int master_taken;
} RestoredPty;

typedef struct {
    uint32_t number;
    uint8_t master;
    uint32_t flags;
    int has_async;
    GuestFileAsync async;
    uint8_t locked, master_closed, replica_opened;
    uint32_t uid, gid;
} PtySnapshotHeader;

static int read_pty_header(SnapshotReader *in, PtySnapshotHeader *h) {
    *h = (PtySnapshotHeader){0};
    h->number = snapshot_get_u32(in);
    h->master = snapshot_get_u8(in);
    h->flags = snapshot_get_u32(in);
    h->has_async = snapshot_get_u8(in) != 0;
    if (h->has_async) {
        uint8_t record[KERNEL_FASYNC_RECORD];
        snapshot_get_bytes(in, record, sizeof(record));
        int error = in->error ? in->error : kernel_fasync_decode(record, 1, &h->async);
        if (error) return error;
    }
    h->locked = snapshot_get_u8(in) != 0;
    h->master_closed = snapshot_get_u8(in) != 0;
    h->replica_opened = snapshot_get_u8(in) != 0;
    h->uid = snapshot_get_u32(in);
    h->gid = snapshot_get_u32(in);
    if (in->error || h->number >= KERNEL_PTYS || h->master > 1) return -LINUX_EINVAL;
    return 0;
}

static int read_pty_line(SnapshotReader *in, uint32_t version, KernelTtyLine *line) {
    memset(line, 0, sizeof(*line));
    line->termios.iflag = snapshot_get_u32(in);
    line->termios.oflag = snapshot_get_u32(in);
    line->termios.cflag = snapshot_get_u32(in);
    line->termios.lflag = snapshot_get_u32(in);
    line->termios.line = snapshot_get_u8(in);
    snapshot_get_bytes(in, line->termios.cc, sizeof(line->termios.cc));
    if (version >= PTY_SNAPSHOT_SPEEDS) {
        line->ispeed = snapshot_get_u32(in);
        line->ospeed = snapshot_get_u32(in);
    } else {
        // A record from before the speeds were kept: what its codes say (TCSETS keeps them).
        KernelTermios modes = line->termios;
        kernel_tty_set_termios2(line, &(KernelTermios2){modes, 0, 0});
    }

    line->size.rows = snapshot_get_u16(in);
    line->size.cols = snapshot_get_u16(in);
    line->size.xpixel = snapshot_get_u16(in);
    line->size.ypixel = snapshot_get_u16(in);

    line->read_tail = snapshot_get_u32(in);
    line->canon_head = snapshot_get_u32(in);
    line->read_head = snapshot_get_u32(in);
    line->output_tail = snapshot_get_u32(in);
    line->output_head = snapshot_get_u32(in);
    line->column = snapshot_get_u32(in);
    line->canon_column = snapshot_get_u32(in);
    line->literal = snapshot_get_u8(in) != 0;
    line->stopped = snapshot_get_u8(in) != 0;

    uint32_t in_len = snapshot_get_u32(in);
    if (in->error || in_len > KERNEL_TTY_INPUT) return -LINUX_EINVAL;
    if (in_len) {
        uint32_t start = line->read_tail % KERNEL_TTY_INPUT;
        uint32_t first = KERNEL_TTY_INPUT - start;
        if (first > in_len) first = in_len;
        snapshot_get_bytes(in, line->input + start, first);
        if (in_len > first) snapshot_get_bytes(in, line->input, in_len - first);
        snapshot_get_bytes(in, line->delimiters, sizeof(line->delimiters));
        snapshot_get_bytes(in, line->eofs, sizeof(line->eofs));
    }

    uint32_t out_len = snapshot_get_u32(in);
    if (in->error || out_len > KERNEL_TTY_OUTPUT) return -LINUX_EINVAL;
    if (out_len) {
        uint32_t start = line->output_tail % KERNEL_TTY_OUTPUT;
        uint32_t first = KERNEL_TTY_OUTPUT - start;
        if (first > out_len) first = out_len;
        snapshot_get_bytes(in, line->output + start, first);
        if (out_len > first) snapshot_get_bytes(in, line->output, out_len - first);
    }
    return in->error;
}

static int pty_snapshot_restore(KernelSnapshotRestore *restore, uint32_t version, SnapshotReader *in,
                                GuestFdResource *out) {
    PtySnapshotHeader h;
    if (read_pty_header(in, &h)) return -LINUX_EINVAL;
    KernelTtyLine *line_buf = malloc(sizeof(*line_buf));
    if (!line_buf) return -LINUX_ENOMEM;
    int line_err = read_pty_line(in, version, line_buf);
    if (line_err) {
        free(line_buf);
        return line_err;
    }

    struct Instance *instance = restore->process->instance;
    if (!instance || !instance->ptys || !instance->objects) {
        free(line_buf);
        return -LINUX_ENODEV;
    }

    uint64_t key = pty_snapshot_key(h.number);
    RestoredPty *kept = kernel_snapshot_object(restore, key);
    if (!kept) {
        kept = calloc(1, sizeof(*kept));
        if (!kept) {
            free(line_buf);
            return -LINUX_ENOMEM;
        }
        kept->index = h.number;
        KernelPtyArea *area = area_of(instance);
        lock(instance);
        KernelPty *pty = &area->ptys[h.number];
        int conflict = pty->used != 0;
        if (conflict && restore->session && !restore->shared_objects && !h.master) {
            // Multi-host-process session restore: another worker already created this PTY slot.
            unlock(instance);
            free(line_buf);
            free(kept);
            KernelObjectId rep_id;
            PtyFile *rep_file;
            int rerr = new_end(instance, h.flags, &rep_id, &rep_file);
            if (rerr) return rerr;
            lock(instance);
            uint32_t rep_slot = install_end(instance, rep_id, h.number, 0, h.flags);
            if (rep_slot) {
                ++area->ptys[h.number].replicas;
                area->ptys[h.number].replica_opened = 1;
            }
            unlock(instance);
            if (!rep_slot) {
                kernel_object_put(instance->objects, rep_id);
                free(rep_file);
                return -LINUX_ENFILE;
            }
            *out = bind_file(rep_file, instance, rep_id, rep_slot, h.number, 0);
            return 0;
        }
        if (!conflict) {
            pty->used = 1;
            pty->locked = h.locked;
            pty->master_closed = h.master_closed;
            pty->replica_opened = h.replica_opened;
            pty->replicas = 0;
            pty->asyncs = 0;
            pty->uid = h.uid;
            pty->gid = h.gid;
            pty->line = *line_buf;
        }
        unlock(instance);
        free(line_buf);
        if (conflict) {
            free(kept);
            return -LINUX_EEXIST;
        }
        int keep_err = kernel_snapshot_keep(restore, key, kept, free);
        if (keep_err) {
            free(kept);
            return keep_err;
        }
    } else {
        free(line_buf);
    }

    if (h.master) {
        if (kept->master_taken || h.master_closed) return -LINUX_EINVAL;
        KernelObjectId master_id;
        PtyFile *master_file;
        int err = new_end(instance, h.flags, &master_id, &master_file);
        if (err) return err;
        lock(instance);
        uint32_t master_slot =
            install_end(instance, master_id, kept->index, 1, (h.flags & (KOPEN_ACCMODE | SETFL_FLAGS)) | KOPEN_LARGEFILE);
        unlock(instance);
        if (!master_slot) {
            kernel_object_put(instance->objects, master_id);
            free(master_file);
            return -LINUX_ENFILE;
        }
        kept->master_taken = 1;
        *out = bind_file(master_file, instance, master_id, master_slot, kept->index, 1);
        return 0;
    }

    KernelObjectId rep_id;
    PtyFile *rep_file;
    int err = new_end(instance, h.flags, &rep_id, &rep_file);
    if (err) return err;
    KernelPtyArea *area = area_of(instance);
    lock(instance);
    uint32_t rep_slot = install_end(instance, rep_id, kept->index, 0, h.flags);
    if (rep_slot) {
        KernelPty *pty = &area->ptys[kept->index];
        ++pty->replicas;
        pty->replica_opened = 1;
    }
    unlock(instance);
    if (!rep_slot) {
        kernel_object_put(instance->objects, rep_id);
        free(rep_file);
        return -LINUX_ENFILE;
    }
    *out = bind_file(rep_file, instance, rep_id, rep_slot, kept->index, 0);
    return 0;
}

static int pty_snapshot_link(KernelSnapshotRestore *restore, uint32_t version, SnapshotReader *in, int fd) {
    (void)version; // the header, which reads the same in every version
    PtySnapshotHeader h;
    if (read_pty_header(in, &h)) return -LINUX_EINVAL;
    if (!h.has_async) return 0;
    const GuestFdResource *resource = guest_fd_get(restore->files->table, fd);
    if (!resource || resource->ops != &pty_ops) return -LINUX_EINVAL;
    KernelProcessTable *table = restore->process->instance->processes;
    kernel_fasync_restore_owner(table, &h.async, 0);
    pty_async_state(resource->metadata, &h.async, GUEST_ASYNC_OWNER | GUEST_ASYNC_SIGNAL | GUEST_ASYNC_ENABLE);
    return 0;
}

const KernelSnapshotFileKind kernel_pty_snapshot_kind = {
    KERNEL_SNAPSHOT_FILE_PTY, PTY_SNAPSHOT_SPEEDS, pty_snapshot_restore, pty_snapshot_link,
};

int kernel_pty_attach_console(struct Instance *instance, GuestFdTable *table, GuestFileDescription **master) {
    *master = NULL;
    if (!instance || !instance->ptys || !instance->objects || !table) return 0;
    uint32_t number = KERNEL_PTYS;
    for (int fd = 0; fd < 3; ++fd) {
        const GuestFdResource *r = guest_fd_get(table, fd);
        if (r && kernel_pty_file(r) == 1) {
            const PtyFile *pf = r->metadata;
            number = pf->index;
            break;
        }
    }
    if (number >= KERNEL_PTYS) return 0;

    KernelPtyArea *area = area_of(instance);
    lock(instance);
    KernelPty *pty = &area->ptys[number];
    if (!pty->used) {
        unlock(instance);
        return 0;
    }
    KERNEL_SLOT_POOL_FOR_EACH(area, end_pool, slot) {
        const KernelPtyEnd *end = &area->ends[slot - 1u];
        if (end->pty == number + 1u && end->master && kernel_object_live(instance->objects, end->id)) {
            unlock(instance);
            return 0;
        }
    }
    unlock(instance);

    PtyFile *file = NULL;
    KernelObjectId id;
    int error = new_end(instance, KOPEN_RDWR | KOPEN_NONBLOCK, &id, &file);
    if (error) return error;
    lock(instance);
    uint32_t end_slot = install_end(instance, id, number, 1, KOPEN_RDWR | KOPEN_NONBLOCK);
    if (end_slot) pty->master_closed = 0;
    unlock(instance);
    if (!end_slot) {
        kernel_object_put(instance->objects, id);
        free(file);
        return -LINUX_ENFILE;
    }

    GuestFdResource res = bind_file(file, instance, id, end_slot, number, 1);
    GuestFileDescription *own = description(res);
    if (!own) {
        if (res.ops && res.ops->close) res.ops->close(res.metadata);
        return -LINUX_ENOMEM;
    }
    *master = own;
    return 0;
}
