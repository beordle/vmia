#ifndef VMIA_EXTERNAL_AARCH64_H
#define VMIA_EXTERNAL_AARCH64_H

#include "arch/aarch64/cpu_state.h"

// Synchronous EL0 boundary. The caller owns scheduling, syscalls, and page faults.
// A borrowed frame is stable until run returns. All aliases must share its bytes.
// resolve checks the requested access and reports GUEST_READ / GUEST_WRITE
// for data translations. A write that still needs COW must not grant GUEST_WRITE.
// resolve returns 1 with a 4 KiB aligned frame, 0 for a guest fault, -1 on host error.
enum ExternalAccess { EXT_READ, EXT_WRITE, EXT_EXEC };
enum ExternalStop { EXT_BUDGET, EXT_SVC, EXT_FAULT, EXT_ILLEGAL, EXT_BREAK, EXT_ALIGNMENT, EXT_INTERRUPT };

typedef struct {
    void *context;
    int (*resolve)(void *, uint64_t page, enum ExternalAccess, uintptr_t *frame, unsigned *permissions);
    int (*pending)(void *);
} ExternalMemory;

typedef struct {
    enum ExternalStop reason;
    enum ExternalAccess access;
    uint64_t address;
    uint64_t retired;
    uint32_t instruction;
} ExternalExit;

// Returns 0 for all guest stops. On -1 the host must abort the slice.
int external_aarch64_run(AArch64CpuState *state, const ExternalMemory *memory, uint64_t budget, ExternalExit *stop);

#endif
