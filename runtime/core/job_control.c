#include "job_control.h"

#include <assert.h>
#include <errno.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

struct GuestProcess {
    GuestProcess *next;
    GuestProcessGroup *group;
    int32_t pid, parent;
    int32_t host_pid;
    uint32_t terminal;
    int execed;
    KernelProcIdentity identity;
    uint64_t proc_version;
    KernelProcSample sample;
};

struct GuestProcessGroup {
    GuestProcessGroup *next;
    GuestSession *session;
    int32_t id;
    unsigned members;
};

struct GuestSession {
    GuestSession *next;
    GuestProcessGroup *foreground;
    int32_t id;
    uint32_t terminal;
    unsigned groups;
};

static GuestProcess *process_at(GuestJobs *jobs, int32_t pid) {
    for (GuestProcess *process = jobs->processes; process; process = process->next)
        if (process->pid == pid) return process;
    return NULL;
}

int32_t guest_jobs_guest_pid(const GuestJobs *jobs, int32_t host_pid) {
    for (const GuestProcess *process = jobs->processes; process; process = process->next)
        if (process->host_pid == host_pid) return process->pid;
    return 0;
}

static GuestProcessGroup *group_at(GuestJobs *jobs, int32_t id) {
    for (GuestProcessGroup *group = jobs->groups; group; group = group->next)
        if (group->id == id) return group;
    return NULL;
}

static GuestSession *session_at(GuestJobs *jobs, int32_t id) {
    for (GuestSession *session = jobs->sessions; session; session = session->next)
        if (session->id == id) return session;
    return NULL;
}

static GuestSession *terminal_session(GuestJobs *jobs, uint32_t terminal) {
    if (!terminal) return NULL;
    for (GuestSession *session = jobs->sessions; session; session = session->next)
        if (session->terminal == terminal) return session;
    return NULL;
}

static GuestProcessGroup *new_group(GuestJobs *jobs, GuestSession *session, int32_t id) {
    GuestProcessGroup *group = calloc(1, sizeof(*group));
    if (!group) return NULL;
    *group = (GuestProcessGroup){.next = jobs->groups, .session = session, .id = id};
    jobs->groups = group;
    ++session->groups;
    return group;
}

static int enter_session(GuestJobs *jobs, GuestProcess *process) {
    if (group_at(jobs, process->pid) || session_at(jobs, process->pid)) return EPERM;
    GuestSession *session = calloc(1, sizeof(*session));
    if (!session) return ENOMEM;
    GuestProcessGroup *group = new_group(jobs, session, process->pid);
    if (!group) { free(session); return ENOMEM; }
    session->id = process->pid;
    session->next = jobs->sessions;
    jobs->sessions = session;
    process->group = group;
    process->terminal = 0;
    ++group->members;
    return 0;
}

static void leave_group(GuestJobs *jobs, GuestProcessGroup *group) {
    if (--group->members) return;
    GuestSession *session = group->session;
    if (session->foreground == group) session->foreground = NULL;
    GuestProcessGroup **at = &jobs->groups;
    while (*at && *at != group) at = &(*at)->next;
    assert(*at == group);
    *at = group->next;
    free(group);
    if (--session->groups) return;
    GuestSession **owner = &jobs->sessions;
    while (*owner && *owner != session) owner = &(*owner)->next;
    assert(*owner == session);
    *owner = session->next;
    free(session);
}

int guest_jobs_start(GuestJobs *jobs, int32_t pid, int32_t parent) {
    return guest_jobs_start_bound(jobs, pid, parent, pid);
}

int guest_jobs_start_bound(GuestJobs *jobs, int32_t pid, int32_t parent, int32_t host_pid) {
    if (pid <= 1 || process_at(jobs, pid)) return EEXIST;
    if (host_pid <= 1) return EINVAL;
    if (guest_jobs_guest_pid(jobs, host_pid)) return EEXIST;
    GuestProcess *source = parent ? process_at(jobs, parent) : NULL;
    if (parent && !source) return ESRCH;
    GuestProcess *process = calloc(1, sizeof(*process));
    if (!process) return ENOMEM;
    process->pid = pid;
    process->parent = parent ? parent : 1;
    process->host_pid = host_pid;
    if (source) {
        process->identity = source->identity;
        process->group = source->group;
        process->terminal = source->terminal;
        ++process->group->members;
    } else {
        int error = enter_session(jobs, process);
        if (error) { free(process); return error; }
    }
    process->next = jobs->processes;
    jobs->processes = process;
    return 0;
}

void guest_jobs_hangup(GuestJobs *jobs, uint32_t terminal) {
    GuestSession *session = terminal_session(jobs, terminal);
    if (!session) return;
    session->terminal = 0;
    session->foreground = NULL;
    for (GuestProcess *process = jobs->processes; process; process = process->next)
        if (process->terminal == terminal) process->terminal = 0;
}

void guest_jobs_signal_foreground(GuestJobs *jobs, int32_t leader, int signal,
                                  int (*send_signal)(int32_t, int)) {
    GuestProcess *process = process_at(jobs, leader);
    if (!process || !process->terminal) return;
    GuestSession *session = process->group->session;
    if (!session->foreground) return;
    for (GuestProcess *member = jobs->processes; member; member = member->next)
        if (member->group == session->foreground) send_signal(member->host_pid, signal);
}

void guest_jobs_exit(GuestJobs *jobs, int32_t pid) {
    GuestProcess **at = &jobs->processes;
    while (*at && (*at)->pid != pid) at = &(*at)->next;
    if (!*at) return;
    GuestProcess *process = *at;
    *at = process->next;
    jobs->retired_user_ns += process->sample.user_ns;
    jobs->retired_system_ns += process->sample.system_ns;
    GuestSession *session = process->group->session;
    if (session->id == pid) guest_jobs_hangup(jobs, session->terminal);
    for (GuestProcess *child = jobs->processes; child; child = child->next)
        if (child->parent == pid) child->parent = 1;
    leave_group(jobs, process->group);
    free(process);
}

int guest_jobs_proc_identity(GuestJobs *jobs, int32_t pid, const KernelProcIdentity *identity, uint64_t version) {
    GuestProcess *process = process_at(jobs, pid);
    if (!process) return ESRCH;
    if (identity->cmdline_len > sizeof(identity->cmdline)) return EINVAL;
    if (version < process->proc_version) return 0;
    process->identity = *identity;
    process->proc_version = version;
    process->identity.comm[sizeof(process->identity.comm) - 1] = '\0';
    return 0;
}

static int sample_process(GuestProcess *process, int (*sample)(int32_t, KernelProcSample *)) {
    KernelProcSample current;
    int error = sample(process->host_pid, &current);
    if (error) return error;
    if (process->sample.start_epoch_ns && current.start_epoch_ns != process->sample.start_epoch_ns) return ESRCH;
    if (current.user_ns < process->sample.user_ns) current.user_ns = process->sample.user_ns;
    if (current.system_ns < process->sample.system_ns) current.system_ns = process->sample.system_ns;
    process->sample = current;
    return 0;
}

int guest_jobs_proc_task(GuestJobs *jobs, int32_t pid, int (*sample)(int32_t, KernelProcSample *),
                         KernelProcTask *task) {
    GuestProcess *process = process_at(jobs, pid);
    if (!process) return ESRCH;
    int error = sample_process(process, sample);
    if (error) return error;
    GuestSession *session = process->group->session;
    uint64_t start = process->sample.start_epoch_ns;
    *task = (KernelProcTask){
        .pid = pid, .parent = process->parent, .group = process->group->id, .session = session->id,
        .foreground = session->foreground ? session->foreground->id : -1,
        .start_ns = start > jobs->proc_boot_epoch_ns ? start - jobs->proc_boot_epoch_ns : 0,
        .identity = process->identity, .sample = process->sample,
    };
    return 0;
}

int guest_jobs_proc_summary(GuestJobs *jobs, int (*sample)(int32_t, KernelProcSample *),
                            KernelProcSummary *summary, int32_t **pids) {
    if (pids) {
        size_t capacity = 0;
        for (GuestProcess *process = jobs->processes; process; process = process->next) ++capacity;
        *pids = capacity ? calloc(capacity, sizeof(**pids)) : NULL;
        if (capacity && !*pids) return ENOMEM;
    }
    summary->user_ns = jobs->retired_user_ns;
    summary->system_ns = jobs->retired_system_ns;
    for (GuestProcess *process = jobs->processes; process; process = process->next) {
        int error = sample_process(process, sample);
        summary->user_ns += process->sample.user_ns;
        summary->system_ns += process->sample.system_ns;
        if (error) continue;
        if (pids) (*pids)[summary->processes] = process->pid;
        ++summary->processes;
        summary->running += process->sample.state == 'R';
        summary->resident_bytes += process->sample.resident_bytes;
    }
    guest_proc_update_load(jobs->load, &jobs->load_sample_ns, summary);
    return 0;
}

void guest_proc_update_load(double load[3], uint64_t *last_sample, KernelProcSummary *summary) {
    if (summary->elapsed_ns > *last_sample && summary->elapsed_ns - *last_sample >= UINT64_C(1000000000)) {
        double elapsed = (double)(summary->elapsed_ns - *last_sample) / 1e9;
        const double periods[] = {60.0, 300.0, 900.0};
        for (size_t i = 0; i < sizeof(periods) / sizeof(periods[0]); ++i)
            load[i] += (summary->running - load[i]) * -expm1(-elapsed / periods[i]);
        *last_sample = summary->elapsed_ns;
    }
    memcpy(summary->load, load, sizeof(summary->load));
}

void guest_jobs_destroy(GuestJobs *jobs) {
    while (jobs->processes) guest_jobs_exit(jobs, jobs->processes->pid);
}

static int move_group(GuestJobs *jobs, GuestProcess *caller, int32_t pid, int32_t group_id) {
    if (pid < 0) return ESRCH;
    if (group_id < 0) return EINVAL;
    GuestProcess *target = pid ? process_at(jobs, pid) : caller;
    if (!target || (target != caller && target->parent != caller->pid)) return ESRCH;
    GuestProcessGroup *old = target->group;
    GuestSession *session = old->session;
    if (session->id == target->pid || session != caller->group->session) return EPERM;
    if (target != caller && target->execed) return EACCES;
    if (!group_id) group_id = target->pid;
    if (group_id == old->id) return 0;
    GuestProcessGroup *group = group_at(jobs, group_id);
    if (group && group->session != session) return EPERM;
    if (!group) {
        if (group_id != target->pid) return EPERM;
        group = new_group(jobs, session, group_id);
        if (!group) return ENOMEM;
    }
    target->group = group;
    ++group->members;
    leave_group(jobs, old);
    return 0;
}

int guest_jobs_apply(GuestJobs *jobs, int32_t caller_id, enum GuestJobOperation op,
                     int32_t target, uint32_t terminal, int32_t argument, int32_t *value) {
    GuestProcess *caller = process_at(jobs, caller_id);
    if (!caller) return ESRCH;
    GuestSession *session = caller->group->session;
    *value = 0;
    switch (op) {
    case JOB_EXEC: caller->execed = 1; return 0;
    case JOB_GET_PARENT: *value = caller->parent; return 0;
    case JOB_GET_GROUP: case JOB_GET_SESSION: {
        GuestProcess *process = target ? process_at(jobs, target) : caller;
        if (!process) return ESRCH;
        *value = op == JOB_GET_GROUP ? process->group->id : process->group->session->id;
        return 0;
    }
    case JOB_SET_GROUP: return move_group(jobs, caller, target, argument);
    case JOB_SET_SESSION: {
        GuestProcessGroup *old = caller->group;
        int error = enter_session(jobs, caller);
        if (error) return error;
        leave_group(jobs, old);
        *value = caller->pid;
        return 0;
    }
    case JOB_TTY_CURRENT:
        if (!caller->terminal) return ENXIO;
        *value = (int32_t)caller->terminal;
        return 0;
    case JOB_TTY_ATTACH: {
        if (session->id != caller->pid || (caller->terminal && caller->terminal != terminal)) return EPERM;
        GuestSession *owner = terminal_session(jobs, terminal);
        if (owner && owner != session) return EPERM;
        if (caller->terminal == terminal) return 0;
        caller->terminal = session->terminal = terminal;
        session->foreground = caller->group;
        return 0;
    }
    case JOB_TTY_DETACH:
        if (caller->terminal != terminal) return ENOTTY;
        if (session->id == caller->pid) guest_jobs_hangup(jobs, terminal);
        else caller->terminal = 0;
        return 0;
    case JOB_TTY_GET_GROUP: case JOB_TTY_GET_SESSION: {
        // The master can observe its replica's session from outside it.
        if (target) session = terminal_session(jobs, terminal);
        else if (caller->terminal != terminal) return ENOTTY;
        if (!session) {
            if (op == JOB_TTY_GET_SESSION) return ENOTTY;
            return 0;
        }
        *value = op == JOB_TTY_GET_SESSION ? session->id : session->foreground ? session->foreground->id : 0;
        return 0;
    }
    case JOB_TTY_SET_GROUP: {
        if (caller->terminal != terminal || session->terminal != terminal) return ENOTTY;
        if (argument < 0) return EINVAL;
        GuestProcessGroup *group = group_at(jobs, argument);
        if (!group) return ESRCH;
        if (group->session != session) return EPERM;
        session->foreground = group;
        return 0;
    }
    default: return EINVAL;
    }
}
