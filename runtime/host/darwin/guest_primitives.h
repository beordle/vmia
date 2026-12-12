#ifndef VMIA_HOST_DARWIN_GUEST_PRIMITIVES_H
#define VMIA_HOST_DARWIN_GUEST_PRIMITIVES_H

#include "core/task/darwin_syscall.h"

extern const DarwinHost darwin_guest_primitives;
int darwin_host_immutable_code(const GuestFdResource *file);

#endif
