#include "core/util/cache_budget.h"

uint64_t cache_budget_bytes(uint64_t fixed, uint64_t files_bytes, uint64_t free_bytes) {
    if (fixed) return fixed;
    // The room the cache could have is what it holds and what is free: counting only what is free
    // would shrink the budget as the cache fills.
    uint64_t room = files_bytes + free_bytes < files_bytes ? UINT64_MAX : files_bytes + free_bytes;
    uint64_t budget = room / CACHE_BUDGET_SHARE;
    if (budget > CACHE_BUDGET_MOST) budget = CACHE_BUDGET_MOST;
    if (budget < CACHE_BUDGET_LEAST) budget = CACHE_BUDGET_LEAST;
    return budget;
}

uint64_t cache_budget_trim(CacheBudgetFile *files, size_t count, size_t keep, uint64_t budget, int64_t now) {
    uint64_t left = 0;
    for (size_t i = 0; i < count; ++i) {
        CacheBudgetFile *file = &files[i];
        int64_t age = now - file->taken;
        int64_t most = file->foreign      ? CACHE_BUDGET_FOREIGN_SECONDS
                       : file->unfinished ? CACHE_BUDGET_UNFINISHED_SECONDS
                                          : CACHE_BUDGET_UNUSED_SECONDS;
        file->remove = i != keep && age > most;
        if (!file->remove) left += file->bytes;
    }
    if (keep < count && files[keep].bytes > budget) {
        files[keep].remove = 1;
        left -= files[keep].bytes;
    }
    // The least recently taken first. A file being written by another instance is not this one's to
    // judge: only age takes it.
    while (left > budget) {
        size_t oldest = count;
        for (size_t i = 0; i < count; ++i)
            if (i != keep && !files[i].remove && !files[i].unfinished &&
                (oldest == count || files[i].taken < files[oldest].taken))
                oldest = i;
        if (oldest == count) break;
        files[oldest].remove = 1;
        left -= files[oldest].bytes;
    }
    return left;
}
