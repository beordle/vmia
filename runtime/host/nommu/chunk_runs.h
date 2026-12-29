#ifndef ELF_RUNTIME_HOST_NOMMU_CHUNK_RUNS_H
#define ELF_RUNTIME_HOST_NOMMU_CHUNK_RUNS_H

// Runs of whole chunks of a host's memory that are free: where the bytes of memory objects
// (memory_object.h) come from and go back to on a host whose memory only grows (WebAssembly). Runs
// that touch become one, so that objects of any size can use what others left, and nothing is spent
// on aligning them: a run is whole chunks. A run's record lies in its own first bytes. No lock of its
// own: the host's (host/wasm/memory.c, pool_lock).

#include <stddef.h>
#include <stdint.h>

typedef struct ChunkRun ChunkRun;

typedef struct {
    unsigned shift;  // a chunk is 2^shift bytes, and so aligned
    ChunkRun *first; // in order of their addresses
} ChunkRuns;

// `count` chunks in a row, from the smallest run that has them; 0 when none has. What is in them is
// what was left there.
uintptr_t chunk_runs_take(ChunkRuns *runs, size_t count);
// The `count` chunks at `at` are free.
void chunk_runs_put(ChunkRuns *runs, uintptr_t at, size_t count);

#endif
