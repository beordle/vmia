#ifndef VMIA_DARWIN_PROGRAM_X86_64_H
#define VMIA_DARWIN_PROGRAM_X86_64_H

#include "abi/cpu_model.h"
#include "memory_x86_64.h"

const char *darwin_x86_program_load(DarwinX86Memory *address_space, const unsigned char *bytes, size_t size,
                                    const GuestCpuModel *model, int argc, char **argv, char **envp,
                                    GuestAddress *entry, GuestAddress *sp);

#endif
