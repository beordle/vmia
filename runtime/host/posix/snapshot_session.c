#include "host/posix/snapshot_session.h"

#include <errno.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "core/event/waiter.h"
#include "core/event/wake.h"
#include "core/instance/process_table.h"
#include "core/linux_errno.h"
#include "core/task/clock.h"
#include "core/task/task.h"
#include "host/posix/snapshot_lazy.h"

static void coord_wait_step(Instance *inst, KernelWakeWatch *watch, KernelThreadBlocker *blocker, int64_t deadline_ns) {
    int64_t now = kernel_clock_monotonic_ns();
    int64_t cap = now + INT64_C(10000000); // 10ms max slice prevents any lost cross-process wakeup
    int64_t until = (deadline_ns < 0 || deadline_ns > cap) ? cap : deadline_ns;
    KernelWaiter waiter = {.blocker = blocker};
    kernel_blocker_reset(blocker);
    kernel_wake_arm(inst->wake, &inst->snapshot_coord->wake);
    kernel_wq_add(&watch->queue, &waiter);
    (void)kernel_blocker_wait_until(blocker, until);
    kernel_wq_remove(&watch->queue, &waiter);
}

static void coord_ring(Instance *inst) {
    if (!inst || !inst->wake || !inst->snapshot_coord) return;
    kernel_wake_notify(inst->wake, &inst->snapshot_coord->wake, GUEST_EVENT_IN);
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

int posix_snapshot_leader_prepare(Instance *inst, int same_cpu, const uint32_t *pids, unsigned count, char *err_msg,
                                  size_t err_cap) {
    KernelSnapshotCoord *coord = inst ? inst->snapshot_coord : NULL;
    if (!coord || !inst->wake) return -LINUX_ENOTSUP;

    KernelWakeWatch watch = {0};
    KernelThreadBlocker blocker;
    kernel_blocker_init(&blocker);
    kernel_wake_watch(inst->wake, &watch, &coord->wake);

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
    // Phase 1: wait for all peer workers to freeze their guest threads.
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
            if (st != SNAPSHOT_MEMBER_FROZEN) all_frozen = 0;
        }
        if (error || all_frozen) break;
        if (kernel_clock_monotonic_ns() >= deadline) {
            error = -LINUX_ETIMEDOUT;
            snprintf(err_msg, err_cap, "timed out waiting for peer processes to freeze");
            break;
        }
        coord_wait_step(inst, &watch, &blocker, deadline);
    }

    // Phase 2: ask all frozen peers to capture their member snapshot into a broker-held fd.
    if (!error) {
        atomic_store_explicit(&coord->state, SNAPSHOT_COORD_CAPTURING, memory_order_release);
        coord_ring(inst);
        deadline = kernel_clock_monotonic_ns() + INT64_C(30000000000);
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
                if (st != SNAPSHOT_MEMBER_CAPTURED) all_captured = 0;
            }
            if (error || all_captured) break;
            if (kernel_clock_monotonic_ns() >= deadline) {
                error = -LINUX_ETIMEDOUT;
                snprintf(err_msg, err_cap, "timed out waiting for peer snapshot capture");
                break;
            }
            coord_wait_step(inst, &watch, &blocker, deadline);
        }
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
    kernel_wake_watch(inst->wake, &watch, &coord->wake);

    atomic_store_explicit(&coord->state, SNAPSHOT_COORD_ABORT, memory_order_release);
    coord_ring(inst);
    int64_t deadline = kernel_clock_monotonic_ns() + INT64_C(2000000000);
    while (kernel_clock_monotonic_ns() < deadline) {
        int all_done = 1;
        for (unsigned i = 1; i < count; ++i) {
            uint32_t st = atomic_load_explicit(&coord->members[i].status, memory_order_acquire);
            if (st != SNAPSHOT_MEMBER_DONE && st != SNAPSHOT_MEMBER_IDLE) all_done = 0;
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

static void peer_participate(KernelProcess *proc, Instance *inst, KernelSnapshotCoord *coord, KernelWakeWatch *watch,
                             KernelThreadBlocker *blocker, unsigned slot, const PosixSnapshotPeerOps *ops,
                             void *opaque) {
    KernelSnapshotCoordMember *me = &coord->members[slot];
    KernelTask control = {.process = proc};
    kernel_current = &control;
    kernel_snapshot_freeze(&control);
    if (ops->after_freeze) ops->after_freeze(opaque, proc);
    atomic_store_explicit(&me->status, SNAPSHOT_MEMBER_FROZEN, memory_order_release);
    coord_ring(inst);

    // Wait for leader to advance to CAPTURING or ABORT.
    uint32_t st = atomic_load_explicit(&coord->state, memory_order_acquire);
    while (st == SNAPSHOT_COORD_FREEZING) {
        coord_wait_step(inst, watch, blocker, -1);
        st = atomic_load_explicit(&coord->state, memory_order_acquire);
    }
    if (st != SNAPSHOT_COORD_CAPTURING) {
        kernel_snapshot_resume(&control);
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
        // Capture peer snapshot into an unlinked tmpfile and hand its fd to the broker.
        SnapshotBuffer buf = {0};
        SnapshotWriter writer;
        snapshot_writer_init(&writer, snapshot_collect, &buf);
        int err = kernel_snapshot_capture(&control, &save, &writer);
        snapshot_writer_release(&writer);

        FILE *tmp = err ? NULL : tmpfile();
        if (!err && !tmp) err = -LINUX_ENOMEM;
        if (!err && buf.size && fwrite(buf.data, 1, buf.size, tmp) != buf.size) err = -LINUX_EIO;
        if (!err && fflush(tmp)) err = -LINUX_EIO;
        int64_t hold_id = -1;
        if (!err && (!inst->hold_handle || (err = inst->hold_handle(inst, fileno(tmp), &hold_id)) != 0)) {
            if (!err) err = -LINUX_ENOTSUP;
        }
        if (tmp) fclose(tmp);
        uint64_t img_size = buf.size;
        free(buf.data);

        if (err) {
            me->error = err;
            // The member's message is shorter than the save's: the reason is cut, not lost.
            snprintf(me->message, sizeof(me->message), "%.*s", (int)sizeof(me->message) - 1,
                     save.message[0] ? save.message : "peer capture failed");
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
    kernel_current = NULL;
    atomic_store_explicit(&me->status, SNAPSHOT_MEMBER_DONE, memory_order_release);
    coord_ring(inst);
}

void posix_snapshot_peer_serve(KernelProcess *process, const PosixSnapshotPeerOps *ops, void *opaque) {
    Instance *inst = process ? process->instance : NULL;
    KernelSnapshotCoord *coord = inst ? inst->snapshot_coord : NULL;
    if (!inst || !coord || !ops || !ops->prepare) return;

    KernelWakeWatch watch = {0};
    KernelThreadBlocker blocker;
    kernel_blocker_init(&blocker);
    kernel_wake_watch(inst->wake, &watch, &coord->wake);

    uint32_t seen_epoch = atomic_load_explicit(&coord->epoch, memory_order_acquire);
    for (;;) {
        uint32_t ep = atomic_load_explicit(&coord->epoch, memory_order_acquire);
        uint32_t st = atomic_load_explicit(&coord->state, memory_order_acquire);
        if (ep != seen_epoch && st == SNAPSHOT_COORD_FREEZING) {
            seen_epoch = ep;
            int32_t my_pid = process->pid;
            unsigned count = coord->member_count;
            if (count > SNAPSHOT_SESSION_LIMIT) count = SNAPSHOT_SESSION_LIMIT;
            for (unsigned i = 1; i < count; ++i) {
                if (coord->members[i].pid == my_pid) {
                    peer_participate(process, inst, coord, &watch, &blocker, i, ops, opaque);
                    break;
                }
            }
            continue;
        }
        coord_wait_step(inst, &watch, &blocker, -1);
    }
}

int posix_snapshot_restore_member_barrier(Instance *inst, KernelSnapshotRestore *restore, unsigned member_idx,
                                          unsigned member_count, int restore_error,
                                          void (*on_leader_ready)(void *opaque), void *opaque) {
    KernelSnapshotCoord *coord = inst ? inst->snapshot_coord : NULL;
    if (!coord) return restore_error ? restore_error : -LINUX_EINVAL;
    if (restore_error) {
        snapshot_coord_restore_signal_fail(coord, member_idx);
        return restore_error;
    }
    if (member_idx == 0) {
        if (snapshot_coord_restore_leader_wait(coord, member_count, 15000, posix_snapshot_sleep_1ms) != 0) {
            snprintf(restore->message, sizeof(restore->message), "a peer member failed to restore");
            return -LINUX_EIO;
        }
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
        kernel_snapshot_restore_release(restore);
        if (on_leader_ready) on_leader_ready(opaque);
        snapshot_coord_restore_leader_go(coord);
        return 0;
    }
    (void)kernel_ptable_set_host(inst->processes, restore->process->pid, getpid(), 0);
    if (snapshot_coord_restore_peer_wait(coord, 15000, posix_snapshot_sleep_1ms) != 0) {
        snprintf(restore->message, sizeof(restore->message), "session restore aborted");
        return -LINUX_EIO;
    }
    return 0;
}
