#ifndef VMIA_TESTS_AARCH64_ENGINE_REFERENCE_H
#define VMIA_TESTS_AARCH64_ENGINE_REFERENCE_H

#include "engine_host.h"
#include "guest_reference.h"

static _Thread_local uint64_t breakpoint_pc;

static void checkpoint(uint64_t pc) {
    breakpoint_pc = pc;
    longjmp(current->back, 1);
}

// Native execution reports its own faults to the oracle. Translated stores
// still take the engine host's normal write-watch fault path.
static void reference_or_write_fault(int signal, siginfo_t *info, void *context) {
    if (native_running) native_signal(signal, info, context);
    else on_fault(signal, info, context);
}

static void init_engine_reference(void) {
    stop_on_breakpoint = checkpoint;
    init_reference();
    struct sigaction action = {.sa_sigaction = reference_or_write_fault, .sa_flags = SA_SIGINFO | SA_ONSTACK};
    sigemptyset(&action.sa_mask);
    if (sigaction(SIGSEGV, &action, NULL)) unexpected("engine reference signal setup");
}

static Registers run_in_shadow(GuestThread *thread, const uint32_t *entry, const uint32_t *stop) {
    AArch64ThreadState *state = &thread->state;
    memcpy(state->saved_x, initial.x, sizeof(initial.x));
    state->virt_x[0] = initial.x[18];
    state->virt_x[1] = initial.x[26];
    state->virt_x[2] = initial.x[27];
    state->virt_x[3] = initial.x[28];
    state->saved_sp = initial.sp;
    state->saved_nzcv = initial.nzcv;
    state->saved_fpcr = initial.fpcr;
    state->saved_fpsr = initial.fpsr;
    memcpy(state->saved_v, initial.v, sizeof(initial.v));

    breakpoint_pc = 0;
    run_configured(thread, (uintptr_t)entry);
    if (breakpoint_pc != (uintptr_t)stop) {
        fprintf(stderr, "%sExpected checkpoint %+td, reached %+td bytes from entry\n", shadow_case,
                (ptrdiff_t)((uintptr_t)stop - (uintptr_t)entry),
                (ptrdiff_t)(breakpoint_pc - (uintptr_t)entry));
        exit(1);
    }

    Registers out = {.sp = state->saved_sp, .nzcv = state->saved_nzcv,
                     .fpcr = state->saved_fpcr, .fpsr = state->saved_fpsr};
    memcpy(out.x, state->saved_x, sizeof(out.x));
    out.x[18] = state->virt_x[0];
    out.x[26] = state->virt_x[1];
    out.x[27] = state->virt_x[2];
    out.x[28] = state->virt_x[3];
    memcpy(out.v, state->saved_v, sizeof(out.v));
    return out;
}

#endif
