#ifndef ELF_RUNTIME_HOST_POSIX_CONTENT_CACHE_H
#define ELF_RUNTIME_HOST_POSIX_CONTENT_CACHE_H

// The content cache (core/content_cache.h) of a POSIX host: a directory of files named by their
// key, one subdirectory per kind. An entry is loaded as a shared read-only mapping of its file,
// and its code mapped privately (ContentCache.map), so processes that map one entry share its
// page cache pages.
//
// The directory is $ELFRUN_CACHE_DIR/KIND, or $XDG_CACHE_HOME/elfrun/KIND, or
// $HOME/.cache/elfrun/KIND. ELFRUN_CACHE_DIR set to the empty string turns the cache off.

#include "../../core/content_cache.h"

extern const ContentCache posix_content_cache;

#endif
