#include "core/no_vector.h" // first: this file is in the no-vector zone

// The engine's system calls, which come from the syscall trampoline (arch/x86_64/shadow_entry.S)
// with the guest's vector registers live and the thread still running: as far as the engine's
// reuse of code space can tell (x86_64.c, continue_unlocked), the thread has not left translated
// code. A call core/ answers in the zone (core/syscall_fast.h) goes back the way translated code's
// indirect branches go, through the lookup table, without saving or loading any vector
// register; any other way leaves the zone first (leave_zone) and then is the one every call took
// before: the host's handler (x86_shadow_host_syscall) and the engine's lookup.

#include "x86_64_internal.h"
#include "gdb_rsp.h"
#include "core/syscall_fast.h"

// The translation of the block at guest RIP `rip` the lookup table of the thread's engine has, or 0:
// as translated code probes it (shadow_emit.c, emit_indirect_jump). While the thread is running,
// the engine does not reuse the code of the epoch it runs (wait_for_threads_locked), so what the
// table holds now stays.
static uintptr_t lookup(const X86ThreadState *state, uint64_t rip) {
    const unsigned char *table = state->engine->table;
    const uintptr_t *entries = (const uintptr_t *)(table + X86_TABLE_ENTRIES);
    for (unsigned way = 0; way < X86_TABLE_WAYS; ++way) {
        uintptr_t entry = __atomic_load_n(&entries[x86_table_slot(rip, way)], __ATOMIC_ACQUIRE);
        const uint64_t *header = (const uint64_t *)((uintptr_t)table + entry); // wraps (table_entry)
        if (entry && __atomic_load_n(header, __ATOMIC_ACQUIRE) == x86_table_key(rip))
            return (uintptr_t)header + X86_BLOCK_HEADER_BYTES;
    }
    return 0;
}

// The thread leaves translated code (as the other trampolines do) and the zone: from here on, its
// vector registers are in its state, and any code may run.
static void leave_zone(X86ThreadState *state) {
    __atomic_store_n(&state->running, 0, __ATOMIC_RELAXED);
    x86_64_shadow_save_vector(state);
}

uintptr_t x86_64_shadow_handle_syscall(X86ThreadState *state, uint64_t next_rip) {
    int64_t value;
    // A guest that single-steps: R11 has its TF, as SYSCALL saves RFLAGS, and the instruction has no
    // trap after it (Linux's SYSRET or IRET brings TF back, which traps after the next one).
    if (state->guest_tf) {
        state->saved_r11 |= 0x100;
        state->step_pending = 0;
    }
    // Its AC, which the engine keeps (X86ThreadState.guest_ac), is in R11 as well.
    if (state->guest_ac) state->saved_r11 |= 0x40000;
    if (state->task && kernel_syscall_fast(state->task, GUEST_X86_64, state->saved_rax, &value)) {
        state->saved_rax = (uint64_t)value;
        state->saved_rip = next_rip;
        // Compatibility-mode code is found by the engine's lookup alone (x86_64.c, continue_learning).
        uintptr_t pc = state->segment_selectors[1] != X86_USER32_CS && !state->guest_tf && !state->guest_ac && !gdb_rsp_active()
                           ? lookup(state, next_rip)
                           : 0;
        if (pc) return pc;
        leave_zone(state);
        return x86_shadow_continue(state);
    }
    leave_zone(state);
    return x86_shadow_host_syscall(state, next_rip);
}

NO_VECTOR_END
