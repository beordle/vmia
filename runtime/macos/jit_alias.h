#ifndef ELF_RUNTIME_MACOS_JIT_ALIAS_H
#define ELF_RUNTIME_MACOS_JIT_ALIAS_H

#include <stddef.h>
#include <stdint.h>

enum { JIT_GUEST_PAGE_SIZE = 4096, JIT_HOST_PAGE_SIZE = 16384 };

typedef struct JitAliasCache JitAliasCache;
typedef size_t (*JitEmit)(const void *source, void *output, size_t capacity);

typedef struct {
    unsigned char *writable;
    const unsigned char *executable;
} JitAliasViews;

typedef struct {
    uint64_t generation;
    uint64_t published_generation;
    uint64_t publications;
    uint64_t write_faults;
} JitAliasPageStats;

JitAliasCache *jit_alias_create(JitEmit emit);
void jit_alias_destroy(JitAliasCache *cache);
JitAliasViews jit_alias_views(const JitAliasCache *cache);
int jit_alias_store(JitAliasCache *cache, const void *guest_address, uint32_t word);
int jit_alias_call(JitAliasCache *cache, const void *guest_pc, int *result);
JitAliasPageStats jit_alias_page_stats(JitAliasCache *cache, size_t page_offset);

// Call only from the probe's synchronous SIGBUS/SIGSEGV handler.
void jit_alias_handle_fault(const void *address);

#endif
