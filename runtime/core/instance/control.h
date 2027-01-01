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
//                   (a snapshot kept for many restores: " mappable", ControlHost.take_mappable)
//   snapshot-exit   the same, and the instance stays stopped after CONTROL_DONE: the client
//                   publishes the file and sends CONTROL_COMMIT, the instance answers
//                   CONTROL_COMMITTED and ends with status 0. A client that goes away before it
//                   commits lets the instance go on: a snapshot is never the only copy of a
//                   process until its file is whole.
//   stop            the instance ends, after it answered CONTROL_DONE
//   exec            one more process in the instance (vmia exec). After the line the client sends
//                   one CONTROL_REQUEST frame, the request (ControlExec, kernel_control_exec_encode),
//                   and with it the host's handles of the process's standard input, output and
//                   error, in that order, as the host's transport carries handles (SCM_RIGHTS on a
//                   Unix socket; on Windows their values in the client before the frame, which the
//                   broker duplicates: host/win32/control.h). The reply is CONTROL_FAILED when no process started, else
//                   CONTROL_EXITED once the process ended: four bytes, its wait status as Linux's
//                   wait reports it (little-endian). A client that goes away leaves the process be.
//   volumes         the reply is one CONTROL_DATA frame or more with a line of text for each volume that cloudfs keeps,
//                   after one of column names: LIMIT USED PENDING STATE GUEST. The first three are bytes: what the
//                   files may take on this machine, what they take, and what was written and is not uploaded yet.
//                   STATE is ok, over (more is used than the limit says, and is being let go of), failing
//                   (the store is away) or lost (another instance has the session); before the instance runs,
//                   opening, or waiting (the same, and the store is away). GUEST, the path, is the rest
//   volume-limit BYTES GUEST   sets the limit of the volume at GUEST, and answers as `volumes` does without waiting
//                   for it to hold. Nothing that is not uploaded is lost to it
//   wait            the reply comes when the instance ends, and says why (ControlEnd): one CONTROL_DATA frame, the
//                   line `STATUS REASON [MESSAGE]`. Linux alone has it so far
//   anything else   is the host's (ControlHost.other): devices, for one

#include <stddef.h>
#include <stdint.h>

enum {
    CONTROL_DATA = 'd',
    CONTROL_DONE = 'k',
    CONTROL_FAILED = 'e',
    CONTROL_COMMIT = 'c',
    CONTROL_COMMITTED = 'a',
    CONTROL_REQUEST = 'r',
    CONTROL_EXITED = 'x',
    CONTROL_RESIZE = 'w', // 4 bytes: u16 cols, u16 rows (little-endian), client -> instance
    // The longest command line, and the longest text of a CONTROL_FAILED frame.
    CONTROL_LINE_BYTES = 4096,
    CONTROL_MESSAGE_BYTES = 512,
    // A frame's header: its kind, then its length in four bytes, little-endian.
    CONTROL_HEADER_BYTES = 5,
    // The largest exec request, and the most arguments and variables it holds.
    CONTROL_REQUEST_BYTES = 1 << 20,
    CONTROL_EXEC_STRINGS = 1 << 16,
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
    // `exec`: takes the request off `stream` (its frame and the handles that came with it are the
    // host's transport's to read: kernel_control_request_size checks the frame's header) and starts
    // the process. Returns 0 once it runs: the reply is then the host's to send when the process
    // ends (kernel_control_exited), with whatever holds the stream by then. Otherwise a negative
    // Linux errno with why in `message`, and no process. NULL when the host has no exec.
    int (*exec)(void *host, const ControlStream *stream, char *message, size_t capacity);
    // `stop`: what the instance keeps for the next one before it ends (the translations it shared,
    // refactor/30-persistent-translations.md), before the answer, so that an instance the client
    // starts next finds it. NULL when it keeps nothing.
    void (*keep)(void *host);
    // `take`, for a snapshot whose restores map its file and share the memory they do not write
    // (KernelSnapshotSave.mappable). NULL when the host has none.
    int (*take_mappable)(void *host, int same_cpu, int (*emit)(void *context, const void *data, size_t size),
                         void *context, char *message, size_t capacity);
} ControlHost;

// In the instance: answers the one command of the client at `stream`.
void kernel_control_serve(const ControlStream *stream, const ControlHost *host);

// The same in two steps, for a host where the process that owns the endpoint is not the one that
// can stop the guest (the Linux broker and the instance's first process): the owner takes the
// command line off the stream, without its newline and however it waits for it, and hands the
// stream and the line to the other, which goes on with kernel_control_serve_command. `stop` the
// other carries out too, keeping what the instance keeps first; the owner ends the instance itself
// should that not happen (kernel_control_is_stop): when it cannot hand the command over, or the
// other does not end in time.
// kernel_control_read_command is the plain way to take the line: it waits for the client, so it
// is for an owner that gives each client a thread of its own. `line` holds CONTROL_LINE_BYTES.
// Returns 0, or a negative Linux errno (-LINUX_EMSGSIZE for a line that is too long).
int kernel_control_read_command(const ControlStream *stream, char *line);
int kernel_control_is_stop(const char *line);
void kernel_control_serve_command(const ControlStream *stream, const char *line, const ControlHost *host);
// Text or a part of a snapshot, in CONTROL_DATA frames. 0, or a negative Linux errno.
int kernel_control_send_data(const ControlStream *stream, const void *data, size_t size);
// The last frame of a reply: CONTROL_DONE when `error` is 0, else CONTROL_FAILED with `message`.
void kernel_control_answer(const ControlStream *stream, int error, const char *message);

// Why an instance ended, for who takes care of it: what to do about it is theirs. The words are of the protocol, and
// stay what they are; `message` is for people.
typedef enum {
    CONTROL_ENDED_EXITED,      // "exited": its first process did
    CONTROL_ENDED_KILLED,      // "killed": a signal ended that
    CONTROL_ENDED_STOPPED,     // "stopped": somebody asked with `stop`
    CONTROL_ENDED_NOT_STARTED, // "not-started": it cannot, as it was asked to
    CONTROL_ENDED_TAKEN_OVER,  // "taken-over": another instance has a session of its
    CONTROL_ENDED_UNSAVED,     // "unsaved": it ended, and some of what it wrote is on this machine alone
} ControlEndReason;
typedef struct {
    ControlEndReason reason;
    int status; // what a shell reports of the instance: its exit status, or 128 plus the signal
    const char *message;
} ControlEnd;

int kernel_control_is_wait(const char *line);
// The whole reply to `wait`. 0, or a negative Linux errno.
int kernel_control_tell_end(const ControlStream *stream, const ControlEnd *end);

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

// ---- exec -------------------------------------------------------------------------------------

// What `vmia exec` asks for: a process that starts on its own, in a session of its own and with no
// parent in the instance, as a process that nsenter brings into another
// process's namespaces has none there. The client says it all, its environment included: what `-e NAME`
// passes on is the client's, not the instance's.
typedef struct {
    const char *const *argv; // the program, a guest path, then its arguments: at least one
    size_t argc;
    const char *const *env; // NAME=VALUE
    size_t envc;
    const char *cwd;  // a guest path, or NULL for the root
    const char *user; // UID[:GID], or NULL for the instance's own (vmia run --user)
    uint8_t tty;       // nonzero: allocate a core/tty pseudo-terminal for standard streams 0/1/2
    uint16_t tty_cols; // initial terminal columns (0: 80)
    uint16_t tty_rows; // initial terminal rows (0: 24)
} ControlExec;

// The request's bytes, into *data (malloc'd; the caller frees it) and *size. 0, -LINUX_E2BIG when
// they would be more than CONTROL_REQUEST_BYTES or CONTROL_EXEC_STRINGS, -LINUX_EINVAL for a
// request without a program, -LINUX_ENOMEM.
int kernel_control_exec_encode(const ControlExec *exec, unsigned char **data, size_t *size);
// The request in `data`: *out points into it, which must outlive *out; its arrays are its own
// (kernel_control_exec_free). 0, -LINUX_EINVAL for bytes that are not one, -LINUX_ENOMEM.
int kernel_control_exec_decode(const void *data, size_t size, ControlExec *out);
void kernel_control_exec_free(ControlExec *exec);

// A frame's header for `kind` and `size`.
void kernel_control_frame_header(unsigned char header[CONTROL_HEADER_BYTES], int kind, size_t size);
// In the instance: the size of the CONTROL_REQUEST frame whose header is `header`. 0, or
// -LINUX_EPROTO for another frame or one larger than CONTROL_REQUEST_BYTES.
int kernel_control_request_size(const unsigned char header[CONTROL_HEADER_BYTES], size_t *size);
// The last frame of an exec's reply: the process ended with wait status `status`. 0 or a
// negative Linux errno (the client went away, which is no matter to the instance).
int kernel_control_exited(const ControlStream *stream, int32_t status);
// In a client, once it sent the line and the request: waits for the process to end. CONTROL_OK
// with its wait status in *status; CONTROL_REJECTED (it did not start) or CONTROL_BROKEN, with
// why in `message`.
int kernel_control_exec_wait(const ControlStream *stream, int32_t *status, char *message, size_t capacity);
// Sends a CONTROL_RESIZE frame (u16 cols, u16 rows, little-endian) on `stream`. 0 or negative errno.
int kernel_control_send_resize(const ControlStream *stream, uint16_t cols, uint16_t rows);
// Decodes a CONTROL_RESIZE frame payload (`size` must be 4). 0 or -LINUX_EPROTO.
int kernel_control_decode_resize(const void *data, size_t size, uint16_t *cols, uint16_t *rows);
// What a shell reports for wait status `status`: the exit code, or 128 plus the signal that ended
// the process.
int kernel_control_shell_status(int32_t status);

#endif
