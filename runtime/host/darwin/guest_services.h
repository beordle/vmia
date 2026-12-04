#ifndef VMIA_DARWIN_GUEST_SERVICES_H
#define VMIA_DARWIN_GUEST_SERVICES_H

#include "core/guest.h"

int64_t darwin_guest_random(const GuestMemory *memory, const uint64_t args[6]);
int darwin_sample_clock(uint32_t id, int resolution, int64_t output[2]);

int darwin_linux_to_darwin_sig(int signal);
int darwin_darwin_to_linux_sig(int signal);

#endif
