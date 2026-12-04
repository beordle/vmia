#ifndef VMIA_DARWIN_PERF_RECORD_H
#define VMIA_DARWIN_PERF_RECORD_H

#include "../../gui/display_hal.h"
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>

typedef struct {
    pthread_t thread;
    atomic_bool stop;
    _Atomic uint64_t lost;
    int channel, worker_channel, output, error;
} PerfRecording;

int perf_recording_start(PerfRecording *recording, const char *path);
int perf_recording_stop(PerfRecording *recording);
void perf_recording_resize(void *recording, HostResizeEvent event);

#endif
