#ifndef VMIA_DARWIN_TRACE_H
#define VMIA_DARWIN_TRACE_H

#include <stddef.h>
#include <stdint.h>

// Resolves a guest dyld_shared_cache address (given guest cache_base) or raw cache offset
// against the host dyld_shared_cache via _dyld_get_shared_cache_range() + dladdr().
// Formats "ImageName :: symbol + 0xoff" into out. Returns 1 on hit, 0 on miss.
int darwin_trace_symbolize_offset(uint64_t offset, char *out, size_t out_cap);
int darwin_trace_symbolize_addr(uint64_t cache_base, uint64_t addr, char *out, size_t out_cap);

// Native CLI subcommand: `vmia trace-darwin <waitgraph|crashes|sym|screen|hid> ...`
int role_trace_darwin(int argc, char **argv);

#endif
