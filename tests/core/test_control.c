// The control channel's protocol (core/instance/control.h; refactor/31-cli.md, section 5): a
// client and an instance at the two ends of a socket pair. A snapshot comes back through the
// channel, a refusal comes back as its reason, and an instance that was asked to exit after its
// snapshot ends only once the client has published the file.

#include "check.h"
#include "linux_errno.h"
#include "instance/control.h"

#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static int stream_read(void *stream, void *data, size_t size) {
    for (size_t done = 0; done < size;) {
        ssize_t got = read(*(int *)stream, (char *)data + done, size - done);
        if (got <= 0) return -LINUX_EPIPE;
        done += (size_t)got;
    }
    return 0;
}

static int stream_write(void *stream, const void *data, size_t size) {
    for (size_t done = 0; done < size;) {
        ssize_t put = send(*(int *)stream, (const char *)data + done, size - done, MSG_NOSIGNAL);
        if (put <= 0) return -LINUX_EPIPE;
        done += (size_t)put;
    }
    return 0;
}

// The instance's end: what it was asked, and what it answers.
typedef struct {
    int fd;
    size_t image_bytes;  // the snapshot it gives: bytes 0, 1, 2, ... of this length
    int refuse;          // take fails with this errno and `why`
    const char *why;
    int has_other;
    int taken, same_cpu, resumed, ended, stopped;
    char other[64];
} Instance;

static unsigned char image_byte(size_t at) { return (unsigned char)(at * 7 + at / 251); }

static int take(void *host, int same_cpu, int (*emit)(void *context, const void *data, size_t size), void *context,
                char *message, size_t capacity) {
    Instance *instance = host;
    instance->taken++;
    instance->same_cpu = same_cpu;
    if (instance->refuse) {
        if (instance->why) snprintf(message, capacity, "%s", instance->why);
        return instance->refuse;
    }
    // In pieces of uneven sizes, as a snapshot's sections are.
    unsigned char piece[4099];
    for (size_t done = 0; done < instance->image_bytes;) {
        size_t part = instance->image_bytes - done < sizeof(piece) ? instance->image_bytes - done : sizeof(piece);
        for (size_t i = 0; i < part; i++) piece[i] = image_byte(done + i);
        int error = emit(context, piece, part);
        if (error) return error;
        done += part;
    }
    return 0;
}

static void resume(void *host, int end) {
    Instance *instance = host;
    instance->resumed++;
    instance->ended = end;
}

static void stop(void *host) { ((Instance *)host)->stopped++; }

static int other(void *host, const char *command, char *message, size_t capacity) {
    Instance *instance = host;
    snprintf(instance->other, sizeof(instance->other), "%s", command);
    if (!strcmp(command, "camera attach")) return 0;
    snprintf(message, capacity, "no such device");
    return -LINUX_ENODEV;
}

static void *serve(void *argument) {
    Instance *instance = argument;
    ControlStream stream = {stream_read, stream_write, &instance->fd};
    ControlHost host = {take, resume, stop, instance->has_other ? other : NULL, instance};
    kernel_control_serve(&stream, &host);
    close(instance->fd);
    return NULL;
}

// The client's file.
typedef struct {
    size_t bytes;
    int wrong, published;
    int fail_publish;
} Sink;

static int sink_write(void *sink_, const void *data, size_t size) {
    Sink *sink = sink_;
    for (size_t i = 0; i < size; i++) sink->wrong += ((const unsigned char *)data)[i] != image_byte(sink->bytes + i);
    sink->bytes += size;
    return 0;
}

static int sink_publish(void *sink_) {
    Sink *sink = sink_;
    if (sink->fail_publish) return -LINUX_ENOSPC;
    sink->published++;
    return 0;
}

// One command from a client to `instance`; the client's status, its message in `message`.
static int request(Instance *instance, const char *command, Sink *sink, char *message, size_t capacity) {
    int pair[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, pair)) abort();
    instance->fd = pair[0];
    pthread_t thread;
    if (pthread_create(&thread, NULL, serve, instance)) abort();
    ControlStream stream = {stream_read, stream_write, &pair[1]};
    ControlSink control_sink = {sink_write, sink_publish, sink};
    int status = kernel_control_request(&stream, command, sink ? &control_sink : NULL, message, capacity);
    close(pair[1]);
    pthread_join(thread, NULL);
    return status;
}

static void check_snapshot(void) {
    // Larger than a frame, and than the client's buffer: every byte arrives, in order.
    Instance instance = {.image_bytes = (3u << 20) + 12345};
    Sink sink = {0};
    char message[CONTROL_MESSAGE_BYTES];
    CHECK_EQ(request(&instance, "snapshot", &sink, message, sizeof(message)), CONTROL_OK);
    CHECK_EQ(sink.bytes, instance.image_bytes);
    CHECK_EQ(sink.wrong, 0);
    CHECK_EQ(sink.published, 1);
    CHECK_EQ(instance.taken, 1);
    CHECK_EQ(instance.same_cpu, 0);
    CHECK_EQ(instance.resumed, 1);
    CHECK_EQ(instance.ended, 0);

    Instance same = {.image_bytes = 10};
    Sink small = {0};
    CHECK_EQ(request(&same, "snapshot same-cpu", &small, message, sizeof(message)), CONTROL_OK);
    CHECK_EQ(same.same_cpu, 1);
    CHECK_EQ(small.bytes, 10);
}

static void check_refusal(void) {
    Instance instance = {.refuse = -LINUX_EBUSY, .why = "the instance has another process (pid 2)"};
    Sink sink = {0};
    char message[CONTROL_MESSAGE_BYTES];
    CHECK_EQ(request(&instance, "snapshot-exit", &sink, message, sizeof(message)), CONTROL_REJECTED);
    CHECK(!strcmp(message, "the instance has another process (pid 2)"));
    CHECK_EQ(sink.published, 0);
    // The guest goes on.
    CHECK_EQ(instance.resumed, 1);
    CHECK_EQ(instance.ended, 0);

    // A refusal without a reason still says something.
    Instance silent = {.refuse = -LINUX_EIO};
    CHECK_EQ(request(&silent, "snapshot", &sink, message, sizeof(message)), CONTROL_REJECTED);
    CHECK(strstr(message, "the snapshot failed") != NULL);
}

static void check_exit(void) {
    Instance instance = {.image_bytes = 70000};
    Sink sink = {0};
    char message[CONTROL_MESSAGE_BYTES];
    CHECK_EQ(request(&instance, "snapshot-exit same-cpu", &sink, message, sizeof(message)), CONTROL_OK);
    CHECK_EQ(sink.bytes, 70000);
    CHECK_EQ(sink.published, 1);
    CHECK_EQ(instance.same_cpu, 1);
    CHECK_EQ(instance.resumed, 1);
    CHECK_EQ(instance.ended, 1);

    // A file that could not be published: the client does not commit, and the instance goes on.
    Instance kept = {.image_bytes = 70000};
    Sink full = {.fail_publish = 1};
    CHECK_EQ(request(&kept, "snapshot-exit", &full, message, sizeof(message)), CONTROL_BROKEN);
    CHECK(strstr(message, "cannot publish the snapshot") != NULL);
    CHECK_EQ(kept.resumed, 1);
    CHECK_EQ(kept.ended, 0);
}

static void check_other_commands(void) {
    char message[CONTROL_MESSAGE_BYTES];
    Instance instance = {.has_other = 1};
    CHECK_EQ(request(&instance, "stop", NULL, message, sizeof(message)), CONTROL_OK);
    CHECK_EQ(instance.stopped, 1);
    CHECK_EQ(instance.taken, 0);

    CHECK_EQ(request(&instance, "camera attach", NULL, message, sizeof(message)), CONTROL_OK);
    CHECK(!strcmp(instance.other, "camera attach"));
    CHECK_EQ(request(&instance, "camera eject", NULL, message, sizeof(message)), CONTROL_REJECTED);
    CHECK(!strcmp(message, "no such device"));

    // A word that only starts like a command is not that command.
    CHECK_EQ(request(&instance, "snapshots", NULL, message, sizeof(message)), CONTROL_REJECTED);
    CHECK_EQ(request(&instance, "snapshot elsewhere", NULL, message, sizeof(message)), CONTROL_REJECTED);
    CHECK_EQ(instance.taken, 0);

    Instance plain = {0};
    CHECK_EQ(request(&plain, "camera attach", NULL, message, sizeof(message)), CONTROL_REJECTED);
    CHECK(strstr(message, "unknown control command: camera attach") != NULL);
}

// The two halves, as a host has them where one process owns the endpoint and another can stop the
// guest: the owner took the line off the stream; the other serves it, and has no `stop` of its own.
static void *serve_handed(void *argument) {
    Instance *instance = argument;
    ControlStream stream = {stream_read, stream_write, &instance->fd};
    ControlHost host = {take, resume, NULL, NULL, instance};
    char line[CONTROL_LINE_BYTES];
    size_t used = 0;
    while (used < sizeof(line) && !stream_read(&instance->fd, line + used, 1) && line[used] != '\n') used++;
    line[used] = 0;
    if (kernel_control_is_stop(line)) {
        kernel_control_answer(&stream, 0, "");
        instance->stopped++;
    } else {
        kernel_control_serve_command(&stream, line, &host);
    }
    close(instance->fd);
    return NULL;
}

static int request_handed(Instance *instance, const char *command, Sink *sink, char *message, size_t capacity) {
    int pair[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, pair)) abort();
    instance->fd = pair[0];
    pthread_t thread;
    if (pthread_create(&thread, NULL, serve_handed, instance)) abort();
    ControlStream stream = {stream_read, stream_write, &pair[1]};
    ControlSink control_sink = {sink_write, sink_publish, sink};
    int status = kernel_control_request(&stream, command, sink ? &control_sink : NULL, message, capacity);
    close(pair[1]);
    pthread_join(thread, NULL);
    return status;
}

static void check_handed(void) {
    char message[CONTROL_MESSAGE_BYTES];
    Instance instance = {.image_bytes = 5000};
    Sink sink = {0};
    CHECK_EQ(request_handed(&instance, "snapshot-exit", &sink, message, sizeof(message)), CONTROL_OK);
    CHECK_EQ(sink.bytes, 5000);
    CHECK_EQ(instance.ended, 1);
    CHECK_EQ(request_handed(&instance, "stop", NULL, message, sizeof(message)), CONTROL_OK);
    CHECK_EQ(instance.stopped, 1);
    CHECK(kernel_control_is_stop("stop") && !kernel_control_is_stop("stop now") && !kernel_control_is_stop("snapshot"));
    // The second half has no stop: handed one all the same, it says so rather than end anything.
    ControlHost host = {take, resume, NULL, NULL, &instance};
    int pair[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, pair)) abort();
    ControlStream served = {stream_read, stream_write, &pair[0]};
    kernel_control_serve_command(&served, "stop", &host);
    unsigned char header[5] = {0};
    CHECK_EQ(stream_read(&pair[1], header, sizeof(header)), 0);
    CHECK_EQ(header[0], CONTROL_FAILED);
    close(pair[0]);
    close(pair[1]);
}

static void check_gone(void) {
    // An instance that goes away without an answer.
    int pair[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, pair)) abort();
    close(pair[0]);
    ControlStream stream = {stream_read, stream_write, &pair[1]};
    char message[CONTROL_MESSAGE_BYTES];
    CHECK_EQ(kernel_control_request(&stream, "stop", NULL, message, sizeof(message)), CONTROL_BROKEN);
    close(pair[1]);

    // A command too long to be one is not sent.
    char *line = malloc(CONTROL_LINE_BYTES + 1);
    memset(line, 'x', CONTROL_LINE_BYTES);
    line[CONTROL_LINE_BYTES] = 0;
    Instance instance = {0};
    CHECK_EQ(request(&instance, line, NULL, message, sizeof(message)), CONTROL_BROKEN);
    free(line);
}

int main(void) {
    check_snapshot();
    check_refusal();
    check_exit();
    check_other_commands();
    check_handed();
    check_gone();
    return check_result();
}
