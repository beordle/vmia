#ifndef ELF_RUNTIME_CORE_CACHE_BUDGET_H
#define ELF_RUNTIME_CORE_CACHE_BUDGET_H

// How much a directory of kept translations may take, and which of its files go when it takes more
// (refactor/30-persistent-translations.md, section 4.5). The rule is every host's: a host lists the
// directory, says how much room its disk has and removes what this says.

#include <stddef.h>
#include <stdint.h>

// The budget of a directory with no fixed one: a tenth of the room the cache could have (what its
// files take now and what the disk has free), no more than CACHE_BUDGET_MOST and no less than
// CACHE_BUDGET_LEAST.
#define CACHE_BUDGET_SHARE 10
#define CACHE_BUDGET_MOST (UINT64_C(4) << 30)
#define CACHE_BUDGET_LEAST (UINT64_C(64) << 20)

// Files no instance took for this long go whatever the budget, and files half written for this long.
#define CACHE_BUDGET_UNUSED_SECONDS (INT64_C(30) * 86400)
#define CACHE_BUDGET_UNFINISHED_SECONDS INT64_C(86400)
// A file of another build, which this build never takes, goes once no instance took it for this
// long: an instance of that build may be running, and would keep its file fresh.
#define CACHE_BUDGET_FOREIGN_SECONDS INT64_C(3600)

typedef struct {
    uint64_t bytes;
    int64_t taken;   // when an instance last took (or wrote) it, in seconds
    uint8_t unfinished; // half written: a temporary file
    uint8_t foreign; // another build's: no instance of this one can take it
    uint8_t remove;  // out: it goes
} CacheBudgetFile;

// `fixed` (from --debug translation-cache-limit), when not 0, or else the share of `files_bytes`
// (what the directory's files take) and `free_bytes` (what its disk has free for this user).
uint64_t cache_budget_bytes(uint64_t fixed, uint64_t files_bytes, uint64_t free_bytes);

// Marks the files that go, at `now`: the ones too old (another build's sooner), then the least
// recently taken until what is left fits `budget`. files[keep] (the file just written; or count: none) goes only when it alone
// takes more than the budget. Returns what is left, in bytes.
uint64_t cache_budget_trim(CacheBudgetFile *files, size_t count, size_t keep, uint64_t budget, int64_t now);

#endif
