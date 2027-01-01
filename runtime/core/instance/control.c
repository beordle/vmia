#include "control.h"

#include "core/linux_errno.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void kernel_control_frame_header(unsigned char header[CONTROL_HEADER_BYTES], int kind, size_t size) {
    header[0] = (unsigned char)kind;
    for (int i = 0; i < 4; ++i) header[1 + i] = (unsigned char)(size >> (8 * i));
}

static size_t frame_size(const unsigned char header[CONTROL_HEADER_BYTES]) {
    return (size_t)header[1] | (size_t)header[2] << 8 | (size_t)header[3] << 16 | (size_t)header[4] << 24;
}

static int send_frame(const ControlStream *stream, int kind, const void *data, size_t size) {
    unsigned char header[CONTROL_HEADER_BYTES];
    kernel_control_frame_header(header, kind, size);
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

int kernel_control_send_data(const ControlStream *stream, const void *data, size_t size) {
    return emit_data((void *)(uintptr_t)stream, data, size);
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

int kernel_control_is_wait(const char *line) { return !strcmp(line, "wait"); }

int kernel_control_tell_end(const ControlStream *stream, const ControlEnd *end) {
    static const char *const words[] = {
        [CONTROL_ENDED_EXITED] = "exited",           [CONTROL_ENDED_KILLED] = "killed",
        [CONTROL_ENDED_STOPPED] = "stopped",         [CONTROL_ENDED_NOT_STARTED] = "not-started",
        [CONTROL_ENDED_TAKEN_OVER] = "taken-over",   [CONTROL_ENDED_UNSAVED] = "unsaved",
    };
    char line[CONTROL_LINE_BYTES];
    const char *message = end->message ? end->message : "";
    int size = snprintf(line, sizeof(line) - 1, "%d %s%s%s", end->status, words[end->reason], *message ? " " : "", message);
    if (size < 0) return -LINUX_EINVAL;
    if ((size_t)size > sizeof(line) - 2) size = sizeof(line) - 2;
    for (int i = 0; i < size; ++i)
        if (line[i] == '\n') line[i] = ' '; // one line, whatever the message is
    line[size] = '\n';
    int error = send_frame(stream, CONTROL_DATA, line, (size_t)size + 1);
    return error ? error : send_frame(stream, CONTROL_DONE, NULL, 0);
}

void kernel_control_serve(const ControlStream *stream, const ControlHost *host) {
    char line[CONTROL_LINE_BYTES];
    if (!kernel_control_read_command(stream, line)) kernel_control_serve_command(stream, line, host);
}

void kernel_control_serve_command(const ControlStream *stream, const char *line, const ControlHost *host) {
    char message[CONTROL_MESSAGE_BYTES] = "";
    static const char mappable_word[] = " mappable", same_cpu_word[] = " same-cpu";
    size_t word = strcspn(line, " "), options = word;
    int mappable = !strncmp(line + options, mappable_word, sizeof(mappable_word) - 1);
    if (mappable) options += sizeof(mappable_word) - 1;
    int same_cpu = !strcmp(line + options, same_cpu_word), known = same_cpu || !line[options];
    int exits = known && word == 13 && !memcmp(line, "snapshot-exit", 13);
    if (exits || (known && word == 8 && !memcmp(line, "snapshot", 8))) {
        if (mappable && !host->take_mappable) {
            answer(stream, -LINUX_ENOTSUP, "this host has no mappable snapshots");
            return;
        }
        int error = (mappable ? host->take_mappable : host->take)(host->host, same_cpu, emit_data, (void *)stream,
                                                                  message, sizeof(message));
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
    } else if (!strcmp(line, "exec")) {
        int error = host->exec ? host->exec(host->host, stream, message, sizeof(message)) : -LINUX_ENOSYS;
        if (error && !*message) snprintf(message, sizeof(message), "this instance cannot start a process (%d)", error);
        // A process that runs is answered for when it ends.
        if (error) answer(stream, error, message);
    } else if (kernel_control_is_stop(line) && host->stop) {
        if (host->keep) host->keep(host->host);
        // The answer before the end: the process that serves may be one of those that end.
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
        size_t size = frame_size(header);
        if (header[0] == CONTROL_DATA && sink) {
            for (size_t part; size; size -= part) {
                part = size < sizeof(data) ? size : sizeof(data);
                if ((error = stream->read(stream->stream, data, part)))
                    return broken(message, capacity, "the instance went away while it sent its answer", error);
                if ((error = sink->write(sink->sink, data, part)))
                    return broken(message, capacity, "cannot write the instance's answer", error);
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

// ---- exec ---------------------------------------------------------------------------------------
//
// The request's bytes: the number of arguments and of variables (four bytes each, little-endian),
// one byte of which optional strings follow (1: the working directory, 2: the user), then those,
// the arguments and the variables, each ended by a NUL.

enum { EXEC_HAS_CWD = 1, EXEC_HAS_USER = 2, EXEC_HAS_TTY = 4, EXEC_FIXED = 9, EXEC_TTY_BYTES = 4 };

static void put_u16(unsigned char *at, uint16_t value) {
    at[0] = (unsigned char)(value & 0xffu);
    at[1] = (unsigned char)((value >> 8) & 0xffu);
}

static uint16_t get_u16(const unsigned char *at) {
    return (uint16_t)((unsigned)at[0] | ((unsigned)at[1] << 8));
}

static void put_u32(unsigned char *at, size_t value) {
    for (int i = 0; i < 4; ++i) at[i] = (unsigned char)(value >> (8 * i));
}

static size_t get_u32(const unsigned char *at) {
    return (size_t)at[0] | (size_t)at[1] << 8 | (size_t)at[2] << 16 | (size_t)at[3] << 24;
}

// Copies `text` and its NUL to `bytes` + *at, and moves *at past them.
static void put_string(unsigned char *bytes, size_t *at, const char *text) {
    size_t length = strlen(text) + 1;
    memcpy(bytes + *at, text, length);
    *at += length;
}

int kernel_control_exec_encode(const ControlExec *exec, unsigned char **data, size_t *size) {
    *data = NULL;
    *size = 0;
    if (!exec->argc || !exec->argv[0] || !*exec->argv[0]) return -LINUX_EINVAL;
    if (exec->argc + exec->envc > CONTROL_EXEC_STRINGS) return -LINUX_E2BIG;
    size_t total = EXEC_FIXED + (exec->tty ? EXEC_TTY_BYTES : 0);
    if (exec->cwd) total += strlen(exec->cwd) + 1;
    if (exec->user) total += strlen(exec->user) + 1;
    for (size_t i = 0; i < exec->argc; ++i) total += strlen(exec->argv[i]) + 1;
    for (size_t i = 0; i < exec->envc; ++i) total += strlen(exec->env[i]) + 1;
    if (total > CONTROL_REQUEST_BYTES) return -LINUX_E2BIG;
    unsigned char *bytes = malloc(total);
    if (!bytes) return -LINUX_ENOMEM;
    put_u32(bytes, exec->argc);
    put_u32(bytes + 4, exec->envc);
    bytes[8] = (unsigned char)((exec->cwd ? EXEC_HAS_CWD : 0) | (exec->user ? EXEC_HAS_USER : 0) |
                               (exec->tty ? EXEC_HAS_TTY : 0));
    size_t at = EXEC_FIXED;
    if (exec->tty) {
        put_u16(bytes + at, exec->tty_cols);
        put_u16(bytes + at + 2, exec->tty_rows);
        at += EXEC_TTY_BYTES;
    }
    const char *optional[2] = {exec->cwd, exec->user};
    for (size_t i = 0; i < 2; ++i)
        if (optional[i]) put_string(bytes, &at, optional[i]);
    for (size_t i = 0; i < exec->argc; ++i) put_string(bytes, &at, exec->argv[i]);
    for (size_t i = 0; i < exec->envc; ++i) put_string(bytes, &at, exec->env[i]);
    *data = bytes;
    *size = total;
    return 0;
}

// The next string at *at in bytes [*at, size): it, ended by its NUL within them, or NULL.
static const char *next_string(const char *bytes, size_t size, size_t *at) {
    if (*at >= size) return NULL;
    const char *start = bytes + *at;
    const char *end = memchr(start, 0, size - *at);
    if (!end) return NULL;
    *at += (size_t)(end - start) + 1;
    return start;
}

int kernel_control_exec_decode(const void *data, size_t size, ControlExec *out) {
    *out = (ControlExec){0};
    const unsigned char *bytes = data;
    if (size < EXEC_FIXED || size > CONTROL_REQUEST_BYTES) return -LINUX_EINVAL;
    size_t argc = get_u32(bytes), envc = get_u32(bytes + 4);
    unsigned optional = bytes[8];
    if (!argc || argc + envc > CONTROL_EXEC_STRINGS ||
        (optional & ~(unsigned)(EXEC_HAS_CWD | EXEC_HAS_USER | EXEC_HAS_TTY)))
        return -LINUX_EINVAL;
    size_t at = EXEC_FIXED;
    uint8_t tty = 0;
    uint16_t tty_cols = 0, tty_rows = 0;
    if (optional & EXEC_HAS_TTY) {
        if (size < EXEC_FIXED + EXEC_TTY_BYTES) return -LINUX_EINVAL;
        tty = 1;
        tty_cols = get_u16(bytes + at);
        tty_rows = get_u16(bytes + at + 2);
        at += EXEC_TTY_BYTES;
    }
    const char **strings = malloc((argc + envc) * sizeof(*strings));
    if (!strings) return -LINUX_ENOMEM;
    const char *cwd = NULL, *user = NULL;
    int bad = ((optional & EXEC_HAS_CWD) && !(cwd = next_string(data, size, &at))) ||
              ((optional & EXEC_HAS_USER) && !(user = next_string(data, size, &at)));
    for (size_t i = 0; !bad && i < argc + envc; ++i) bad = !(strings[i] = next_string(data, size, &at));
    if (bad || at != size || !*strings[0]) {
        free(strings);
        return -LINUX_EINVAL;
    }
    *out = (ControlExec){.argv = strings, .argc = argc, .env = strings + argc, .envc = envc, .cwd = cwd, .user = user,
                         .tty = tty, .tty_cols = tty_cols, .tty_rows = tty_rows};
    return 0;
}

void kernel_control_exec_free(ControlExec *exec) {
    free((void *)exec->argv);
    *exec = (ControlExec){0};
}

int kernel_control_request_size(const unsigned char header[CONTROL_HEADER_BYTES], size_t *size) {
    *size = frame_size(header);
    return header[0] == CONTROL_REQUEST && *size <= CONTROL_REQUEST_BYTES ? 0 : -LINUX_EPROTO;
}

int kernel_control_exited(const ControlStream *stream, int32_t status) {
    unsigned char bytes[4];
    put_u32(bytes, (uint32_t)status);
    return send_frame(stream, CONTROL_EXITED, bytes, sizeof(bytes));
}

int kernel_control_send_resize(const ControlStream *stream, uint16_t cols, uint16_t rows) {
    unsigned char bytes[4];
    put_u16(bytes, cols);
    put_u16(bytes + 2, rows);
    return send_frame(stream, CONTROL_RESIZE, bytes, sizeof(bytes));
}

int kernel_control_decode_resize(const void *data, size_t size, uint16_t *cols, uint16_t *rows) {
    if (size != 4) return -LINUX_EPROTO;
    const unsigned char *bytes = data;
    *cols = get_u16(bytes);
    *rows = get_u16(bytes + 2);
    return 0;
}

int kernel_control_exec_wait(const ControlStream *stream, int32_t *status, char *message, size_t capacity) {
    if (capacity) *message = 0;
    unsigned char header[CONTROL_HEADER_BYTES];
    int error = stream->read(stream->stream, header, sizeof(header));
    if (error) {
        // Not a failure of the channel: the instance's end took the process with it.
        snprintf(message, capacity, "the instance ended before the process did");
        return CONTROL_BROKEN;
    }
    size_t size = frame_size(header);
    if (header[0] == CONTROL_EXITED && size == 4) {
        unsigned char bytes[4];
        if ((error = stream->read(stream->stream, bytes, sizeof(bytes))))
            return broken(message, capacity, "the instance went away while it answered", error);
        *status = (int32_t)(uint32_t)get_u32(bytes);
        return CONTROL_OK;
    }
    if (header[0] == CONTROL_FAILED && size < CONTROL_MESSAGE_BYTES) {
        char text[CONTROL_MESSAGE_BYTES] = "";
        if (size && (error = stream->read(stream->stream, text, size)))
            return broken(message, capacity, "the instance went away while it answered", error);
        snprintf(message, capacity, "%s", text);
        return CONTROL_REJECTED;
    }
    return broken(message, capacity, "the instance's answer is not one", -LINUX_EPROTO);
}

int kernel_control_shell_status(int32_t status) {
    // Linux's wait status: the signal in the low seven bits, else the code in the next eight.
    int signal = status & 0x7f;
    return signal ? 128 + signal : (status >> 8) & 0xff;
}
