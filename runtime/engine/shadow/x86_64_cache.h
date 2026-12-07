#ifndef ELF_RUNTIME_ENGINE_SHADOW_X86_64_CACHE_H
#define ELF_RUNTIME_ENGINE_SHADOW_X86_64_CACHE_H

// An instance's shared translations kept in a file for later instances
// (refactor/30-persistent-translations.md): the index's part a later instance may take
// (x86_64_share.h, x86_share_export) and the code of the shared banks, which a later instance puts
// back where it was (its banks are at the same address, or it takes nothing). The file is
// X86CacheHeader, the export, then each bank's code from its header's end to what it handed out.
//
// The host does the file's I/O (here, a reader or a writer of whole runs of bytes) and says which
// file: the engine only decides what goes in and whether what comes out fits. A file is written
// whole under a name of its own and then renamed (the host's part), so a reader sees one whole or
// none; the header's total, against the file's size, catches one cut short by a crash of the host.

#include <stddef.h>
#include <stdint.h>

#define X86_CACHE_MAGIC UINT64_C(0x3143545861696d76) // "vmiaXTC1"
enum { X86_CACHE_FORMAT = 1 };
// A file is written again once the index has at least this many entries more than it held, and at
// least a sixteenth more.
enum { X86_CACHE_GROWTH = 64 };

// The banks a process shares (x86_64.h, X86SharedBanks) as the instance's first process made them:
// where they are, the views it writes their code and its cells' template through (offsets as from
// `base`), and the instance's index (KernelCodeShareArea), with the lock word that guards it.
typedef struct {
    uintptr_t base;
    size_t count;
    unsigned char *code;
    unsigned char *cells;
    void *area;
    void (*lock)(void);
    void (*unlock)(void);
    // What made the translations: the worker's build (the host's: its executable's identity). A file
    // of another build is not taken.
    uint64_t build[4];
} X86CacheBanks;

// Reads exactly `size` bytes on from where the last read ended: 0, or -1.
typedef int (*X86CacheRead)(void *context, void *to, size_t size);
// Writes `size` bytes on: 0, or -1.
typedef int (*X86CacheWrite)(void *context, const void *from, size_t size);

// Puts a file of `file_size` bytes back into `banks`, which no process has used yet (the instance's
// first, before anything runs): its code into the banks, its index into the area, the cells it
// handed out into the template. Returns the number of entries it put back, or -1 when the file is not
// one for these banks and this build (the area is then empty again).
long x86_cache_load(const X86CacheBanks *banks, X86CacheRead read, void *context, uint64_t file_size);

// What x86_cache_save would do.
typedef enum {
    X86_CACHE_SAVED,
    X86_CACHE_UNCHANGED, // nothing to keep beyond the `loaded` entries the file had: no file written
    X86_CACHE_TOO_LARGE, // more code than `limit` bytes: no file written, and the old one should go
    X86_CACHE_FAILED,    // the writer failed: what it wrote should go
} X86CacheSaved;

// Writes the instance's shared translations, under the area's lock, so that every link in the code
// leads to a block the index has: when its banks' code is at most `limit` bytes and the index has
// grown enough beyond the `loaded` entries the file had to be worth writing it all again
// (X86_CACHE_GROWTH): a program that runs as it ran before translates a few blocks each time (what
// depends on its input, its environment, the time), which are not worth a write of the whole file.
X86CacheSaved x86_cache_save(const X86CacheBanks *banks, long loaded, uint64_t limit, X86CacheWrite write,
                             void *context);

#endif
