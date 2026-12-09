// The client side of core/instance/launch.h on a POSIX host (Linux, macOS): the commands that reach
// a running instance through its control channel (host/posix/control.h), and where the state
// directory is by default. The instance's own side is the host's.

#include "host/posix/control.h"

#include "host/posix/errno_map.h"
#include "core/instance/launch.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>

extern char **environ;

typedef struct {
    void (*each)(void *context, const InstanceListed *listed);
    void *context;
} Listing;

static void list_one(void *context, const PosixControlListed *listed) {
    const Listing *listing = context;
    listing->each(listing->context, &(InstanceListed){.name = listed->name, .pid = listed->pid});
}

int instance_list(const char *state_dir, void (*each)(void *context, const InstanceListed *listed), void *context) {
    Listing listing = {each, context};
    return posix_control_list(state_dir, list_one, &listing) ? CONTROL_BROKEN : CONTROL_OK;
}

int instance_request(const char *state_dir, const char *name, const char *command, const char *file, char *message,
                     size_t capacity) {
    return posix_control_request(state_dir, name, command, file, message, capacity);
}

int instance_exec(const char *state_dir, const char *name, const RunSpec *spec) {
    RunStrings environment;
    if (run_spec_environment(spec, environ, &environment)) {
        fputs("vmia: cannot allocate the process's environment\n", stderr);
        return INSTANCE_FAILED;
    }
    const ControlExec exec = {.argv = spec->argv.items, .argc = spec->argv.count, .env = environment.items,
                              .envc = environment.count, .cwd = spec->cwd, .user = spec->user};
    unsigned char *request;
    size_t size;
    int error = kernel_control_exec_encode(&exec, &request, &size);
    free(environment.items);
    if (error) {
        fprintf(stderr, "vmia: exec: %s\n", error == -LINUX_E2BIG ? "the arguments and environment are too long" : strerror(-error));
        return INSTANCE_FAILED;
    }
    char message[CONTROL_MESSAGE_BYTES + 64];
    int32_t status = 0;
    int result;
    if (spec->tty) {
        char pts_name[128];
        int master = posix_openpt(O_RDWR | O_NOCTTY);
        int slave = -1;
        int pty_err = master < 0 || fcntl(master, F_SETFD, FD_CLOEXEC) || grantpt(master) || unlockpt(master) ||
                              ptsname_r(master, pts_name, sizeof(pts_name))
                          ? errno
                          : 0;
        if (!pty_err && (slave = open(pts_name, O_RDWR | O_NOCTTY | O_CLOEXEC)) < 0) pty_err = errno;
        if (pty_err) {
            if (master >= 0) close(master);
            free(request);
            fprintf(stderr, "vmia: exec: cannot open a pseudo-terminal: %s\n", strerror(pty_err));
            return INSTANCE_FAILED;
        }
        struct winsize ws = {.ws_row = 24, .ws_col = 80};
        if (spec->tty_cols > 0 && spec->tty_rows > 0) {
            ws.ws_col = (unsigned short)spec->tty_cols;
            ws.ws_row = (unsigned short)spec->tty_rows;
        } else {
            for (int fd = STDOUT_FILENO; fd >= STDIN_FILENO; --fd) {
                if (isatty(fd) && !ioctl(fd, TIOCGWINSZ, &ws)) break;
            }
        }
        (void)ioctl(master, TIOCSWINSZ, &ws);
        result = posix_control_exec_tty(state_dir, name, request, size, slave, master, spec->interactive ? 1 : 0,
                                        &status, message, sizeof(message));
        close(master);
    } else {
        // Without -i the process reads nothing: an empty standard input, as `docker exec` gives one.
        int input = spec->interactive ? STDIN_FILENO : open("/dev/null", O_RDONLY | O_CLOEXEC);
        if (input < 0) {
            free(request);
            fprintf(stderr, "vmia: exec: cannot open /dev/null: %s\n", strerror(errno));
            return INSTANCE_FAILED;
        }
        const int streams[3] = {input, STDOUT_FILENO, STDERR_FILENO};
        result = posix_control_exec(state_dir, name, request, size, streams, &status, message, sizeof(message));
        if (!spec->interactive) close(input);
    }
    free(request);
    if (result == CONTROL_OK) return kernel_control_shell_status(status);
    fprintf(stderr, "vmia: %s\n", message);
    return INSTANCE_FAILED;
}

