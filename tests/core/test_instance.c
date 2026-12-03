// The instance in this process (core/instance.h, core/instance_local.c): job control with
// Linux's rules over core/job_control.c, the Unix domain socket names and the pid counter.

#include "check.h"
#include "errno_map.h"
#include "instance.h"

static int64_t job(Instance *instance, int32_t caller, KernelJobOperation operation, int64_t pid, int64_t pgid) {
    return instance->job_control(instance, caller, operation, pid, pgid);
}

// A first process with a parent: a member of the parent's group and session, as a program a
// shell starts.
static void check_child_of_a_shell(void) {
    KernelLocalInstance local;
    CHECK_EQ(kernel_local_instance_init(&local, 200, 100), 0);
    Instance *instance = &local.instance;
    CHECK_EQ(job(instance, 200, KERNEL_JOB_GETPGID, 0, 0), 100);
    CHECK_EQ(job(instance, 200, KERNEL_JOB_GETSID, 0, 0), 100);
    CHECK_EQ(job(instance, 200, KERNEL_JOB_GETPGID, 100, 0), 100);
    CHECK_EQ(job(instance, 200, KERNEL_JOB_GETPGID, 999, 0), -LINUX_ESRCH);
    // A group of its own: setpgid(0, 0), then again (no change).
    CHECK_EQ(job(instance, 200, KERNEL_JOB_SETPGID, 0, 0), 0);
    CHECK_EQ(job(instance, 200, KERNEL_JOB_GETPGID, 0, 0), 200);
    CHECK_EQ(job(instance, 200, KERNEL_JOB_SETPGID, 200, 200), 0);
    CHECK_EQ(job(instance, 200, KERNEL_JOB_SETPGID, 0, -1), -LINUX_EINVAL);
    CHECK_EQ(job(instance, 200, KERNEL_JOB_SETPGID, -1, 0), -LINUX_ESRCH);
    // Back into the parent's group, which is in the same session.
    CHECK_EQ(job(instance, 200, KERNEL_JOB_SETPGID, 0, 100), 0);
    CHECK_EQ(job(instance, 200, KERNEL_JOB_GETPGID, 0, 0), 100);
    // A group that does not exist, other than its own: EPERM.
    CHECK_EQ(job(instance, 200, KERNEL_JOB_SETPGID, 0, 555), -LINUX_EPERM);
    // A process that is not its child: ESRCH.
    CHECK_EQ(job(instance, 200, KERNEL_JOB_SETPGID, 100, 0), -LINUX_ESRCH);
    // A new session: it leads it and its group, and then cannot change group.
    CHECK_EQ(job(instance, 200, KERNEL_JOB_SETSID, 0, 0), 200);
    CHECK_EQ(job(instance, 200, KERNEL_JOB_GETSID, 0, 0), 200);
    CHECK_EQ(job(instance, 200, KERNEL_JOB_GETPGID, 0, 0), 200);
    CHECK_EQ(job(instance, 200, KERNEL_JOB_SETSID, 0, 0), -LINUX_EPERM);
    CHECK_EQ(job(instance, 200, KERNEL_JOB_SETPGID, 0, 0), -LINUX_EPERM); // a session leader, as Linux
    CHECK_EQ(job(instance, 200, KERNEL_JOB_SETPGID, 0, 100), -LINUX_EPERM);
    // A caller the instance does not know.
    CHECK_EQ(job(instance, 300, KERNEL_JOB_GETPGID, 0, 0), -LINUX_ESRCH);
    kernel_local_instance_destroy(&local);
}

// A first process without a parent leads a session, as a container's first process.
static void check_first_process(void) {
    KernelLocalInstance local;
    CHECK_EQ(kernel_local_instance_init(&local, 7, 1), 0);
    Instance *instance = &local.instance;
    CHECK_EQ(job(instance, 7, KERNEL_JOB_GETSID, 0, 0), 7);
    CHECK_EQ(job(instance, 7, KERNEL_JOB_GETPGID, 0, 0), 7);
    CHECK_EQ(job(instance, 7, KERNEL_JOB_SETSID, 0, 0), -LINUX_EPERM);
    CHECK_EQ(job(instance, 7, KERNEL_JOB_SETPGID, 0, 0), -LINUX_EPERM);
    CHECK_EQ(job(instance, 7, KERNEL_JOB_SETPGID, 0, 8), -LINUX_EPERM);
    // The pid counter starts above the first process.
    CHECK_EQ(instance->pid_alloc(instance), 8);
    CHECK_EQ(instance->pid_alloc(instance), 9);
    kernel_local_instance_destroy(&local);
}

static void check_local_names(void) {
    KernelLocalInstance local;
    CHECK_EQ(kernel_local_instance_init(&local, 7, 0), 0);
    Instance *instance = &local.instance;
    uintptr_t first = 11, second = 22, found = 0;
    CHECK_EQ(instance->local_bind(instance, KERNEL_LOCAL_CONNECT, "/tmp/sock", &found), -LINUX_ECONNREFUSED);
    CHECK_EQ(instance->local_bind(instance, KERNEL_LOCAL_BIND, "/tmp/sock", &first), 0);
    CHECK_EQ(instance->local_bind(instance, KERNEL_LOCAL_BIND, "/tmp/sock", &second), -LINUX_EADDRINUSE);
    CHECK_EQ(instance->local_bind(instance, KERNEL_LOCAL_BIND, "@abstract", &second), 0);
    CHECK_EQ(instance->local_bind(instance, KERNEL_LOCAL_CONNECT, "/tmp/sock", &found), 0);
    CHECK_EQ(found, 11);
    // Only the socket that holds a name frees it.
    CHECK_EQ(instance->local_bind(instance, KERNEL_LOCAL_UNBIND, "/tmp/sock", &second), 0);
    CHECK_EQ(instance->local_bind(instance, KERNEL_LOCAL_CONNECT, "/tmp/sock", &found), 0);
    CHECK_EQ(instance->local_bind(instance, KERNEL_LOCAL_UNBIND, "/tmp/sock", &first), 0);
    CHECK_EQ(instance->local_bind(instance, KERNEL_LOCAL_CONNECT, "/tmp/sock", &found), -LINUX_ECONNREFUSED);
    CHECK_EQ(instance->local_bind(instance, KERNEL_LOCAL_CONNECT, "@abstract", &found), 0);
    CHECK_EQ(found, 22);
    CHECK_EQ(instance->local_bind(instance, KERNEL_LOCAL_BIND, "", &first), -LINUX_EINVAL);
    kernel_local_instance_destroy(&local); // frees "@abstract"
}

int main(void) {
    check_child_of_a_shell();
    check_first_process();
    check_local_names();
    return check_result();
}
