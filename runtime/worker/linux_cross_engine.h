#ifndef ELF_RUNTIME_WORKER_LINUX_CROSS_ENGINE_H
#define ELF_RUNTIME_WORKER_LINUX_CROSS_ENGINE_H

// The Linux worker's engine for the programs of the ARM architectures that the host's shadow engine
// does not run: AArch64 and ARM ones on x86-64, ARM ones on AArch64 (refactor/58-aarch32.md).

#include "core/instance/run_spec.h"
#include "personality/darwin/syscall.h"
#include "host/linux/engine.h"
#include "worker/cross_elf.h"

extern const LinuxEngine linux_cross_engine;
// Its debugging switches, for a worker whose shadow engine does not list the same (AArch64's).
extern const DebugOptionInfo linux_cross_debug_options[];

// The translations the instance's processes share, kept between runs in the broker's cache. The
// executable's identity, before the sandbox hides it; the instance's file of them, which the first
// process to start the engine attaches and which that process keeps, with the ones made since, as
// the instance ends (not for a restored instance, whose memory may need the pool's addresses).
void linux_cross_engine_capture_build(void);
void linux_cross_engine_name(const RunSpec *spec, const char *cache_directory);
// The instance's first program is Darwin's: before the engine starts, it names the file the root's
// Darwin programs share instead, for nearly all they run is one mapping, the dyld shared cache.
void linux_cross_engine_name_darwin(void);
void linux_cross_engine_keep(void);
// What this process's threads counted (--debug shadow-stats, ir-jit-exits), as it ends.
void linux_cross_engine_dump_counts(void);
// A new thread of a Darwin program, which linux_cross_engine.clone made, begins as `start` has it.
void linux_cross_engine_darwin_start(LinuxGuestThread *thread, const DarwinThreadStart *start);

// The engine's executor alone, for AArch64 code on the threads of a process that is another engine's
// (refactor/60-native-bridge.md): the instance's shared pool, whose savers' lock is a word of
// `processes`; an address space's part, of whose changes its owner has it told (cross_exec_hooks,
// whose backend is its CrossSpace); and a thread's, a cross_guest_aarch64 one.
typedef struct LinuxCrossSpace LinuxCrossSpace;
typedef struct LinuxCrossThread LinuxCrossThread;
void linux_cross_executor_init(struct KernelProcessTable *processes);
LinuxCrossSpace *linux_cross_space_new(LinuxAddressSpace *space); // NULL without memory
void linux_cross_space_free(LinuxCrossSpace *space);
CrossSpace *linux_cross_space_shared(LinuxCrossSpace *space);
LinuxCrossThread *linux_cross_thread_new(LinuxCrossSpace *space, const GuestCpuModel *cpu); // NULL without memory
void linux_cross_thread_free(LinuxCrossThread *thread);
CrossThread *linux_cross_thread_core(LinuxCrossThread *thread);
void linux_cross_thread_ran(LinuxCrossThread *thread); // after a slice: its counters, when they are asked for

#endif
