// Runs of free chunks (host/nommu/chunk_runs.h): what is taken is whole chunks nobody else has, and
// what was put back is one run again, whichever the order.
#include "host/nommu/chunk_runs.c" // NOLINT(bugprone-suspicious-include): its static functions are tested

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#undef NDEBUG
#include <assert.h>

enum { SHIFT = 12, CHUNKS = 256, CHUNK = 1 << SHIFT, HELD = 64 };

int main(void) {
    unsigned char *memory = aligned_alloc(CHUNK, (size_t)CHUNKS * CHUNK);
    assert(memory);
    ChunkRuns runs = {.shift = SHIFT};
    assert(!chunk_runs_take(&runs, 1));
    chunk_runs_put(&runs, (uintptr_t)memory, CHUNKS);
    struct { uintptr_t at; size_t count; } held[HELD] = {{0}};
    size_t out = 0;
    unsigned char owner[CHUNKS] = {0};
    srand(1);
    for (int step = 0; step < 200000; ++step) {
        unsigned i = (unsigned)rand() % HELD;
        if (held[i].at) {
            size_t first = (held[i].at - (uintptr_t)memory) >> SHIFT;
            for (size_t c = first; c < first + held[i].count; ++c) {
                assert(owner[c] == i + 1 && memory[c * CHUNK] == i + 1 && memory[c * CHUNK + CHUNK - 1] == i + 1);
                owner[c] = 0;
            }
            chunk_runs_put(&runs, held[i].at, held[i].count);
            out -= held[i].count, held[i].at = 0;
            continue;
        }
        size_t count = 1 + (size_t)rand() % 12, longest = 0, run = 0;
        for (size_t c = 0; c < CHUNKS; ++c) run = owner[c] ? 0 : run + 1, longest = run > longest ? run : longest;
        uintptr_t at = chunk_runs_take(&runs, count);
        assert(!!at == (longest >= count)); // chunks free in a row are one run
        if (!at) continue;
        assert(!(at & (CHUNK - 1)) && at >= (uintptr_t)memory && at + count * CHUNK <= (uintptr_t)memory + (size_t)CHUNKS * CHUNK);
        size_t first = (at - (uintptr_t)memory) >> SHIFT;
        for (size_t c = first; c < first + count; ++c) assert(!owner[c]), owner[c] = (unsigned char)(i + 1);
        memset((void *)at, (int)(i + 1), count * CHUNK);
        held[i].at = at, held[i].count = count, out += count;
    }
    for (unsigned i = 0; i < HELD; ++i)
        if (held[i].at) chunk_runs_put(&runs, held[i].at, held[i].count), out -= held[i].count;
    assert(!out && chunk_runs_take(&runs, CHUNKS) == (uintptr_t)memory && !chunk_runs_take(&runs, 1));
    free(memory);
    puts("chunk runs: ok");
    return 0;
}
