#ifndef ELF_RUNTIME_MACOS_GUEST_CODE_H
#define ELF_RUNTIME_MACOS_GUEST_CODE_H

#include "../core/guest.h"

enum {
    GUEST_CODE_NEXT_TRAP = 0xd420e600,
    GUEST_CODE_BRANCH_TRAP = 0xd420e620,
    GUEST_CODE_ADDRESS_TRAP = 0xd420e640,
    GUEST_CODE_CTR_TRAP = 0xd420f400,
    // Virtual reservation. Banks and executable pages are populated on demand.
    GUEST_CODE_STATIC_ARENA = 1 << 30,
    GUEST_CODE_NODE_ARENA = 1 << 30,
};

typedef struct {
    uintptr_t pc;
    uint32_t instruction;
} GuestCodeLocation;

int guest_code_init(void *arena, size_t bytes, size_t page_size);
void guest_code_set_near_veneers(void *arena);
void guest_code_reset(void);
int guest_code_available(void);
int guest_code_active(void);
void guest_code_invalidate(uint64_t start, size_t size);
void guest_code_link_call(uintptr_t pc, uintptr_t logical_target, int trace);
int guest_code_retry_veneer_spill(uintptr_t pc, uintptr_t fault, uintptr_t *sp, unsigned *reg);
void guest_code_report(int fd);
// Called under the process lock. Suspend scopes before blocking I/O and resume
// them after reacquiring the lock, before touching guest memory again.
void guest_code_host_enter(void);
void guest_code_host_leave(void);
void guest_code_host_block(void);
void guest_code_host_unblock(void);
int guest_code_write_fault(const GuestMemory *memory, uintptr_t address);
// ELF loader mappings are already executable. Only mmap sources take this
// backend's separate generated-code path.
static inline int guest_code_mapping(GuestRegion region) {
    return (region.flags & (GUEST_MAP_ANONYMOUS | GUEST_MAP_FILE)) != 0;
}

// Publication is serialized by the worker process lock. Signal handlers may
// look up a published PC. Published generations are immutable until exec.
uintptr_t guest_code_enter(const GuestMemory *memory, uintptr_t guest_pc, int trace);
int guest_code_location(uintptr_t host_pc, GuestCodeLocation *location);
uintptr_t guest_code_address(uint32_t instruction, uintptr_t guest_pc);
uintptr_t guest_code_branch(uint32_t instruction, uintptr_t guest_pc);
uint32_t guest_code_cache_instruction(uint32_t instruction);

#endif
