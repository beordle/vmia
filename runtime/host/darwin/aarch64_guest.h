#ifndef ELF_RUNTIME_DARWIN_AARCH64_GUEST_H
#define ELF_RUNTIME_DARWIN_AARCH64_GUEST_H

// The AArch64 guest processes of a Darwin worker, as both AArch64 workers assemble them (the macOS
// one, worker/darwin_aarch64.c, and the iOS one, worker/ios_aarch64.c): the engine as the kernel
// layer sees it (darwin_guest.h, DarwinGuestEngine, over fixed_native.h), the operations that make
// guest processes in this host process (core/task/inprocess.h; refactor/22-single-process.md,
// section 15), and the first program. A worker chooses what differs: where the instance's service
// is, the memory, the standard streams, whether forks stay in the host process.

#include "darwin_guest.h"
#include "fixed_native.h"

// The engine (darwin_guest_init's), whose execve reports what keeps a program from running on
// `diagnostic_fd` when `trace` is set (aarch64_guest_set_diagnostics).
extern const DarwinGuestEngine aarch64_guest_engine;
void aarch64_guest_set_diagnostics(int diagnostic_fd, int trace);
void aarch64_guest_trace_stderr(const char *data, size_t size);

// From now on, before the root's first program runs (no other guest thread runs yet), a fork makes
// the child in this host process and a vfork child's execve starts its program in a new one
// (darwin_guest_set_inprocess, fixed_native_set_inprocess). `inprocess` stays valid.
void aarch64_guest_start_inprocess(KernelInprocess *inprocess);

// The root's first program, argv[0] through the mount table, loaded into `space`: NULL with the
// initial stack pointer and entry in *sp and *entry, or why it cannot run (in `message`, of
// `capacity` bytes, or a constant). Before any other guest thread runs.
const char *aarch64_guest_first_program(DarwinGuestSpace *space, size_t argc, char *const argv[], size_t envc,
                                        char *const envp[], GuestAddress *sp, GuestAddress *entry, char *message,
                                        size_t capacity);

#endif
