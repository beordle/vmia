#ifndef ELF_RUNTIME_ENGINE_SHADOW_GDB_RSP_H
#define ELF_RUNTIME_ENGINE_SHADOW_GDB_RSP_H

#include "core/guest.h"
#include "core/util/debug_options.h"

#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>

// Drops the engine's translations of [start, start + size), with the engine's lock held.
typedef void (*GdbRspInvalidateFn)(void *engine, uint64_t start, size_t size);

typedef struct {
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

// The server's debugging switch (core/util/debug_options.h), which a worker whose engine starts the
// server lists: gdb=PORT.
extern const DebugOptionInfo gdb_rsp_debug_options[];

// The port of `--debug gdb=PORT`: 0 when the switch is not set, -1 when PORT is not a port.
int gdb_rsp_port(void);
// The same for the text of a setting: macOS's launcher passes ELFRUN_GDB until it takes a RunSpec
// (refactor/31-cli.md, section 3).
int gdb_rsp_parse_port(const char *text);

// Little-endian hex helpers for GdbRspArchOps implementations.
void gdb_rsp_encode_le64(char *out, uint64_t v);
void gdb_rsp_encode_le32(char *out, uint32_t v);
int gdb_rsp_decode_le64(const char *hex, uint64_t *out);
int gdb_rsp_decode_le32(const char *hex, uint32_t *out);

// Starts listening on 127.0.0.1:port when port > 0. Returns 0 on success, -1 on error.
int gdb_rsp_init(int port, const GuestMemory *memory, const GdbRspArchOps *arch,
                 GdbRspInvalidateFn invalidate_locked, void *engine, uint64_t page_size, int diagnostic_fd);

// The engine whose translations invalidate_locked drops from now on: the one that stops or enters
// translated code (an execve gives the guest process a new one).
void gdb_rsp_set_engine(void *engine);

// Non-zero when a vdebug RSP session is enabled (--debug gdb=PORT). Data, read inline: the
// x86-64 engine's no-vector zone asks it (x86_64_syscall.c), and the zone calls nothing it does
// not own (core/no_vector.h, tools/no_vector_symbols.txt).
extern _Atomic int gdb_rsp_enabled;
static inline int gdb_rsp_active(void) {
    return atomic_load_explicit(&gdb_rsp_enabled, memory_order_acquire);
}

// Non-zero while executing a single-step (either user `s` or stepping over a breakpoint).
int gdb_rsp_step_active(void);

// Non-zero if a software breakpoint is set at `addr`.
int gdb_rsp_has_breakpoint(uint64_t addr);

// Returns the active software breakpoint array.
void gdb_rsp_breakpoints(const uint64_t **breakpoints, size_t *breakpoint_count);

// Populates breakpoint and single-step fields for translating an AArch64 guest page `unit`.
void gdb_rsp_translate_params(uint64_t unit, const uint64_t **breakpoints, size_t *breakpoint_count,
                              int *single_step, uint64_t *single_step_pc);

// Called before entering translated code. Handles single-step completion and breakpoint step-over.
// Returns non-zero if the caller should reload registers from `ctx` (e.g. debugger modified state).
int gdb_rsp_before_enter_context(void *ctx, uint64_t *pc, int32_t tid);

// Transitions STEP_ARMED -> STEP_EXECUTED once the single-step translation is ready to run.
void gdb_rsp_after_enter_locked(void);

// Enters the RSP stop loop for an initial stop, breakpoint, single-step, or fatal signal.
// Updates *pc on resume.
void gdb_rsp_stop_context(void *ctx, uint64_t *pc, int signal_num, int is_swbreak, int32_t tid);

// The guest process ends with Linux's wait status `status` ((code << 8) for an exit, the signal
// for a death by one): the debugger is told (W or X) and the connection closed. Each worker calls
// it where its process ends.
void gdb_rsp_on_exit(int status);

// In the child of a fork, before it runs guest code: the session is the parent's, as a debugger
// that does not follow forks sees it. Lets go of the copies of the parent's socket, and from then
// on gdb_rsp_port() is 0 in this process, its execve's engines too. The engine's host-fork hook
// calls it (x86_shadow_thread_alone), and a worker that starts a fork child in a host process of
// its own (Windows).
void gdb_rsp_fork_child(void);

// Async-signal-safe: records a fatal guest signal so the safe-point trampoline stops in RSP.
void gdb_rsp_arm_fault(int linux_sig);
int gdb_rsp_take_fault(void);

#endif
