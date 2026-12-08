#include "process.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

int worker_checkpoint_answer(int channel, const WorkerCheckpointPublisher *publisher) {
    char request;
    ssize_t count;
    do { count = recv(channel, &request, 1, MSG_DONTWAIT); } while (count < 0 && errno == EINTR);
    if (count < 0) return errno == EAGAIN ? 0 : errno;
    if (!count) return EPIPE;
    if (request != CHECKPOINT_READY) return EPROTO;
    char answer = publisher->publish(publisher->context) ? CHECKPOINT_ABORT : CHECKPOINT_COMMIT;
    do { count = send(channel, &answer, 1, MSG_NOSIGNAL); } while (count < 0 && errno == EINTR);
    return count == 1 ? 0 : count < 0 ? errno : EIO;
}

int worker_spawn(pid_t *pid, const char *worker, int broker, int lifetime, int start, int restore, int checkpoint,
                 int checkpoint_control, int ready, const int streams[3]) {
    posix_spawnattr_t attributes;
    posix_spawn_file_actions_t actions;
    int error = posix_spawnattr_init(&attributes);
    if (error) return error;
    error = posix_spawn_file_actions_init(&actions);
    if (error) {
        posix_spawnattr_destroy(&attributes);
        return error;
    }
    sigset_t mask, defaults;
    sigemptyset(&mask);
    sigfillset(&defaults);
    short flags = POSIX_SPAWN_CLOEXEC_DEFAULT | POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_SETSIGDEF | POSIX_SPAWN_SETPGROUP;
    if (!(error = posix_spawnattr_setsigmask(&attributes, &mask)))
        error = posix_spawnattr_setsigdefault(&attributes, &defaults);
    if (!error) error = posix_spawnattr_setpgroup(&attributes, 0);
    if (!error) error = posix_spawnattr_setflags(&attributes, flags);
    const int sources[WORKER_FIRST_FREE_FD] = {streams[0], streams[1], streams[2], broker, lifetime,
                                              checkpoint, checkpoint_control, start, ready, restore};
    int copies[WORKER_FIRST_FREE_FD];
    for (int fd = 0; fd < WORKER_FIRST_FREE_FD; ++fd) copies[fd] = -1;
    for (int target = 0; !error && target < WORKER_FIRST_FREE_FD; ++target) {
        if (sources[target] < 0) continue;
        int copy = fcntl(sources[target], F_DUPFD_CLOEXEC, WORKER_FIRST_FREE_FD);
        if (copy < 0) error = errno;
        else {
            copies[target] = copy;
            error = posix_spawn_file_actions_adddup2(&actions, copy, target);
        }
    }
    // Everything the worker runs with is in its start record: no environment.
    char *argv[] = {(char *)worker, WORKER_ROLE, NULL}, *environment[] = {NULL};
    if (!error) error = posix_spawn(pid, worker, &actions, &attributes, argv, environment);
    for (int i = 0; i < WORKER_FIRST_FREE_FD; ++i)
        if (copies[i] >= 0) close(copies[i]);
    posix_spawn_file_actions_destroy(&actions);
    posix_spawnattr_destroy(&attributes);
    return error;
}
