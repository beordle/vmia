#ifndef ELF_RUNTIME_CORE_INSTANCE_CONTROL_H
#define ELF_RUNTIME_CORE_INSTANCE_CONTROL_H

// The control channel of an instance that has a name (refactor/31-cli.md, section 5): how a
// command from outside the instance (vmia snapshot, vmia stop) reaches it. This is the protocol
// alone, over a stream of bytes that a host provides: a Unix socket under the state directory on
// Linux and macOS, a named pipe on Windows. It is apart from the broker's channel
// (core/instance/broker.h), which only the instance's own processes hold.
//
// A client connects, writes one command line ended by a newline, and reads the reply: a run of
// frames, each one byte of kind, four bytes of length (little-endian) and that many bytes.
// CONTROL_DATA frames hold a snapshot; the last frame is CONTROL_DONE (no bytes) or
// CONTROL_FAILED (why, as text). The instance never opens a host path for a client, which a
// sandboxed one could not: a snapshot comes back through the channel, and the client writes it.
//
//   snapshot        the reply is the instance's snapshot; the instance goes on. " same-cpu"
//                   after the word allows a snapshot that only resumes on a CPU like this one
//   snapshot-exit   the same, and the instance stays stopped after CONTROL_DONE: the client
//                   publishes the file and sends CONTROL_COMMIT, the instance answers
//                   CONTROL_COMMITTED and ends with status 0. A client that goes away before it
//                   commits lets the instance go on: a snapshot is never the only copy of a
//                   process until its file is whole.
//   stop            the instance ends, after it answered CONTROL_DONE
//   anything else   is the host's (ControlHost.other): devices, for one

#include <stddef.h>

enum {
    CONTROL_DATA = 'd',
    CONTROL_DONE = 'k',
    CONTROL_FAILED = 'e',
    CONTROL_COMMIT = 'c',
    CONTROL_COMMITTED = 'a',
    // The longest command line, and the longest text of a CONTROL_FAILED frame.
    CONTROL_LINE_BYTES = 4096,
    CONTROL_MESSAGE_BYTES = 512,
};

// A connected stream. Each function moves exactly `size` bytes and returns 0, or a negative Linux
// errno (-LINUX_EPIPE when the other end is gone).
typedef struct {
    int (*read)(void *stream, void *data, size_t size);
    int (*write)(void *stream, const void *data, size_t size);
    void *stream;
} ControlStream;

// What the instance does for the channel.
typedef struct {
    // Stops the instance and writes its whole snapshot through `emit`; with `same_cpu`, one that
    // only resumes on a CPU like this one may do. Returns 0, or a negative Linux errno with why
    // in `message`. The instance stays stopped until `resume`.
    int (*take)(void *host, int same_cpu, int (*emit)(void *context, const void *data, size_t size), void *context,
                char *message, size_t capacity);
    // Lets the instance go on; with `end`, ends it instead, with status 0 (and does not return).
    void (*resume)(void *host, int end);
    // Ends the instance; the client has its answer by then. May not return. NULL in a process
    // that is handed only the commands another one does not answer itself (see below).
    void (*stop)(void *host);
    // A command that is none of the above. Returns 0, or a negative Linux errno with why in
    // `message`; NULL when the host has none.
    int (*other)(void *host, const char *command, char *message, size_t capacity);
    void *host;
} ControlHost;

// In the instance: answers the one command of the client at `stream`.
void kernel_control_serve(const ControlStream *stream, const ControlHost *host);

// The same in two steps, for a host where the process that owns the endpoint is not the one that
// can stop the guest (the Linux broker and the instance's first process): the owner takes the
// command line off the stream, without its newline and however it waits for it, answers `stop`
// itself (kernel_control_is_stop, kernel_control_answer), and hands the stream and the line to
// the other, which goes on with kernel_control_serve_command.
// kernel_control_read_command is the plain way to take the line: it waits for the client, so it
// is for an owner that gives each client a thread of its own. `line` holds CONTROL_LINE_BYTES.
// Returns 0, or a negative Linux errno (-LINUX_EMSGSIZE for a line that is too long).
int kernel_control_read_command(const ControlStream *stream, char *line);
int kernel_control_is_stop(const char *line);
void kernel_control_serve_command(const ControlStream *stream, const char *line, const ControlHost *host);
// The last frame of a reply: CONTROL_DONE when `error` is 0, else CONTROL_FAILED with `message`.
void kernel_control_answer(const ControlStream *stream, int error, const char *message);

// Where a client puts a snapshot.
typedef struct {
    int (*write)(void *sink, const void *data, size_t size); // 0, or a negative Linux errno
    // The snapshot is whole: makes it durable under its name. 0, or a negative Linux errno.
    int (*publish)(void *sink);
    void *sink;
} ControlSink;

enum {
    CONTROL_OK = 0,
    CONTROL_REJECTED = 1,  // the instance said no: `message` says why
    CONTROL_BROKEN = 125,  // the channel or the sink failed: `message` says what
};

// In a client: sends `command` on `stream` and takes the reply. A snapshot command needs `sink`;
// any other takes NULL. With snapshot-exit, publishes before it lets the instance end.
int kernel_control_request(const ControlStream *stream, const char *command, const ControlSink *sink, char *message,
                           size_t capacity);

#endif
