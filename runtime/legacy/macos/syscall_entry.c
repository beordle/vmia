#include "syscall_entry.h"

#include <stdatomic.h>
#include <string.h>

_Atomic(unsigned) guest_syscall_pid;
extern const unsigned char guest_syscall_veneer[], guest_syscall_veneer_end[];
extern void guest_syscall_fast(void);

static int known_number(uint32_t instruction) {
    // MOVZ X8/W8, #imm, with no shift. The veneer still checks X8 for callers
    // which branch directly to the SVC instead of executing this instruction.
    if ((instruction & UINT32_C(0x7fe0001f)) != UINT32_C(0x52800008)) return 0;
    unsigned nr = (instruction >> 5) & 65535;
    return nr == 172 || (nr >= 174 && nr <= 177);
}

size_t syscall_entry_bytes(const unsigned char *image, const ElfImage *plan) {
    size_t count = 0;
    for (size_t index = 0; index < plan->region_count; ++index) {
        if (!(plan->regions[index].permissions & GUEST_EXEC)) continue;
        const struct ElfFileSegment *segment = &plan->file_segments[index];
        const unsigned char *text = image + segment->offset;
        uint32_t previous = 0;
        for (size_t offset = 0; offset < segment->size / 4; ++offset) {
            uint32_t instruction;
            memcpy(&instruction, text + offset * 4, sizeof(instruction));
            if (instruction == LINUX_SVC && known_number(previous)) ++count;
            previous = instruction;
        }
    }
    return count > SIZE_MAX / SYSCALL_ENTRY_SIZE ? SIZE_MAX : count * SYSCALL_ENTRY_SIZE;
}

static uint32_t branch(uintptr_t pc, uintptr_t target) {
    intptr_t delta = (intptr_t)target - (intptr_t)pc;
    if (delta < -(1 << 27) || delta >= (1 << 27) || delta % 4) return 0;
    return UINT32_C(0x14000000) | ((uint32_t)(delta / 4) & UINT32_C(0x03ffffff));
}

uint32_t syscall_entry_rewrite(SyscallEntries *entries, uint32_t previous, uintptr_t pc) {
    if (!known_number(previous) || entries->capacity - entries->used < SYSCALL_ENTRY_SIZE ||
        (uintptr_t)guest_syscall_veneer_end - (uintptr_t)guest_syscall_veneer != SYSCALL_ENTRY_SIZE)
        return SYSCALL_TRAP;
    unsigned char *target = entries->base + entries->used;
    uintptr_t address = (uintptr_t)target;
    uint32_t enter = branch(pc, address);
    uint32_t slow = branch(address + SYSCALL_ENTRY_SLOW_BRANCH, pc + 4);
    uint32_t fast = branch(address + SYSCALL_ENTRY_FAST_BRANCH, pc + 4);
    if (!enter || !slow || !fast) return SYSCALL_TRAP;

    // The loader already holds the MAP_JIT write window for this text segment.
    memcpy(target, guest_syscall_veneer, SYSCALL_ENTRY_SIZE);
    memcpy(target + SYSCALL_ENTRY_SLOW_BRANCH, &slow, sizeof(slow));
    memcpy(target + SYSCALL_ENTRY_FAST_BRANCH, &fast, sizeof(fast));
    uintptr_t handler = (uintptr_t)guest_syscall_fast;
    memcpy(target + SYSCALL_ENTRY_LITERAL, &handler, sizeof(handler));
    entries->used += SYSCALL_ENTRY_SIZE;
    return enter;
}

int syscall_entry_is_trap(const SyscallEntries *entries, uintptr_t pc) {
    uintptr_t offset = pc - (uintptr_t)entries->base;
    return offset < entries->used && offset % SYSCALL_ENTRY_SIZE == SYSCALL_ENTRY_TRAP;
}

void syscall_entry_set_pid(unsigned pid) {
    atomic_store_explicit(&guest_syscall_pid, pid, memory_order_relaxed);
}
