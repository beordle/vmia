#ifndef ELF_RUNTIME_WORKER_LINUX_CROSS_ENGINE_H
#define ELF_RUNTIME_WORKER_LINUX_CROSS_ENGINE_H

// The Linux worker's engine for the programs of the ARM architectures that the host's shadow engine
// does not run: AArch64 and ARM ones on x86-64, ARM ones on AArch64 (refactor/58-arm32.md).

#include "core/instance/run_spec.h"
#include "host/linux/engine.h"

extern const LinuxEngine linux_cross_engine;
// Its debugging switches, for a worker whose shadow engine does not list the same (AArch64's).
extern const DebugOptionInfo linux_cross_debug_options[];

// The translations the instance's processes share, kept between runs in the broker's cache. The
// executable's identity, before the sandbox hides it; what an earlier run of `spec` kept, once the
// engine is initialised; and what this one keeps, as the instance's first process ends.
void linux_cross_engine_capture_build(void);
void linux_cross_engine_take(const RunSpec *spec, const char *cache_directory);
void linux_cross_engine_keep(void);

#endif
