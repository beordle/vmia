// The iOS worker (ios_aarch64.h): a Linux AArch64 instance in an app's own process
// (refactor/06-hosts.md, section 6.4). It assembles what the macOS worker does (the kernel layer
// darwin_guest.c over core/, the shadow engine hosted by fixed_native.c, aarch64_guest.h), on a
// host that creates no process, need not generate code, and does not own its process
// (host_abilities.h):
//
// - every guest process runs in this host process, each in a guest window of its own, chunked
//   unless --debug window asks for another (window_memory.h, core/instance/window_setting.h;
//   refactor/22-single-process.md, sections 14 and 15): no host fork, ever;
// - the instance's service (host directories, Unix socket names, jobs) is a thread of this process
//   (instance_service_start), on the same channel the macOS worker uses to its supervisor;
// - the guest's standard streams are a terminal or pipes the app shell reads and writes through the
//   calls below, not the app's own;
// - the instance's end is told to the shell (darwin_host_end), not the app's.
//
// It reads no environment and no command line: what it runs is the RunSpec the shell gives.
// Compiled only (refactor/06-hosts.md, section 6.4, "What was verified").

#include "ios_aarch64.h"
#include "../host/darwin/aarch64_guest.h"
#include "../host/darwin/darwin_guest.h"
#include "../host/darwin/fixed_native.h"
#include "../host/darwin/host_abilities.h"
#include "../host/darwin/instance_service.h"
#include "../host/darwin/window_memory.h"
#include "../abi/guest_abi.h"
#include "core/instance/window_setting.h"
#include "core/task/cred.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <termios.h>
#include <unistd.h>

// The guest window every guest process's memory is in without --debug window: a chunked one, with
// chunks of 1 GiB and an arena of 8 GiB. An app's address space is smaller than a Mac process's:
// the arena is what the extended virtual addressing entitlement leaves room for (to measure on a
// device).
static const char DEFAULT_WINDOW[] = "chunked:8:30";

// The switches this worker takes (core/util/debug_options.h): the guest window's alone.
static const DebugOptionInfo *const debug_tables[] = {window_debug_options, NULL};

enum {
    ROOT_STACK = 8 << 20,
    LINUX_SIGKILL = 9,
    LINUX_SIGWINCH = 28,
};

struct VmiaIosInstance {
    VmiaIosCallbacks callbacks;
    InstanceService service;
    DarwinGuestSettings settings;
    WindowSetting window; // what the guest window is (check_spec)
    DarwinGuestSpace space;
    DarwinGuestThread main_thread;
    KernelInprocess inprocess;
    pthread_mutex_t process_lock;
    int diagnostic_fd;
    // The shell's side of the guest's streams: the terminal's master, which is all three, or the
    // pipes' ends: standard input's writer, standard output's and error's readers (-1: none).
    int terminal;
    int input;
    int outputs[2];
    // The start (vmia_ios_start waits for the root thread to load the first program).
    const RunSpec *spec;
    char *message;
    size_t capacity;
    // Under `lock`: the start's outcome (1 running, -1 failed), the instance's end, and whether
    // `exited` was called.
    pthread_mutex_t lock;
    pthread_cond_t changed;
    int started, ended, reported, status;
    pthread_t root, reader;
};

// One instance per process: the kernel layer's state is the host process's (darwin_guest.c).
static atomic_flag taken = ATOMIC_FLAG_INIT;

static void set_state(VmiaIosInstance *self, int *field, int value) {
    pthread_mutex_lock(&self->lock);
    *field = value;
    pthread_cond_broadcast(&self->changed);
    pthread_mutex_unlock(&self->lock);
}

// ---- What the worker takes of the specification ------------------------------------------------

static int refuse(char *message, size_t capacity, const char *why) {
    snprintf(message, capacity, "%s", why);
    return EINVAL;
}

// The host directories the service holds (rootfs.h): the root, /root, and one more.
static int choose_mounts(const RunSpec *spec, RootfsConfig *config, char *message, size_t capacity) {
    if (spec->root_kind != RUN_ROOT_DIRECTORY || !spec->root.host)
        return refuse(message, capacity, "the iOS worker takes a root directory (--root), no image");
    *config = (RootfsConfig){.root = spec->root.host, .writable_root = !spec->root.read_only && !spec->root.immutable};
    for (size_t i = 0; i < spec->mount_count; ++i) {
        const RunMount *mount = &spec->mounts[i];
        if (!strcmp(mount->guest, "/root") && !config->home && !mount->read_only && !mount->immutable) {
            config->home = mount->host;
        } else if (!config->volume) {
            config->volume = mount->host;
            config->volume_guest = mount->guest;
            config->volume_writable = !mount->read_only && !mount->immutable;
        } else {
            return refuse(message, capacity, "the iOS worker takes a writable /root and one more host directory (-v)");
        }
    }
    return 0;
}

// Whether this worker can run `spec`, and the guest window it asks for (--debug window, else
// DEFAULT_WINDOW; core/instance/window_setting.h) into *window. 0, or EINVAL with why in `message`.
static int check_spec(const RunSpec *spec, WindowSetting *window, char *message, size_t capacity) {
    if (spec->restore) return refuse(message, capacity, "the iOS worker restores no snapshot yet");
    if (!spec->argv.count) return refuse(message, capacity, "no program to run");
    if (!spec->state_dir || !*spec->state_dir) return refuse(message, capacity, "no state directory");
    if (spec->upper) return refuse(message, capacity, "the iOS worker has no --upper");
    if (spec->cwd) return refuse(message, capacity, "the Darwin workers take no -w yet");
    if (spec->platform && strcmp(spec->platform, "linux/arm64"))
        return refuse(message, capacity, "the iOS worker runs linux/arm64 programs");
    if (spec->cpu || spec->insn_policy)
        return refuse(message, capacity, "the Darwin workers take no --cpu or instruction policy yet");
    if (spec->publish.count || spec->detach || spec->gui || spec->audio || spec->serial_count || spec->trace ||
        spec->name)
        return refuse(message, capacity, "the iOS worker takes none of -p, -d, --name, a display, audio, serial "
                                         "ports or --trace");
    // The switches are set once, here, before any thread of the instance runs.
    if (debug_options_set(spec->debug.items, spec->debug.count, debug_tables))
        return refuse(message, capacity, "the iOS worker takes no --debug but window");
    const char *window_error = window_setting_from_debug(window);
    if (!window_error && window->kind == WINDOW_SETTING_NONE)
        window_error = window_setting_parse(DEFAULT_WINDOW, NULL, window);
    if (window_error) return refuse(message, capacity, window_error);
    if (window->fork_host) return refuse(message, capacity, "the iOS worker has no host fork (--debug window-fork)");
    return 0;
}

// ---- The guest's standard streams -------------------------------------------------------------

static void close_all(int *fds, size_t count) {
    for (size_t i = 0; i < count; ++i)
        if (fds[i] >= 0) close(fds[i]);
}

static int cloexec(int fd) { return fcntl(fd, F_SETFD, FD_CLOEXEC); }

// A terminal, where the host lets the app open one (posix_openpt, decided when the instance starts):
// three descriptors of its replica for the guest, the master for the shell. 0, or a host errno.
static int open_terminal(VmiaIosInstance *self, int guest[3]) {
    int master = posix_openpt(O_RDWR | O_NOCTTY);
    if (master < 0) return errno;
    char name[128];
    int replica = -1;
    int error = cloexec(master) || grantpt(master) || unlockpt(master) || ptsname_r(master, name, sizeof(name))
                    ? errno : 0;
    if (!error && (replica = open(name, O_RDWR | O_NOCTTY | O_CLOEXEC)) < 0) error = errno;
    guest[0] = replica;
    for (int i = 1; !error && i < 3; ++i)
        if ((guest[i] = fcntl(replica, F_DUPFD_CLOEXEC, 0)) < 0) error = errno;
    if (error) {
        close(master);
        close_all(guest, 3);
        return error;
    }
    struct winsize size = {.ws_row = 24, .ws_col = 80};
    ioctl(master, TIOCSWINSZ, &size);
    self->terminal = self->input = self->outputs[0] = master;
    return 0;
}

static int open_pipes(VmiaIosInstance *self, int guest[3]) {
    int in[2] = {-1, -1}, out[2] = {-1, -1}, err[2] = {-1, -1};
    int error = pipe(in) || pipe(out) || pipe(err) ? errno : 0;
    int all[] = {in[0], in[1], out[0], out[1], err[0], err[1]};
    for (size_t i = 0; !error && i < 6; ++i)
        if (cloexec(all[i])) error = errno;
    if (error) {
        close_all(all, 6);
        return error;
    }
    guest[0] = in[0], guest[1] = out[1], guest[2] = err[1];
    self->input = in[1];
    self->outputs[0] = out[0];
    self->outputs[1] = err[0];
    return 0;
}

// The guest owns `guest` once darwin_guest_init installed them (darwin_stream_file).
static int open_streams(VmiaIosInstance *self, int tty, int guest[3]) {
    self->terminal = self->input = self->outputs[0] = self->outputs[1] = -1;
    if (tty && !open_terminal(self, guest)) return 0;
    return open_pipes(self, guest);
}

// What the guest writes goes to the shell, until the instance ended and nothing more is there.
static void *read_output(void *argument) {
    VmiaIosInstance *self = argument;
    for (size_t i = 0; i < 2; ++i)
        if (self->outputs[i] >= 0) fcntl(self->outputs[i], F_SETFL, fcntl(self->outputs[i], F_GETFL) | O_NONBLOCK);
    static char buffer[16384];
    for (;;) {
        pthread_mutex_lock(&self->lock);
        int ended = self->ended;
        pthread_mutex_unlock(&self->lock);
        struct pollfd ready[2];
        nfds_t count = 0;
        int streams[2];
        for (int i = 0; i < 2; ++i) {
            if (self->outputs[i] < 0) continue;
            streams[count] = i + 1;
            ready[count++] = (struct pollfd){self->outputs[i], POLLIN, 0};
        }
        if (!count && !ended) {
            // Every writer is gone: wait for the end.
            pthread_mutex_lock(&self->lock);
            while (!self->ended) pthread_cond_wait(&self->changed, &self->lock);
            pthread_mutex_unlock(&self->lock);
            continue;
        }
        if (poll(ready, count, ended ? 0 : 200) < 0 && errno != EINTR) break;
        int read_some = 0;
        for (nfds_t i = 0; i < count; ++i) {
            if (!ready[i].revents) continue;
            ssize_t size = read(ready[i].fd, buffer, sizeof(buffer));
            if (size > 0) {
                read_some = 1;
                if (self->callbacks.output) self->callbacks.output(self->callbacks.context, streams[i], buffer, (size_t)size);
            } else if (!size || (errno != EAGAIN && errno != EINTR)) {
                // No writer left (a terminal's master reads EIO then).
                self->outputs[streams[i] - 1] = -1;
            }
        }
        if (ended && !read_some) break;
    }
    pthread_mutex_lock(&self->lock);
    self->reported = 1;
    int status = self->status;
    pthread_cond_broadcast(&self->changed);
    pthread_mutex_unlock(&self->lock);
    if (self->callbacks.exited) self->callbacks.exited(self->callbacks.context, status);
    return NULL;
}

// darwin_host_end's hook: the instance's first process ended, or the instance cannot go on.
static void instance_ended(void *context, int status) {
    VmiaIosInstance *self = context;
    pthread_mutex_lock(&self->lock);
    self->status = status;
    self->ended = 1;
    pthread_cond_broadcast(&self->changed);
    pthread_mutex_unlock(&self->lock);
}

// ---- The root: the instance's first guest process ----------------------------------------------

static const char *start_root(VmiaIosInstance *self, GuestAddress *sp, GuestAddress *entry) {
    const RunSpec *spec = self->spec;
    pthread_mutexattr_t attributes;
    if (pthread_mutexattr_init(&attributes)) return "cannot initialize guest process lock attributes";
    int error = pthread_mutexattr_setpolicy_np(&attributes, PTHREAD_MUTEX_POLICY_FAIRSHARE_NP);
    if (!error) error = pthread_mutex_init(&self->process_lock, &attributes);
    pthread_mutexattr_destroy(&attributes);
    if (error) return "cannot initialize fair guest process lock";
    size_t page = guest_abi_aarch64.page_size;
    const char *page_error = guest_abi_check_host_page(&guest_abi_aarch64, (size_t)getpagesize());
    if (page_error) return page_error;
    const WindowSetting *window = &self->window;
    if (window->kind == WINDOW_SETTING_LINEAR ? darwin_space_init_linear(&self->space, page, window->bytes)
                                              : darwin_space_init_chunked(&self->space, page, window->shift, window->bytes))
        return "cannot reserve the guest window";
    // The instance's identity (refactor/15-credentials.md), which its process table keeps.
    if (kernel_identity_setup(spec->user, spec->allow_setuid ? "1" : NULL)) return "--user is not UID or UID:GID";
    // The process's first thread, before any other runs; fixed_native_run carries it on.
    self->main_thread = (DarwinGuestThread){.task = {.process = darwin_guest_process()}, .tid = (int32_t)getpid()};
    darwin_guest_thread_attach(&self->main_thread, pthread_self());
    darwin_guest_thread_enter(&self->main_thread);
    pthread_mutex_lock(&self->process_lock);
    aarch64_guest_set_diagnostics(self->diagnostic_fd, 0);
    darwin_guest_set_settings(&self->settings);
    if (darwin_guest_init(&self->space.memory, &self->space, self->service.broker[1], &aarch64_guest_engine,
                          &self->process_lock, 0)) {
        pthread_mutex_unlock(&self->process_lock);
        return "cannot initialize guest descriptors";
    }
    // Every fork and execve of the instance stays in this host process: there is no other way here.
    aarch64_guest_start_inprocess(&self->inprocess);
    // The guest's environment: its own PATH, HOME and LANG, TERM with a terminal, and what -e sets.
    char *const terminal_environment[] = {"TERM=xterm-256color", NULL};
    char *const no_environment[] = {NULL};
    RunStrings environment = {0};
    const char *result = NULL;
    if (run_spec_environment(spec, self->terminal >= 0 ? terminal_environment : no_environment, &environment))
        result = "out of memory";
    if (!result)
        result = aarch64_guest_first_program(&self->space, spec->argv.count, (char *const *)spec->argv.items,
                                             environment.count, (char *const *)environment.items, sp, entry,
                                             self->message, self->capacity);
    free((void *)environment.items);
    pthread_mutex_unlock(&self->process_lock);
    return result;
}

static void *run_root(void *argument) {
    VmiaIosInstance *self = argument;
    GuestAddress sp, entry;
    const char *error = start_root(self, &sp, &entry);
    if (error) {
        if (error != self->message) snprintf(self->message, self->capacity, "%s", error);
        set_state(self, &self->started, -1);
        return NULL;
    }
    set_state(self, &self->started, 1);
    // Returns only when the engine cannot start (on a host without code generation, until the
    // engine has its threaded tier: refactor/32-no-jit.md); the reason is on the guest's standard
    // error.
    int status = fixed_native_run(&self->space, sp, entry, &self->process_lock, self->diagnostic_fd, 0, -1);
    darwin_host_end(status);
}

// ---- The shell's calls ------------------------------------------------------------------------

int vmia_ios_start(const RunSpec *spec, const VmiaIosCallbacks *callbacks, VmiaIosInstance **out, char *message,
                   size_t capacity) {
    char unused[1];
    if (!message || !capacity) message = unused, capacity = sizeof(unused);
    *message = 0;
    WindowSetting window;
    int error = check_spec(spec, &window, message, capacity);
    RootfsConfig mounts;
    if (!error) error = choose_mounts(spec, &mounts, message, capacity);
    if (error) return error;
    if (atomic_flag_test_and_set(&taken)) return refuse(message, capacity, "an instance ran in this process already"), EBUSY;
    VmiaIosInstance *self = calloc(1, sizeof(*self));
    if (!self) return ENOMEM;
    self->callbacks = *callbacks;
    self->spec = spec;
    self->window = window;
    self->message = message;
    self->capacity = capacity;
    pthread_mutex_init(&self->lock, NULL);
    pthread_cond_init(&self->changed, NULL);
    // What this host lets the worker do (host_abilities.h): code generation as probed; on a device
    // it is not there, and the engine says so as the guest starts.
    darwin_host_set_abilities(&(DarwinHostAbilities){.create_processes = false,
                                                     .generate_code = darwin_host_probe_code(),
                                                     .owns_process = false});
    darwin_host_set_end(instance_ended, self);
    // The guest's /tmp, below the state directory: the app's container, as the sandbox allows.
    char scratch[1024];
    if (snprintf(scratch, sizeof(scratch), "%s/tmp", spec->state_dir) >= (int)sizeof(scratch))
        return refuse(message, capacity, "the state directory's path is too long");
    if (mkdir(scratch, 0700) && errno != EEXIST) {
        snprintf(message, capacity, "cannot make %s: %s", scratch, strerror(errno));
        return errno;
    }
    chmod(scratch, 01777);
    int guest[3] = {-1, -1, -1};
    error = open_streams(self, spec->tty, guest);
    if (error) return refuse(message, capacity, "cannot make the guest's standard streams"), error;
    self->settings = (DarwinGuestSettings){.streams = {guest[0], guest[1], guest[2]}, .egress = spec->egress,
                                           .dns = spec->dns};
    self->diagnostic_fd = fcntl(guest[2], F_DUPFD_CLOEXEC, 0);
    // The instance's service, a thread of this process (instance_service.h). Without a short enough
    // state directory the guest's Unix sockets have no host names (local_namespace.h).
    error = instance_service_init(&self->service, &mounts, scratch, spec->state_dir, 1, NULL, spec->egress);
    if (!error) error = instance_service_start(&self->service, getpid());
    if (error) {
        snprintf(message, capacity, "cannot start the instance's service: %s", strerror(error));
        return error;
    }
    // The root's thread, with the stack a process's main thread has.
    pthread_attr_t attributes;
    error = pthread_attr_init(&attributes);
    if (!error) error = pthread_attr_setstacksize(&attributes, ROOT_STACK);
    if (!error) error = pthread_create(&self->root, &attributes, run_root, self);
    pthread_attr_destroy(&attributes);
    if (error) {
        snprintf(message, capacity, "cannot start the guest's thread: %s", strerror(error));
        return error;
    }
    pthread_mutex_lock(&self->lock);
    while (!self->started) pthread_cond_wait(&self->changed, &self->lock);
    int started = self->started;
    pthread_mutex_unlock(&self->lock);
    self->spec = NULL;
    self->message = NULL;
    if (started < 0) return EINVAL;
    // What the guest writes reaches the shell from now on, and its end after that.
    error = pthread_create(&self->reader, NULL, read_output, self);
    if (error) {
        vmia_ios_stop(self);
        return error;
    }
    *out = self;
    return 0;
}

ssize_t vmia_ios_write(VmiaIosInstance *self, const void *data, size_t size) {
    if (self->input < 0) {
        errno = EPIPE;
        return -1;
    }
    ssize_t written;
    do written = write(self->input, data, size); while (written < 0 && errno == EINTR);
    return written;
}

int vmia_ios_close_input(VmiaIosInstance *self) {
    if (self->terminal >= 0) return ENOTTY;
    if (self->input < 0) return EBADF;
    close(self->input);
    self->input = -1;
    return 0;
}

int vmia_ios_set_terminal_size(VmiaIosInstance *self, unsigned rows, unsigned columns) {
    if (self->terminal < 0) return ENOTTY;
    if (rows > UINT16_MAX || columns > UINT16_MAX) return EINVAL;
    struct winsize size = {.ws_row = (unsigned short)rows, .ws_col = (unsigned short)columns};
    if (ioctl(self->terminal, TIOCSWINSZ, &size)) return errno;
    darwin_guest_terminal_signal(LINUX_SIGWINCH);
    return 0;
}

int vmia_ios_signal(VmiaIosInstance *self, int signal) {
    (void)self;
    if (signal < 1 || signal > 64) return EINVAL;
    darwin_guest_terminal_signal(signal);
    return 0;
}

int vmia_ios_stop(VmiaIosInstance *self) { return vmia_ios_signal(self, LINUX_SIGKILL); }

int vmia_ios_wait(VmiaIosInstance *self, int *status) {
    pthread_mutex_lock(&self->lock);
    while (!self->reported) pthread_cond_wait(&self->changed, &self->lock);
    *status = self->status;
    pthread_mutex_unlock(&self->lock);
    return 0;
}
