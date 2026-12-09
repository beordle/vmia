#include "snapshot_gate.h"

#include "checkpoint_channel.h"
#include "darwin_guest.h"
#include "host_abilities.h"
#include "process.h"
#include "host/posix/errno_map.h"
#include "host/posix/host_file.h"
#include "core/event/shared_pipe.h"
#include "core/event/waiter.h"
#include "core/event/wake.h"
#include "core/fs/tmpfs.h"
#include "core/instance/instance.h"
#include "core/instance/process_table.h"
#include "core/snapshot/session_coord.h"
#include "core/task/clock.h"
#include "core/task/inprocess.h"
#include "core/task/task.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static const DarwinSnapshotEngine *gate_engine; // set once the gate is served
static int gate_is_leader;                      // 1 in the leader worker, 0 in forked/restored peers

static int write_image(void *opaque, const void *data, size_t size) {
    (void)opaque;
    const unsigned char *p = data;
    while (size) {
        size_t chunk = size > (1u << 20) ? (1u << 20) : size;
        uint32_t count = (uint32_t)chunk;
        int error = checkpoint_channel_send(WORKER_CHECKPOINT_FD, &count, sizeof(count));
        if (!error) error = checkpoint_channel_send(WORKER_CHECKPOINT_FD, p, chunk);
        if (error) return -linux_errno_from_posix(error);
        p += chunk;
        size -= chunk;
    }
    return 0;
}

static uint64_t darwin_description_key(const GuestFdResource *file) {
    return posix_snapshot_description_key(file);
}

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
    kernel_wake_notify(inst->wake, &inst->snapshot_coord->wake, GUEST_EVENT_IN);
}

// vmia's answer once the image is whole: CHECKPOINT_COMMIT (the snapshot is published and the guest
// ends), CHECKPOINT_ABORT (the guest goes on), or 0 when the gate broke.
static char published(void) {
    const char ready = CHECKPOINT_READY;
    ssize_t count;
    do { count = send(WORKER_CHECKPOINT_CONTROL_FD, &ready, 1, MSG_NOSIGNAL); } while (count < 0 && errno == EINTR);
    if (count != 1) return 0;
    char reply;
    // A save request can arrive again while vmia publishes the first image.
    do { count = read(WORKER_CHECKPOINT_CONTROL_FD, &reply, 1); }
    while ((count < 0 && errno == EINTR) ||
           (count == 1 && (reply == CHECKPOINT_SAVE || reply == CHECKPOINT_SAVE_SAME_CPU)));
    return count == 1 && (reply == CHECKPOINT_COMMIT || reply == CHECKPOINT_ABORT) ? reply : 0;
}

// No snapshot: the stream ends with CHECKPOINT_STREAM_CANCEL and why, for the client.
static void refuse(const char *why) {
    const uint32_t cancel = CHECKPOINT_STREAM_CANCEL;
    uint32_t length = (uint32_t)strnlen(why, CHECKPOINT_REASON_MAX);
    if (!checkpoint_channel_send(WORKER_CHECKPOINT_FD, &cancel, sizeof(cancel)) &&
        !checkpoint_channel_send(WORKER_CHECKPOINT_FD, &length, sizeof(length)))
        (void)checkpoint_channel_send(WORKER_CHECKPOINT_FD, why, length);
}

// Collects all live guest process PIDs in the instance, with `leader_pid` at index 0.
static int collect_live_pids(Instance *inst, int32_t leader_pid, uint32_t pids[SNAPSHOT_SESSION_LIMIT],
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

typedef struct {
    Instance *inst;
    KernelTask *control;
    KernelSnapshotSave *leader_save;
    KernelSnapshotCoord *coord;
    int multi;
} DarwinSessionSaveCtx;

static int read_fd_into_buf(int fd, uint64_t size, SnapshotBuffer *out_buf) {
    if (size > SIZE_MAX) return -LINUX_EFBIG;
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

static int darwin_capture_member_cb(void *host, unsigned index, uint32_t pid, SnapshotMemberRole role,
                                    SnapshotBuffer *out_buf, char *err_msg, size_t err_cap) {
    (void)pid;
    DarwinSessionSaveCtx *ctx = host;
    if (index == 0) {
        ctx->leader_save->session_member = role;
        ctx->leader_save->description_key = role == SNAPSHOT_STANDALONE ? NULL : darwin_description_key;
        SnapshotWriter writer;
        snapshot_writer_init(&writer, snapshot_collect, out_buf);
        int err = kernel_snapshot_capture(ctx->control, ctx->leader_save, &writer);
        snapshot_writer_release(&writer);
        if (err) {
            snprintf(err_msg, err_cap, "%s",
                     ctx->leader_save->message[0] ? ctx->leader_save->message : "leader capture failed");
            free(out_buf->data);
            *out_buf = (SnapshotBuffer){0};
        }
        return err;
    }
    KernelSnapshotCoordMember *m = &ctx->coord->members[index];
    int64_t fd64 = -1;
    int err = ctx->inst->fetch_handle(ctx->inst, m->image_handle_id, 1, &fd64);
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

static void abort_peers(Instance *inst, KernelSnapshotCoord *coord, KernelWakeWatch *watch,
                        KernelThreadBlocker *blocker, unsigned count) {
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
        coord_wait_step(inst, watch, blocker, deadline);
    }
    for (unsigned i = 1; i < count; ++i) {
        if (coord->members[i].image_handle_id >= 0 && inst->release_handle)
            (void)inst->release_handle(inst, coord->members[i].image_handle_id);
        coord->members[i].image_handle_id = -1;
    }
    atomic_store_explicit(&coord->state, SNAPSHOT_COORD_IDLE, memory_order_release);
}

static void take(int same_cpu) {
    KernelSnapshotSave save = {.same_cpu_only = same_cpu};
    darwin_guest_checkpoint_save(&save);
    MmSpace memory;
    const char *why = gate_engine->prepare(&save, &memory);
    if (why) {
        refuse(why);
        return;
    }
    save.memory = &memory;
    Instance *inst = save.process->instance;
    KernelSnapshotCoord *coord = inst ? inst->snapshot_coord : NULL;

    // When running multiple guest processes in-process (--debug window without window-fork=host),
    // freeze and capture all live in-process guests directly via kernel_snapshot_session_save().
    if (gate_engine->inprocess && gate_engine->prepare_process) {
        KernelProcess *inprocs[SNAPSHOT_SESSION_LIMIT] = {0};
        KernelTask ctrls[SNAPSHOT_SESSION_LIMIT] = {0};
        uint32_t inproc_pids[SNAPSHOT_SESSION_LIMIT] = {0};
        unsigned inproc_count = 1;
        inprocs[0] = save.process;
        ctrls[0] = (KernelTask){.process = save.process};
        inproc_pids[0] = (uint32_t)save.process->pid;
        for (KernelProcess *kp = gate_engine->inprocess->set.first; kp; kp = kp->set_next) {
            if (kp == save.process || !kp->tasks) continue;
            if (inproc_count >= SNAPSHOT_SESSION_LIMIT) {
                refuse("the instance has more than 16 live processes");
                return;
            }
            inprocs[inproc_count] = kp;
            ctrls[inproc_count] = (KernelTask){.process = kp};
            inproc_pids[inproc_count++] = (uint32_t)kp->pid;
        }
        for (unsigned i = 0; i < inproc_count; ++i) {
            kernel_current = &ctrls[i];
            kernel_snapshot_freeze(&ctrls[i]);
        }
        kernel_current = &ctrls[0];
        struct {
            KernelProcess **procs;
            KernelTask *ctrls;
            unsigned count;
            int same_cpu;
        } ictx = {.procs = inprocs, .ctrls = ctrls, .count = inproc_count, .same_cpu = same_cpu};
        char err_msg[256] = {0};
        SnapshotBuffer bufs[SNAPSHOT_SESSION_LIMIT] = {0};
        SnapshotMember members[SNAPSHOT_SESSION_LIMIT] = {0};
        int err = 0;
        for (unsigned i = 0; i < inproc_count && !err; ++i) {
            KernelSnapshotSave msave = {.same_cpu_only = ictx.same_cpu};
            darwin_guest_checkpoint_save_process(ictx.procs[i], &msave);
            MmSpace mm;
            const char *mwhy = gate_engine->prepare_process(ictx.procs[i], &msave, &mm);
            if (mwhy) {
                snprintf(err_msg, sizeof(err_msg), "%s", mwhy);
                err = -LINUX_ENOTSUP;
                break;
            }
            msave.memory = &mm;
            if (inproc_count > 1) {
                msave.session_member = i == 0 ? SNAPSHOT_SESSION_LEADER : SNAPSHOT_SESSION_PEER;
                msave.description_key = darwin_description_key;
            }
            SnapshotWriter writer;
            snapshot_writer_init(&writer, snapshot_collect, &bufs[i]);
            kernel_current = &ictx.ctrls[i];
            err = kernel_snapshot_capture(&ictx.ctrls[i], &msave, &writer);
            snapshot_writer_release(&writer);
            if (err) {
                snprintf(err_msg, sizeof(err_msg), "%s", msave.message[0] ? msave.message : "snapshot capture failed");
                break;
            }
            members[i] = (SnapshotMember){.pid = inproc_pids[i], .image = {.data = bufs[i].data, .size = bufs[i].size}};
        }
        kernel_current = &ctrls[0];
        if (!err) {
            if (inproc_count == 1) {
                err = write_image(NULL, bufs[0].data, bufs[0].size);
            } else {
                SnapshotWriter sw;
                snapshot_writer_init(&sw, write_image, NULL);
                err = snapshot_session_write(&sw, members, inproc_count);
                snapshot_writer_release(&sw);
                if (err) snprintf(err_msg, sizeof(err_msg), "cannot write session snapshot");
            }
        }
        for (unsigned i = 0; i < inproc_count; ++i) free(bufs[i].data);
        if (err) {
            refuse(err_msg[0] ? err_msg : "snapshot failed");
        } else {
            const uint32_t end = 0;
            uint32_t status = 0;
            int stream_error = checkpoint_channel_send(WORKER_CHECKPOINT_FD, &end, sizeof(end));
            if (!stream_error) stream_error = checkpoint_channel_read(WORKER_CHECKPOINT_FD, &status, sizeof(status));
            if (!stream_error && !status && published() == CHECKPOINT_COMMIT) darwin_host_end(0);
        }
        for (unsigned i = 0; i < inproc_count; ++i) {
            kernel_current = &ctrls[i];
            kernel_snapshot_resume(&ctrls[i]);
        }
        kernel_current = NULL;
        return;
    }

    uint32_t pids[SNAPSHOT_SESSION_LIMIT] = {0};
    unsigned count = 1;
    if (inst && inst->processes) {
        if (collect_live_pids(inst, save.process->pid, pids, &count)) {
            refuse("the instance has more than 16 live processes");
            return;
        }
    } else {
        pids[0] = (uint32_t)save.process->pid;
    }

    KernelTask control = {.process = save.process};
    kernel_current = &control;
    kernel_snapshot_freeze(&control);

    int multi = count > 1 && coord && inst->fetch_handle;
    KernelWakeWatch watch = {0};
    KernelThreadBlocker blocker;
    int watch_armed = 0;
    char err_msg[256] = {0};
    int error = 0;

    if (multi) {
        kernel_blocker_init(&blocker);
        kernel_wake_watch(inst->wake, &watch, &coord->wake);
        watch_armed = 1;

        coord->same_cpu = (uint32_t)same_cpu;
        coord->member_count = count;
        for (unsigned i = 0; i < count; ++i) {
            coord->members[i] = (KernelSnapshotCoordMember){
                .pid = (int32_t)pids[i],
                .role = i == 0 ? SNAPSHOT_SESSION_LEADER : SNAPSHOT_SESSION_PEER,
                .image_handle_id = -1,
            };
            atomic_store_explicit(&coord->members[i].status,
                                  i == 0 ? SNAPSHOT_MEMBER_FROZEN : SNAPSHOT_MEMBER_IDLE, memory_order_relaxed);
        }
        atomic_store_explicit(&coord->state, SNAPSHOT_COORD_FREEZING, memory_order_release);
        atomic_fetch_add_explicit(&coord->epoch, 1, memory_order_acq_rel);
        coord_ring(inst);

        // Phase 1: wait for all peer workers to freeze their guest threads.
        int64_t deadline = kernel_clock_monotonic_ns() + INT64_C(10000000000);
        for (;;) {
            int all_frozen = 1;
            for (unsigned i = 1; i < count; ++i) {
                uint32_t st = atomic_load_explicit(&coord->members[i].status, memory_order_acquire);
                if (st == SNAPSHOT_MEMBER_FAILED) {
                    error = coord->members[i].error ? coord->members[i].error : -LINUX_EIO;
                    snprintf(err_msg, sizeof(err_msg), "%s",
                             coord->members[i].message[0] ? coord->members[i].message : "peer freeze failed");
                    break;
                }
                if (st != SNAPSHOT_MEMBER_FROZEN) all_frozen = 0;
            }
            if (error || all_frozen) break;
            if (kernel_clock_monotonic_ns() >= deadline) {
                error = -LINUX_ETIMEDOUT;
                snprintf(err_msg, sizeof(err_msg), "timed out waiting for peer processes to freeze");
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
                        snprintf(err_msg, sizeof(err_msg), "%s",
                                 coord->members[i].message[0] ? coord->members[i].message : "peer capture failed");
                        break;
                    }
                    if (st != SNAPSHOT_MEMBER_CAPTURED) all_captured = 0;
                }
                if (error || all_captured) break;
                if (kernel_clock_monotonic_ns() >= deadline) {
                    error = -LINUX_ETIMEDOUT;
                    snprintf(err_msg, sizeof(err_msg), "timed out waiting for peer snapshot capture");
                    break;
                }
                coord_wait_step(inst, &watch, &blocker, deadline);
            }
        }
    }

    if (!error) {
        DarwinSessionSaveCtx ctx = {
            .inst = inst, .control = &control, .leader_save = &save, .coord = coord, .multi = multi,
        };
        const KernelSnapshotSessionSaveOps ops = {.capture_member = darwin_capture_member_cb};
        error = kernel_snapshot_session_save(write_image, NULL, pids, count, &ops, &ctx, err_msg, sizeof(err_msg));
    }

    if (error) {
        if (multi) abort_peers(inst, coord, &watch, &blocker, count);
        refuse(err_msg[0] ? err_msg : (save.message[0] ? save.message : "snapshot failed"));
    } else {
        const uint32_t end = 0;
        uint32_t status = 0;
        int stream_error = checkpoint_channel_send(WORKER_CHECKPOINT_FD, &end, sizeof(end));
        if (!stream_error) stream_error = checkpoint_channel_read(WORKER_CHECKPOINT_FD, &status, sizeof(status));
        if (!stream_error && !status) {
            char answer = published();
            if (answer == CHECKPOINT_COMMIT) {
                if (multi) {
                    atomic_store_explicit(&coord->state, SNAPSHOT_COORD_COMMIT, memory_order_release);
                    coord_ring(inst);
                }
                darwin_host_end(0);
            }
            if (answer == CHECKPOINT_ABORT) {
                if (multi) abort_peers(inst, coord, &watch, &blocker, count);
                if (watch_armed) {
                    kernel_wake_unwatch(inst->wake, &watch);
                    kernel_blocker_destroy(&blocker);
                }
                kernel_snapshot_resume(&control);
                kernel_current = NULL;
                return;
            }
            dprintf(gate_engine->diagnostic_fd, "vmia: snapshot publication was not confirmed, guest resumed\n");
        }
        if (multi) abort_peers(inst, coord, &watch, &blocker, count);
    }
    if (watch_armed) {
        kernel_wake_unwatch(inst->wake, &watch);
        kernel_blocker_destroy(&blocker);
    }
    kernel_snapshot_resume(&control);
    kernel_current = NULL;
    darwin_guest_checkpoint_rejected();
}

static void *serve(void *unused) {
    (void)unused;
    for (;;) {
        char action;
        ssize_t count = read(WORKER_CHECKPOINT_CONTROL_FD, &action, 1);
        if (count < 0 && errno == EINTR) continue;
        if (count != 1) break;
        if (action == CHECKPOINT_SAVE || action == CHECKPOINT_SAVE_SAME_CPU) take(action == CHECKPOINT_SAVE_SAME_CPU);
    }
    close(WORKER_CHECKPOINT_CONTROL_FD);
    close(WORKER_CHECKPOINT_FD);
    return NULL;
}

static void peer_participate(Instance *inst, KernelSnapshotCoord *coord, KernelWakeWatch *watch,
                             KernelThreadBlocker *blocker, unsigned slot) {
    KernelSnapshotCoordMember *me = &coord->members[slot];
    KernelSnapshotSave save = {.same_cpu_only = (int)coord->same_cpu};
    darwin_guest_checkpoint_save(&save);
    MmSpace memory;
    const char *why = gate_engine->prepare(&save, &memory);
    if (why) {
        snprintf(me->message, sizeof(me->message), "%s", why);
        me->error = -LINUX_ENOTSUP;
        atomic_store_explicit(&me->status, SNAPSHOT_MEMBER_FAILED, memory_order_release);
        coord_ring(inst);
        return;
    }
    save.memory = &memory;
    save.session_member = SNAPSHOT_SESSION_PEER;
    save.description_key = darwin_description_key;

    KernelTask control = {.process = save.process};
    kernel_current = &control;
    kernel_snapshot_freeze(&control);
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
        snprintf(me->message, sizeof(me->message), "%s", save.message[0] ? save.message : "peer capture failed");
        atomic_store_explicit(&me->status, SNAPSHOT_MEMBER_FAILED, memory_order_release);
        coord_ring(inst);
    } else {
        me->image_handle_id = hold_id;
        me->image_size = img_size;
        atomic_store_explicit(&me->status, SNAPSHOT_MEMBER_CAPTURED, memory_order_release);
        coord_ring(inst);
    }

    // Wait for leader's COMMIT or ABORT decision.
    st = atomic_load_explicit(&coord->state, memory_order_acquire);
    while (st == SNAPSHOT_COORD_CAPTURING) {
        coord_wait_step(inst, watch, blocker, -1);
        st = atomic_load_explicit(&coord->state, memory_order_acquire);
    }
    if (st == SNAPSHOT_COORD_COMMIT) darwin_host_end(0);

    kernel_snapshot_resume(&control);
    kernel_current = NULL;
    atomic_store_explicit(&me->status, SNAPSHOT_MEMBER_DONE, memory_order_release);
    coord_ring(inst);
}

static void *serve_peer(void *unused) {
    (void)unused;
    KernelProcess *proc = darwin_guest_process();
    Instance *inst = proc ? proc->instance : NULL;
    KernelSnapshotCoord *coord = inst ? inst->snapshot_coord : NULL;
    if (!inst || !coord) return NULL;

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
            int32_t my_pid = proc->pid;
            unsigned count = coord->member_count;
            if (count > SNAPSHOT_SESSION_LIMIT) count = SNAPSHOT_SESSION_LIMIT;
            for (unsigned i = 1; i < count; ++i) {
                if (coord->members[i].pid == my_pid) {
                    peer_participate(inst, coord, &watch, &blocker, i);
                    break;
                }
            }
            continue;
        }
        coord_wait_step(inst, &watch, &blocker, -1);
    }
    return NULL;
}

int darwin_snapshot_gate_start(const DarwinSnapshotEngine *engine) {
    gate_engine = engine;
    gate_is_leader = 1;
    pthread_t thread;
    if (darwin_guest_create_host_thread(&thread, serve, NULL)) return -1;
    pthread_detach(thread);
    return 0;
}

int darwin_snapshot_gate_start_peer(const DarwinSnapshotEngine *engine) {
    if (engine) gate_engine = engine;
    if (!gate_engine) return 0;
    gate_is_leader = 0;
    pthread_t thread;
    if (darwin_guest_create_host_thread(&thread, serve_peer, NULL)) return -1;
    pthread_detach(thread);
    return 0;
}

void darwin_snapshot_gate_forked(void) {
    if (!gate_engine) return;
    if (gate_is_leader) {
        close(WORKER_CHECKPOINT_FD);
        close(WORKER_CHECKPOINT_CONTROL_FD);
        gate_is_leader = 0;
    }
}

static int write_fd(void *opaque, const void *data, size_t size) {
    int fd = *(const int *)opaque;
    const unsigned char *p = data;
    while (size) {
        ssize_t n = write(fd, p, size);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -linux_errno_from_posix(errno);
        }
        if (n == 0) return -LINUX_EIO;
        p += (size_t)n;
        size -= (size_t)n;
    }
    return 0;
}

int darwin_snapshot_capture_file(const DarwinSnapshotEngine *engine, const char *path, int same_cpu, char *message,
                                 size_t capacity) {
    char unused[1];
    if (!message || !capacity) message = unused, capacity = sizeof(unused);
    *message = 0;
    if (!engine || !engine->prepare || !path || !*path) {
        snprintf(message, capacity, "invalid snapshot arguments");
        return EINVAL;
    }
    KernelSnapshotSave save = {.same_cpu_only = same_cpu};
    darwin_guest_checkpoint_save(&save);
    MmSpace memory;
    const char *why = engine->prepare(&save, &memory);
    if (why) {
        snprintf(message, capacity, "%s", why);
        return ENOTSUP;
    }
    save.memory = &memory;

    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0) {
        int err = errno;
        snprintf(message, capacity, "cannot open %s: %s", path, strerror(err));
        return err;
    }

    KernelProcess *inprocs[SNAPSHOT_SESSION_LIMIT] = {0};
    uint32_t inproc_pids[SNAPSHOT_SESSION_LIMIT] = {0};
    unsigned inproc_count = 0;
    if (engine->inprocess && engine->prepare_process) {
        inprocs[inproc_count] = save.process;
        inproc_pids[inproc_count++] = (uint32_t)save.process->pid;
        for (KernelProcess *kp = engine->inprocess->set.first; kp; kp = kp->set_next) {
            if (kp == save.process || !kp->tasks) continue;
            if (inproc_count >= SNAPSHOT_SESSION_LIMIT) {
                close(fd);
                unlink(path);
                snprintf(message, capacity, "the instance has more than %u live processes",
                         (unsigned)SNAPSHOT_SESSION_LIMIT);
                return ENOSPC;
            }
            inprocs[inproc_count] = kp;
            inproc_pids[inproc_count++] = (uint32_t)kp->pid;
        }
    } else {
        inprocs[0] = save.process;
        inproc_pids[0] = (uint32_t)save.process->pid;
        inproc_count = 1;
    }

    KernelTask ctrls[SNAPSHOT_SESSION_LIMIT];
    memset(ctrls, 0, sizeof(ctrls));
    for (unsigned i = 0; i < inproc_count; ++i) {
        ctrls[i].process = inprocs[i];
        kernel_current = &ctrls[i];
        kernel_snapshot_freeze(&ctrls[i]);
    }
    kernel_current = &ctrls[0];

    int err = 0;
    if (inproc_count == 1) {
        SnapshotWriter writer;
        snapshot_writer_init(&writer, write_fd, &fd);
        err = kernel_snapshot_capture(&ctrls[0], &save, &writer);
        snapshot_writer_release(&writer);
        if (err) snprintf(message, capacity, "%s", save.message[0] ? save.message : "snapshot capture failed");
    } else {
        SnapshotBuffer bufs[SNAPSHOT_SESSION_LIMIT] = {0};
        SnapshotMember members[SNAPSHOT_SESSION_LIMIT] = {0};
        for (unsigned i = 0; i < inproc_count && !err; ++i) {
            KernelSnapshotSave msave = {.same_cpu_only = same_cpu};
            darwin_guest_checkpoint_save_process(inprocs[i], &msave);
            MmSpace mm;
            const char *mwhy = engine->prepare_process(inprocs[i], &msave, &mm);
            if (mwhy) {
                snprintf(message, capacity, "%s", mwhy);
                err = -LINUX_ENOTSUP;
                break;
            }
            msave.memory = &mm;
            msave.session_member = i == 0 ? SNAPSHOT_SESSION_LEADER : SNAPSHOT_SESSION_PEER;
            msave.description_key = darwin_description_key;
            SnapshotWriter writer;
            snapshot_writer_init(&writer, snapshot_collect, &bufs[i]);
            kernel_current = &ctrls[i];
            err = kernel_snapshot_capture(&ctrls[i], &msave, &writer);
            snapshot_writer_release(&writer);
            if (err) {
                snprintf(message, capacity, "%s", msave.message[0] ? msave.message : "snapshot capture failed");
                break;
            }
            members[i] = (SnapshotMember){.pid = inproc_pids[i], .image = {.data = bufs[i].data, .size = bufs[i].size}};
        }
        kernel_current = &ctrls[0];
        if (!err) {
            SnapshotWriter sw;
            snapshot_writer_init(&sw, write_fd, &fd);
            err = snapshot_session_write(&sw, members, inproc_count);
            snapshot_writer_release(&sw);
            if (err) snprintf(message, capacity, "cannot write session snapshot");
        }
        for (unsigned i = 0; i < inproc_count; ++i) free(bufs[i].data);
    }

    for (unsigned i = 0; i < inproc_count; ++i) {
        kernel_current = &ctrls[i];
        kernel_snapshot_resume(&ctrls[i]);
    }
    kernel_current = NULL;

    close(fd);
    if (err) {
        unlink(path);
        return EIO;
    }
    return 0;
}
