#ifndef ELF_RUNTIME_WORKER_IOS_AARCH64_H
#define ELF_RUNTIME_WORKER_IOS_AARCH64_H

// The iOS worker as a library (worker/ios_aarch64.c; refactor/06-hosts.md, section 6.4): what an
// app shell calls to run a Linux AArch64 program in its own process. C only; the shell's Swift or
// Objective-C wraps it.
//
// An instance runs entirely in the app's process: every guest process in a guest window of its own
// (in-process fork and execve), the instance's service in a thread, no launcher, no supervisor, no
// host process created. At most one instance runs at a time per app process (a concurrent start
// fails with EBUSY); call vmia_ios_destroy after vmia_ios_wait to join all threads and release the
// instance's resources.
//
// The calls take Linux signal numbers and return 0 or a positive host errno, unless they say
// otherwise.

#include "core/instance/run_spec.h"
#include "display/display_hal.h"

#include <stddef.h>
#include <sys/types.h>

typedef struct {
    // What the guest wrote to its standard output (stream 1) or error (2); with a terminal, both
    // come as stream 1. On a thread of the library's, one call at a time; `data` is valid for the
    // call only.
    void (*output)(void *context, int stream, const void *data, size_t size);
    // The instance ended: its first process exited with `status`, or was killed (128 plus the
    // signal), or could not start (125). After the last output; once, on a thread of the
    // library's.
    void (*exited)(void *context, int status);
    // Optional: native iOS display HAL (UIKit/CALayer/Metal view) used when `spec->gui` is set.
    // When NULL, `spec->gui` may be "headless" or "headless-once".
    const HostDisplayHal *display_hal;
    // Optional: called once the in-instance Wayland compositor is ready with the input/window
    // callbacks the app shell uses to forward touch/pointer/keyboard/resize events.
    void (*display_ready)(void *context, const HostDisplayCallbacks *callbacks);
    void *context;
} VmiaIosCallbacks;

typedef struct VmiaIosInstance VmiaIosInstance;

// Starts the instance `spec` describes (core/instance/run_spec.h, as cli/command.c fills it in):
// returns once its first program is loaded and about to run, or failed to. What the iOS worker
// takes of it: the root directory (--root, read-only or not), a host directory at /root and one
// more at any other guest path (-v), the program and its arguments, the environment (-e; there is
// no caller's environment to pass on, but TERM with a terminal), the user (--user), the egress
// setting and DNS rules, a terminal (--tty), and `state_dir`, which must be a short path of the
// app's container (its tmp/ is the guest's /tmp; the guest's Unix socket names live below it). It
// refuses the rest, with why in `message`. `spec` need not outlive the call. On success *out is
// the instance, which the shell keeps until `exited` was called.
int vmia_ios_start(const RunSpec *spec, const VmiaIosCallbacks *callbacks, VmiaIosInstance **out, char *message,
                   size_t capacity);

// Writes `size` bytes of the guest's standard input (with a terminal: what is typed at it). Blocks
// while the guest does not read; returns the count written, or -1 with errno.
ssize_t vmia_ios_write(VmiaIosInstance *instance, const void *data, size_t size);
// The guest's standard input ends (EOF). Without a terminal only; with one, write ^D.
int vmia_ios_close_input(VmiaIosInstance *instance);
// The terminal is `rows` by `columns` characters now: the guest is sent SIGWINCH. ENOTTY without
// a terminal.
int vmia_ios_set_terminal_size(VmiaIosInstance *instance, unsigned rows, unsigned columns);
// Sends `signal` to the guest's processes as its terminal would (SIGINT for ^C, SIGTSTP is not
// followed: nothing stops the app).
int vmia_ios_signal(VmiaIosInstance *instance, int signal);
// Ends the instance as SIGKILL does: `exited` follows with 137.
int vmia_ios_stop(VmiaIosInstance *instance);
// Captures a snapshot of the running instance into `path` (compatible with macOS arm64 and Linux
// aarch64). When `exit_after` is non-zero, ends the instance cleanly with status 0 after saving.
// Returns 0 or a positive host errno, with why in `message` on failure.
int vmia_ios_snapshot(VmiaIosInstance *instance, const char *path, int exit_after, char *message, size_t capacity);
// Waits until `exited` was called, and gives the status it was called with.
int vmia_ios_wait(VmiaIosInstance *instance, int *status);
// Joins the instance's threads and releases its service, console, and guest address space.
// Call after vmia_ios_wait (or after the `exited` callback). `instance` must not be used again.
void vmia_ios_destroy(VmiaIosInstance *instance);

#endif
