#ifndef VMIA_DARWIN_PROGRAM_X86_64_H
#define VMIA_DARWIN_PROGRAM_X86_64_H

#include "abi/cpu_model.h"
#include "core/task/program.h"
#include "memory_x86_64.h"

struct Instance;

const char *darwin_x86_program_load(DarwinX86Memory *address_space, struct Instance *instance, KernelProgram *program,
                                    const GuestCpuModel *model,
                                    GuestAddress *entry, GuestAddress *sp);

#endif
