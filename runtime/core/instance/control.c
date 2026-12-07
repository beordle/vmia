#include "control.h"

#include "core/linux_errno.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

static int send_frame(const ControlStream *stream, int kind, const void *data, size_t size) {
    unsigned char header[5] = {(unsigned char)kind, (unsigned char)size, (unsigned char)(size >> 8),
                               (unsigned char)(size >> 16), (unsigned char)(size >> 24)};
    int error = stream->write(stream->stream, header, sizeof(header));
    return error || !size ? error : stream->write(stream->stream, data, size);
}

// A snapshot's bytes, cut into frames a client can hold.
static int emit_data(void *context, const void *data, size_t size) {
    enum { FRAME_BYTES = 1 << 20 };
    for (size_t done = 0; done < size;) {
        size_t part = size - done < FRAME_BYTES ? size - done : FRAME_BYTES;
        int error = send_frame(context, CONTROL_DATA, (const char *)data + done, part);
        if (error) return error;
        done += part;
    }
    return 0;
}

void kernel_control_answer(const ControlStream *stream, int error, const char *message) {
    if (error) send_frame(stream, CONTROL_FAILED, message, strnlen(message, CONTROL_MESSAGE_BYTES - 1));
    else send_frame(stream, CONTROL_DONE, NULL, 0);
}

static void answer(const ControlStream *stream, int error, const char *message) {
    kernel_control_answer(stream, error, message);
}

int kernel_control_read_command(const ControlStream *stream, char *line) {
    for (size_t used = 0; used < CONTROL_LINE_BYTES; ++used) {
        int error = stream->read(stream->stream, line + used, 1);
        if (error) return error;
        if (line[used] == '\n') {
            line[used] = 0;
            return 0;
        }
    }
    return -LINUX_EMSGSIZE;
}

int kernel_control_is_stop(const char *line) { return !strcmp(line, "stop"); }

void kernel_control_serve(const ControlStream *stream, const ControlHost *host) {
    char line[CONTROL_LINE_BYTES];
    if (!kernel_control_read_command(stream, line)) kernel_control_serve_command(stream, line, host);
}

void kernel_control_serve_command(const ControlStream *stream, const char *line, const ControlHost *host) {
    char message[CONTROL_MESSAGE_BYTES] = "";
    static const char same_cpu_word[] = " same-cpu";
    size_t word = strcspn(line, " ");
    int same_cpu = !strcmp(line + word, same_cpu_word);
    int exits = (same_cpu || !line[word]) && word == 13 && !memcmp(line, "snapshot-exit", 13);
    if (exits || ((same_cpu || !line[word]) && word == 8 && !memcmp(line, "snapshot", 8))) {
        int error = host->take(host->host, same_cpu, emit_data, (void *)stream, message, sizeof(message));
        if (error && !*message) snprintf(message, sizeof(message), "the snapshot failed (%d)", error);
        answer(stream, error, message);
        // The instance ends only once the client says the file is whole.
        unsigned char commit = 0;
        int end = !error && exits && !stream->read(stream->stream, &commit, 1) && commit == CONTROL_COMMIT;
        if (end) {
            unsigned char committed = CONTROL_COMMITTED;
            stream->write(stream->stream, &committed, 1);
        }
        host->resume(host->host, end);
    } else if (kernel_control_is_stop(line) && host->stop) {
        // The answer first: the process that serves may be one of those that end.
        answer(stream, 0, message);
        host->stop(host->host);
    } else {
        int error = host->other ? host->other(host->host, line, message, sizeof(message)) : -LINUX_EINVAL;
        if (error && !*message) snprintf(message, sizeof(message), "unknown control command: %.200s", line);
        answer(stream, error, message);
    }
}

static int broken(char *message, size_t capacity, const char *what, int error) {
    snprintf(message, capacity, "%s (%d)", what, error);
    return CONTROL_BROKEN;
}

int kernel_control_request(const ControlStream *stream, const char *command, const ControlSink *sink, char *message,
                           size_t capacity) {
    static unsigned char data[1 << 16];
    size_t length = strlen(command);
    if (capacity) *message = 0;
    int error = length < CONTROL_LINE_BYTES ? stream->write(stream->stream, command, length) : -LINUX_EINVAL;
    if (!error) error = stream->write(stream->stream, "\n", 1);
    if (error) return broken(message, capacity, "cannot send the command", error);
    for (;;) {
        unsigned char header[5];
        if ((error = stream->read(stream->stream, header, sizeof(header))))
            return broken(message, capacity, "the instance went away before it answered", error);
        size_t size = (size_t)header[1] | (size_t)header[2] << 8 | (size_t)header[3] << 16 | (size_t)header[4] << 24;
        if (header[0] == CONTROL_DATA && sink) {
            for (size_t part; size; size -= part) {
                part = size < sizeof(data) ? size : sizeof(data);
                if ((error = stream->read(stream->stream, data, part)))
                    return broken(message, capacity, "the instance went away while it sent the snapshot", error);
                if ((error = sink->write(sink->sink, data, part)))
                    return broken(message, capacity, "cannot write the snapshot", error);
            }
        } else if (header[0] == CONTROL_FAILED && size < CONTROL_MESSAGE_BYTES) {
            char text[CONTROL_MESSAGE_BYTES] = "";
            if (size && (error = stream->read(stream->stream, text, size)))
                return broken(message, capacity, "the instance went away while it answered", error);
            snprintf(message, capacity, "%s", text);
            return CONTROL_REJECTED;
        } else if (header[0] == CONTROL_DONE && !size) {
            break;
        } else {
            return broken(message, capacity, "the instance's answer is not one", -LINUX_EPROTO);
        }
    }
    if (!sink) return CONTROL_OK;
    if ((error = sink->publish(sink->sink))) return broken(message, capacity, "cannot publish the snapshot", error);
    if (strncmp(command, "snapshot-exit", 13)) return CONTROL_OK;
    unsigned char commit = CONTROL_COMMIT, committed = 0;
    if ((error = stream->write(stream->stream, &commit, 1)) || (error = stream->read(stream->stream, &committed, 1)) ||
        committed != CONTROL_COMMITTED)
        return broken(message, capacity, "the snapshot is published, but the instance did not confirm that it ended",
                      error ? error : -LINUX_EPROTO);
    return CONTROL_OK;
}
