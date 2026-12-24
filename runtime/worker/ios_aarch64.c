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
#include "worker/darwin_cross_engine.h"
#include "../host/darwin/aarch64_guest.h"
#include "../host/darwin/audio_aq.h"
#include "../host/darwin/darwin_guest.h"
#include "../host/darwin/fixed_native.h"
#include "../host/darwin/gles_eagl.h"
#include "../host/darwin/host_abilities.h"
#include "../host/darwin/instance_service.h"
#include "../host/darwin/snapshot_gate.h"
#include "../host/darwin/window_memory.h"
#include "../abi/guest_abi.h"
#include "core/audio/dsp.h"
#include "core/event/pipe.h"
#include "core/event/waiter.h"
#include "core/fd/files.h"
#include "core/fd/sys_file.h"
#include "core/gpu/virtgpu.h"
#include "core/instance/instance.h"
#include "core/instance/window_setting.h"
#include "core/instance/worker_start.h"
#include "core/linux_errno.h"
#include "core/task/cred.h"
#include "core/tty/pty.h"
#include "display/gui_darwin.h"
#include "engine/shadow/aarch64.h"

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
#include <sys/mman.h>
#include <sys/stat.h>
#include <termios.h>
#include <unistd.h>

// The guest window every guest process's memory is in without --debug window: a chunked one, with
// chunks of 1 GiB and an arena of 8 GiB. An app's address space is smaller than a Mac process's:
// the arena is what the extended virtual addressing entitlement leaves room for (to measure on a
// device).
static const char DEFAULT_WINDOW[] = "chunked:8:30";

// The switches this worker takes (core/util/debug_options.h): the guest window's, the engine's and
// its host's.
static const DebugOptionInfo *const debug_tables[] = {window_debug_options, aarch64_shadow_debug_options,
                                                      fixed_native_debug_options, NULL};

enum {
    ROOT_STACK = 8 << 20,
    LINUX_SIGKILL = 9,
    LINUX_SIGWINCH = 28,
};

struct VmiaIosInstance {
    VmiaIosCallbacks callbacks;
    InstanceService service;
    int service_ready;
    DarwinGuestSettings settings;
    WindowSetting window; // what the guest window is (check_spec)
    DarwinGuestSpace space;
    DarwinGuestThread main_thread;
    KernelInprocess inprocess;
    DarwinAudio *audio;
    DarwinIosGles *gles;
    DarwinGui *gui;
    int diagnostic_fd;
    int restore_fd;
    int snapshot_exit;
    char *remap;
    WorkerStart restore_start;
    // The shell's side of the guest's streams: core/tty/pty.h's console master when RunSpec.tty is
    // set (zero host posix_openpt usage, iOS App Sandbox safe), or the pipes' ends otherwise.
    GuestFileDescription *console;
    KernelThreadBlocker console_blocker;
    int console_blocker_init;
    int want_tty;
    int input;
    int outputs[2];
    // The start (vmia_ios_start waits for the root thread to load the first program).
    const RunSpec *spec;
    char *message;
    size_t capacity;
    // Under `lock`: the start's outcome (1 running, -1 failed), whether the output reader thread is
    // live, the instance's end, and whether `exited` was called.
    pthread_mutex_t lock;
    pthread_cond_t changed;
    int started, reader_ready, ended, reported, status;
    int output_wake; // write end of the reader's private exit pipe, or -1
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

// Whether this worker can run `spec`, and the guest window it asks for (--debug window, else
// DEFAULT_WINDOW; core/instance/window_setting.h) into *window. 0, or EINVAL with why in `message`.
static int check_spec(const RunSpec *spec, WindowSetting *window, char *message, size_t capacity) {
    if (!spec->restore && !spec->argv.count) return refuse(message, capacity, "no program to run");
    if (!spec->state_dir || !*spec->state_dir) return refuse(message, capacity, "no state directory");
    if (spec->platform && strcmp(spec->platform, "linux/arm64"))
        return refuse(message, capacity, "the iOS worker runs linux/arm64 programs");
    if (spec->insn_policy)
        return refuse(message, capacity, "the Darwin workers take no instruction policy yet");
    if (spec->publish.count || spec->detach || spec->serial_count || spec->name)
        return refuse(message, capacity, "the iOS worker takes none of -p, -d, --name or serial ports");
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
// When `tty` is requested, initial streams are /dev/null and start_root replaces descriptors 0..2
// with a core/tty/pty.h console PTY (avoiding host posix_openpt, which iOS App Sandbox denies).
static int open_streams(VmiaIosInstance *self, int tty, int guest[3]) {
    self->console = NULL;
    self->want_tty = tty != 0;
    self->input = self->outputs[0] = self->outputs[1] = -1;
    if (tty) {
        int null_fd = open("/dev/null", O_RDWR | O_CLOEXEC);
        if (null_fd < 0) return errno;
        guest[0] = null_fd;
        guest[1] = fcntl(null_fd, F_DUPFD_CLOEXEC, 0);
        guest[2] = fcntl(null_fd, F_DUPFD_CLOEXEC, 0);
        if (guest[1] < 0 || guest[2] < 0) {
            int error = errno;
            close_all(guest, 3);
            return error;
        }
        return 0;
    }
    return open_pipes(self, guest);
}

// What the guest writes goes to the shell, until the instance ended and nothing more is there.
static void *read_output(void *argument) {
    VmiaIosInstance *self = argument;
    static char buffer[16384];
    if (self->console) {
        const GuestFdResource *file = guest_file_resource(self->console);
        KernelWaiterQueue *wq = file->ops->wait_queue ? file->ops->wait_queue(file->metadata, 0) : NULL;
        for (;;) {
            int64_t size = kernel_file_read(*file, buffer, sizeof(buffer), NULL);
            if (size > 0) {
                if (self->callbacks.output)
                    self->callbacks.output(self->callbacks.context, 1, buffer, (size_t)size);
                continue;
            }
            pthread_mutex_lock(&self->lock);
            int ended = self->ended;
            pthread_mutex_unlock(&self->lock);
            if (ended) {
                while ((size = kernel_file_read(*file, buffer, sizeof(buffer), NULL)) > 0) {
                    if (self->callbacks.output)
                        self->callbacks.output(self->callbacks.context, 1, buffer, (size_t)size);
                }
                break;
            }
            if (size == 0 || (size < 0 && size != -LINUX_EAGAIN)) {
                pthread_mutex_lock(&self->lock);
                while (!self->ended) pthread_cond_wait(&self->changed, &self->lock);
                pthread_mutex_unlock(&self->lock);
                break;
            }
            if (wq) {
                KernelWaiter waiter = {.blocker = &self->console_blocker,
                                       .interest_mask = GUEST_EVENT_IN | GUEST_EVENT_HUP | GUEST_EVENT_ERR};
                kernel_blocker_reset(&self->console_blocker);
                kernel_wq_add(wq, &waiter);
                // Re-check after arming so no write or exit between read and wait is missed.
                size = kernel_file_read(*file, buffer, sizeof(buffer), NULL);
                pthread_mutex_lock(&self->lock);
                ended = self->ended;
                pthread_mutex_unlock(&self->lock);
                if (size > 0) {
                    kernel_wq_remove(wq, &waiter);
                    if (self->callbacks.output)
                        self->callbacks.output(self->callbacks.context, 1, buffer, (size_t)size);
                    continue;
                }
                if (!ended && size == -LINUX_EAGAIN)
                    kernel_blocker_wait_interruptible(&self->console_blocker, -1);
                kernel_wq_remove(wq, &waiter);
            } else {
                struct timespec nap = {.tv_nsec = 5 * 1000 * 1000};
                nanosleep(&nap, NULL);
            }
        }
    } else {
        // A diagnostic fd can keep stderr open past guest exit. Poll the
        // end notification alongside the streams, even for a silent guest.
        // Publish before checking ended. An earlier exit skips the wait.
        int wake[2] = {-1, -1};
        if (pipe(wake) == 0) {
            if (cloexec(wake[0]) || cloexec(wake[1])) {
                close_all(wake, 2);
                wake[0] = -1;
            } else {
                pthread_mutex_lock(&self->lock);
                self->output_wake = wake[1];
                pthread_mutex_unlock(&self->lock);
            }
        }
        for (size_t i = 0; i < 2; ++i)
            if (self->outputs[i] >= 0)
                fcntl(self->outputs[i], F_SETFL, fcntl(self->outputs[i], F_GETFL) | O_NONBLOCK);
        for (;;) {
            pthread_mutex_lock(&self->lock);
            int ended = self->ended;
            pthread_mutex_unlock(&self->lock);
            struct pollfd ready[3];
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
            // Only stream entries are read. On hangup, recheck ended and
            // drain both streams nonblocking before reporting the status.
            nfds_t events = count;
            if (!ended && wake[0] >= 0) ready[events++] = (struct pollfd){wake[0], POLLIN, 0};
            int timeout = ended ? 0 : (wake[0] >= 0 ? -1 : 200);
            if (poll(ready, events, timeout) < 0) {
                if (errno == EINTR) continue;
                break;
            }
            int read_some = 0;
            for (nfds_t i = 0; i < count; ++i) {
                if (!ready[i].revents) continue;
                ssize_t size;
                do size = read(ready[i].fd, buffer, sizeof(buffer)); while (size < 0 && errno == EINTR);
                if (size > 0) {
                    read_some = 1;
                    if (self->callbacks.output)
                        self->callbacks.output(self->callbacks.context, streams[i], buffer, (size_t)size);
                } else if (!size || errno != EAGAIN) {
                    close(ready[i].fd);
                    self->outputs[streams[i] - 1] = -1;
                }
            }
            if (ended && !read_some) break;
        }
        if (wake[0] >= 0) close(wake[0]);
    }
    pthread_mutex_lock(&self->lock);
    if (self->output_wake >= 0) {
        close(self->output_wake);
        self->output_wake = -1;
    }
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
    self->status = self->snapshot_exit ? 0 : status;
    self->ended = 1;
    if (self->output_wake >= 0) {
        close(self->output_wake);
        self->output_wake = -1;
    }
    pthread_cond_broadcast(&self->changed);
    pthread_mutex_unlock(&self->lock);
    if (self->console_blocker_init) kernel_blocker_signal(&self->console_blocker, GUEST_EVENT_HUP);
}

// ---- The root: the instance's first guest process ----------------------------------------------

static const char *start_root(VmiaIosInstance *self, GuestAddress *sp, GuestAddress *entry) {
    const RunSpec *spec = self->spec;
    int restoring = spec->restore != NULL;
    if (!restoring) {
        const char *cpu_error = fixed_native_choose_cpu(spec->cpu);
        if (cpu_error) return cpu_error;
    }
    size_t page = guest_abi_aarch64.page_size;
    const char *page_error = guest_abi_check_host_page(&guest_abi_aarch64, (size_t)getpagesize());
    if (page_error) return page_error;
    const WindowSetting *window = &self->window;
    if (window->kind == WINDOW_SETTING_LINEAR ? darwin_space_init_linear(&self->space, page, window->bytes)
                                              : darwin_space_init_chunked(&self->space, page, window->shift, window->bytes))
        return "cannot reserve the guest window";
    if (self->space.kind == DARWIN_SPACE_CHUNKED) {
        // Place PIE programs and stacks inside [MM_ARENA, MM_ARENA_END) so snapshots taken on iOS
        // restore directly on macOS arm64 and Linux aarch64.
        self->space.snapshots = 1;
        self->space.top = self->space.next = MM_ARENA_END;
    }
    // The instance's identity (refactor/15-credentials.md), which its process table keeps.
    if (kernel_identity_setup(spec->user, spec->allow_setuid ? "1" : NULL)) return "--user is not UID or UID:GID";
    // The process's first thread, before any other runs; fixed_native_run carries it on.
    self->main_thread = (DarwinGuestThread){.task = {.process = darwin_guest_process()}, .tid = (int32_t)getpid()};
    darwin_guest_thread_attach(&self->main_thread, pthread_self());
    darwin_guest_thread_enter(&self->main_thread);
    aarch64_guest_set_diagnostics(self->diagnostic_fd, 0);
    darwin_guest_set_settings(&self->settings);
    linux_trace_set_mask(linux_trace_parse(spec->trace));
    if (darwin_guest_init(&self->space.memory, &self->space, self->service.broker[1], &aarch64_guest_engine, restoring))
        return "cannot initialize guest descriptors";
    if (spec->gpu) {
        self->gles = darwin_ios_gles_start(self->message, self->capacity);
        if (!self->gles) return self->message[0] ? self->message : "cannot initialize iOS GPU";
        darwin_guest_process()->instance->gpu = kernel_gpu_new(darwin_ios_gles_gpu(self->gles));
        if (!darwin_guest_process()->instance->gpu) return "cannot initialize virtio-gpu";
    }
    if (spec->audio) {
        self->audio = darwin_audio_start(self->message, self->capacity);
        if (!self->audio) return self->message[0] ? self->message : "cannot initialize iOS audio";
        darwin_guest_process()->instance->audio = kernel_audio_new(darwin_audio_host(self->audio));
        if (!darwin_guest_process()->instance->audio) return "cannot initialize /dev/dsp";
    }
    if (spec->gui) {
        HostDisplayCallbacks display_cb = {0};
        if (self->callbacks.display_hal) {
            self->gui = darwin_gui_start_hal(self->callbacks.display_hal, darwin_guest_process()->instance,
                                             darwin_guest_process()->files, 0, &display_cb, self->message,
                                             self->capacity);
            if (!self->gui) return self->message[0] ? self->message : "cannot initialize iOS display";
            if (self->callbacks.display_ready)
                self->callbacks.display_ready(self->callbacks.context, &display_cb);
        } else {
            self->gui = darwin_gui_start(spec->gui, darwin_guest_process()->instance, darwin_guest_process()->files,
                                         spec->trace != NULL, self->message, self->capacity);
            if (!self->gui) return self->message[0] ? self->message : "cannot initialize display";
        }
    }
    if (self->want_tty) {
        if (kernel_pty_console(&self->main_thread.task, darwin_guest_process()->files->table,
                               spec->tty_cols, spec->tty_rows, &self->console))
            return "cannot initialize core pseudo-terminal";
    }
    // Every fork and execve of the instance stays in this host process: there is no other way here.
    // A 32-bit ARM program's engine is the IR's interpreter (refactor/58-aarch32.md, section 8).
    fixed_native_set_successor(&darwin_cross_successor);
    aarch64_guest_start_inprocess(&self->inprocess);
    if (restoring) {
        int fd = open(spec->restore, O_RDONLY | O_CLOEXEC);
        if (fd < 0) {
            snprintf(self->message, self->capacity, "cannot open %s: %s", spec->restore, strerror(errno));
            return self->message;
        }
        self->restore_fd = fd;
        return NULL;
    }
    // The guest's environment: its own PATH, HOME and LANG, TERM with a terminal, and what -e sets.
    char *const terminal_environment[] = {"TERM=xterm-256color", NULL};
    char *const no_environment[] = {NULL};
    RunStrings environment = {0};
    const char *result = NULL;
    if (run_spec_environment(spec, self->console ? terminal_environment : no_environment, &environment))
        result = "out of memory";
    if (!result && spec->cwd && darwin_guest_chdir(spec->cwd)) result = "-w is not a directory of the guest";
    if (!result)
        result = aarch64_guest_first_program(&self->space, spec->argv.count, (char *const *)spec->argv.items,
                                             environment.count, (char *const *)environment.items, sp, entry,
                                             self->message, self->capacity);
    free((void *)environment.items);
    return result;
}

static void ios_restore_ready(const void *context) {
    VmiaIosInstance *self = (VmiaIosInstance *)((const char *)context - offsetof(VmiaIosInstance, restore_start));
    set_state(self, &self->started, 1);
    pthread_mutex_lock(&self->lock);
    while (!self->reader_ready) pthread_cond_wait(&self->changed, &self->lock);
    int cancelled = self->reader_ready < 0;
    pthread_mutex_unlock(&self->lock);
    if (cancelled) darwin_host_end(125);
}

static void *run_root(void *argument) {
    VmiaIosInstance *self = argument;
    GuestAddress sp = {0}, entry = {0};
    const char *error = start_root(self, &sp, &entry);
    if (error) {
        if (error != self->message) snprintf(self->message, self->capacity, "%s", error);
        set_state(self, &self->started, -1);
        return NULL;
    }
    if (self->restore_fd >= 0) {
        int fd = self->restore_fd;
        self->restore_fd = -1;
        self->restore_start = (WorkerStart){.restore = 1, .remap = self->remap};
        int status = fixed_native_restore(&self->space, self->diagnostic_fd, 0, fd, 0, ios_restore_ready,
                                          &self->restore_start);
        if (!self->started) {
            char diag[256] = {0};
            if (self->outputs[1] >= 0) {
                fcntl(self->outputs[1], F_SETFL, fcntl(self->outputs[1], F_GETFL) | O_NONBLOCK);
                ssize_t n = read(self->outputs[1], diag, sizeof(diag) - 1);
                if (n > 0) {
                    while (n > 0 && (diag[n - 1] == '\n' || diag[n - 1] == '\r')) --n;
                    diag[n] = 0;
                }
            }
            snprintf(self->message, self->capacity, "%s", diag[0] ? diag : "cannot restore snapshot");
            set_state(self, &self->started, -1);
            return NULL;
        }
        darwin_host_end(status);
    }
    set_state(self, &self->started, 1);
    pthread_mutex_lock(&self->lock);
    while (!self->reader_ready) pthread_cond_wait(&self->changed, &self->lock);
    int cancelled = self->reader_ready < 0;
    pthread_mutex_unlock(&self->lock);
    if (cancelled) darwin_host_end(125);
    // Returns only when the engine cannot start (on a host without code generation, until the
    // engine has its threaded tier: refactor/32-no-jit.md); the reason is on the guest's standard
    // error.
    int status = fixed_native_run(&self->space, sp, entry, self->diagnostic_fd, 0, 0);
    darwin_host_end(status);
}

static int peek_snapshot_pid(const char *path, int32_t *pid_out) {
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return errno;
    struct stat st;
    if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_size <= 0) {
        int err = errno ? errno : EINVAL;
        close(fd);
        return err;
    }
    size_t size = (size_t)st.st_size;
    void *data = mmap(NULL, size, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (data == MAP_FAILED) return errno;
    int error = EINVAL;
    SnapshotReader reader, section;
    uint32_t type = 0, flags = 0;
    if (!snapshot_reader_init(&reader, data, size)) {
        while (snapshot_next(&reader, &type, &flags, &section) > 0) {
            if (type != SNAPSHOT_PROCESS) continue;
            uint32_t recorded = snapshot_get_u32(&section);
            if (!section.error && recorded > 0 && recorded <= INT32_MAX) {
                *pid_out = (int32_t)recorded;
                error = 0;
            }
            break;
        }
    }
    munmap(data, size);
    return error;
}

// ---- The shell's calls ------------------------------------------------------------------------

static void release_instance(VmiaIosInstance *self);

int vmia_ios_start(const RunSpec *spec, const VmiaIosCallbacks *callbacks, VmiaIosInstance **out, char *message,
                   size_t capacity) {
    char unused[1];
    if (!message || !capacity) message = unused, capacity = sizeof(unused);
    *message = 0;
    WindowSetting window;
    int error = check_spec(spec, &window, message, capacity);
    RootfsConfig mounts;
    if (!error) error = rootfs_config_from_spec(spec, &mounts, message, capacity);
    if (error) return error;
    if (atomic_flag_test_and_set(&taken)) return refuse(message, capacity, "an instance ran in this process already"), EBUSY;
    VmiaIosInstance *self = calloc(1, sizeof(*self));
    if (!self) {
        atomic_flag_clear(&taken);
        return ENOMEM;
    }
    self->input = self->outputs[0] = self->outputs[1] = self->diagnostic_fd = -1;
    for (int i = 0; i < 3; ++i) self->settings.streams[i] = -1;
    self->callbacks = *callbacks;
    self->spec = spec;
    self->window = window;
    self->message = message;
    self->capacity = capacity;
    self->restore_fd = -1;
    self->output_wake = -1;
    if (run_spec_remap(spec, &self->remap)) {
        free(self);
        atomic_flag_clear(&taken);
        return ENOMEM;
    }
    pthread_mutex_init(&self->lock, NULL);
    pthread_cond_init(&self->changed, NULL);
    kernel_blocker_init(&self->console_blocker);
    self->console_blocker_init = 1;
    // What this host lets the worker do (host_abilities.h): code generation as probed; on a device
    // it is not there, and the engine says so as the guest starts.
    darwin_host_set_abilities(&(DarwinHostAbilities){.create_processes = false,
                                                     .generate_code = darwin_host_probe_code(),
                                                     .owns_process = false});
    darwin_host_set_end(instance_ended, self);
    // The guest's /tmp, below the state directory: the app's container, as the sandbox allows.
    char scratch[1024];
    if (snprintf(scratch, sizeof(scratch), "%s/tmp", spec->state_dir) >= (int)sizeof(scratch)) {
        error = refuse(message, capacity, "the state directory's path is too long");
        goto failed;
    }
    if (mkdir(scratch, 0700) && errno != EEXIST) {
        error = errno;
        snprintf(message, capacity, "cannot make %s: %s", scratch, strerror(error));
        goto failed;
    }
    chmod(scratch, 01777);
    int guest[3] = {-1, -1, -1};
    error = open_streams(self, spec->tty, guest);
    if (error) {
        refuse(message, capacity, "cannot make the guest's standard streams");
        goto failed;
    }
    self->settings = (DarwinGuestSettings){.streams = {guest[0], guest[1], guest[2]}, .egress = spec->egress,
                                           .dns = spec->dns, .remap = self->remap, .publish = spec->publish.items,
                                           .publish_count = spec->publish.count, .local_jobs = &self->service.jobs};
    self->diagnostic_fd = fcntl(guest[2], F_DUPFD_CLOEXEC, 0);
    // The instance's service, a thread of this process (instance_service.h).
    int32_t restore_pid = 0;
    if (spec->restore) {
        error = peek_snapshot_pid(spec->restore, &restore_pid);
        if (error) {
            snprintf(message, capacity, "cannot read snapshot %s: %s", spec->restore, strerror(error));
            goto failed;
        }
    }
    error = instance_service_init(&self->service, &mounts, scratch, NULL, spec->egress, 0);
    if (!error) {
        self->service_ready = 1;
        error = instance_service_start_restore(&self->service, getpid(), restore_pid);
    }
    if (error) {
        snprintf(message, capacity, "cannot start the instance's service: %s", strerror(error));
        goto failed;
    }
    // The root's thread, with the stack a process's main thread has.
    pthread_attr_t attributes;
    error = pthread_attr_init(&attributes);
    if (!error) {
        error = pthread_attr_setstacksize(&attributes, ROOT_STACK);
        if (!error) error = pthread_create(&self->root, &attributes, run_root, self);
        pthread_attr_destroy(&attributes);
    }
    if (error) {
        snprintf(message, capacity, "cannot start the guest's thread: %s", strerror(error));
        goto failed;
    }
    pthread_mutex_lock(&self->lock);
    while (!self->started) pthread_cond_wait(&self->changed, &self->lock);
    int started = self->started;
    pthread_mutex_unlock(&self->lock);
    self->spec = NULL;
    self->message = NULL;
    if (started < 0) {
        pthread_join(self->root, NULL);
        error = EINVAL;
        goto failed;
    }
    // What the guest writes reaches the shell from now on, and its end after that.
    error = pthread_create(&self->reader, NULL, read_output, self);
    if (error) {
        set_state(self, &self->reader_ready, -1);
        pthread_join(self->root, NULL);
        goto failed;
    }
    set_state(self, &self->reader_ready, 1);
    *out = self;
    return 0;
failed:
    release_instance(self);
    return error;
}

ssize_t vmia_ios_write(VmiaIosInstance *self, const void *data, size_t size) {
    if (self->console) {
        int64_t n = kernel_file_write(*guest_file_resource(self->console), data, size, NULL);
        if (n < 0) {
            errno = (int)(-n);
            return -1;
        }
        return (ssize_t)n;
    }
    if (self->input < 0) {
        errno = EPIPE;
        return -1;
    }
    ssize_t written;
    do written = write(self->input, data, size); while (written < 0 && errno == EINTR);
    return written;
}

int vmia_ios_close_input(VmiaIosInstance *self) {
    if (self->console) return ENOTTY;
    if (self->input < 0) return EBADF;
    close(self->input);
    self->input = -1;
    return 0;
}

int vmia_ios_set_terminal_size(VmiaIosInstance *self, unsigned rows, unsigned columns) {
    if (!self->console) return ENOTTY;
    if (rows > UINT16_MAX || columns > UINT16_MAX) return EINVAL;
    int err = kernel_pty_resize(guest_file_resource(self->console), columns, rows);
    return err < 0 ? -err : 0;
}

int vmia_ios_signal(VmiaIosInstance *self, int signal) {
    (void)self;
    if (signal < 1 || signal > 64) return EINVAL;
    darwin_guest_terminal_signal(signal);
    return 0;
}

int vmia_ios_stop(VmiaIosInstance *self) { return vmia_ios_signal(self, LINUX_SIGKILL); }

int vmia_ios_snapshot(VmiaIosInstance *self, const char *path, int exit_after, char *message, size_t capacity) {
    if (!self) return EINVAL;
    int error = darwin_snapshot_capture_file(fixed_native_snapshot_engine(), path, 0, message, capacity);
    if (!error && exit_after) {
        pthread_mutex_lock(&self->lock);
        self->snapshot_exit = 1;
        pthread_mutex_unlock(&self->lock);
        vmia_ios_stop(self);
    }
    return error;
}

int vmia_ios_wait(VmiaIosInstance *self, int *status) {
    pthread_mutex_lock(&self->lock);
    while (!self->reported) pthread_cond_wait(&self->changed, &self->lock);
    if (status) *status = self->status;
    pthread_mutex_unlock(&self->lock);
    return 0;
}

void vmia_ios_destroy(VmiaIosInstance *self) {
    if (!self) return;
    int status = 0;
    vmia_ios_wait(self, &status);
    pthread_join(self->reader, NULL);
    pthread_join(self->root, NULL);
    release_instance(self);
}

// Both normal destruction and failed starts arrive here with no running
// root or output reader. Keep the service alive until guest detach finishes.
static void release_instance(VmiaIosInstance *self) {
    if (self->gui) {
        darwin_gui_stop(self->gui);
        self->gui = NULL;
    }
    if (self->audio) {
        darwin_audio_stop(self->audio);
        self->audio = NULL;
    }
    if (self->gles) {
        darwin_ios_gles_stop(self->gles);
        self->gles = NULL;
    }
    if (self->console) {
        guest_file_release(self->console);
        self->console = NULL;
    }
    if (self->input >= 0) close(self->input);
    for (int i = 0; i < 2; ++i)
        if (self->outputs[i] >= 0) close(self->outputs[i]);
    if (self->diagnostic_fd >= 0) close(self->diagnostic_fd);
    if (self->restore_fd >= 0) close(self->restore_fd);
    darwin_guest_stop_relays();
    if (self->started > 0) fixed_native_reset(&self->space);
    darwin_space_destroy(&self->space);
    darwin_guest_detach_local();
    free(self->remap);
    close_all(self->settings.streams, 3);
    if (self->service_ready) {
        instance_service_stop(&self->service);
        instance_service_destroy(&self->service);
    }
    darwin_host_set_end(NULL, NULL);
    if (self->console_blocker_init) kernel_blocker_destroy(&self->console_blocker);
    pthread_cond_destroy(&self->changed);
    pthread_mutex_destroy(&self->lock);
    free(self);
    atomic_flag_clear(&taken);
}

// iOS has no macOS Dock; darwin_guest.c calls these when staging a guest .app icon.
int cocoa_plist_icon_file(const void *plist_bytes, size_t plist_len, char *out_name, size_t out_cap);
int cocoa_plist_icon_file(const void *plist_bytes, size_t plist_len, char *out_name, size_t out_cap) {
    (void)plist_bytes, (void)plist_len, (void)out_name, (void)out_cap;
    return 0;
}

void cocoa_set_dock_icon_data(const void *image_bytes, size_t image_len);
void cocoa_set_dock_icon_data(const void *image_bytes, size_t image_len) {
    (void)image_bytes, (void)image_len;
}
