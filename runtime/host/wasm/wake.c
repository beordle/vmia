// Waking a process of the instance on the WebAssembly host (core/event/wake.h). Every guest process
// is in this module, and one wasm thread runs them all (M:1): a ring of a doorbell is the word
// changing, which the scheduler's watch of it sees between two slices (kernel_wake_use_sched). No
// thread sleeps on the word, so there is nobody to wake and no relay thread to start.

#include "core/event/wake.h"

static void wake_word(void *context, int64_t host, _Atomic uint32_t *word) {
    (void)context, (void)host, (void)word;
}

static const KernelWakeHost wasm_wake = {.wake = wake_word};

const KernelWakeHost *kernel_wake_host(void) { return &wasm_wake; }
