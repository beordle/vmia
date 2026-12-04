#ifndef VMIA_DARWIN_SHADOW_X86_64_H
#define VMIA_DARWIN_SHADOW_X86_64_H

#include "engine/shadow/x86_64.h"

const char *darwin_x86_shadow_init(const GuestMemory *memory, const X86InsnPolicy *policy);
const char *darwin_x86_shadow_enter(uint64_t rip, uint64_t rsp);
int64_t darwin_x86_arch_prctl(const GuestMemory *memory, uint64_t request, uint64_t argument);

#endif
