#ifndef ELF_RUNTIME_ENGINE_SHADOW_GDB_RSP_H
#define ELF_RUNTIME_ENGINE_SHADOW_GDB_RSP_H

#include "core/guest.h"
#include "engine/shadow/switches.h"

#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>

struct KernelTask;
struct KernelProcess;

// What the session asks of the engine that serves it, each with the engine as its argument.
typedef struct GdbRspEngineOps {
    // Drops the engine's translations of [start, start + size), with the engine's lock held.
    void (*invalidate_locked)(void *engine, uint64_t start, size_t size);
    // For an engine whose threads stop for the debugger holding its lock (AArch64's): lets go of
    // it while the other threads are stopped and let go on, since they may need it to reach the
    // point where they stop, and takes it back. NULL for an engine that holds none there.
    void (*unlock)(void *engine);
    void (*lock)(void *engine);
} GdbRspEngineOps;

// The debugger's forced access to guest memory: reading a guarded page (PROT_NONE) the guest may
// not, and writing a read-only one (its code, KUSER_SHARED_DATA) through the copy that takes the
// access and puts the protection back. This is a host capability — ptrace's FOLL_FORCE path,
// core/task/remote.h — so the engine, and the engine unit tests that run no debugger, leave it
// unset (reads and writes of such pages then fail); a build with a host registers it from
// gdb_rsp_remote.c. `space` is 0 (the process's own), `force` is 1. Returns the bytes done, or a
// negative Linux errno. Signatures match kernel_remote_read / kernel_remote_write.
typedef int64_t (*GdbRspRemoteRead)(struct KernelTask *task, int32_t pid, uint32_t space, uint64_t address,
                                    void *buffer, size_t size, int force);
typedef int64_t (*GdbRspRemoteWrite)(struct KernelTask *task, int32_t pid, uint32_t space, uint64_t address,
                                     const void *buffer, size_t size, int force);
void gdb_rsp_set_remote_access(GdbRspRemoteRead read, GdbRspRemoteWrite write);

typedef struct GdbRspArchOps {
    const char *target_xml;
    const char *host_info;
    void (*format_process_info)(char *out, size_t cap, int32_t tid);
    void (*format_register_info)(unsigned regno, char *out, size_t cap);
    size_t (*read_all_regs)(void *ctx, char *hex_out, size_t cap);
    int (*write_all_regs)(void *ctx, const char *hex_in);
    int (*read_reg)(void *ctx, unsigned regno, char *hex_out, size_t cap);
    int (*write_reg)(void *ctx, unsigned regno, const char *hex_in);
    uint64_t (*get_pc)(void *ctx);
} GdbRspArchOps;

// The server's debugging switch, gdb=PORT, is gdb_rsp_debug_options (switches.h).

// The port of `--debug gdb=PORT`: 0 when the switch is not set, -1 when PORT is not a port.
int gdb_rsp_port(void);

// Little-endian hex helpers for GdbRspArchOps implementations.
void gdb_rsp_encode_le64(char *out, uint64_t v);
void gdb_rsp_encode_le32(char *out, uint32_t v);
int gdb_rsp_decode_le64(const char *hex, uint64_t *out);
int gdb_rsp_decode_le32(const char *hex, uint32_t *out);

// Starts listening on 127.0.0.1:port when port > 0. Returns 0 on success, -1 on error.
int gdb_rsp_init(int port, const GuestMemory *memory, const GdbRspArchOps *arch, const GdbRspEngineOps *ops,
                 void *engine, uint64_t page_size, int diagnostic_fd);

// The engine whose translations invalidate_locked drops from now on: the one whose thread `task`
// stops or enters translated code (an execve gives the guest process a new one), when `task` is
// of the session's process (gdb_rsp_stop_context); another process's engine, which may end
// before the session's, never is.
void gdb_rsp_set_engine(void *engine, const struct KernelTask *task);

// Non-zero when a vdebug RSP session is enabled (--debug gdb=PORT). Data, read inline: the
// x86-64 engine's no-vector zone asks it (x86_64_syscall.c), and the zone calls nothing it does
// not own (core/no_vector.h, tools/no_vector_symbols.txt).
extern _Atomic int gdb_rsp_enabled;
static inline int gdb_rsp_active(void) {
    return atomic_load_explicit(&gdb_rsp_enabled, memory_order_acquire);
}

// Non-zero while some thread executes a single step (the debugger's `s`, or a step over a
// breakpoint): what an engine translates may be for it (gdb_rsp_translate_params).
int gdb_rsp_step_active(void);

// Non-zero when the session needs the engine's slow, re-enter-every-block mode: a software
// breakpoint is set, or a single step is armed. An attached but idle session (no breakpoint, not
// stepping) returns 0, and the engine keeps its fast paths (block linking, the native fast return):
// a fault still stops the guest through the host signal path, so a session that only waits for a
// fault runs at full speed. The x86-64 engine gates its fast paths on this, not on gdb_rsp_active.
int gdb_rsp_slow_needed(void);
// Non-zero while `task` is the thread that steps (the session's step belongs to one thread; NULL
// is the only thread of an engine without tasks).
int gdb_rsp_stepping(const struct KernelTask *task);

// Non-zero if a software breakpoint is set at `addr`.
int gdb_rsp_has_breakpoint(uint64_t addr);

// Returns the active software breakpoint array.
void gdb_rsp_breakpoints(const uint64_t **breakpoints, size_t *breakpoint_count);

// Populates breakpoint and single-step fields for translating an AArch64 guest page `unit`.
void gdb_rsp_translate_params(uint64_t unit, const uint64_t **breakpoints, size_t *breakpoint_count,
                              int *single_step, uint64_t *single_step_pc);

// The thread that stops or steps is `task` (its process's KernelTask; NULL for an engine without
// tasks, such as the engine tests and runtime/tools/vtrace_darwin, whose one thread is thread 1). A thread
// of another guest process than the session's (the first that stopped; a fork in a guest window
// makes the child in the same host process) neither stops nor steps.

// Called before entering translated code. Handles single-step completion and breakpoint step-over
// for the thread that steps. Returns non-zero if the caller should reload registers from `ctx`
// (e.g. debugger modified state).
int gdb_rsp_before_enter_context(void *ctx, uint64_t *pc, struct KernelTask *task);

// Transitions STEP_ARMED -> STEP_EXECUTED once the single-step translation is ready to run, when
// `task` is the thread that steps.
void gdb_rsp_after_enter_locked(struct KernelTask *task);

// Enters the RSP stop loop for an initial stop, breakpoint, single-step, or fatal signal of
// `task`, whose registers are `ctx` (a GuestContext). Updates *pc on resume. All-stop: the
// process's other threads are stopped first (kernel_debug_stop_others) and go on when this one
// does; the debugger sees each, with its registers. A breakpoint stop whose breakpoint the
// debugger removed while this thread waited for another's stop is no stop.
void gdb_rsp_stop_context(void *ctx, uint64_t *pc, int signal_num, int is_swbreak, struct KernelTask *task);

// The guest process `process` ends with Linux's wait status `status` ((code << 8) for an exit,
// the signal for a death by one): when it is the session's, the debugger is told (W or X) and the
// connection closed. NULL: the host process's only guest process. Each worker calls it where its
// process ends.
void gdb_rsp_on_exit(const struct KernelProcess *process, int status);

// In the child of a fork, before it runs guest code: by default the session is the parent's, as a
// debugger that does not follow forks sees it. Lets go of the copies of the parent's socket, and
// from then on gdb_rsp_port() is 0 in this process, its execve's engines too. With --debug
// gdb-follow-fork the child instead serves a session of its own on a fresh 127.0.0.1 port, which it
// prints, and returns non-zero so the caller arms the child's entry stop (the x86-64 engine does;
// aarch64 and Windows re-serve but do not force that stop yet). Returns 0 when it detached. The
// engine's host-fork hook calls it (x86_shadow_thread_alone), and a worker that starts a fork child
// in a host process of its own (Windows).
int gdb_rsp_fork_child(void);

// Async-signal-safe: records a fatal guest signal so the safe-point trampoline stops in RSP.
void gdb_rsp_arm_fault(int linux_sig);
int gdb_rsp_take_fault(void);

#endif
