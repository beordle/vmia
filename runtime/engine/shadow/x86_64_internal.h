#ifndef ELF_RUNTIME_ENGINE_SHADOW_X86_64_INTERNAL_H
#define ELF_RUNTIME_ENGINE_SHADOW_X86_64_INTERNAL_H

// Shared by the parts of the x86-64 shadow engine: x86_64.c (banks, blocks, lookup, linking,
// invalidation, traps) and x86_64_system.c (the system instructions).

#include "x86_64.h"

enum {
    X86_BANK_BYTES = 64u << 20, // one code bank: its code, then its cells
    X86_PAGE_SIZE = 4096,
    // Each bank starts with a stub per trampoline (`jmp [rip]` and its target), and blocks reach
    // the trampolines through them, wherever the host loaded the engine; the lookup table's
    // address follows them, then an empty block header for cells that point to no block yet.
    //
    // Blocks fill the bank upwards from its header; indirect branch cells (shadow_abi.h) fill it
    // downwards from its end. Code is read-execute and cells read-write (X86ShadowHost), so the
    // two are committed apart: at least a commit step of neither lies between them.
    X86_STUB_INDIRECT = 0,
    X86_STUB_DIRECT,
    X86_STUB_SYSCALL,
    X86_STUB_TRAP,
    X86_STUB_LEARN,
    X86_STUB_EXIT,
    X86_STUB_TRAP_EXIT,
    X86_STUB_COUNT,
    X86_STUB_BYTES = 16,
    X86_BANK_TABLE_SLOT = X86_STUB_COUNT * X86_STUB_BYTES,
    X86_BANK_EMPTY_HEADER = X86_BANK_TABLE_SLOT + 8,
    // 0 while one thread runs the process's code, 1 once several may (shadow_emit.h,
    // X86TranslateRequest.shared_cells_slot). Code reads it; the engine changes it.
    X86_BANK_SHARED_CELLS = X86_BANK_EMPTY_HEADER + 8,
    X86_BANK_HEADER_BYTES = X86_BANK_SHARED_CELLS + 16, // blocks start at a 16-byte boundary
    X86_BANK_CELL_GAP = 2 * X86_CODE_COMMIT_STEP,
    // Banks are only ever added (x86_shadow_steer reads them without the lock), but all of them go
    // at once at execve (x86_shadow_reset_all).
    X86_MAX_BANKS = 256,
};

// A shared bank is a bank (x86_64.h, X86SharedBanks), whose header is a bank's.
_Static_assert((size_t)X86_SHARED_BANK_BYTES == (size_t)X86_BANK_BYTES, "a shared bank is a bank");
_Static_assert((size_t)X86_BANK_HEADER_BYTES <= (size_t)X86_SHARED_HEADER_BYTES, "a shared bank's header");

enum { X86_USER32_CS = 0x23, X86_USER_DS = 0x2b, X86_USER_CS = 0x33, X86_TLS_FIRST = 12 };

const X86ShadowHost *x86_shadow_host(void);
int64_t x86_shadow_compat_syscall(X86ThreadState *state);
enum { X86_COMPAT_MAPPING_HISTORY = 32 };
typedef struct { uint64_t start, end; } X86CompatMappingChange;
size_t x86_shadow_compat_mapping_changes(uint64_t *epoch, X86CompatMappingChange *changes);

// The system instructions (x86_64_system.c). x86_shadow_system carries out the one at guest_rip,
// whose trap info is `info` (X86_TRAP_SYSTEM), on the guest registers in `state`, as Linux does for
// a 64-bit process: the state then holds where the guest goes on (state->saved_rip), in its signal
// handler if the instruction raised one. Needs no lock held.
void x86_shadow_system(X86ThreadState *state, uint64_t guest_rip, uint64_t info);
// A synchronous signal of the guest instruction at state->saved_rip: the host delivers it (the
// state then holds the handler's registers), or the process ends of it when the host has no
// safe points.
void x86_shadow_raise(X86ThreadState *state, X86ShadowSignal signal);
// The XSAVE components a thread state keeps (X86ThreadState.xsave_mask).
uint64_t x86_shadow_xsave_mask(void);
// Linux's PKRU for a new process: every protection key but 0 denies access.
enum { X86_INIT_PKRU = 0x55555554 };
// The lookup table's address (shadow_abi.h), from x86_shadow_init on: the no-vector zone probes it
// as translated code does (x86_64_syscall.c).
extern const unsigned char *x86_shadow_lookup_table;

#endif
