#include "snapshot_gate.h"

#include "checkpoint_channel.h"
#include "darwin_guest.h"
#include "host_abilities.h"
#include "process.h"
#include "host/posix/errno_map.h"
#include "core/task/task.h"

#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static const DarwinSnapshotEngine *gate_engine; // set once the gate is served

static int write_image(void *opaque, const void *data, size_t size) {
    (void)opaque;
    if (!size) return 0;
    if (size >= CHECKPOINT_STREAM_CANCEL) return -LINUX_EOVERFLOW;
    uint32_t count = (uint32_t)size;
    int error = checkpoint_channel_send(WORKER_CHECKPOINT_FD, &count, sizeof(count));
    if (!error) error = checkpoint_channel_send(WORKER_CHECKPOINT_FD, data, size);
    return error ? -linux_errno_from_posix(error) : 0;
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
    KernelTask control = {.process = save.process};
    kernel_current = &control;
    SnapshotWriter writer;
    snapshot_writer_init(&writer, write_image, NULL);
    int error = kernel_snapshot_take(&control, &save, &writer);
    snapshot_writer_release(&writer);
    if (error) {
        refuse(save.message);
    } else {
        const uint32_t end = 0;
        uint32_t status = 0;
        int stream_error = checkpoint_channel_send(WORKER_CHECKPOINT_FD, &end, sizeof(end));
        if (!stream_error) stream_error = checkpoint_channel_read(WORKER_CHECKPOINT_FD, &status, sizeof(status));
        if (!stream_error && !status) {
            // The client has the image whole before vmia answers.
            char answer = published();
            if (answer == CHECKPOINT_COMMIT) darwin_host_end(0);
            if (answer == CHECKPOINT_ABORT) {
                kernel_snapshot_resume(&control);
                kernel_current = NULL;
                return;
            }
            dprintf(gate_engine->diagnostic_fd, "vmia: snapshot publication was not confirmed, guest resumed\n");
        }
        // Else vmia told the client why.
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

int darwin_snapshot_gate_start(const DarwinSnapshotEngine *engine) {
    gate_engine = engine;
    pthread_t thread;
    if (darwin_guest_create_host_thread(&thread, serve, NULL)) return -1;
    pthread_detach(thread);
    return 0;
}

void darwin_snapshot_gate_forked(void) {
    if (!gate_engine) return;
    gate_engine = NULL;
    close(WORKER_CHECKPOINT_FD);
    close(WORKER_CHECKPOINT_CONTROL_FD);
}
