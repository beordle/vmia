#ifndef ELF_RUNTIME_CORE_HOST_SWAP_H
#define ELF_RUNTIME_CORE_HOST_SWAP_H

// Where core/fs/swap_dev.c keeps what the guest writes to /dev/vmia-swap: areas of bytes, outside
// the memory the guest and this kernel run in. The host decides where that is (a file its page
// cache holds and writes back, for one). No host headers or OS types here.
//
// Every operation may run in several threads at once, on one area too. Results are what is said
// below or a negative Linux errno.

#include <stddef.h>
#include <stdint.h>

typedef struct HostSwap {
    void *ctx;
    // A new, empty area: its id (> 0), which the host does not give to another area later.
    int64_t (*open)(void *ctx);
    // `size` bytes from `offset` on; the bytes written, all of them unless the host has no room.
    int64_t (*write)(void *ctx, int64_t area, const void *data, size_t size, int64_t offset);
    // As pread(2) of a file: bytes never written, or discarded, before the area's end are zero, and
    // the bytes read are fewer than asked at its end.
    int64_t (*read)(void *ctx, int64_t area, void *data, size_t size, int64_t offset);
    // The range is not needed any more: the host may take its room back. 0.
    int64_t (*discard)(void *ctx, int64_t area, int64_t offset, int64_t size);
    // The area and what is in it go.
    void (*close)(void *ctx, int64_t area);
} HostSwap;

#endif
