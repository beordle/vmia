#ifndef ELF_RUNTIME_POSIX_CONTROL_H
#define ELF_RUNTIME_POSIX_CONTROL_H

// The transport of an instance's control channel (core/instance/control.h) on Linux and macOS: a
// Unix stream socket STATE_DIR/run/NAME, in a directory only this user can enter. A socket's path
// is at most 107 bytes on Linux and 103 on macOS, which a state directory can exceed: on Linux
// both ends name the socket through a descriptor of the directory (/proc/self/fd/N/NAME), which
// is always short; macOS has no such name, and a name whose path does not fit is refused.

#include "core/instance/control.h"

#include <poll.h>
#include <stdint.h>

// A name an instance holds: the listening socket, and what removes the name again.
typedef struct {
    int listener;  // -1 when the instance has no name
    int directory; // STATE_DIR/run
    char name[128];
} PosixControlName;

// In the instance, before it has any process: takes the name. Returns 0, or -1 with a line in
// `message`: another running instance has the name, or the directory cannot be made. A socket
// that a dead instance left is replaced.
int posix_control_listen(const char *state_dir, const char *name, PosixControlName *taken, char *message,
                         size_t capacity);
// In the instance: the next client at the listener, closed on exec and raising no SIGPIPE when
// it goes away. -1 with errno.
int posix_control_accept(int listener);
// Gives the name back: the socket is removed. For the process that answers at it, as it ends.
void posix_control_release(PosixControlName *taken);
// Closes the descriptors in a process that does not answer at the name.
void posix_control_forget(PosixControlName *taken);

// The clients at a listener that have not said what they want yet, for an owner that answers among
// other business and so never waits for one (the Linux broker, the macOS supervisor): it takes
// what a client has sent as it comes, up to the end of its command line and no further (what
// follows is for whoever answers), and a client that says nothing only holds its place until a
// newer one needs it.
enum { POSIX_CONTROL_PENDING = 8 };
typedef struct {
    struct {
        int fd; // -1: free
        uint64_t order;
        size_t used;
        char line[CONTROL_LINE_BYTES];
    } slots[POSIX_CONTROL_PENDING];
    uint64_t order;
} PosixControlClients;
void posix_control_clients_init(PosixControlClients *clients);
// Closes the clients that are still there.
void posix_control_clients_destroy(PosixControlClients *clients);
// The POSIX_CONTROL_PENDING entries to poll, into `waits` (a free slot's descriptor is -1, which
// poll passes over).
void posix_control_clients_waits(const PosixControlClients *clients, struct pollfd *waits);
// Takes the next client at `listener`, in place of the one that has waited longest when all are
// taken.
void posix_control_clients_accept(PosixControlClients *clients, int listener);
// Takes what client `slot` sent, once poll said it has something. The client's descriptor, now
// the caller's, once its line is whole, the line in `line` (CONTROL_LINE_BYTES, without the
// newline); else -1 (the line is not whole yet, or the client went away or sent no command line).
int posix_control_clients_read(PosixControlClients *clients, size_t slot, char *line);

// The descriptors of a command this process carries out: its client's connection and, of exec, the
// streams that came with it. They are the command's alone. A process forked from this one
// meanwhile, on another thread, has no part in it, and would keep them open for as long as it
// lives: the reader of an exec's output would never see its end. So a fork's child closes the
// descriptors of every command that is held (close on exec is no help: a worker's fork runs on).
typedef struct PosixControlCommand {
    int client;     // -1: none
    int streams[3]; // -1: none
    struct PosixControlCommand *next, **link; // among those held; link is NULL for one that is not
} PosixControlCommand;
// Starts holding `command`, with no descriptors yet; it stays where it is until it is let go of.
void posix_control_hold(PosixControlCommand *command);
// Closes what `command` holds, and holds it no more.
void posix_control_let_go(PosixControlCommand *command);

// The broker answers at the name, and only the instance's first process can stop the guest for a
// snapshot: the broker hands it the client's connection and the command line it read
// (core/instance/control.h, kernel_control_serve_command) over a socket pair of theirs.
// posix_control_hand returns 0 or a negative Linux errno, at once: -LINUX_EAGAIN while the other
// end has not taken what was handed before. posix_control_take waits for the next one, which
// `command` holds from then on; `line` has CONTROL_LINE_BYTES; returns 0, or a negative Linux errno
// when the broker is gone.
int posix_control_hand(int pair, int client, const char *line);
int posix_control_take(int pair, PosixControlCommand *command, char *line);

// One running instance of a state directory.
typedef struct {
    const char *name;
    long pid; // the host process that answers at the name
} PosixControlListed;
// Calls `each` for every name of `state_dir` that something answers at, and removes the sockets
// that dead instances left. Returns 0, or a negative Linux errno when the directory cannot be read
// (none yet is no instance, not an error).
int posix_control_list(const char *state_dir, void (*each)(void *context, const PosixControlListed *listed),
                       void *context);

// A stream over the connected descriptor *`fd`, for kernel_control_serve and
// kernel_control_request.
ControlStream posix_control_stream(int *fd);

// In a client: instance_request (core/instance/launch.h).
int posix_control_request(const char *state_dir, const char *name, const char *command, const char *file,
                          char *message, size_t capacity);

// exec's request (core/instance/control.h): its frame, with the three standard streams in
// SCM_RIGHTS on the frame's first bytes.
//
// In the instance: takes the request off client `fd`, once its command line is read: the bytes
// into *data (malloc'd; the caller frees them) and *size, the streams into `command`, which is held.
// 0, or a negative Linux errno with no data to free.
int posix_control_take_request(int fd, void **data, size_t *size, PosixControlCommand *command);
// In a client: sends exec and `request` (ControlExec's bytes) with `streams` to the instance `name`
// of `state_dir`, and waits for the process to end (kernel_control_exec_wait): CONTROL_OK with its
// wait status in *status, else CONTROL_REJECTED or CONTROL_BROKEN with why in `message`.
int posix_control_exec(const char *state_dir, const char *name, const void *request, size_t size,
                       const int streams[3], int32_t *status, char *message, size_t capacity);
// Same as posix_control_exec, but when `tty` is nonzero puts stdin in raw mode (if interactive
// and a terminal) and forwards SIGWINCH as CONTROL_RESIZE frames on the control channel until
// the process exits (the PTY itself lives in core/tty inside the instance).
int posix_control_exec_tty(const char *state_dir, const char *name, const void *request, size_t size,
                           const int streams[3], int interactive, int32_t *status, char *message,
                           size_t capacity);

#endif
