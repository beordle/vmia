#ifndef ELF_RUNTIME_FILE_IO_H
#define ELF_RUNTIME_FILE_IO_H

#include "core/guest.h"

// The caller holds an open-file reference. The transfer may drop the host's
// process locks while using the staged buffer, then must restore them. One call moves at most
// GUEST_STREAM_CHUNK bytes, or the file's own KernelFileOps.transfer_limit, or a pipe's capacity
// where that is more (guest_stream_limit).
enum { GUEST_STREAM_CHUNK = 64 * 1024 };
size_t guest_stream_limit(GuestFdResource resource);
typedef int64_t (*GuestStreamTransfer)(const void *context, GuestFdResource resource,
                                       void *buffer, size_t count, int writing);

int64_t guest_stream_rw(const GuestMemory *memory, GuestFdResource resource,
                        GuestAddress address, size_t count, int writing,
                        GuestStreamTransfer transfer, const void *context);
int64_t guest_stream_writev(const GuestMemory *memory, GuestFdResource resource, const GuestIOVec *vectors, size_t count,
                            GuestStreamTransfer transfer, const void *context);
// One read of `resource` into guest memory at `address` with no staging copy, where the file
// reads without letting the caller's locks go (KernelFileOps.read_held) and the backend lets the
// host store there (guest_memory_plain_stores): at the file's position (offset < 0) or at `offset`. 1 with
// the result in *result, or 0: the caller stages the read (it also finds what is not writable).
int guest_read_held(const GuestMemory *memory, GuestFdResource resource, GuestAddress address, size_t length,
                    int64_t offset, int64_t *result);
int guest_write_held(const GuestMemory *memory, GuestFdResource resource, GuestAddress address, size_t length,
                     int64_t offset, int64_t *result);
int64_t guest_stream_readv(const GuestMemory *memory, GuestFdResource resource, const GuestIOVec *vectors,
                           size_t count, GuestStreamTransfer transfer, const void *context);

#endif
