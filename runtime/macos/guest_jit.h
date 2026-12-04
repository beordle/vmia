#ifndef ELF_RUNTIME_MACOS_GUEST_JIT_H
#define ELF_RUNTIME_MACOS_GUEST_JIT_H

#include "../core/guest.h"

// These operations are serialized by the worker's process lock. A retained
// code version may execute outside that lock until the caller releases it.
typedef struct {
    int (*entry)(uintptr_t, uintptr_t);
    size_t slot;
    int gated;
} GuestJitCall;

void guest_jit_set_arena(void *arena, uintptr_t image_start);
void guest_jit_enable_calls(GuestRegion text);
void guest_jit_reset(void);
int guest_jit_active(void);
int guest_jit_backing_fd(int fd);
int guest_jit_memfd(GuestFdTable *files, const GuestMemory *memory, int broker, uint64_t name, uint64_t flags);
int guest_jit_truncate(int fd, uint64_t length);
int64_t guest_jit_map(GuestMemory *memory, int fd, const uint64_t args[6]);
int guest_jit_overlaps(uint64_t start, uint64_t size);
int guest_jit_unmap(GuestMemory *memory, uint64_t start, uint64_t size);
int guest_jit_store(uintptr_t address, uint64_t value, unsigned size, int trace);
int guest_jit_retain(uintptr_t pc, GuestJitCall *call, int trace);
void guest_jit_release(const GuestJitCall *call);
void guest_jit_report(void);

#endif
