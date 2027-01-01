// The control channel's protocol (core/instance/control.h; refactor/31-cli.md, section 5): a
// client and an instance at the two ends of a socket pair. A snapshot comes back through the
// channel, a refusal comes back as its reason, and an instance that was asked to exit after its
// snapshot ends only once the client has published the file.

#include "check.h"
#include "linux_errno.h"
#include "instance/control.h"
#include "core/task/sys_process.h"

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
    int maps; // it can take a mappable snapshot
    int mappable, taken, same_cpu, resumed, ended, stopped, kept, kept_first;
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

static int take_mappable(void *host, int same_cpu, int (*emit)(void *context, const void *data, size_t size),
                         void *context, char *message, size_t capacity) {
    ((Instance *)host)->mappable++;
    return take(host, same_cpu, emit, context, message, capacity);
}

static void resume(void *host, int end) {
    Instance *instance = host;
    instance->resumed++;
    instance->ended = end;
}

static void stop(void *host) { ((Instance *)host)->stopped++; }

// What the instance keeps as it stops, before it ends (ControlHost.keep).
static void keep(void *host) {
    Instance *instance = host;
    instance->kept++;
    instance->kept_first = !instance->stopped;
}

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
    ControlHost host = {take, resume, stop, instance->has_other ? other : NULL, instance, NULL, keep,
                        instance->maps ? take_mappable : NULL};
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
    // What it keeps, it keeps before it ends.
    CHECK_EQ(instance.kept, 1);
    CHECK(instance.kept_first);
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
    ControlHost host = {take, resume, NULL, NULL, instance, NULL, NULL, NULL};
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
    ControlHost host = {take, resume, NULL, NULL, &instance, NULL, NULL, NULL};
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

// A snapshot whose restores map its file is asked of the host's own function, where it has one.
static void check_mappable(void) {
    char message[CONTROL_MESSAGE_BYTES];
    Instance instance = {.image_bytes = 5000, .maps = 1};
    Sink sink = {0};
    CHECK_EQ(request(&instance, "snapshot mappable", &sink, message, sizeof(message)), CONTROL_OK);
    CHECK_EQ(instance.mappable, 1);
    CHECK_EQ(instance.same_cpu, 0);
    CHECK_EQ(instance.ended, 0);
    CHECK_EQ(request(&instance, "snapshot-exit mappable same-cpu", &sink, message, sizeof(message)), CONTROL_OK);
    CHECK_EQ(instance.mappable, 2);
    CHECK_EQ(instance.same_cpu, 1);
    CHECK_EQ(instance.ended, 1);
    CHECK_EQ(request(&instance, "snapshot same-cpu", &sink, message, sizeof(message)), CONTROL_OK);
    CHECK_EQ(instance.mappable, 2);
    Instance without = {.image_bytes = 5000};
    CHECK_EQ(request(&without, "snapshot mappable", &sink, message, sizeof(message)), CONTROL_REJECTED);
    CHECK_EQ(without.taken, 0);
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

// exec: the request's bytes, both ways, and what a client makes of the answers.
static void check_exec_request(void) {
    const char *argv[] = {"/bin/sh", "-c", "echo hi", ""};
    const char *env[] = {"PATH=/bin", "A="};
    ControlExec exec = {.argv = argv, .argc = 4, .env = env, .envc = 2, .cwd = "/tmp", .user = "1000:1000"};
    unsigned char *data;
    size_t size;
    CHECK_EQ(kernel_control_exec_encode(&exec, &data, &size), 0);
    ControlExec back;
    CHECK_EQ(kernel_control_exec_decode(data, size, &back), 0);
    CHECK_EQ(back.argc, 4);
    CHECK_EQ(back.envc, 2);
    for (size_t i = 0; i < 4; i++) CHECK(!strcmp(back.argv[i], argv[i]));
    for (size_t i = 0; i < 2; i++) CHECK(!strcmp(back.env[i], env[i]));
    CHECK(!strcmp(back.cwd, "/tmp") && !strcmp(back.user, "1000:1000"));
    kernel_control_exec_free(&back);
    // Every shorter prefix, and one more byte, is not a request.
    for (size_t cut = 0; cut < size; cut++) CHECK_EQ(kernel_control_exec_decode(data, cut, &back), -LINUX_EINVAL);
    unsigned char *longer = malloc(size + 1);
    memcpy(longer, data, size);
    longer[size] = 0;
    CHECK_EQ(kernel_control_exec_decode(longer, size + 1, &back), -LINUX_EINVAL);
    free(longer);
    free(data);

    // Without the optional strings, and without variables.
    ControlExec bare = {.argv = argv, .argc = 1};
    CHECK_EQ(kernel_control_exec_encode(&bare, &data, &size), 0);
    CHECK_EQ(kernel_control_exec_decode(data, size, &back), 0);
    CHECK(back.argc == 1 && back.envc == 0 && !back.cwd && !back.user);
    kernel_control_exec_free(&back);
    // An unknown flag is refused rather than ignored.
    data[8] |= 0x80;
    CHECK_EQ(kernel_control_exec_decode(data, size, &back), -LINUX_EINVAL);
    free(data);

    // No program, an empty one, or too many strings.
    ControlExec none = {.argv = argv};
    CHECK_EQ(kernel_control_exec_encode(&none, &data, &size), -LINUX_EINVAL);
    ControlExec empty = {.argv = argv + 3, .argc = 1};
    CHECK_EQ(kernel_control_exec_encode(&empty, &data, &size), -LINUX_EINVAL);
    ControlExec many = {.argv = argv, .argc = 1, .env = env, .envc = CONTROL_EXEC_STRINGS};
    CHECK_EQ(kernel_control_exec_encode(&many, &data, &size), -LINUX_E2BIG);

    unsigned char header[CONTROL_HEADER_BYTES];
    kernel_control_frame_header(header, CONTROL_REQUEST, 1234);
    CHECK_EQ(kernel_control_request_size(header, &size), 0);
    CHECK_EQ(size, 1234);
    kernel_control_frame_header(header, CONTROL_REQUEST, CONTROL_REQUEST_BYTES + 1);
    CHECK_EQ(kernel_control_request_size(header, &size), -LINUX_EPROTO);
    kernel_control_frame_header(header, CONTROL_DATA, 4);
    CHECK_EQ(kernel_control_request_size(header, &size), -LINUX_EPROTO);

    // Linux's wait status, as a shell's $? has it.
    CHECK_EQ(kernel_control_shell_status(7 << 8), 7);
    CHECK_EQ(kernel_control_shell_status(9), 137);
    CHECK_EQ(kernel_control_shell_status(0), 0);
}

// The instance's end of an exec: it says no, or the process ends with `status`.
typedef struct {
    int fd;
    int refuse;
    int32_t status;
    size_t argc;
    char program[64];
} Execer;

static int run_exec(void *host, const ControlStream *stream, char *message, size_t capacity) {
    Execer *execer = host;
    unsigned char header[CONTROL_HEADER_BYTES];
    size_t size;
    if (stream->read(stream->stream, header, sizeof(header)) || kernel_control_request_size(header, &size))
        return -LINUX_EPROTO;
    unsigned char *data = malloc(size ? size : 1);
    ControlExec exec;
    int error = stream->read(stream->stream, data, size);
    if (!error) error = kernel_control_exec_decode(data, size, &exec);
    if (!error) {
        // The strings are the request's bytes.
        execer->argc = exec.argc;
        snprintf(execer->program, sizeof(execer->program), "%s", exec.argv[0]);
        kernel_control_exec_free(&exec);
    }
    free(data);
    if (error) return error;
    if (execer->refuse) {
        snprintf(message, capacity, "cannot run %s", execer->program);
        return execer->refuse;
    }
    // The process runs elsewhere; whoever sees it end answers.
    return kernel_control_exited(stream, execer->status);
}

static void *serve_exec(void *argument) {
    Execer *execer = argument;
    ControlStream stream = {stream_read, stream_write, &execer->fd};
    ControlHost host = {take, resume, stop, NULL, execer, run_exec, NULL, NULL};
    kernel_control_serve(&stream, &host);
    close(execer->fd);
    return NULL;
}

static int request_exec(Execer *execer, int32_t *status, char *message, size_t capacity) {
    int pair[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, pair)) abort();
    execer->fd = pair[0];
    pthread_t thread;
    if (pthread_create(&thread, NULL, serve_exec, execer)) abort();
    const char *argv[] = {"/bin/true", "x"};
    ControlExec exec = {.argv = argv, .argc = 2};
    unsigned char *data, header[CONTROL_HEADER_BYTES];
    size_t size;
    if (kernel_control_exec_encode(&exec, &data, &size)) abort();
    kernel_control_frame_header(header, CONTROL_REQUEST, size);
    if (stream_write(&pair[1], "exec\n", 5) || stream_write(&pair[1], header, sizeof(header)) ||
        stream_write(&pair[1], data, size))
        abort();
    free(data);
    ControlStream stream = {stream_read, stream_write, &pair[1]};
    int answer = kernel_control_exec_wait(&stream, status, message, capacity);
    close(pair[1]);
    pthread_join(thread, NULL);
    return answer;
}

static void check_exec(void) {
    char message[CONTROL_MESSAGE_BYTES];
    int32_t status = -1;
    Execer ran = {.status = 7 << 8};
    CHECK_EQ(request_exec(&ran, &status, message, sizeof(message)), CONTROL_OK);
    CHECK_EQ(status, 7 << 8);
    CHECK_EQ(ran.argc, 2);
    CHECK(!strcmp(ran.program, "/bin/true"));

    Execer refused = {.refuse = -LINUX_ENOENT};
    CHECK_EQ(request_exec(&refused, &status, message, sizeof(message)), CONTROL_REJECTED);
    CHECK(!strcmp(message, "cannot run /bin/true"));

    // An instance without exec says so.
    int pair[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, pair)) abort();
    Instance plain = {0};
    ControlHost host = {take, resume, stop, NULL, &plain, NULL, NULL, NULL};
    ControlStream served = {stream_read, stream_write, &pair[0]};
    kernel_control_serve_command(&served, "exec", &host);
    ControlStream client = {stream_read, stream_write, &pair[1]};
    CHECK_EQ(kernel_control_exec_wait(&client, &status, message, sizeof(message)), CONTROL_REJECTED);
    close(pair[0]);
    // And an instance that ends before the process did.
    CHECK_EQ(kernel_control_exec_wait(&client, &status, message, sizeof(message)), CONTROL_BROKEN);
    CHECK(!strcmp(message, "the instance ended before the process did"));
    close(pair[1]);
}

// What the instance does with an exec request before a host starts the process
// (kernel_process_admit_outside): a request that is not one, or names no user, is refused with
// why; one that is takes a pid with no parent in the instance, in a session and group of its own.
static void check_admit(void) {
    KernelProcessTable table;
    KernelPidTable *records = calloc(1, sizeof(*records));
    kernel_ptable_format(records);
    kernel_ptable_attach(&table, records, NULL, NULL);
    CHECK_EQ(kernel_ptable_add_process(&table, 0, 0, 17, 500, 500, "/bin/init"), 1);
    char message[CONTROL_MESSAGE_BYTES] = "";
    CHECK_EQ(kernel_process_admit_outside(&table, "nonsense", 8, message, sizeof(message)), -LINUX_EINVAL);
    CHECK(!strcmp(message, "the request is not one"));
    const char *argv[] = {"/bin/true"};
    ControlExec exec = {.argv = argv, .argc = 1, .user = "nobody"};
    unsigned char *data;
    size_t size;
    CHECK_EQ(kernel_control_exec_encode(&exec, &data, &size), 0);
    CHECK_EQ(kernel_process_admit_outside(&table, data, size, message, sizeof(message)), -LINUX_EINVAL);
    CHECK(!strcmp(message, "--user nobody is not UID or UID:GID"));
    free(data);
    exec.user = "1000:100";
    CHECK_EQ(kernel_control_exec_encode(&exec, &data, &size), 0);
    for (int32_t expected = 2; expected <= 3; ++expected) {
        int32_t pid = kernel_process_admit_outside(&table, data, size, message, sizeof(message));
        CHECK_EQ(pid, expected);
        KernelPidRecord record;
        CHECK_EQ(kernel_ptable_get(&table, pid, &record), 0);
        CHECK_EQ(record.parent, 0);
        CHECK_EQ(record.sid, pid);
        CHECK_EQ(record.pgid, pid);
    }
    free(data);
    free(records);
}

// Why an instance ended, as its client reads it: one line, whatever the message is.
static void check_end(void) {
    const struct {
        ControlEnd end;
        const char *line;
    } cases[] = {
        {{CONTROL_ENDED_EXITED, 3, ""}, "3 exited\n"},
        {{CONTROL_ENDED_KILLED, 139, NULL}, "139 killed\n"},
        {{CONTROL_ENDED_STOPPED, 137, ""}, "137 stopped\n"},
        {{CONTROL_ENDED_NOT_STARTED, 125, "two\nlines"}, "125 not-started two lines\n"},
        {{CONTROL_ENDED_TAKEN_OVER, 125, "by another"}, "125 taken-over by another\n"},
        {{CONTROL_ENDED_UNSAVED, 125, "here"}, "125 unsaved here\n"},
    };
    CHECK(kernel_control_is_wait("wait") && !kernel_control_is_wait("wait ") && !kernel_control_is_wait("stop"));
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        int ends[2];
        CHECK_EQ(socketpair(AF_UNIX, SOCK_STREAM, 0, ends), 0);
        const ControlStream stream = {stream_read, stream_write, &ends[0]};
        CHECK_EQ(kernel_control_tell_end(&stream, &cases[i].end), 0);
        unsigned char header[CONTROL_HEADER_BYTES];
        char text[64] = "";
        CHECK_EQ(stream_read(&ends[1], header, sizeof(header)), 0);
        CHECK_EQ(header[0], CONTROL_DATA);
        CHECK_EQ(header[1], strlen(cases[i].line));
        CHECK_EQ(stream_read(&ends[1], text, header[1]), 0);
        CHECK(!strcmp(text, cases[i].line));
        CHECK_EQ(stream_read(&ends[1], header, sizeof(header)), 0);
        CHECK_EQ(header[0], CONTROL_DONE);
        close(ends[0]);
        close(ends[1]);
    }
    // A message that is longer than a line is cut, and still ends it.
    static char huge[2 * CONTROL_LINE_BYTES], got[CONTROL_LINE_BYTES];
    memset(huge, 'x', sizeof(huge) - 1);
    int ends[2];
    CHECK_EQ(socketpair(AF_UNIX, SOCK_STREAM, 0, ends), 0);
    const ControlStream stream = {stream_read, stream_write, &ends[0]};
    CHECK_EQ(kernel_control_tell_end(&stream, &(ControlEnd){CONTROL_ENDED_NOT_STARTED, 125, huge}), 0);
    unsigned char header[CONTROL_HEADER_BYTES];
    CHECK_EQ(stream_read(&ends[1], header, sizeof(header)), 0);
    const size_t size = (size_t)header[1] | (size_t)header[2] << 8;
    CHECK(size < sizeof(got) && !stream_read(&ends[1], got, size) && got[size - 1] == '\n' && got[size - 2] == 'x');
    close(ends[0]);
    close(ends[1]);
}

int main(void) {
    check_end();
    check_snapshot();
    check_refusal();
    check_exit();
    check_other_commands();
    check_handed();
    check_mappable();
    check_gone();
    check_exec_request();
    check_exec();
    check_admit();
    return check_result();
}
