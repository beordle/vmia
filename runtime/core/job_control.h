#ifndef ELF_RUNTIME_JOB_CONTROL_H
#define ELF_RUNTIME_JOB_CONTROL_H

#include <stdint.h>

typedef struct GuestProcess GuestProcess;
typedef struct GuestProcessGroup GuestProcessGroup;
typedef struct GuestSession GuestSession;

typedef struct {
    GuestProcess *processes;
    GuestProcessGroup *groups;
    GuestSession *sessions;
} GuestJobs;

enum GuestJobOperation {
    JOB_FORK, JOB_EXEC, JOB_GET_PARENT, JOB_GET_GROUP, JOB_GET_SESSION, JOB_SET_GROUP, JOB_SET_SESSION,
    JOB_TTY_OPEN, JOB_TTY_PEER, JOB_TTY_LOCK, JOB_TTY_ATTACH, JOB_TTY_DETACH,
    JOB_TTY_GET_GROUP, JOB_TTY_SET_GROUP, JOB_TTY_GET_SESSION, JOB_TTY_CURRENT, JOB_TTY_SET_SIZE,
    JOB_TTY_GET_MODE, JOB_TTY_SET_MODE, JOB_TTY_BYTES, JOB_TTY_IDENTIFY,
};

// Process identities are positive. Terminal identities are positive and never
// reused within the table. The instance serializes all operations on the table.
int guest_jobs_start(GuestJobs *jobs, int32_t pid, int32_t parent);
void guest_jobs_exit(GuestJobs *jobs, int32_t pid);
void guest_jobs_destroy(GuestJobs *jobs);
void guest_jobs_hangup(GuestJobs *jobs, uint32_t terminal);
int guest_jobs_apply(GuestJobs *jobs, int32_t caller, enum GuestJobOperation operation,
                     int32_t target, uint32_t terminal, int32_t argument, int32_t *value);

#endif
