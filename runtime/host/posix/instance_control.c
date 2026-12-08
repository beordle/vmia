// The parts of core/instance/launch.h that reach a named instance over its control channel, the
// same on Linux and macOS (host/posix/control.h): listing the running ones and sending one a
// command.

#include "host/posix/control.h"
#include "core/instance/launch.h"

typedef struct {
    void (*each)(void *context, const InstanceListed *listed);
    void *context;
} Listing;

static void list_one(void *context, const PosixControlListed *listed) {
    const Listing *listing = context;
    listing->each(listing->context, &(InstanceListed){.name = listed->name, .pid = listed->pid});
}

int instance_list(const char *state_dir, void (*each)(void *context, const InstanceListed *listed), void *context) {
    Listing listing = {each, context};
    return posix_control_list(state_dir, list_one, &listing) ? CONTROL_BROKEN : CONTROL_OK;
}

int instance_request(const char *state_dir, const char *name, const char *command, const char *file, char *message,
                     size_t capacity) {
    return posix_control_request(state_dir, name, command, file, message, capacity);
}
