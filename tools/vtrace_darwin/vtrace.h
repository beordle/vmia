#ifndef VMIA_VTRACE_DARWIN_H
#define VMIA_VTRACE_DARWIN_H

#include "arch/aarch64/shadow_emit.h"

#include <stddef.h>
#include <stdint.h>

typedef struct {
    int trace_enabled;
    int trace_fd;
    int gdb_port;
    int quiet;
} VtraceOptions;

typedef struct {
    uint64_t main_header;
    uint64_t dyld_entry;
    uint64_t initial_sp;
    uint64_t shared_cache_base;
    uint64_t shared_cache_span;
    uint64_t guest_bsdthread_start;
    uint64_t guest_wqthread_start;
    uint64_t guest_pthread_size;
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
void vtrace_dbt_invalidate(uint64_t start, size_t size);
_Noreturn void vtrace_dbt_run(uint64_t entry_pc, uint64_t initial_sp);

// Passthrough svc #0x80 dispatcher + strace formatter (vtrace_dispatch.c).
void vtrace_handle_darwin_svc(AArch64ThreadState *state, uint64_t pc);

#endif
