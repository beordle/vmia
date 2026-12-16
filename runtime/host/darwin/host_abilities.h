#ifndef ELF_RUNTIME_DARWIN_HOST_ABILITIES_H
#define ELF_RUNTIME_DARWIN_HOST_ABILITIES_H

// What a Darwin host lets a worker do, decided at run time (refactor/06-hosts.md, section 6.4): the
// one Darwin host (host/darwin/) serves macOS and iOS, and what differs between them is what the
// host can do, not which platform it is. The macOS worker is a process of its own that a launcher
// started: it may create host processes and generate code. The iOS worker is a library in an app:
// it may do neither, and its instance ends without ending the app's process.
//
// Every path that creates a host process (a host fork, a supervisor, a worker spawn) or writes
// code to run asks darwin_host_abilities first; nothing tests the platform with #if. The one
// compile-time conditional is for an interface the iOS SDK does not declare at all
// (darwin_jit_write_protect).

#include <stdbool.h>
#include <stdint.h>
#include <sys/types.h>

typedef struct {
    // The worker may create host processes: a host fork for a guest fork (the guest's fork without
    // a guest window, a vfork child's execve), and the instance has a supervisor of its own
    // (host/darwin/instance.c). Without it every guest process runs in this host process
    // (core/task/inprocess.h), and the instance's service is a thread of it
    // (host/darwin/instance_service.h).
    bool create_processes;
    // The worker may map memory it writes and then runs (MAP_JIT): the shadow engine's code banks
    // (AArch64ShadowHost.allocate_code). Without it the engine has no code to allocate: the
    // threaded tier (refactor/32-no-jit.md) runs the guest, once it is built.
    bool generate_code;
    // The worker's host process is its instance's: it ends when the instance's first guest process
    // does (_exit). Without it the worker is a library in a process of someone else's, which
    // darwin_host_end tells instead.
    bool owns_process;
} DarwinHostAbilities;

// The abilities from now on; the worker states them once, before darwin_guest_init. Until it
// does, they are a macOS worker's, with code generation as probed (darwin_host_probe_code).
void darwin_host_set_abilities(const DarwinHostAbilities *abilities);
const DarwinHostAbilities *darwin_host_abilities(void);

// Whether this process may map and write code (an anonymous MAP_JIT mapping succeeds): the hardened
// runtime's allow-jit entitlement on macOS; never on iOS outside a debugger. Probed once.
bool darwin_host_probe_code(void);

// Whether this host CPU executes Apple Silicon AMX instructions natively without SIGILL.
// Probed once via a temporary SIGILL handler so non-Apple or virtualized CPUs fall back cleanly
// to the portable pure-C AMX emulator.
bool darwin_host_probe_amx(void);

// The instance's first guest process ended with `status` (_exit's), or the instance cannot go on:
// _exit where the worker owns its host process; otherwise the end hook (darwin_host_set_end) is
// told, and the calling thread waits for ever. The other guest threads go on until their own
// ends: a second instance in the same host process is not supported yet.
_Noreturn void darwin_host_end(int status);
void darwin_host_set_end(void (*end)(void *context, int status), void *context);
// Optional best-effort cleanup (e.g. flushing translation cache) invoked right before _exit.
void darwin_host_set_cleanup(void (*cleanup)(void));

// Makes the calling thread's MAP_JIT memory writable (0) or executable (1): Apple silicon's
// per-thread W^X switch. Absent from the iOS SDK, and never needed there: an iOS worker has no
// code memory (generate_code is false).
void darwin_jit_write_protect(int executable);

// Reads CPU times (in nanoseconds) for a host child process via libproc on macOS; returns ENOSYS
// on iOS (which never creates host child processes and has no <libproc.h>).
int darwin_host_child_cpu_times(pid_t child, int include_children, uint64_t *user_ns, uint64_t *system_ns);

#endif
