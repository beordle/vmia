#ifndef VMIA_CORE_SESSION_CHECKPOINT_H
#define VMIA_CORE_SESSION_CHECKPOINT_H

#include <stdint.h>

typedef enum {
    SESSION_RUNNING, SESSION_FREEZING, SESSION_CAPTURING, SESSION_RESTORING,
    SESSION_COMMITTED, SESSION_ABORTED,
} SessionCheckpointPhase;

// The session owner serializes calls and wakes waiters after a state change.
typedef struct {
    SessionCheckpointPhase phase;
    unsigned workers, threads, parked, reports;
    int error;
} SessionCheckpoint;

int session_checkpoint_add_worker(SessionCheckpoint *session, unsigned limit);
int session_checkpoint_add_thread(SessionCheckpoint *session);
void session_checkpoint_exit(SessionCheckpoint *session, unsigned threads);
int session_checkpoint_begin_freeze(SessionCheckpoint *session);
int session_checkpoint_park(SessionCheckpoint *session);
void session_checkpoint_begin_restore(SessionCheckpoint *session, unsigned workers, unsigned threads);
void session_checkpoint_report(SessionCheckpoint *session, int error);
int session_checkpoint_finish(SessionCheckpoint *session, int error);
void session_checkpoint_abort(SessionCheckpoint *session, int error);

#endif
