#ifndef ELF_RUNTIME_MACOS_SYSCALL_ENTRY_H
#define ELF_RUNTIME_MACOS_SYSCALL_ENTRY_H

#define SYSCALL_ENTRY_SIZE 48
#define SYSCALL_ENTRY_TRAP 20
#define SYSCALL_ENTRY_SLOW_BRANCH 24
#define SYSCALL_ENTRY_FAST_BRANCH 32
#define SYSCALL_ENTRY_LITERAL 40
#define SYSCALL_TRAP_IMMEDIATE 0x712

#ifndef __ASSEMBLER__
#include "../core/guest.h"

enum { LINUX_SVC = 0xd4000001, SYSCALL_TRAP = 0xd4200000 | (SYSCALL_TRAP_IMMEDIATE << 5) };

typedef struct {
    unsigned char *base;
    size_t capacity, used;
} SyscallEntries;

size_t syscall_entry_bytes(const unsigned char *image, const ElfImage *plan);
uint32_t syscall_entry_rewrite(SyscallEntries *entries, uint32_t previous, uintptr_t pc);
int syscall_entry_is_trap(const SyscallEntries *entries, uintptr_t pc);
void syscall_entry_set_pid(unsigned pid);
#endif

#endif
