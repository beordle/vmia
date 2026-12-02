#include "job_control.h"

#include <assert.h>
#include <errno.h>
#include <stdlib.h>

struct GuestProcess {
    GuestProcess *next;
    GuestProcessGroup *group;
    int32_t pid, parent;
    uint32_t terminal;
    int execed;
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
    if (pid <= 1 || process_at(jobs, pid)) return EEXIST;
    GuestProcess *source = parent ? process_at(jobs, parent) : NULL;
    if (parent && !source) return ESRCH;
    GuestProcess *process = calloc(1, sizeof(*process));
    if (!process) return ENOMEM;
    process->pid = pid;
    process->parent = parent ? parent : 1;
    if (source) {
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

void guest_jobs_exit(GuestJobs *jobs, int32_t pid) {
    GuestProcess **at = &jobs->processes;
    while (*at && (*at)->pid != pid) at = &(*at)->next;
    if (!*at) return;
    GuestProcess *process = *at;
    *at = process->next;
    GuestSession *session = process->group->session;
    if (session->id == pid) guest_jobs_hangup(jobs, session->terminal);
    for (GuestProcess *child = jobs->processes; child; child = child->next)
        if (child->parent == pid) child->parent = 1;
    leave_group(jobs, process->group);
    free(process);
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
