#ifndef ELF_RUNTIME_CORE_CONTENT_CACHE_H
#define ELF_RUNTIME_CORE_CONTENT_CACHE_H

// A host's store of byte blobs named by a kind and a content key (a SHA-256 digest), for data the
// runtime can always compute again, such as the x86-64 engine's translated images
// (engine/shadow/x86_64_image.c, kind "x86-64-image"). The user of the cache names the kind and
// computes the key, which covers everything the blob depends on; the host only keeps the bytes:
// a directory of files on POSIX hosts (host/posix/content_cache.c), and on Windows a directory the
// launcher opens for its sandboxed worker (windows/content_cache.c). Every failure is a miss, never
// an error.
//
// Entries are replaced, never changed in place: store writes a file of its own and renames it over
// the entry, so a reader sees a whole entry, the old one or the new. Of several processes that
// store one entry at once, one wins; any is right, since the key says what the entry is made
// from. What load returns is still bytes anyone with access to the directory could have written:
// the user of the cache checks an entry completely before it uses any of it.

#include <stddef.h>
#include <stdint.h>

typedef struct ContentCache {
    // 0 with a read-only view of entry `key` of `kind`, `size` bytes at `data`, which stays the
    // same until release(handle) ends it; -1 on a miss.
    int (*load)(const char *kind, const unsigned char key[32], const void **data, size_t *size, void **handle);
    void (*release)(void *handle);
    // Puts the `size` bytes at `offset` in a loaded entry at host address `address` (memory the
    // caller reserved), readable, writable and executable and copy-on-write: the pages nothing
    // writes stay shared with every process that maps the same entry. `offset` and `address` are
    // multiples of 64 KiB; what follows `size` up to the host's next page boundary is unspecified.
    // Returns 0, or -1 when it cannot. Optional: a host without it leaves the caller to copy.
    int (*map)(void *handle, uint64_t offset, void *address, size_t size);
    // Replaces entry `key` of `kind` atomically.
    void (*store)(const char *kind, const unsigned char key[32], const void *data, size_t size);
} ContentCache;

// The largest entry a host loads; a bigger file is a miss.
enum { CONTENT_CACHE_MAX_ENTRY = 1 << 30 };

// The file name of an entry: the key in lowercase hexadecimal, 64 characters and a NUL.
static inline void content_cache_name(const unsigned char key[32], char name[65]) {
    static const char digits[] = "0123456789abcdef";
    for (int i = 0; i < 32; ++i) {
        name[2 * i] = digits[key[i] >> 4];
        name[2 * i + 1] = digits[key[i] & 15];
    }
    name[64] = 0;
}

#endif
