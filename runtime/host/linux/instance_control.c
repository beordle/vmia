// The instance's end of its control channel (instance_control.h).

#include "host/linux/instance_control.h"

#include "core/linux_errno.h"
#include "host/linux/cloudfs.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <unistd.h>

void linux_instance_control_init(LinuxInstanceControl *control) {
    control->name = (PosixControlName){.listener = -1, .directory = -1};
    posix_control_clients_init(&control->clients);
    control->waiting_count = 0;
    control->opened[0] = control->opened[1] = -1;
}

void linux_instance_control_polls(const LinuxInstanceControl *control, struct pollfd *polls) {
    polls[0] = (struct pollfd){.fd = control->name.listener, .events = POLLIN};
    posix_control_clients_waits(&control->clients, polls + 1);
}

// Forgets those who no longer wait.
static void drop_gone(LinuxInstanceControl *control) {
    size_t left = 0;
    for (size_t i = 0; i < control->waiting_count; ++i) {
        struct pollfd poll_one = {.fd = control->waiting[i]}; // whether the other end is closed
        if (poll(&poll_one, 1, 0) > 0) close(control->waiting[i]);
        else control->waiting[left++] = control->waiting[i];
    }
    control->waiting_count = left;
}

static void keep_waiting(LinuxInstanceControl *control, int client) {
    if (control->waiting_count == LINUX_CONTROL_WAITING) drop_gone(control);
    if (control->waiting_count < LINUX_CONTROL_WAITING) {
        control->waiting[control->waiting_count++] = client;
        return;
    }
    const ControlStream stream = posix_control_stream(&client);
    kernel_control_answer(&stream, -LINUX_EAGAIN, "too many wait for the instance already");
    close(client);
}

void linux_instance_control_serve(LinuxInstanceControl *control, const struct pollfd *polls,
                                  void (*each)(void *context, int client, const char *line), void *context) {
    for (size_t i = 0; i < POSIX_CONTROL_PENDING; ++i) {
        char line[CONTROL_LINE_BYTES];
        int client = polls[1 + i].revents ? posix_control_clients_read(&control->clients, i, line) : -1;
        if (client < 0) continue;
        if (kernel_control_is_wait(line)) keep_waiting(control, client);
        else each(context, client, line);
    }
    if (polls[0].revents & POLLIN) posix_control_clients_accept(&control->clients, control->name.listener);
}

void linux_instance_control_tell(LinuxInstanceControl *control, const ControlEnd *end) {
    for (size_t i = 0; i < control->waiting_count; ++i) {
        const ControlStream stream = posix_control_stream(&control->waiting[i]);
        kernel_control_tell_end(&stream, end); // one that went away meanwhile is not told
        close(control->waiting[i]);
    }
    control->waiting_count = 0;
}

void linux_instance_control_forget(LinuxInstanceControl *control) {
    posix_control_forget(&control->name);
    posix_control_clients_destroy(&control->clients);
    for (size_t i = 0; i < control->waiting_count; ++i) close(control->waiting[i]);
    control->waiting_count = 0;
}

// ---- During the opening

// As SIGKILL ends an instance that runs. What was opened so far is as after any other kill.
static _Noreturn void stop_early(LinuxInstanceControl *control) {
    posix_control_release(&control->name);
    linux_instance_control_tell(control, &(ControlEnd){CONTROL_ENDED_STOPPED, 128 + SIGKILL, ""});
    (void)kill(getpid(), SIGKILL);
    _exit(128 + SIGKILL);
}

static void carry_out_early(void *context, int client, const char *line) {
    const ControlStream stream = posix_control_stream(&client);
    if (kernel_control_is_stop(line)) {
        kernel_control_answer(&stream, 0, "");
        stop_early(context);
    }
    if (!linux_cloudfs_control(&stream, line))
        kernel_control_answer(&stream, -LINUX_EAGAIN, "the instance has not started yet: its cloudfs volumes are being opened");
    close(client);
}

static void *opening_thread(void *argument) {
    LinuxInstanceControl *control = argument;
    for (;;) {
        struct pollfd polls[LINUX_CONTROL_POLLS + 1];
        linux_instance_control_polls(control, polls);
        polls[LINUX_CONTROL_POLLS] = (struct pollfd){.fd = control->opened[0], .events = POLLIN};
        if (poll(polls, LINUX_CONTROL_POLLS + 1, -1) < 0) {
            if (errno == EINTR) continue;
            return NULL;
        }
        if (polls[LINUX_CONTROL_POLLS].revents) return NULL;
        linux_instance_control_serve(control, polls, carry_out_early, control);
    }
}

int linux_instance_control_opening(LinuxInstanceControl *control) {
    if (control->name.listener < 0) return 0;
    if (pipe2(control->opened, O_CLOEXEC)) return -1;
    sigset_t all, previous;
    sigfillset(&all);
    pthread_sigmask(SIG_SETMASK, &all, &previous);
    const int error = pthread_create(&control->opening, NULL, opening_thread, control);
    pthread_sigmask(SIG_SETMASK, &previous, NULL);
    if (!error) return 0;
    close(control->opened[0]);
    close(control->opened[1]);
    control->opened[0] = control->opened[1] = -1;
    return -1;
}

void linux_instance_control_opened(LinuxInstanceControl *control) {
    if (control->opened[1] < 0) return;
    close(control->opened[1]);
    pthread_join(control->opening, NULL);
    close(control->opened[0]);
    control->opened[0] = control->opened[1] = -1;
}
