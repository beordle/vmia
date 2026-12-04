#include "session_checkpoint.h"

#include <errno.h>
#include <limits.h>

static int can_create(const SessionCheckpoint *session) {
    return session->phase == SESSION_RUNNING || session->phase == SESSION_ABORTED;
}

int session_checkpoint_add_worker(SessionCheckpoint *session, unsigned limit) {
    if (!can_create(session)) return -EBUSY;
    if (session->workers == limit || session->threads == UINT_MAX) return -EAGAIN;
    ++session->threads;
    return (int)session->workers++;
}

int session_checkpoint_add_thread(SessionCheckpoint *session) {
    if (!can_create(session)) return -EBUSY;
    if (session->threads == UINT_MAX) return -EAGAIN;
    ++session->threads;
    return 0;
}

void session_checkpoint_exit(SessionCheckpoint *session, unsigned threads) {
    if (session->phase == SESSION_FREEZING || session->phase == SESSION_CAPTURING)
        session_checkpoint_abort(session, -ECANCELED);
    if (threads <= session->threads) session->threads -= threads;
}

int session_checkpoint_begin_freeze(SessionCheckpoint *session) {
    if (session->phase != SESSION_RUNNING) return -EBUSY;
    session->phase = SESSION_FREEZING;
    return 0;
}

int session_checkpoint_park(SessionCheckpoint *session) {
    if (session->phase == SESSION_ABORTED) return session->error;
    if (session->phase != SESSION_FREEZING) return -EBUSY;
    if (++session->parked == session->threads) session->phase = SESSION_CAPTURING;
    return 0;
}

void session_checkpoint_begin_restore(SessionCheckpoint *session, unsigned workers, unsigned threads) {
    *session = (SessionCheckpoint){.phase = SESSION_RESTORING, .workers = workers, .threads = threads};
}

void session_checkpoint_report(SessionCheckpoint *session, int error) {
    if (session->phase != SESSION_CAPTURING && session->phase != SESSION_RESTORING) return;
    if (error && !session->error) session->error = error;
    ++session->reports;
}

int session_checkpoint_finish(SessionCheckpoint *session, int error) {
    if (session->phase == SESSION_ABORTED) return session->error;
    if (session->phase != SESSION_CAPTURING && session->phase != SESSION_RESTORING) return -EINVAL;
    unsigned expected = session->phase == SESSION_CAPTURING ? session->workers : session->threads;
    if (session->reports != expected) return -EAGAIN;
    if (!error) error = session->error;
    if (error) session_checkpoint_abort(session, error);
    else session->phase = SESSION_COMMITTED;
    return error;
}

void session_checkpoint_abort(SessionCheckpoint *session, int error) {
    if (session->phase == SESSION_COMMITTED || session->phase == SESSION_ABORTED) return;
    if (!session->error) session->error = error ? error : -ECANCELED;
    session->phase = SESSION_ABORTED;
}
