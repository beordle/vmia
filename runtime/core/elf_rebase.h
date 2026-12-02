#ifndef ELF_RUNTIME_ELF_REBASE_H
#define ELF_RUNTIME_ELF_REBASE_H

#include "guest.h"

typedef struct {
    uint64_t address, target;
} ElfRebasePatch;

typedef struct {
    ElfRebasePatch *patches;
    size_t count;
} ElfRebasePlan;

const char *elf_rebase_plan(const unsigned char *bytes, size_t size, const ElfImage *image, ElfRebasePlan *plan);
void elf_rebase_destroy(ElfRebasePlan *plan);

#endif
