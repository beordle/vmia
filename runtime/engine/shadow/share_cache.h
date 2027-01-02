#ifndef ELF_RUNTIME_ENGINE_SHADOW_SHARE_CACHE_H
#define ELF_RUNTIME_ENGINE_SHADOW_SHARE_CACHE_H

// An instance's shared translations kept in a file for later instances
// (refactor/30-persistent-translations.md): the index's part a later instance may take
// (share.h, shadow_share_export) and the code of the shared banks, which a later instance puts
// back where it was (its banks are at the same address, or it takes nothing). The file is
// ShadowCacheHeader, the export, then each bank's code from its header's end to what it handed out.
//
// The host does the file's I/O (here, a reader or a writer of whole runs of bytes) and says which
// file: the engine only decides what goes in and whether what comes out fits. A file is written
// whole under a name of its own and then renamed (the host's part), so a reader sees one whole or
// none; the header's total, against the file's size, catches one cut short by a crash of the host.

#include "share.h"

#include <stddef.h>
#include <stdint.h>

#define SHADOW_CACHE_MAGIC UINT64_C(0x3143545861696d76) // "vmiaXTC1"
enum { SHADOW_CACHE_FORMAT = 3 }; // 3: page-aligned bank code runs for lazy file-backed mmap
// A file is written again (shadow_cache_outgrown) once the index has at least this many entries more
// than it held, and at least a sixteenth more; or once the instance changed this many bytes of the
// code it runs from the file, and at least a thirty-second of it.
enum { SHADOW_CACHE_GROWTH = 64, SHADOW_CACHE_CHANGED = 1 << 20 };

// The banks a process shares (share.h, ShadowSharedBanks) as the instance's first process made them:
// where they are, how the engine lays them out, the views it writes their code and its cells'
// template through (offsets as from `base`; cells NULL for an engine without), and the instance's
// index (KernelCodeShareArea), with the lock word that guards it. The cells a bank handed out hold,
// in the template, the address of the bank's `empty_cell` (from its start: the engine's empty block
// header, which every process has there), as the engine fills them.
typedef struct {
    uintptr_t base;
    size_t count;
    ShadowShareLayout layout;
    uint32_t empty_cell;
    unsigned char *code;
    unsigned char *cells;
    void *area;
    void (*lock)(void);
    void (*unlock)(void);
    // What made the translations: the worker's build (the host's: its executable's identity). A file
    // of another build is not taken.
    uint64_t build[4];
    // Non-zero when every translation in the banks is position-independent with respect to `base`
    // (AArch64): the file stores header.base = 0 and loads at any bank base address.
    int position_independent;
    // Optional: lazily maps `size` page-aligned bytes of bank `bank_index`'s code directly from the
    // cache file at `file_offset` (and advances the reader past them). Returns 0 if mapped, 1 to
    // fall back to `read`, or -1 on error.
    int (*map_bank)(void *context, size_t bank_index, uint64_t file_offset, size_t size);
} ShadowCacheBanks;

// The file's header.
typedef struct {
    uint64_t magic;
    uint32_t format, bank_count;
    uint64_t base;
    uint64_t build[4];
    // The sizes of what ShadowShareArea, ShadowShareEntry and ShadowShareRegionKey are in the build that wrote it:
    // a build's identity changes with them anyway, this only makes a mistake there loud.
    uint32_t area_bytes, entry_bytes, region_bytes, reserved;
    uint64_t index_bytes;
    uint64_t code_bytes[SHADOW_SHARED_MAX_BANKS]; // each bank's, from its header's end
    uint64_t total_bytes;
} ShadowCacheHeader;

// Reads exactly `size` bytes on from where the last read ended: 0, or -1.
typedef int (*ShadowCacheRead)(void *context, void *to, size_t size);
// Writes `size` bytes on: 0, or -1.
typedef int (*ShadowCacheWrite)(void *context, const void *from, size_t size);

// Puts a file of `file_size` bytes back into `banks`, which no process has used yet (the instance's
// first, before anything runs): its code into the banks, its index into the area, the cells it
// handed out into the template. Returns the number of entries it put back, or -1 when the file is not
// one for these banks and this build (the area is then empty again).
long shadow_cache_load(const ShadowCacheBanks *banks, ShadowCacheRead read, void *context, uint64_t file_size);

// Whether the instance's shared translations are worth writing it all again for, beyond the file it
// took, which had `loaded` entries (0: it took none). Either is enough:
//
// - It has enough more translations (SHADOW_CACHE_GROWTH). A program that runs as it ran before
//   translates a few blocks each time (what depends on its input, its environment, the time), which
//   are not.
// - It changed enough of the file's (`changed` bytes, SHADOW_CACHE_CHANGED): an engine that links
//   its code in place has a copy of its own of what it links (ShadowSharedBanks.own_code), and every
//   instance that takes the file makes the same links and the same copies, for as long as it runs.
//   Links are only ever added, so what the next instance changes of the new file is less, and the
//   files settle.
int shadow_cache_outgrown(const ShadowCacheBanks *banks, long loaded, uint64_t changed);

// What shadow_cache_save did.
typedef enum {
    SHADOW_CACHE_SAVED,
    SHADOW_CACHE_TOO_LARGE, // more code than `limit` bytes or half the banks: no file written, and the old one should go
    SHADOW_CACHE_FAILED,    // the writer failed: what it wrote should go
} ShadowCacheSaved;

// Writes the instance's shared translations, under the area's lock, so that every link in the code
// leads to a block the index has: when its banks' code is at most `limit` bytes and half of what the
// banks can hold. Whether it is worth it is the caller's to ask first (shadow_cache_outgrown).
ShadowCacheSaved shadow_cache_save(const ShadowCacheBanks *banks, uint64_t limit, ShadowCacheWrite write,
                             void *context);

#endif
