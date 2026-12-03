#ifndef ELF_RUNTIME_HOST_POSIX_CONTENT_CACHE_H
#define ELF_RUNTIME_HOST_POSIX_CONTENT_CACHE_H

// A directory of files named by a content key (a SHA-256 digest), for data the runtime can always
// compute again, such as translated images (engine/shadow/x86_64_image.c). Every failure is a
// cache miss, never an error.
//
// The directory is $ELFRUN_CACHE_DIR/KIND, or $XDG_CACHE_HOME/elfrun/KIND, or
// $HOME/.cache/elfrun/KIND. ELFRUN_CACHE_DIR set to the empty string turns the cache off.

#include <stddef.h>

// A read-only descriptor of the entry, with its size, or -1. An entry is replaced, never changed
// in place, so what the descriptor reads never changes.
int posix_content_cache_open(const char *kind, const unsigned char key[32], size_t *size);
// Replaces the entry atomically: a concurrent reader sees the old entry or the new one.
void posix_content_cache_store(const char *kind, const unsigned char key[32], const void *data, size_t size);

#endif
