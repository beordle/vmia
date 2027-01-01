#ifndef ELF_RUNTIME_CORE_INSTANCE_WORKER_START_H
#define ELF_RUNTIME_CORE_INSTANCE_WORKER_START_H
// What a launcher tells a worker it starts as another host process (refactor/31-cli.md, section
// 4): the part of the RunSpec that is one process's, the same record on every host. A host only
// carries its bytes: macOS in a file (host/darwin/worker_start.h), Windows after the handles of its
// options section (host/win32/worker_options.c). The Linux worker is `vmia` itself and keeps the
// RunSpec it was given; its clean workers start from an exec record (core/task/exec_record.h).
//
// The record is the bytes "VMIAWS1" and a NUL, then pairs of NUL-ended strings, a key and its
// value: `arg`, `env`, `debug` and `publish` once per item, in order; `cwd`, `user`, `trace`,
// `cpu`, `platform`, `insn-policy`, `egress`, `dns` and `remap` at most once; `allow-setuid`, `restore` and
// `ready` with the value "1". A key a worker does not know makes the record not one: launcher and
// worker are one build.
#include "run_spec.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum { WORKER_START_BYTES = 1 << 20 };

typedef struct {
    RunStrings argv;  // empty for a restore
    RunStrings env;   // NAME=VALUE, as run_spec_environment made them
    RunStrings debug; // KEY or KEY=VALUE, which the worker sets (debug_options_set)
    // The ports the instance publishes (-p, core/net/loopback.h), which its first process enters in
    // the instance's loopback table; empty for any other.
    RunStrings publish;
    const char *cwd; // the guest's working directory (-w); NULL: /
    const char *user, *trace, *cpu, *insn_policy, *engine, *egress, *dns; // NULL when not given
    // The guest platform of its program where the worker runs more than one and must know before it
    // starts (macOS's x86_64 slice: linux/arm64), as RunSpec.platform; NULL: the host's.
    const char *platform;
    // A restore's guest mount points taken from the command line whatever the snapshot recorded
    // (run_spec_remap); NULL: none.
    const char *remap;
    // Optional http:// or https:// URL when restoring directly from COS/S3 instead of a local fd.
    const char *restore_url;
    // --gui[=MODE]: NULL when disabled, "" for native host display, "headless" / "headless-once" for offscreen.
    const char *gui;
    // Optional http:// or https:// URL when --root names a remote COS/S3 ELFROOT3 rootfs pack.
    const char *root_url;
    // Multi-process SNAPSHOT_SESSION restore: member index (0 = leader, 1..N-1 = peer), total
    // member count, and the member's recorded guest PID (for remote HTTP/COS restore).
    uint32_t restore_member, restore_member_count, restore_member_pid;
    bool allow_setuid, restore, restore_lazy, saved_clock, standby, pinned_pack, audio, tty, unsafe, boot_darwin;
    int gpu; // RUN_GPU_AUTO / RUN_GPU_ON / RUN_GPU_OFF
    uint16_t tty_cols, tty_rows;
    // The worker says, once, that its program is about to run or its snapshot to resume
    // (`vmia run -d`, core/instance/launch.h), where its host gave it the means to.
    bool ready;
} WorkerStart;

// The settings of the instance `spec` starts that each of its workers has: the debugging switches,
// the trace, the CPU and instruction policy, egress, DNS and --allow-setuid. The rest is the
// caller's: a process's program, environment, directory and identity, the ports, whether it
// restores and says it is ready. *start points into `spec`.
void worker_start_of_instance(const RunSpec *spec, WorkerStart *start);

// The record of `start` into *data (malloc'd; the caller frees it) and *size. 0, -LINUX_E2BIG past
// WORKER_START_BYTES, or -LINUX_ENOMEM.
int worker_start_encode(const WorkerStart *start, char **data, size_t *size);
// The record in `data`: *start points into it, which must outlive *start; its arrays are its own
// (worker_start_free). 0, -LINUX_EINVAL for bytes that are not one (a program is needed unless it
// restores), or -LINUX_ENOMEM.
int worker_start_decode(const char *data, size_t size, WorkerStart *start);
void worker_start_free(WorkerStart *start);

#endif
