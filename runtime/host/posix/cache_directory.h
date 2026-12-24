#ifndef ELF_RUNTIME_HOST_POSIX_CACHE_DIRECTORY_H
#define ELF_RUNTIME_HOST_POSIX_CACHE_DIRECTORY_H

// A directory of kept translations held to its budget (core/util/cache_budget.h,
// refactor/30-persistent-translations.md section 4.5): its owner (the Linux broker, macOS's
// instance) calls this once it put a new file in it.

#include <stdint.h>

// Removes what core/util/cache_budget.h says goes from the directory `directory` (a descriptor):
// files no instance took for long, then the least recently taken until the directory fits its budget
// (`fixed`, or one from its disk's free room when 0). `keep` (a name in it, or NULL) is the file just
// written: it goes only when it alone is larger than the budget. `own` (or NULL: every file is this
// build's) is what the names of this build's files start with: the others are another build's, and
// go sooner. Returns 0, or -1 when `keep` went.
int posix_cache_directory_trim(int directory, const char *keep, uint64_t fixed, const char *own);

// The budget of the directory (`fixed`, or the one from what its files take and its disk has
// free) once the file `except` (a name in it, or NULL) is gone: what a file about to be written in
// its place may take and be kept.
uint64_t posix_cache_directory_budget(int directory, uint64_t fixed, const char *except);

#endif
