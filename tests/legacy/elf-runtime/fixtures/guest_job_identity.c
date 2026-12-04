#include "job_control.h"

#include <assert.h>
#include <errno.h>
#include <stdlib.h>

static int sample_host(int32_t host_pid, KernelProcSample *sample) {
    assert(host_pid == 101 || host_pid == 102);
    *sample = (KernelProcSample){.start_epoch_ns = (uint64_t)host_pid, .state = 'R', .threads = 1};
    return 0;
}

static int signal_count;
static int32_t signalled_host;

static int signal_host(int32_t host_pid, int signal) {
    assert(signal == 2);
    ++signal_count;
    signalled_host = host_pid;
    return 0;
}

int main(void) {
    GuestJobs jobs = {0};
    assert(guest_jobs_start_bound(&jobs, 41, 0, 101) == 0);
    assert(guest_jobs_start_bound(&jobs, 42, 41, 102) == 0);
    assert(guest_jobs_start_bound(&jobs, 41, 0, 103) == EEXIST);
    assert(guest_jobs_start_bound(&jobs, 43, 0, 102) == EEXIST);
    assert(guest_jobs_start_bound(&jobs, 43, 101, 103) == ESRCH);
    assert(guest_jobs_start_bound(&jobs, 43, 0, 0) == EINVAL);
    assert(guest_jobs_guest_pid(&jobs, 102) == 42);
    assert(guest_jobs_guest_pid(&jobs, 42) == 0);

    KernelProcTask child;
    assert(guest_jobs_proc_task(&jobs, 42, sample_host, &child) == 0);
    assert(child.pid == 42 && child.parent == 41 && child.group == 41 && child.session == 41);
    assert(child.sample.start_epoch_ns == 102);
    assert(guest_jobs_proc_task(&jobs, 102, sample_host, &child) == ESRCH);

    KernelProcSummary summary = {0};
    int32_t *pids;
    assert(guest_jobs_proc_summary(&jobs, sample_host, &summary, &pids) == 0);
    assert(summary.processes == 2 && summary.running == 2);
    assert((pids[0] == 41 && pids[1] == 42) || (pids[0] == 42 && pids[1] == 41));
    free(pids);

    int32_t value;
    assert(guest_jobs_apply(&jobs, 41, JOB_TTY_ATTACH, 0, 1, 0, &value) == 0);
    assert(guest_jobs_apply(&jobs, 41, JOB_SET_GROUP, 42, 0, 42, &value) == 0);
    assert(guest_jobs_apply(&jobs, 41, JOB_TTY_SET_GROUP, 0, 1, 42, &value) == 0);
    guest_jobs_signal_foreground(&jobs, 41, 2, signal_host);
    assert(signal_count == 1 && signalled_host == 102);

    guest_jobs_exit(&jobs, 42);
    assert(guest_jobs_guest_pid(&jobs, 102) == 0);
    guest_jobs_signal_foreground(&jobs, 41, 2, signal_host);
    assert(signal_count == 1);
    assert(guest_jobs_start_bound(&jobs, 43, 41, 102) == 0);
    assert(guest_jobs_guest_pid(&jobs, 102) == 43);
    guest_jobs_exit(&jobs, 41);
    assert(guest_jobs_proc_task(&jobs, 43, sample_host, &child) == 0 && child.parent == 1);
    guest_jobs_destroy(&jobs);
    assert(guest_jobs_guest_pid(&jobs, 102) == 0);
}
