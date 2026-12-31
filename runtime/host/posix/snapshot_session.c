#include "host/posix/snapshot_session.h"

#include <errno.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#ifdef __APPLE__
#include <sys/sysctl.h>
#endif

#include "core/snapshot/personality.h"
#include "core/event/waiter.h"
#include "core/host_memory.h"
#include "core/event/wake.h"
#include "core/instance/process_table.h"
#include "core/linux_errno.h"
#include "core/task/clock.h"
#include "personality/darwin/state.h"
#include "core/task/task.h"
#include "core/util/debug_options.h"
#include "host/posix/snapshot_lazy.h"

const DebugOptionInfo snapshot_session_debug_options[] = {
    {"snapshot-profile", NULL, "report the size and time of the first peers' images of a multi-process snapshot"},
    {"snapshot-hold", NULL, "at a snapshot, before the first process freezes, say so on stderr and wait (10 s at most) for another process (tests)"},
    {"snapshot-exit-hold", NULL, "a process that ends (Linux worker): once its first thread is gone, say so on stderr and wait (10 s at most) until a snapshot has listed it (tests)"},
    {"snapshot-hold-ends", NULL, "the thread that takes in the ends of a worker's children on its own (Linux worker: the reaper) waits while a snapshot is under way, as macOS's relay does (tests)"},
    {NULL, NULL, NULL},
};

// Waits for the coordinator's wake and, given `exits` (a watch of Instance.task_exits), for a
// process of the instance to end too.
static void coord_wait_exits(Instance *inst, KernelWakeWatch *watch, KernelWakeWatch *exits,
                             KernelThreadBlocker *blocker, int64_t deadline_ns) {
    int64_t now = kernel_clock_monotonic_ns();
    int64_t cap = now + INT64_C(10000000); // 10ms max slice prevents any lost cross-process wakeup
    int64_t until = (deadline_ns < 0 || deadline_ns > cap) ? cap : deadline_ns;
    KernelWaiter waiter = {.blocker = blocker}, exit_waiter = {.blocker = blocker};
    kernel_blocker_reset(blocker);
    kernel_wake_arm(inst->wake, &inst->snapshot_coord->wake);
    if (exits) kernel_wake_arm(inst->wake, inst->task_exits);
    kernel_wq_add(&watch->queue, &waiter);
    if (exits) kernel_wq_add(&exits->queue, &exit_waiter);
    (void)kernel_blocker_wait_until(blocker, until);
    if (exits) kernel_wq_remove(&exits->queue, &exit_waiter);
    kernel_wq_remove(&watch->queue, &waiter);
}

static void coord_wait_step(Instance *inst, KernelWakeWatch *watch, KernelThreadBlocker *blocker, int64_t deadline_ns) {
    coord_wait_exits(inst, watch, NULL, blocker, deadline_ns);
}

static int host_pid_gone(pid_t pid) {
    if (pid <= 0) return 1;
    if (kill(pid, 0) < 0 && errno == ESRCH) return 1;
#ifdef __APPLE__
    int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PID, pid};
    struct kinfo_proc kp;
    size_t sz = sizeof(kp);
    if (sysctl(mib, 4, &kp, &sz, NULL, 0) != 0 || sz != sizeof(kp) || kp.kp_proc.p_stat == SZOMB)
        return 1;
#endif
    return 0;
}

static void coord_ring(Instance *inst) {
    if (!inst || !inst->wake || !inst->snapshot_coord) return;
    kernel_wake_notify(inst->wake, &inst->snapshot_coord->wake, GUEST_EVENT_IN);
}

// Where member `pid` is on its way out, as the leader sees it (kernel_ptable_ending): a host whose
// process table has not heard yet that the host process went (macOS's broker reaps it later, and
// sysctl reports it a zombie meanwhile) adds that.
static KernelPidEnding member_ending(Instance *inst, int32_t pid) {
    KernelPidRecord rec = {0};
    if (kernel_ptable_get(inst->processes, pid, &rec) || rec.kind != KERNEL_PID_PROCESS ||
        rec.state == KERNEL_PID_ZOMBIE)
        return KERNEL_PID_SETTLED;
    KernelPidEnding ending = kernel_ptable_ending(inst->processes, pid);
    // A record with no host process yet is a fork child its parent has not finished: it lives.
    if (ending == KERNEL_PID_LIVE && rec.host > 0 && host_pid_gone((pid_t)rec.host)) ending = KERNEL_PID_ENDING;
    return ending;
}

// While a member that is a child of `parent` has neither frozen nor settled, takes in the ends of
// `parent`'s children that the host knows and the table does not yet (kernel_ptable_collect), in
// the worker of `parent`: the one that takes them in (refactor/11-snapshot.md, "正在退出的成员等它
// 成为僵尸"). The leader waits for a member that ends to become a zombie, and macOS's workers take a
// child's end in on their relay, which the freeze holds back in every member (quiesce_relays):
// without this such a member stays ending, IDLE, ENDING or FREEZING as the end caught it, until the
// leader's deadline ("timed out waiting for peer processes to freeze ... st=5"). Not only a member
// already seen ending: whether its host process is gone is the host's to tell first.
static void collect_member_ends(Instance *inst, KernelSnapshotCoord *coord, int32_t parent) {
    if (!inst->processes) return;
    unsigned count = coord->member_count;
    if (count > SNAPSHOT_SESSION_LIMIT) count = SNAPSHOT_SESSION_LIMIT;
    for (unsigned i = 1; i < count; ++i) {
        uint32_t st = atomic_load_explicit(&coord->members[i].status, memory_order_acquire);
        if (st != SNAPSHOT_MEMBER_IDLE && st != SNAPSHOT_MEMBER_ENDING && st != SNAPSHOT_MEMBER_FREEZING) continue;
        KernelPidRecord rec = {0};
        if (kernel_ptable_get(inst->processes, coord->members[i].pid, &rec) || rec.parent != parent ||
            rec.state == KERNEL_PID_ZOMBIE)
            continue;
        kernel_ptable_collect(inst->processes);
        return;
    }
}

static int read_fd_into_buf(int fd, uint64_t size, SnapshotBuffer *out_buf) {
    if (size > (uint64_t)SIZE_MAX) return -LINUX_EFBIG;
    unsigned char *data = malloc(size ? (size_t)size : 1);
    if (!data) return -LINUX_ENOMEM;
    size_t done = 0;
    while (done < (size_t)size) {
        ssize_t n = pread(fd, data + done, (size_t)size - done, (off_t)done);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) {
            free(data);
            return -LINUX_EIO;
        }
        done += (size_t)n;
    }
    out_buf->data = data;
    out_buf->size = (size_t)size;
    out_buf->capacity = size ? (size_t)size : 1;
    return 0;
}

int posix_snapshot_collect_live_pids(Instance *inst, int32_t leader_pid, uint32_t pids[SNAPSHOT_SESSION_LIMIT],
                                     unsigned *count_out) {
    KernelProcessTable *table = inst->processes;
    int32_t listed[SNAPSHOT_SESSION_LIMIT + 1];
    int n = kernel_ptable_list(table, 0, 0, listed, SNAPSHOT_SESSION_LIMIT + 1);
    unsigned count = 0;
    pids[count++] = (uint32_t)leader_pid;
    for (int i = 0; i < n; ++i) {
        if (listed[i] == leader_pid) continue;
        KernelPidRecord rec;
        if (kernel_ptable_get(table, listed[i], &rec) || rec.state == KERNEL_PID_ZOMBIE) continue;
        if (count >= SNAPSHOT_SESSION_LIMIT) {
            *count_out = count;
            return -LINUX_ENOSPC;
        }
        pids[count++] = (uint32_t)listed[i];
    }
    *count_out = count;
    return 0;
}

void posix_snapshot_debug_exit_hold(Instance *inst, int32_t pid) {
    KernelSnapshotCoord *coord = inst ? inst->snapshot_coord : NULL;
    if (!debug_option("snapshot-exit-hold") || !coord || !inst->wake) return;
    static const char said[] = "vmia: snapshot-exit-hold: waiting for a snapshot\n";
    (void)!write(2, said, sizeof(said) - 1);
    KernelWakeWatch watch = {0};
    KernelThreadBlocker blocker;
    kernel_blocker_init(&blocker);
    kernel_wake_watch_call(inst->wake, &watch, &coord->wake);
    int64_t deadline = kernel_clock_monotonic_ns() + INT64_C(10000000000);
    for (;;) {
        int decided = 0;
        if (atomic_load_explicit(&coord->state, memory_order_acquire) != SNAPSHOT_COORD_IDLE) {
            unsigned count = coord->member_count;
            if (count > SNAPSHOT_SESSION_LIMIT) count = SNAPSHOT_SESSION_LIMIT;
            for (unsigned i = 1; i < count; ++i)
                if (coord->members[i].pid == pid &&
                    atomic_load_explicit(&coord->members[i].status, memory_order_acquire) != SNAPSHOT_MEMBER_IDLE)
                    decided = 1;
        }
        if (decided || kernel_clock_monotonic_ns() >= deadline) break;
        coord_wait_step(inst, &watch, &blocker, deadline);
    }
    kernel_wake_unwatch(inst->wake, &watch);
    kernel_blocker_destroy(&blocker);
}

void posix_snapshot_debug_hold_ends(Instance *inst) {
    KernelSnapshotCoord *coord = inst ? inst->snapshot_coord : NULL;
    if (!coord || !debug_option("snapshot-hold-ends")) return;
    while (atomic_load_explicit(&coord->state, memory_order_acquire) != SNAPSHOT_COORD_IDLE) posix_snapshot_sleep_1ms();
}

void posix_snapshot_debug_hold(Instance *inst, int32_t leader_pid) {
    if (!debug_option("snapshot-hold") || !inst || !inst->processes) return;
    static const char said[] = "vmia: snapshot-hold: waiting for another process\n";
    (void)!write(2, said, sizeof(said) - 1);
    int64_t deadline = kernel_clock_monotonic_ns() + INT64_C(10000000000);
    for (;;) {
        uint32_t pids[SNAPSHOT_SESSION_LIMIT];
        unsigned count = 0;
        if (posix_snapshot_collect_live_pids(inst, leader_pid, pids, &count) || count > 1) return;
        if (kernel_clock_monotonic_ns() >= deadline) return;
        posix_snapshot_sleep_1ms();
    }
}

int posix_snapshot_leader_freeze(Instance *inst, int same_cpu, const uint32_t *pids, unsigned count, char *err_msg,
                                 size_t err_cap) {
    KernelSnapshotCoord *coord = inst ? inst->snapshot_coord : NULL;
    if (!coord || !inst->wake) return -LINUX_ENOTSUP;

    KernelWakeWatch watch = {0}, exits = {0};
    KernelThreadBlocker blocker;
    kernel_blocker_init(&blocker);
    kernel_wake_watch_call(inst->wake, &watch, &coord->wake);
    // A member that is ending is waited for until it is a zombie: its end notifies Instance.task_exits.
    KernelWakeWatch *exits_watch = inst->task_exits ? &exits : NULL;
    if (exits_watch) kernel_wake_watch_call(inst->wake, exits_watch, inst->task_exits);

    coord->same_cpu = (uint32_t)same_cpu;
    coord->member_count = count;
    for (unsigned i = 0; i < count; ++i) {
        coord->members[i] = (KernelSnapshotCoordMember){
            .pid = (int32_t)pids[i],
            .role = i == 0 ? SNAPSHOT_SESSION_LEADER : SNAPSHOT_SESSION_PEER,
            .image_handle_id = -1,
        };
        atomic_store_explicit(&coord->members[i].status, i == 0 ? SNAPSHOT_MEMBER_FROZEN : SNAPSHOT_MEMBER_IDLE,
                              memory_order_relaxed);
    }
    atomic_store_explicit(&coord->state, SNAPSHOT_COORD_FREEZING, memory_order_release);
    atomic_fetch_add_explicit(&coord->epoch, 1, memory_order_acq_rel);
    coord_ring(inst);

    int error = 0;
    int64_t deadline = kernel_clock_monotonic_ns() + INT64_C(10000000000);
    for (;;) {
        int all_frozen = 1;
        for (unsigned i = 1; i < count; ++i) {
            uint32_t st = atomic_load_explicit(&coord->members[i].status, memory_order_acquire);
            if (st == SNAPSHOT_MEMBER_FAILED) {
                error = coord->members[i].error ? coord->members[i].error : -LINUX_EIO;
                snprintf(err_msg, err_cap, "%s",
                         coord->members[i].message[0] ? coord->members[i].message : "peer freeze failed");
                break;
            }
            // A member that has not frozen and is ending (refactor/11-snapshot.md, "成员是冻结之后的
            // 进程") is neither dropped as if it had ended nor a refusal: its end is a step to a
            // zombie, which the process table keeps and the snapshot saves with it, its parent's
            // wait to come included. It takes no part (ENDING), and is DONE once it is a zombie or
            // freed. One that took part and whose process then went is DONE as well.
            if ((st == SNAPSHOT_MEMBER_IDLE || st == SNAPSHOT_MEMBER_ENDING || st == SNAPSHOT_MEMBER_FREEZING) &&
                inst->processes) {
                KernelPidEnding ending = member_ending(inst, coord->members[i].pid);
                uint32_t next = ending == KERNEL_PID_SETTLED ? SNAPSHOT_MEMBER_DONE
                                : ending == KERNEL_PID_ENDING && st == SNAPSHOT_MEMBER_IDLE ? SNAPSHOT_MEMBER_ENDING
                                                                                             : st;
                if (next != st && atomic_compare_exchange_strong_explicit(&coord->members[i].status, &st, next,
                                                                          memory_order_acq_rel,
                                                                          memory_order_acquire)) {
                    st = next;
                    coord_ring(inst);
                }
            }
            if (st != SNAPSHOT_MEMBER_FROZEN && st != SNAPSHOT_MEMBER_DONE) all_frozen = 0;
        }
        if (error) break;
        if (all_frozen) {
            // Convergence rescan: catch any peer process that was forked in the microsecond
            // before FREEZING took effect and registered in inst->processes after our initial scan.
            unsigned added = 0;
            if (inst->processes) {
                uint32_t latest[SNAPSHOT_SESSION_LIMIT];
                unsigned latest_count = 0;
                if (posix_snapshot_collect_live_pids(inst, coord->members[0].pid, latest, &latest_count) == 0) {
                    for (unsigned j = 1; j < latest_count && count < SNAPSHOT_SESSION_LIMIT; ++j) {
                        int present = 0;
                        for (unsigned k = 0; k < count; ++k) {
                            if (coord->members[k].pid == (int32_t)latest[j]) { present = 1; break; }
                        }
                        if (present) continue;
                        coord->members[count] = (KernelSnapshotCoordMember){
                            .pid = (int32_t)latest[j],
                            .role = SNAPSHOT_SESSION_PEER,
                            .image_handle_id = -1,
                        };
                        atomic_store_explicit(&coord->members[count].status, SNAPSHOT_MEMBER_IDLE,
                                              memory_order_release);
                        ++count;
                        ++added;
                    }
                }
            }
            if (!added) break;
            coord->member_count = count;
            atomic_fetch_add_explicit(&coord->epoch, 1, memory_order_acq_rel);
            coord_ring(inst);
            continue;
        }
        if (kernel_clock_monotonic_ns() >= deadline) {
            error = -LINUX_ETIMEDOUT;
            unsigned frozen_n = 0;
            char stuck[128] = "";
            size_t slen = 0;
            for (unsigned i = 1; i < count; ++i) {
                uint32_t st = atomic_load_explicit(&coord->members[i].status, memory_order_acquire);
                if (st == SNAPSHOT_MEMBER_FROZEN || st == SNAPSHOT_MEMBER_DONE) ++frozen_n;
                else if (slen + 16 < sizeof(stuck)) {
                    slen += (size_t)snprintf(stuck + slen, sizeof(stuck) - slen, "%s%d(st=%u)",
                                             slen ? "," : "", (int)coord->members[i].pid, (unsigned)st);
                }
            }
            snprintf(err_msg, err_cap, "timed out waiting for peer processes to freeze (%u/%u frozen; stuck: %s)",
                     frozen_n, count > 0 ? count - 1 : 0, stuck);
            break;
        }
        // A child of the leader that ended becomes a zombie once the leader takes its end in.
        collect_member_ends(inst, coord, coord->members[0].pid);
        coord_wait_exits(inst, &watch, exits_watch, &blocker, deadline);
    }

    if (exits_watch) kernel_wake_unwatch(inst->wake, exits_watch);
    kernel_wake_unwatch(inst->wake, &watch);
    kernel_blocker_destroy(&blocker);
    return error;
}

int posix_snapshot_leader_capture(Instance *inst, char *err_msg, size_t err_cap) {
    KernelSnapshotCoord *coord = inst->snapshot_coord;
    const unsigned count = coord->member_count;
    KernelWakeWatch watch = {0};
    KernelThreadBlocker blocker;
    kernel_blocker_init(&blocker);
    kernel_wake_watch_call(inst->wake, &watch, &coord->wake);
    int error = 0;
    atomic_store_explicit(&coord->capture_active, 0, memory_order_release);
    atomic_store_explicit(&coord->state, SNAPSHOT_COORD_CAPTURING, memory_order_release);
    coord_ring(inst);
    const int64_t deadline = kernel_clock_monotonic_ns() + INT64_C(180000000000);
    for (;;) {
        int all_captured = 1;
        for (unsigned i = 1; i < count; ++i) {
            uint32_t st = atomic_load_explicit(&coord->members[i].status, memory_order_acquire);
            if (st == SNAPSHOT_MEMBER_FAILED) {
                error = coord->members[i].error ? coord->members[i].error : -LINUX_EIO;
                snprintf(err_msg, err_cap, "%s",
                         coord->members[i].message[0] ? coord->members[i].message : "peer capture failed");
                break;
            }
            if (st != SNAPSHOT_MEMBER_CAPTURED && st != SNAPSHOT_MEMBER_DONE) all_captured = 0;
        }
        if (error || all_captured) break;
        if (kernel_clock_monotonic_ns() >= deadline) {
            error = -LINUX_ETIMEDOUT;
            unsigned cap_n = 0;
            char stuck[128] = "";
            size_t slen = 0;
            for (unsigned i = 1; i < count; ++i) {
                uint32_t st = atomic_load_explicit(&coord->members[i].status, memory_order_acquire);
                if (st == SNAPSHOT_MEMBER_CAPTURED || st == SNAPSHOT_MEMBER_DONE) ++cap_n;
                else if (slen + 16 < sizeof(stuck)) {
                    slen += (size_t)snprintf(stuck + slen, sizeof(stuck) - slen, "%s%d(st=%u)",
                                             slen ? "," : "", (int)coord->members[i].pid, (unsigned)st);
                }
            }
            snprintf(err_msg, err_cap, "timed out waiting for peer snapshot capture (%u/%u captured; stuck: %s)",
                     cap_n, count > 0 ? count - 1 : 0, stuck);
            break;
        }
        coord_wait_step(inst, &watch, &blocker, deadline);
    }
    if (!error) {
        unsigned out_n = 1;
        for (unsigned i = 1; i < count; ++i) {
            if (atomic_load_explicit(&coord->members[i].status, memory_order_acquire) == SNAPSHOT_MEMBER_CAPTURED) {
                if (out_n != i) coord->members[out_n] = coord->members[i];
                ++out_n;
            }
        }
        coord->member_count = out_n;
    }

    kernel_wake_unwatch(inst->wake, &watch);
    kernel_blocker_destroy(&blocker);
    return error;
}

int posix_snapshot_leader_fetch_peer(Instance *inst, unsigned member_index, SnapshotBuffer *out_buf, char *err_msg,
                                     size_t err_cap) {
    KernelSnapshotCoord *coord = inst ? inst->snapshot_coord : NULL;
    if (!coord || member_index >= SNAPSHOT_SESSION_LIMIT) return -LINUX_EINVAL;
    KernelSnapshotCoordMember *m = &coord->members[member_index];
    if (!inst->fetch_handle || m->image_handle_id < 0) {
        snprintf(err_msg, err_cap, "peer process %d did not publish its snapshot image", (int)m->pid);
        return -LINUX_EIO;
    }
    int64_t fd64 = -1;
    int err = inst->fetch_handle(inst, m->image_handle_id, 1, &fd64);
    m->image_handle_id = -1;
    if (err || fd64 < 0) {
        snprintf(err_msg, err_cap, "cannot fetch snapshot of pid %d", (int)m->pid);
        return err ? err : -LINUX_EIO;
    }
    err = read_fd_into_buf((int)fd64, m->image_size, out_buf);
    close((int)fd64);
    if (err) snprintf(err_msg, err_cap, "cannot read snapshot of pid %d", (int)m->pid);
    return err;
}

void posix_snapshot_leader_commit(Instance *inst) {
    KernelSnapshotCoord *coord = inst ? inst->snapshot_coord : NULL;
    if (!coord) return;
    atomic_store_explicit(&coord->state, SNAPSHOT_COORD_COMMIT, memory_order_release);
    coord_ring(inst);
}

void posix_snapshot_leader_abort(Instance *inst, unsigned count) {
    KernelSnapshotCoord *coord = inst ? inst->snapshot_coord : NULL;
    if (!coord || !inst->wake) return;
    if (count > SNAPSHOT_SESSION_LIMIT) count = SNAPSHOT_SESSION_LIMIT;

    KernelWakeWatch watch = {0};
    KernelThreadBlocker blocker;
    kernel_blocker_init(&blocker);
    kernel_wake_watch_call(inst->wake, &watch, &coord->wake);

    atomic_store_explicit(&coord->state, SNAPSHOT_COORD_ABORT, memory_order_release);
    coord_ring(inst);
    int64_t deadline = kernel_clock_monotonic_ns() + INT64_C(2000000000);
    while (kernel_clock_monotonic_ns() < deadline) {
        int all_done = 1;
        for (unsigned i = 1; i < count; ++i) {
            uint32_t st = atomic_load_explicit(&coord->members[i].status, memory_order_acquire);
            if (st != SNAPSHOT_MEMBER_DONE && st != SNAPSHOT_MEMBER_IDLE && st != SNAPSHOT_MEMBER_ENDING) all_done = 0;
        }
        if (all_done) break;
        coord_wait_step(inst, &watch, &blocker, deadline);
    }
    for (unsigned i = 1; i < count; ++i) {
        if (coord->members[i].image_handle_id >= 0 && inst->release_handle)
            (void)inst->release_handle(inst, coord->members[i].image_handle_id);
        coord->members[i].image_handle_id = -1;
    }
    atomic_store_explicit(&coord->state, SNAPSHOT_COORD_IDLE, memory_order_release);
    coord->member_count = 0;

    kernel_wake_unwatch(inst->wake, &watch);
    kernel_blocker_destroy(&blocker);
}

typedef struct {
    FILE *file;
    uint64_t bytes;
} PeerTmpStream;

static int peer_tmp_emit(void *opaque, const void *data, size_t size) {
    PeerTmpStream *s = opaque;
    if (!size) return 0;
    if (fwrite(data, 1, size, s->file) != size) return -LINUX_EIO;
    s->bytes += size;
    return 0;
}

// The stream a peer's image is written to, for the broker: a host memory object (core/host_memory.h),
// as the guest's tmpfs files are. That is a memfd on Linux, and on macOS an unlinked
// /tmp/vmia-tmpfs.* file, the one place the worker's Seatbelt profile lets it make a file
// (host/darwin/sandbox.c). Not tmpfile(): on macOS it makes /tmp/tmp.*, which that profile denies
// (EPERM). NULL, with errno set, when there is none.
static FILE *peer_stream(void) {
    int64_t handle;
    // A failure leaves the host's errno (memfd_create's or mkstemp's) as it was.
    if (host_memory_create(0, &handle)) return NULL;
    FILE *stream = fdopen((int)handle, "w+b");
    if (!stream) {
        int error = errno;
        close((int)handle);
        errno = error;
    }
    return stream;
}

static void peer_capture_acquire(KernelSnapshotCoord *coord) {
#ifdef __ANDROID__
    const uint32_t max_parallel = 2;
#else
    const uint32_t max_parallel = 8;
#endif
    for (;;) {
        uint32_t cur = atomic_load_explicit(&coord->capture_active, memory_order_acquire);
        if (cur < max_parallel) {
            if (atomic_compare_exchange_weak_explicit(&coord->capture_active, &cur, cur + 1,
                                                      memory_order_acq_rel, memory_order_relaxed))
                return;
            continue;
        }
        if (atomic_load_explicit(&coord->state, memory_order_acquire) != SNAPSHOT_COORD_CAPTURING) return;
        usleep(2000);
    }
}

static void peer_capture_release(KernelSnapshotCoord *coord) {
    atomic_fetch_sub_explicit(&coord->capture_active, 1, memory_order_acq_rel);
}

static void peer_participate(KernelProcess *proc, Instance *inst, KernelSnapshotCoord *coord, KernelWakeWatch *watch,
                             KernelThreadBlocker *blocker, unsigned slot, const PosixSnapshotPeerOps *ops,
                             void *opaque) {
    KernelSnapshotCoordMember *me = &coord->members[slot];
    KernelTask control = {.process = proc};
    kernel_current = &control;
    atomic_store_explicit(&me->status, SNAPSHOT_MEMBER_FREEZING, memory_order_release);
    if (ops->before_freeze) ops->before_freeze(opaque, proc);
    kernel_snapshot_freeze(&control);
    if (ops->after_freeze) ops->after_freeze(opaque, proc);
    atomic_store_explicit(&me->status, SNAPSHOT_MEMBER_FROZEN, memory_order_release);
    coord_ring(inst);

    // Wait for leader to advance to CAPTURING or ABORT. A member that is a child of this process and
    // ended meanwhile becomes a zombie once this worker takes its end in.
    uint32_t st = atomic_load_explicit(&coord->state, memory_order_acquire);
    while (st == SNAPSHOT_COORD_FREEZING) {
        collect_member_ends(inst, coord, proc->pid);
        coord_wait_step(inst, watch, blocker, -1);
        st = atomic_load_explicit(&coord->state, memory_order_acquire);
    }
    if (st != SNAPSHOT_COORD_CAPTURING) {
        kernel_snapshot_resume(&control);
        if (ops->after_resume) ops->after_resume(opaque, proc);
        kernel_current = NULL;
        atomic_store_explicit(&me->status, SNAPSHOT_MEMBER_DONE, memory_order_release);
        coord_ring(inst);
        return;
    }

    // Prepare host-specific snapshot view while all guest threads are frozen.
    KernelSnapshotSave save = {.same_cpu_only = (int)coord->same_cpu};
    MmSpace memory = {0};
    const char *why = ops->prepare(opaque, &save, &memory);
    if (why) {
        snprintf(me->message, sizeof(me->message), "%s", why);
        me->error = -LINUX_ENOTSUP;
        atomic_store_explicit(&me->status, SNAPSHOT_MEMBER_FAILED, memory_order_release);
        coord_ring(inst);
    } else {
        save.session_member = SNAPSHOT_SESSION_PEER;
        // Stream peer snapshot directly into an unnamed file (bounded concurrency to avoid
        // 70-process RAM/SSD thrashing) and hand its fd to the broker.
        peer_capture_acquire(coord);
        int err = 0;
        uint64_t img_size = 0;
        int64_t hold_id = -1;
        if (atomic_load_explicit(&coord->state, memory_order_acquire) != SNAPSHOT_COORD_CAPTURING) {
            err = -LINUX_EINTR;
        } else {
            FILE *tmp = peer_stream();
            if (!tmp) {
                snprintf(save.message, sizeof(save.message), "cannot open peer snapshot stream: %s", strerror(errno));
                err = -LINUX_EIO;
            } else {
                PeerTmpStream stream = {.file = tmp, .bytes = 0};
                SnapshotWriter writer;
                snapshot_writer_init(&writer, peer_tmp_emit, &stream);
                int64_t t0 = kernel_clock_monotonic_ns();
                err = kernel_snapshot_capture(&control, &save, &writer);
                int64_t dt_ms = (kernel_clock_monotonic_ns() - t0) / 1000000LL;
                if (slot <= 4 && debug_option("snapshot-profile")) {
                    fprintf(stderr, "vmia-snap-prof: slot=%u pid=%d err=%d bytes=%llu ms=%lld regions=%zu cache_backings=%u\n",
                            slot, (int)proc->pid, err, (unsigned long long)stream.bytes, (long long)dt_ms,
                            save.memory && save.memory->memory ? save.memory->memory->region_count : 0,
                            kernel_darwin_state(proc) ? kernel_darwin_state(proc)->cache_backing_count : 0);
                }
                snapshot_writer_release(&writer);
                if (!err && fflush(tmp)) err = -LINUX_EIO;
                img_size = stream.bytes;
                if (!err && (!inst->hold_handle || (err = inst->hold_handle(inst, fileno(tmp), &hold_id)) != 0)) {
                    if (!err) err = -LINUX_ENOTSUP;
                }
                (void)fclose(tmp);
            }
        }
        peer_capture_release(coord);

        if (err) {
            me->error = err;
            if (!save.message[0]) snprintf(save.message, sizeof(save.message), "peer capture failed (%d)", err);
            // The member's message is shorter than the save's: the reason is cut, not lost.
            snprintf(me->message, sizeof(me->message), "%.*s", (int)sizeof(me->message) - 1,
                     save.message);
            atomic_store_explicit(&me->status, SNAPSHOT_MEMBER_FAILED, memory_order_release);
            coord_ring(inst);
        } else {
            me->image_handle_id = hold_id;
            me->image_size = img_size;
            atomic_store_explicit(&me->status, SNAPSHOT_MEMBER_CAPTURED, memory_order_release);
            coord_ring(inst);
        }
    }

    // Wait for leader's COMMIT or ABORT decision.
    st = atomic_load_explicit(&coord->state, memory_order_acquire);
    while (st == SNAPSHOT_COORD_CAPTURING) {
        coord_wait_step(inst, watch, blocker, -1);
        st = atomic_load_explicit(&coord->state, memory_order_acquire);
    }
    if (st == SNAPSHOT_COORD_COMMIT) {
        if (ops->on_commit) ops->on_commit(opaque);
        _exit(0);
    }

    kernel_snapshot_resume(&control);
    if (ops->after_resume) ops->after_resume(opaque, proc);
    kernel_current = NULL;
    atomic_store_explicit(&me->status, SNAPSHOT_MEMBER_DONE, memory_order_release);
    coord_ring(inst);
}

// Sleeps until the epoch moves on from `seen` (a freeze begins or takes more members in), as the wake protocol has it (core/event/wake.h):
// subscribe, arm, then look, so that a ring between the look and the sleep is not lost. Not a slice
// of coord_wait_step's: the epoch is all it waits for, and nothing of the host's (a host process
// gone) is polled meanwhile, so an idle process's thread sleeps until a snapshot is asked for, not
// a hundred times a second for good, in every process of the instance. A process with no doorbell
// (kernel_wake_arm: none free, or not in the process table yet) is rung by nobody, and looks again
// every 10 ms as coord_wait_step does.
static void idle_wait(Instance *inst, KernelWakeWatch *watch, KernelThreadBlocker *blocker, uint32_t seen) {
    KernelSnapshotCoord *coord = inst->snapshot_coord;
    KernelWaiter waiter = {.blocker = blocker};
    kernel_blocker_reset(blocker);
    kernel_wq_add(&watch->queue, &waiter);
    int armed = kernel_wake_arm(inst->wake, &coord->wake);
    if (atomic_load_explicit(&coord->epoch, memory_order_acquire) == seen)
        (void)kernel_blocker_wait_until(blocker, armed ? -1 : kernel_clock_monotonic_ns() + INT64_C(10000000));
    kernel_wq_remove(&watch->queue, &waiter);
}

void posix_snapshot_peer_serve(KernelProcess *process, const PosixSnapshotPeerOps *ops, void *opaque) {
    Instance *inst = process ? process->instance : NULL;
    KernelSnapshotCoord *coord = inst ? inst->snapshot_coord : NULL;
    if (!inst || !coord || !ops || !ops->prepare) return;

    KernelWakeWatch watch = {0};
    KernelThreadBlocker blocker;
    kernel_blocker_init(&blocker);
    kernel_wake_watch_call(inst->wake, &watch, &coord->wake);

    uint32_t seen_epoch = atomic_load_explicit(&coord->epoch, memory_order_acquire);
    // A process that starts to serve while a freeze is under way joins it, if the leader listed it:
    // a fork child the leader found in the process table before this thread ran (a fork that was
    // past posix_snapshot_freeze_gate when the freeze began), whose epoch is the one read above.
    // Nothing else answers for it, and the leader would wait for it until its deadline ("timed out
    // waiting for peer processes to freeze ... st=0").
    int started_freezing = 1;
    for (;;) {
        uint32_t ep = atomic_load_explicit(&coord->epoch, memory_order_acquire);
        uint32_t st = atomic_load_explicit(&coord->state, memory_order_acquire);
        if ((ep != seen_epoch || started_freezing) && st == SNAPSHOT_COORD_FREEZING) {
            seen_epoch = ep;
            started_freezing = 0;
            int32_t my_pid = process->pid;
            unsigned count = coord->member_count;
            if (count > SNAPSHOT_SESSION_LIMIT) count = SNAPSHOT_SESSION_LIMIT;
            for (unsigned i = 1; i < count; ++i) {
                if (coord->members[i].pid == my_pid) {
                    // A process that is ending takes no part: what of it is left is its zombie, which
                    // the leader waits for (posix_snapshot_leader_prepare).
                    if (atomic_load_explicit(&coord->members[i].status, memory_order_acquire) == SNAPSHOT_MEMBER_IDLE &&
                        (!inst->processes || kernel_ptable_ending(inst->processes, my_pid) == KERNEL_PID_LIVE))
                        peer_participate(process, inst, coord, &watch, &blocker, i, ops, opaque);
                    break;
                }
            }
            continue;
        }
        started_freezing = 0;
        idle_wait(inst, &watch, &blocker, ep);
    }
}

int posix_snapshot_restore_member_barrier(Instance *inst, KernelSnapshotRestore *restore, unsigned member_idx,
                                          unsigned member_count, int restore_error,
                                          int (*on_leader_ready)(void *opaque, KernelSnapshotRestore *restore), void *opaque) {
    KernelSnapshotCoord *coord = inst ? inst->snapshot_coord : NULL;
    if (!coord) return restore_error ? restore_error : -LINUX_EINVAL;
    if (restore_error) {
        snapshot_coord_restore_signal_fail(coord, member_idx);
        return restore_error;
    }
    if (inst->channels && restore->process)
        kernel_channels_rebind_host(inst->channels, restore->process->pid, getpid());
    if (inst->processes && restore->process)
        (void)kernel_ptable_set_host(inst->processes, restore->process->pid, getpid(), 0);
    if (member_idx == 0) {
        if (snapshot_coord_restore_leader_wait(coord, member_count, 60000, posix_snapshot_sleep_1ms) != 0) {
            snprintf(restore->message, sizeof(restore->message), "a peer member failed to restore");
            return -LINUX_EIO;
        }
        // Every member has restored its clock: all take the session's (core/task/clock.h).
        kernel_clock_join(inst->clock);
        kernel_snapshot_finish_session_tmpfs(restore->files);
        if (inst->release_handle) {
            for (unsigned i = 1; i <= SNAPSHOT_SESSION_OBJECT_LIMIT; ++i) {
                if (coord->shared_files[i].kind == SNAPSHOT_SHARED_HANDLE) {
                    (void)inst->release_handle(inst, coord->shared_files[i].handle_id);
                    coord->shared_files[i].kind = SNAPSHOT_SHARED_NONE;
                    coord->shared_files[i].handle_id = -1;
                }
            }
        }
        if (restore->personality && restore->memory) restore->personality->restored(inst, restore->memory->memory);
        kernel_snapshot_restore_release(restore);
        int error = on_leader_ready ? on_leader_ready(opaque, restore) : 0;
        if (error) {
            atomic_store_explicit(&coord->restore_go, 2, memory_order_release);
            return error;
        }
        snapshot_coord_restore_leader_go(coord);
        return 0;
    }
    if (snapshot_coord_restore_peer_wait(coord, 60000, posix_snapshot_sleep_1ms) != 0) {
        snprintf(restore->message, sizeof(restore->message), "session restore aborted");
        return -LINUX_EIO;
    }
    kernel_clock_join(inst->clock);
    return 0;
}

int posix_snapshot_freeze_gate(KernelTask *task) {
    Instance *inst = task && task->process ? task->process->instance : NULL;
    KernelSnapshotCoord *coord = inst ? inst->snapshot_coord : NULL;
    if (!coord) return 0;
    while (atomic_load_explicit(&coord->state, memory_order_acquire) != SNAPSHOT_COORD_IDLE) {
        if (atomic_load_explicit(&task->process->freezing, memory_order_acquire))
            return -LINUX_ERESTARTNOINTR;
        kernel_block_begin_current();
        usleep(1000);
        kernel_block_end_current();
        if (atomic_load_explicit(&task->process->freezing, memory_order_acquire))
            return -LINUX_ERESTARTNOINTR;
    }
    return 0;
}
