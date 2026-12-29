#include "host/nommu/chunk_runs.h"

#include <assert.h>

struct ChunkRun {
    ChunkRun *next;
    size_t count;
};

static uintptr_t end_of(const ChunkRuns *runs, const ChunkRun *run) {
    return (uintptr_t)run + ((uintptr_t)run->count << runs->shift);
}

uintptr_t chunk_runs_take(ChunkRuns *runs, size_t count) {
    ChunkRun **best = NULL;
    for (ChunkRun **at = &runs->first; count && *at; at = &(*at)->next)
        if ((*at)->count >= count && (!best || (*at)->count < (*best)->count)) best = at;
    if (!best) return 0;
    ChunkRun *run = *best;
    if (run->count > count) { // its end, so that its record stays where it is
        run->count -= count;
        return end_of(runs, run);
    }
    *best = run->next;
    return (uintptr_t)run;
}

void chunk_runs_put(ChunkRuns *runs, uintptr_t at, size_t count) {
    assert(at && !(at & (((uintptr_t)1 << runs->shift) - 1)));
    if (!count) return;
    ChunkRun *before = NULL, *after = runs->first;
    while (after && (uintptr_t)after < at) before = after, after = after->next;
    assert(!before || end_of(runs, before) <= at);
    ChunkRun *run = (ChunkRun *)at;
    *run = (ChunkRun){.next = after, .count = count};
    if (after && end_of(runs, run) == (uintptr_t)after) run->next = after->next, run->count += after->count;
    if (!before) {
        runs->first = run;
    } else if (end_of(runs, before) == at) {
        before->next = run->next, before->count += run->count;
    } else {
        before->next = run;
    }
}
