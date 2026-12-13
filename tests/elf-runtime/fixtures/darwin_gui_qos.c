// Exercise the host-side fork path without relying on wall-clock timing.
#include "host/darwin/gui_qos.h"

#include <libproc.h>
#include <stdio.h>
#include <sys/wait.h>
#include <unistd.h>

// The requested pthread priority survives fork even when the kernel's
// timeshare priority does not. Check both on the second generation.
static int nested_main(void) {
    darwin_gui_fork_main();
    uint64_t tid;
    struct proc_threadinfo info;
    if (pthread_threadid_np(NULL, &tid) ||
        proc_pidinfo(getpid(), PROC_PIDTHREADID64INFO, tid, &info, sizeof(info)) != sizeof(info))
        return 1;
    return info.pth_priority != 37;
}

static int fork_main(int priority) {
    pthread_t thread = pthread_self();
    int policy;
    struct sched_param param;
    if (pthread_getschedparam(thread, &policy, &param) || policy != SCHED_OTHER) return 1;
    param.sched_priority = priority;
    if (pthread_setschedparam(thread, policy, &param)) return 2;
    darwin_gui_fork_main();
    if (pthread_getschedparam(thread, &policy, &param) || policy != SCHED_OTHER) return 3;
    if (param.sched_priority != (priority == 31 ? 37 : priority)) return 4;
    if (priority != 31) return 0;
    pid_t child = fork();
    if (!child) _exit(nested_main());
    int status;
    return child < 0 || waitpid(child, &status, 0) != child || !WIFEXITED(status) || WEXITSTATUS(status);
}

int main(void) {
    darwin_gui_application_role();
    for (int priority = 30; priority <= 32; ++priority) {
        pid_t child = fork();
        if (child < 0) return 1;
        if (!child) _exit(fork_main(priority));
        int status;
        if (waitpid(child, &status, 0) != child || !WIFEXITED(status) || WEXITSTATUS(status)) {
            fprintf(stderr, "unexpected GUI child scheduling at priority %d\n", priority);
            return 1;
        }
    }
    return 0;
}
