#ifndef ELF_RUNTIME_WORKER_DARWIN_CROSS_ENGINE_H
#define ELF_RUNTIME_WORKER_DARWIN_CROSS_ENGINE_H

// The ARM architectures' programs through the IR on a Darwin host (cross_elf.h; refactor/58-aarch32.md,
// section 8), for what the host's own engine does not run. One engine for macOS and iOS and for both
// host architectures: the IR's JIT where the host generates code (host_abilities.h), its interpreter
// where it does not.
//
// - An AArch64 worker (macOS arm64, iOS) runs AArch64 programs in its shadow engine, and a process that
//   starts an ARM one goes on here for good (fixed_native.h, FixedNativeSuccessor): it may start AArch64
//   programs again, which run here too.
// - The x86_64 slice runs an instance whose first program is of an ARM architecture here from its start.
//
// A process here is in a space of independent pages (window_memory.h), checked by the engine at each
// access; every guest process it makes is in this host process (core/task/inprocess.h).

#include "host/darwin/darwin_guest.h"

// For an AArch64 worker's fixed_native_set_successor.
#if defined(__aarch64__)
#include "host/darwin/fixed_native.h"
extern const FixedNativeSuccessor darwin_cross_successor;
#endif

// For a worker that runs nothing else: the engine (darwin_guest_init's), whose space is one of
// independent pages; the CPU the guest sees, a named baseline or NULL for the default (NULL, or why
// not); the first program, once the guest's files are there; and its run, which returns only when the
// engine cannot start (an exit status).
extern const DarwinGuestEngine darwin_cross_guest_engine;
const char *darwin_cross_choose_cpu(const char *name);
const char *darwin_cross_first_program(DarwinGuestSpace *space, size_t argc, char *const argv[], size_t envc,
                                       char *const envp[], GuestAddress *sp, GuestAddress *entry);
int darwin_cross_run(GuestAddress sp, GuestAddress entry);

#endif
