#define _DARWIN_C_SOURCE
#include <errno.h>
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>
#include <util.h>

#include "cli.h"
#include "../abi/darwin/iokit.h"
#include "../display/wayland.h"
#include "../host/darwin/instance_control.h"

static volatile sig_atomic_t g_winch = 0;

static void on_winch(int sig) {
    (void)sig;
    g_winch = 1;
}

static void write_all_fd(int fd, const unsigned char *buf, size_t len) {
    size_t done = 0;
    while (done < len) {
        ssize_t n = write(fd, buf + done, len - done);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        done += (size_t)n;
    }
}

// Docker-style PTY proxy: gives the sandboxed container an isolated PTY slave so the
// worker's separate process group never gets SIGTTIN/SIGTTOU from the host controlling TTY,
// and forwards raw keystrokes (Backspace, arrows, Tab, Ctrl-C) + SIGWINCH cleanly.
int run_wait_pty(char *const argv[]) {
    struct winsize ws = {.ws_row = 24, .ws_col = 80};
    ioctl(STDIN_FILENO, TIOCGWINSZ, &ws);

    int master = -1, slave = -1;
    if (openpty(&master, &slave, NULL, NULL, &ws) != 0)
        return run_wait(argv, 0);

    struct termios saved_tio;
    int raw_ok = (tcgetattr(STDIN_FILENO, &saved_tio) == 0);
    if (raw_ok) {
        struct termios raw = saved_tio;
        cfmakeraw(&raw);
        tcsetattr(STDIN_FILENO, TCSANOW, &raw);
    }

    struct sigaction sa = {.sa_handler = on_winch}, old_winch;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGWINCH, &sa, &old_winch);

    pid_t pid = fork();
    if (pid < 0) {
        close(master);
        close(slave);
        if (raw_ok) tcsetattr(STDIN_FILENO, TCSANOW, &saved_tio);
        sigaction(SIGWINCH, &old_winch, NULL);
        return -1;
    }
    if (pid == 0) {
        close(master);
        dup2(slave, STDIN_FILENO);
        dup2(slave, STDOUT_FILENO);
        dup2(slave, STDERR_FILENO);
        if (slave > STDERR_FILENO) close(slave);
        execvp(argv[0], argv);
        _exit(127);
    }
    close(slave);

    int stdin_open = 1;
    int child_done = 0;
    int status = 0;
    unsigned char buf[4096];

    for (;;) {
        if (g_winch) {
            g_winch = 0;
            if (ioctl(STDIN_FILENO, TIOCGWINSZ, &ws) == 0)
                ioctl(master, TIOCSWINSZ, &ws);
        }
        if (!child_done && waitpid(pid, &status, WNOHANG) == pid)
            child_done = 1;

        struct pollfd pfds[2] = {
            {.fd = master, .events = POLLIN},
            {.fd = stdin_open ? STDIN_FILENO : -1, .events = POLLIN},
        };
        int ready = poll(pfds, 2, child_done ? 50 : 100);
        if (ready < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (ready == 0) {
            if (child_done) break;
            continue;
        }
        if (pfds[0].revents & (POLLIN | POLLHUP)) {
            ssize_t n = read(master, buf, sizeof(buf));
            if (n > 0) write_all_fd(STDOUT_FILENO, buf, (size_t)n);
            else if (n == 0 || (n < 0 && errno != EINTR && errno != EAGAIN)) break;
        }
        if (stdin_open && (pfds[1].revents & (POLLIN | POLLHUP))) {
            ssize_t n = read(STDIN_FILENO, buf, sizeof(buf));
            if (n > 0) write_all_fd(master, buf, (size_t)n);
            else if (n == 0 || (n < 0 && errno != EINTR && errno != EAGAIN)) stdin_open = 0;
        }
        if (pfds[0].revents & (POLLERR | POLLNVAL)) break;
    }

    close(master);
    if (!child_done) {
        while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    }
    sigaction(SIGWINCH, &old_winch, NULL);
    if (raw_ok) tcsetattr(STDIN_FILENO, TCSANOW, &saved_tio);

    if (WIFEXITED(status)) return WEXITSTATUS(status);
    if (WIFSIGNALED(status)) return 128 + WTERMSIG(status);
    return 125;
}

void *wayland_thread_fn(void *arg) {
    wayland_compositor_run((WaylandCompositor *)arg);
    return NULL;
}

void *gui_runner_thread_fn(void *arg) {
    GuiRunnerArgs *g = arg;
    if (g->use_pty) g->rc = run_wait_pty(g->run_argv);
    else if (g->scoped) g->rc = run_wait_scoped(g->run_argv);
    else g->rc = run_wait(g->run_argv, 0);
    cocoa_display_stop(g->disp);
    return NULL;
}

typedef struct {
    CocoaDisplay *display;
    HostDisplayHal hal;
    int control, error;
    _Atomic int closed;
    _Atomic uint64_t extent; // width in the low word and height in the high word
    uint32_t pointer_x, pointer_y, pointer_buttons; // Cocoa thread only
    int pointer_error;
} InstanceDisplay;

static uint32_t instance_pointer_axis(double offset, uint32_t length) {
    if (!(offset > 0)) return 0;
    if (offset >= length) return DARWIN_HID_POINTER_AXIS_MAX;
    return (uint32_t)(offset * DARWIN_HID_POINTER_AXIS_MAX / length);
}

static int instance_display_disconnected(int error) {
    return error == ECONNRESET || error == ECONNREFUSED || error == EPIPE;
}

static void instance_display_pointer_send(InstanceDisplay *viewer, int button_changed) {
    int error = darwin_instance_pointer(viewer->control, viewer->pointer_x, viewer->pointer_y, viewer->pointer_buttons);
    if (error && (!button_changed && (error == EAGAIN || error == ENOBUFS))) return;
    if (instance_display_disconnected(error)) {
        atomic_store(&viewer->closed, 1);
        return;
    }
    if (error && !viewer->pointer_error) {
        viewer->pointer_error = error;
        cocoa_display_stop(viewer->display);
    }
}

static void instance_display_motion(void *context, uint32_t window, double x, double y, uint32_t time_ms) {
    (void)window;
    (void)time_ms;
    InstanceDisplay *viewer = context;
    uint64_t extent = atomic_load(&viewer->extent);
    if (!extent) return;
    uint32_t new_x = instance_pointer_axis(x, (uint32_t)extent);
    uint32_t new_y = instance_pointer_axis(y, (uint32_t)(extent >> 32));
    if (new_x == viewer->pointer_x && new_y == viewer->pointer_y) return;
    viewer->pointer_x = new_x;
    viewer->pointer_y = new_y;
    instance_display_pointer_send(viewer, 0);
}

static void instance_display_button(void *context, uint32_t window, uint32_t button, uint32_t pressed,
                                    uint32_t time_ms) {
    (void)window;
    (void)time_ms;
    InstanceDisplay *viewer = context;
    uint32_t mask;
    switch (button) {
    case DISPLAY_BTN_LEFT: mask = 1; break;
    case DISPLAY_BTN_RIGHT: mask = 2; break;
    case DISPLAY_BTN_MIDDLE: mask = 4; break;
    default: return;
    }
    uint32_t buttons = pressed ? viewer->pointer_buttons | mask : viewer->pointer_buttons & ~mask;
    if (buttons == viewer->pointer_buttons) return;
    viewer->pointer_buttons = buttons;
    instance_display_pointer_send(viewer, 1);
}

static void instance_display_focus(void *context, uint32_t window, int focused) {
    (void)window;
    InstanceDisplay *viewer = context;
    if (focused || !viewer->pointer_buttons) return;
    viewer->pointer_buttons = 0;
    instance_display_pointer_send(viewer, 1);
}

static void instance_display_close(void *context, uint32_t window) {
    (void)window;
    InstanceDisplay *viewer = context;
    atomic_store(&viewer->closed, 1);
}

static int present_instance_frame(InstanceDisplay *viewer, int file, const DarwinInstanceFrame *frame, int first) {
    struct stat st;
    if (fstat(file, &st)) return errno;
    uint64_t pixels_size = (uint64_t)frame->stride * frame->height;
    if (!S_ISREG(st.st_mode) || st.st_size < 0 || !frame->serial || !frame->width || !frame->height ||
        frame->width > INT32_MAX / 4 || frame->height > INT32_MAX || frame->stride > INT32_MAX ||
        frame->stride < frame->width * 4 || frame->pixel_offset > (uint64_t)st.st_size ||
        pixels_size > (uint64_t)st.st_size - frame->pixel_offset || pixels_size > SIZE_MAX - frame->pixel_offset)
        return EPROTO;
    size_t size = (size_t)(frame->pixel_offset + pixels_size);
    const uint8_t *view = mmap(NULL, size, PROT_READ, MAP_PRIVATE, file, 0);
    if (view == MAP_FAILED) return errno;
    HostDisplayHal *hal = &viewer->hal;
    if (first) atomic_store(&viewer->extent, frame->width | ((uint64_t)frame->height << 32));
    if (first && hal->win_create(hal->ctx, 1, (int32_t)frame->width, (int32_t)frame->height,
                                "VMIA macOS", 0, (HostPopupPlacement){0}, (HostWindowPolicy){0})) {
        munmap((void *)view, size);
        return EIO;
    }
    hal->win_present_argb(hal->ctx, 1, view + frame->pixel_offset, (int32_t)frame->width, (int32_t)frame->height,
                          (int32_t)frame->stride, 1, 0);
    munmap((void *)view, size);
    return 0;
}

static void *instance_display_run(void *context) {
    InstanceDisplay *viewer = context;
    uint64_t previous = 0;
    const struct timespec refresh_interval = {.tv_nsec = 33000000};
    while (!atomic_load(&viewer->closed)) {
        DarwinInstanceFrame frame;
        int file;
        int error = darwin_instance_display_frame(viewer->control, previous, &frame, &file);
        if (!error) {
            error = present_instance_frame(viewer, file, &frame, !previous);
            close(file);
            if (!error) previous = frame.serial;
        }
        if (instance_display_disconnected(error)) break;
        if (error && error != EAGAIN && error != ENOBUFS) {
            viewer->error = error;
            break;
        }
        nanosleep(&refresh_interval, NULL);
    }
    cocoa_display_stop(viewer->display);
    return NULL;
}

int cmd_display(int argc, char **argv) {
    if (argc != 1) die("usage: vmia display CONTROL");
    int control = darwin_instance_control_socket(argv[0], 0);
    if (control < 0) die("connect to instance display: %s", strerror(errno));
    CocoaDisplay *display = cocoa_display_create();
    if (!display) {
        close(control);
        die("create instance display");
    }
    InstanceDisplay viewer = {.display = display, .hal = cocoa_display_hal(display), .control = control};
    HostDisplayCallbacks callbacks = {.ctx = &viewer, .on_close = instance_display_close,
        .on_pointer_motion = instance_display_motion, .on_pointer_button = instance_display_button,
        .on_focus = instance_display_focus};
    cocoa_display_set_callbacks(display, &callbacks);
    pthread_t thread;
    int error = pthread_create(&thread, NULL, instance_display_run, &viewer);
    if (!error) {
        cocoa_display_run(display);
        atomic_store(&viewer.closed, 1);
        pthread_join(thread, NULL);
        if (viewer.pointer_buttons) darwin_instance_pointer(control, viewer.pointer_x, viewer.pointer_y, 0);
        error = viewer.pointer_error ? viewer.pointer_error : viewer.error;
    }
    cocoa_display_destroy(display);
    close(control);
    if (error) die("instance display: %s", strerror(error));
    return 0;
}

int cmd_screenshot(int argc, char **argv) {
    if (argc < 1 || argc > 2) die("usage: vmia screenshot CONTAINER|XWD_FILE [OUT.png]");
    const char *src = argv[0];
    const char *out_png = argc == 2 ? argv[1] : "screenshot.png";
    char xwd_path[PATH_MAX];
    if (path_is_file(src)) {
        snprintf(xwd_path, sizeof(xwd_path), "%s", src);
    } else {
        char mp[PATH_MAX], rootfs[PATH_MAX];
        snprintf(mp, sizeof(mp), "%s/%s.meta", g_containers_dir, src);
        if (!meta_read(mp, "rootfs", rootfs, sizeof(rootfs)) || !path_is_dir(rootfs))
            die("no such container or XWD file: '%s'", src);
        snprintf(xwd_path, sizeof(xwd_path), "%s/dev/shm/Xvfb_screen0", rootfs);
        if (!path_is_file(xwd_path))
            die("framebuffer not found at %s (start Xvfb with '-fbdir /dev/shm')", xwd_path);
    }
    if (cocoa_xwd_to_png(xwd_path, out_png) != 0)
        die("failed to convert Xvfb framebuffer '%s' to PNG '%s'", xwd_path, out_png);
    printf("Saved screenshot: %s\n", out_png);
    return 0;
}
