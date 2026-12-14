#ifndef VMIA_HOST_POSIX_PROGRAM_MACHINE_H
#define VMIA_HOST_POSIX_PROGRAM_MACHINE_H
// The guest machine of the first program an instance would run, read before the instance starts:
// what a launcher that is also a vmia of another architecture chooses which one runs it by (macOS's
// universal vmia, whose arm64 slice hands an x86-64 guest to its x86_64 slice: host/darwin/launch.c;
// refactor/06-hosts.md section 6.4.7).
//
// The program is found as the guest's first one is, by core's own lookup (kernel_exec_search): a
// name without "/" in the guest's PATH, links followed inside the root, a "#!" script's
// interpreter. The root here is the one --root names, a host directory or a local rootfs pack,
// read-only, with the -v directories at their places and -w as the working directory; an upper
// layer (--upper) is looked in first, without the overlay's whiteouts. Nothing is written.

#include "core/guest.h"
#include "core/instance/run_spec.h"

// The machine of spec->argv[0] with the environment `env` (as run_spec_environment made it), into
// *machine. 0; or a negative Linux errno: not found this way (no argv, a pack at a URL, ...), or not
// an ELF a guest can be (-LINUX_ENOEXEC). Either way the caller's own worker then runs it and says.
int posix_program_machine(const RunSpec *spec, const RunStrings *env, GuestMachine *machine);

#endif
