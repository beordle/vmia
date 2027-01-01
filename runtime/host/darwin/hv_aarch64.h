#ifndef ELF_RUNTIME_DARWIN_HV_AARCH64_H
#define ELF_RUNTIME_DARWIN_HV_AARCH64_H

// Apple Hypervisor.framework AArch64 hardware execution backend (parallel to fixed_native.h).
// Runs unmodified AArch64 Linux ELFs natively in EL0 with 16 KiB or 4 KiB Stage-1 pages over
// DarwinGuestSpace, reusing 100% of core/ (syscalls, fs, net, GPU, audio) and interoperable
// with fixed_native (shadow) snapshots for bidirectional live migration.

#include "core/guest.h"
#include "core/task/inprocess.h"
#include "core/util/debug_options.h"
#include "host/darwin/darwin_guest.h"
#include "host/darwin/window_memory.h"

extern const DebugOptionInfo hv_aarch64_debug_options[];
extern const DarwinGuestEngine hv_aarch64_guest_engine;

// Sets the CLI `--engine` preference ("auto", "hv", "shadow", or NULL).
void hv_aarch64_set_engine(const char *engine);

// Returns non-zero if `--engine hv` or `--debug engine=hv` was requested.
int hv_aarch64_selected(void);

// Registers the M:N in-process fork/exec ops for hv_aarch64 (single hv_vm, per-process TTBR0_EL1).
void hv_aarch64_start_inprocess(KernelInprocess *inprocess);

// Runs the first guest program loaded into `space` at `(sp, entry)` on a hardware vCPU.
int hv_aarch64_run(DarwinGuestSpace *space, GuestAddress sp, GuestAddress entry,
                   const char *cpu_name, int diagnostic_fd, int trace, int snapshots);

// Restores a VMIA AArch64 snapshot (from either `hv` or `shadow`) and resumes on a hardware vCPU.
int hv_aarch64_restore(DarwinGuestSpace *space, int diagnostic_fd, int trace, int image, int snapshots,
                       int saved_clock, void (*resumed)(const void *context), const void *context);

#endif
