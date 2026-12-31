#include "snapshot_gate.h"

#include "checkpoint_channel.h"
#include "darwin_guest.h"
#include "host_abilities.h"
#include "process.h"
#include "host/posix/errno_map.h"
#include "host/posix/host_file.h"
#include "host/posix/snapshot_session.h"
#include "core/event/shared_pipe.h"
#include "core/fs/tmpfs.h"
#include "core/instance/instance.h"
#include "core/snapshot/session_coord.h"
#include "core/task/inprocess.h"
#include "core/task/task.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static const DarwinSnapshotEngine *gate_engine; // set once the gate is served
static int gate_is_leader;                      // 1 in the leader worker, 0 in forked/restored peers
static DarwinWasm32SnapshotHooks gate_wasm32;

void darwin_snapshot_gate_set_wasm32_hooks(const DarwinWasm32SnapshotHooks *hooks) {
    if (hooks) gate_wasm32 = *hooks;
    else memset(&gate_wasm32, 0, sizeof(gate_wasm32));
}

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

typedef struct {
    Instance *inst;
    KernelTask *control;
    KernelSnapshotSave *leader_save;
} DarwinSessionSaveCtx;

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
    return posix_snapshot_leader_fetch_peer(ctx->inst, index, out_buf, err_msg, err_cap);
}

static void take(int same_cpu) {
    if (gate_wasm32.is_active && gate_wasm32.is_active() && gate_wasm32.take && gate_wasm32.resume) {
        char err_msg[256] = {0};
        int error = gate_wasm32.take(write_image, NULL, err_msg, sizeof(err_msg));
        if (error) {
            refuse(err_msg[0] ? err_msg : "wasm32 snapshot failed");
            return;
        }
        const uint32_t end = 0;
        uint32_t status = 0;
        int stream_error = checkpoint_channel_send(WORKER_CHECKPOINT_FD, &end, sizeof(end));
        if (!stream_error) stream_error = checkpoint_channel_read(WORKER_CHECKPOINT_FD, &status, sizeof(status));
        if (!stream_error && !status) {
            char answer = published();
            if (answer == CHECKPOINT_COMMIT) {
                gate_wasm32.resume(1);
                darwin_host_end(0);
            }
            if (answer == CHECKPOINT_ABORT) {
                gate_wasm32.resume(0);
                return;
            }
            dprintf(gate_engine ? gate_engine->diagnostic_fd : STDERR_FILENO,
                    "vmia: wasm32 snapshot publication was not confirmed, guest resumed\n");
        }
        gate_wasm32.resume(0);
        return;
    }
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
        KernelProcess **inprocs = calloc(SNAPSHOT_SESSION_LIMIT, sizeof(*inprocs));
        KernelTask *ctrls = calloc(SNAPSHOT_SESSION_LIMIT, sizeof(*ctrls));
        uint32_t *inproc_pids = calloc(SNAPSHOT_SESSION_LIMIT, sizeof(*inproc_pids));
        SnapshotBuffer *bufs = calloc(SNAPSHOT_SESSION_LIMIT, sizeof(*bufs));
        SnapshotMember *members = calloc(SNAPSHOT_SESSION_LIMIT, sizeof(*members));
        if (!inprocs || !ctrls || !inproc_pids || !bufs || !members) {
            free(inprocs); free(ctrls); free(inproc_pids); free(bufs); free(members);
            refuse("out of memory preparing snapshot");
            return;
        }
        unsigned inproc_count = 1;
        inprocs[0] = save.process;
        ctrls[0] = (KernelTask){.process = save.process};
        inproc_pids[0] = (uint32_t)save.process->pid;
        for (KernelProcess *kp = gate_engine->inprocess->set.first; kp; kp = kp->set_next) {
            if (kp == save.process || !kp->tasks) continue;
            if (inproc_count >= SNAPSHOT_SESSION_LIMIT) {
                free(inprocs); free(ctrls); free(inproc_pids); free(bufs); free(members);
                refuse("the instance has too many live processes");
                return;
            }
            inprocs[inproc_count] = kp;
            ctrls[inproc_count] = (KernelTask){.process = kp};
            inproc_pids[inproc_count++] = (uint32_t)kp->pid;
        }
        if (gate_engine->quiesce_relays) gate_engine->quiesce_relays(1);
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
        if (gate_engine->quiesce_relays) gate_engine->quiesce_relays(0);
        kernel_current = NULL;
        free(inprocs); free(ctrls); free(inproc_pids); free(bufs); free(members);
        return;
    }

    KernelTask control = {.process = save.process};
    kernel_current = &control;
    posix_snapshot_debug_hold(inst, save.process->pid);
    if (gate_engine->quiesce_relays) gate_engine->quiesce_relays(1);
    kernel_snapshot_freeze(&control);

    // The processes saved are those the instance has once this one is frozen (refactor/11-snapshot.md,
    // "会话快照模型"): a child it forked before is in the table by now, and alone it forks no more.
    uint32_t pids[SNAPSHOT_SESSION_LIMIT] = {0};
    unsigned count = 1;
    pids[0] = (uint32_t)save.process->pid;
    if (inst && inst->processes && posix_snapshot_collect_live_pids(inst, save.process->pid, pids, &count)) {
        refuse("the instance has too many live processes");
        kernel_snapshot_resume(&control);
        if (gate_engine->quiesce_relays) gate_engine->quiesce_relays(0);
        kernel_current = NULL;
        darwin_guest_checkpoint_rejected();
        return;
    }

    int multi = count > 1 && coord && inst->fetch_handle;
    char err_msg[256] = {0};
    int error = 0;

    if (multi) {
        error = posix_snapshot_leader_freeze(inst, same_cpu, pids, count, err_msg, sizeof(err_msg));
        if (!error) error = posix_snapshot_leader_capture(inst, err_msg, sizeof(err_msg));
        if (!error) {
            count = coord->member_count;
            for (unsigned i = 0; i < count; ++i) pids[i] = (uint32_t)coord->members[i].pid;
        }
    }

    if (!error) {
        DarwinSessionSaveCtx ctx = {.inst = inst, .control = &control, .leader_save = &save};
        const KernelSnapshotSessionSaveOps ops = {.capture_member = darwin_capture_member_cb};
        error = kernel_snapshot_session_save(write_image, NULL, pids, count, &ops, &ctx, err_msg, sizeof(err_msg));
    }

    if (error) {
        if (multi) posix_snapshot_leader_abort(inst, count);
        refuse(err_msg[0] ? err_msg : (save.message[0] ? save.message : "snapshot failed"));
    } else {
        const uint32_t end = 0;
        uint32_t status = 0;
        int stream_error = checkpoint_channel_send(WORKER_CHECKPOINT_FD, &end, sizeof(end));
        if (!stream_error) stream_error = checkpoint_channel_read(WORKER_CHECKPOINT_FD, &status, sizeof(status));
        if (!stream_error && !status) {
            char answer = published();
            if (answer == CHECKPOINT_COMMIT) {
                if (multi) posix_snapshot_leader_commit(inst);
                darwin_host_end(0);
            }
            if (answer == CHECKPOINT_ABORT) {
                if (multi) posix_snapshot_leader_abort(inst, count);
                kernel_snapshot_resume(&control);
                if (gate_engine->quiesce_relays) gate_engine->quiesce_relays(0);
                kernel_current = NULL;
                return;
            }
            dprintf(gate_engine->diagnostic_fd, "vmia: snapshot publication was not confirmed, guest resumed\n");
        }
        if (multi) posix_snapshot_leader_abort(inst, count);
    }
    kernel_snapshot_resume(&control);
    if (gate_engine->quiesce_relays) gate_engine->quiesce_relays(0);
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

static const char *darwin_peer_prepare(void *opaque, KernelSnapshotSave *save, MmSpace *memory) {
    (void)opaque;
    darwin_guest_checkpoint_save(save);
    const char *why = gate_engine->prepare(save, memory);
    if (why) return why;
    save->memory = memory;
    save->description_key = darwin_description_key;
    return NULL;
}

static void darwin_peer_commit(void *opaque) {
    (void)opaque;
    darwin_host_end(0);
}

static void darwin_peer_before_freeze(void *opaque, KernelProcess *process) {
    (void)opaque;
    (void)process;
    if (gate_engine && gate_engine->quiesce_relays) gate_engine->quiesce_relays(1);
}

static void darwin_peer_after_resume(void *opaque, KernelProcess *process) {
    (void)opaque;
    (void)process;
    if (gate_engine && gate_engine->quiesce_relays) gate_engine->quiesce_relays(0);
}

static void *serve_peer(void *unused) {
    (void)unused;
    const PosixSnapshotPeerOps ops = {
        .before_freeze = darwin_peer_before_freeze,
        .after_resume = darwin_peer_after_resume,
        .prepare = darwin_peer_prepare,
        .on_commit = darwin_peer_commit,
    };
    posix_snapshot_peer_serve(darwin_guest_process(), &ops, NULL);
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

    KernelProcess **inprocs = calloc(SNAPSHOT_SESSION_LIMIT, sizeof(*inprocs));
    uint32_t *inproc_pids = calloc(SNAPSHOT_SESSION_LIMIT, sizeof(*inproc_pids));
    KernelTask *ctrls = calloc(SNAPSHOT_SESSION_LIMIT, sizeof(*ctrls));
    if (!inprocs || !inproc_pids || !ctrls) {
        free(inprocs); free(inproc_pids); free(ctrls);
        close(fd);
        unlink(path);
        snprintf(message, capacity, "out of memory preparing snapshot");
        return ENOMEM;
    }
    unsigned inproc_count = 0;
    if (engine->inprocess && engine->prepare_process) {
        inprocs[inproc_count] = save.process;
        inproc_pids[inproc_count++] = (uint32_t)save.process->pid;
        for (KernelProcess *kp = engine->inprocess->set.first; kp; kp = kp->set_next) {
            if (kp == save.process || !kp->tasks) continue;
            if (inproc_count >= SNAPSHOT_SESSION_LIMIT) {
                free(inprocs); free(inproc_pids); free(ctrls);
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

    if (engine->quiesce_relays) engine->quiesce_relays(1);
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
        SnapshotBuffer *bufs = calloc(SNAPSHOT_SESSION_LIMIT, sizeof(*bufs));
        SnapshotMember *members = calloc(SNAPSHOT_SESSION_LIMIT, sizeof(*members));
        if (!bufs || !members) {
            err = -LINUX_ENOMEM;
            snprintf(message, capacity, "out of memory preparing session snapshot");
        }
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
        if (bufs) {
            for (unsigned i = 0; i < inproc_count; ++i) free(bufs[i].data);
        }
        free(bufs);
        free(members);
    }

    for (unsigned i = 0; i < inproc_count; ++i) {
        kernel_current = &ctrls[i];
        kernel_snapshot_resume(&ctrls[i]);
    }
    if (engine->quiesce_relays) engine->quiesce_relays(0);
    kernel_current = NULL;
    free(inprocs); free(inproc_pids); free(ctrls);

    close(fd);
    if (err) {
        unlink(path);
        return EIO;
    }
    return 0;
}
