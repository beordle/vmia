// A macOS worker's start (worker_start.h).

#include "worker_start.h"
#include "darwin_guest.h"
#include "process.h"
#include "core/guest.h"
#include "core/task/cred.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>

// The specification's bytes and what darwin_guest takes of it: the process's, for its life.
static char *bytes;
static DarwinGuestSettings settings = {.streams = {0, 1, 2}};

static const char *read_spec(size_t *size) {
    struct stat status;
    if (fstat(WORKER_SPEC_FD, &status)) return "the worker was started without its specification";
    if (!S_ISREG(status.st_mode) || status.st_size <= 0 || status.st_size > WORKER_SPEC_BYTES)
        return "the worker's specification is not a file of the size it may be";
    *size = (size_t)status.st_size;
    if (!(bytes = malloc(*size))) return "out of memory";
    for (size_t done = 0; done < *size;) {
        ssize_t got = pread(WORKER_SPEC_FD, bytes + done, *size - done, (off_t)done);
        if (got < 0 && errno == EINTR) continue;
        if (got <= 0) return "cannot read the worker's specification";
        done += (size_t)got;
    }
    close(WORKER_SPEC_FD);
    return NULL;
}

const char *darwin_worker_start(WorkerSpec *spec, DebugOptionTables tables) {
    static char message[200];
    size_t size;
    const char *error = read_spec(&size);
    if (error) return error;
    if (worker_spec_decode(bytes, size, spec, message, sizeof(message))) return message;
    const char *refused = debug_options_set(spec->debug.items, spec->debug.count, tables);
    if (refused) {
        snprintf(message, sizeof(message), "--debug %.100s: not a switch of this worker", refused);
        return message;
    }
    if (kernel_identity_setup(spec->user, spec->allow_setuid ? "1" : NULL)) return "--user is not UID or UID:GID";
    linux_trace_set_mask(linux_trace_parse(spec->trace));
    settings.egress = spec->egress;
    settings.dns = spec->dns;
    char *remap;
    if (run_strings_remap(&spec->remap, &remap)) return "out of memory";
    settings.remap = remap; // the process's, for its life
    darwin_guest_set_settings(&settings);
    return NULL;
}

void darwin_worker_forget_egress(WorkerSpec *spec) {
    for (volatile char *byte = (volatile char *)spec->egress; byte && *byte; ++byte) *byte = 0;
}
