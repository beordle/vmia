#pragma once
// macOS's vmia is one universal (fat) Mach-O executable with an arm64 and an x86_64 slice
// (tools/build_macos_cross.sh, tools/macho_fat.py; refactor/06-hosts.md section 6.4.7). Which slice
// a new process of it runs is the kernel's choice unless the spawn says: the native one, but under
// Rosetta the x86_64 one by the parent's affinity. What vmia starts of its own executable says
// which, so that nothing rests on that rule: a worker or viewer is the slice of the process that
// starts it (DARWIN_SLICE_SELF), and the arm64 slice hands an x86-64 guest to the x86_64 one.

#include <errno.h>
#include <mach/machine.h>
#include <spawn.h>
#include <stddef.h>

#if defined(__x86_64__)
#define DARWIN_SLICE_SELF CPU_TYPE_X86_64
#else
#define DARWIN_SLICE_SELF CPU_TYPE_ARM64
#endif

// The spawn `attributes` describe runs the slice for `cpu` of a universal executable, and fails
// (EBADARCH) where macOS cannot run it, rather than run another. 0, or an errno.
static inline int darwin_spawn_slice(posix_spawnattr_t *attributes, cpu_type_t cpu) {
    size_t set = 0;
    int error = posix_spawnattr_setbinpref_np(attributes, 1, &cpu, &set);
    return error ? error : set == 1 ? 0 : EINVAL;
}
