#ifndef VMIA_VTRACE_DARWIN_H
#define VMIA_VTRACE_DARWIN_H

#include "arch/aarch64/shadow_emit.h"

#include <stddef.h>
#include <stdint.h>

typedef struct {
    struct KernelRecording *record;
    int trace_enabled;
    int trace_fd;
    int gdb_port;
    int use_hv;
    int quiet;
    const char *session;
    const char *audit_path;
} VtraceOptions;

typedef struct {
    uint64_t main_header;
    int main_arm64e;
    uint64_t dyld_entry;
    uint64_t initial_sp;
    uint64_t shared_cache_base;
    uint64_t shared_cache_span;
    uint64_t guest_bsdthread_start;
    uint64_t guest_wqthread_start;
    uint64_t guest_pthread_size;
    uint32_t guest_tsd_offset;
    uint32_t guest_mach_self_offset;
    VtraceOptions opts;
} VtraceState;

extern VtraceState g_vtrace;

// Mach-O + dyld loader and CoW dyld_shared_cache mapper (vtrace_macho.c).
int vtrace_load_program(const char *path, int argc, char **argv, char **envp,
                        uint64_t *out_entry, uint64_t *out_sp, uint64_t *out_header);
int vtrace_map_shared_cache(uint64_t files_count, uint64_t files_addr,
                            uint64_t mappings_count, uint64_t mappings_addr);

// Standalone ARM64e shadow DBT runtime (vtrace_dbt.c).
int vtrace_dbt_init(int gdb_port);
int vtrace_dbt_start_thread(const uint64_t args[8]);
void vtrace_dbt_invalidate(uint64_t start, size_t size);
_Noreturn void vtrace_dbt_run(uint64_t entry_pc, uint64_t initial_sp);

// Darwin pthread bootstrap, independent of how an engine runs guest instructions.
typedef struct {
    size_t dispatch_stack_size;
    void (*run)(AArch64ThreadState *state, uint64_t pc);
    void (*finish)(void);
    void (*release_stack)(uint64_t address, size_t size);
} VtraceThreadEngine;

int vtrace_pthread_start(const uint64_t args[8], const VtraceThreadEngine *engine);
void vtrace_pthread_finish(const uint64_t args[8]);
int vtrace_pthread_launch(AArch64ThreadState *initial, uint64_t pc, int suspended,
                         const VtraceThreadEngine *engine);
int vtrace_pthread_restart_workqueue(void);
int vtrace_pthread_workqueue_id(uint64_t *id);
int vtrace_dbt_launch_workqueue(AArch64ThreadState *initial);
int vtrace_workqueue_syscall(int64_t number, const uint64_t args[8], uint64_t *result);
uint32_t vtrace_workqueue_features(void);

// Experimental single-process Darwin ABI over the native Apple Silicon HV backend.
void vtrace_hv_track(uint64_t start, size_t size, int executable, int shared);
void vtrace_hv_queue_pac(void *target, uint64_t value, uint64_t modifier, int data_key);
void vtrace_hv_flush_pac(void);
int vtrace_hv_start_thread(const uint64_t args[8]);
_Noreturn void vtrace_hv_run(uint64_t entry_pc, uint64_t initial_sp);

int vtrace_prepare_audit_log(const char *path, char *absolute);
void vtrace_audit_file(int64_t number, const uint64_t args[8], uint64_t result);

// Passthrough svc #0x80 dispatcher + strace formatter (vtrace_dispatch.c).
void vtrace_handle_darwin_svc(AArch64ThreadState *state, uint64_t pc);

#endif
