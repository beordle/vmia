#ifndef VMIA_DARWIN_INSTANCE_RECORD_H
#define VMIA_DARWIN_INSTANCE_RECORD_H

#include "core/instance/record_ring.h"
#include <string.h>
#include <time.h>
#include <unistd.h>

// No guest slot, locks or broker calls. The peer may already be gone.
static inline void instance_record(KernelRecording *log, RecordKind kind, unsigned cause,
                                   pid_t supervisor, pid_t member, int signal, pid_t sender, int result) {
    if (!log || log->filter_tid) return;
    RecordEvent event = {.kind = kind, .identity = UINT64_MAX, .number = -1,
                         .time = clock_gettime_nsec_np(CLOCK_UPTIME_RAW), .code = cause, .result = result,
                         .host = {.observer = getpid(), .supervisor = supervisor, .member = member,
                                  .signal = signal, .sender = sender}};
    strcpy(event.comm, kind == REC_WORKER_END ? "worker" : kind == REC_SUPERVISOR_EXIT ? "launcher" : "supervisor");
    TaskRecording writer = {.log = log};
    record_emit(&writer, &event);
}

#endif
