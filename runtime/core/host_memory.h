#ifndef ELF_RUNTIME_CORE_HOST_MEMORY_H
#define ELF_RUNTIME_CORE_HOST_MEMORY_H

// Host memory objects: memory that is not any process's own, which every process holding a handle
// of it maps and sees the same, as Linux's shmem inodes are (refactor/03-files.md, "tmpfs").
// tmpfs keeps each file's bytes in one (core/fs/tmpfs.c): its reads and writes copy through a view
// of it, and a guest's MAP_SHARED mapping of the file maps it, so both see one copy of the bytes,
// in every process of the instance.
//
// Every host section of sources.txt provides these functions, as it provides host_sync.c:
//   Linux    a memfd (memfd_create): it grows and shrinks with ftruncate.
//   macOS    an unlinked temporary file, as the worker's memfds are (host/darwin/darwin_file.c).
//   Windows  a section of the paging file made with SEC_RESERVE, of a fixed capacity: its pages
//            are committed as the object grows, through any view, and every view of every process
//            sees them (host/win32/memory.h maps such a section as a guest's shared mapping).
//   WebAssembly  a block of the module's memory, of a fixed capacity taken whole when the object
//            is made: a wasm memory reserves nothing (host/wasm/host_memory.c).
//
// A handle is the host's: a file descriptor (close-on-exec) or a HANDLE (not inheritable). The
// object holds `capacity` bytes at most; a caller that needs more makes a new object and copies.
// Bytes the object never held read as zero. Each call returns 0 or a negative Linux errno.

#include <stddef.h>
#include <stdint.h>

// The capacity an object made for `requested` bytes has: UINT64_MAX where an object grows as far
// as it is asked to (POSIX hosts), else `requested` rounded up to the host's allocation granularity.
uint64_t host_memory_capacity(uint64_t requested);
// 1 where an object's whole capacity is memory taken when it is made (WebAssembly), so that a
// caller asks for no more than it will use; 0 where capacity costs nothing until it is grown into
// (Windows reserves it, POSIX hosts have no limit).
int host_memory_capacity_committed(void);
// A new object, holding nothing yet, of host_memory_capacity(capacity) bytes.
int host_memory_create(uint64_t capacity, int64_t *handle);
// Makes [from, to) of the object usable, `view` being a view of it in this process
// (host_memory_map) that covers `to`. What was there before keeps its contents.
int host_memory_grow(int64_t handle, void *view, uint64_t from, uint64_t to);
// Gives the host back what the object holds past `size`, which then reads as zero:
// -LINUX_ENOTSUP where the host cannot (Windows keeps a section's committed pages).
int host_memory_trim(int64_t handle, uint64_t size);
// A view of the object's first `length` bytes in this process, readable and writable, or NULL. The
// bytes the object does not hold must not be touched through it.
void *host_memory_map(int64_t handle, uint64_t length);
void host_memory_unmap(void *view, uint64_t length);
void host_memory_close(int64_t handle);

// Coherence of a view with the guest's shared mappings, where they are not the same memory. On Linux,
// macOS and Windows a guest's MAP_SHARED mapping of an object maps the object itself, and these do
// nothing. On the WebAssembly host a guest's mapping is in the guest's own window and holds its own
// copy of the bytes, which the host keeps coherent with the object (host/wasm/memory.h, "Shared
// mappings"): before code reads [offset, offset + length) of the object through a view, it calls
// host_memory_fetch, which brings there what a guest wrote through its mapping; after it wrote that
// range through a view, host_memory_publish, which shows it to every guest mapping of it.
void host_memory_fetch(int64_t handle, uint64_t offset, uint64_t length);
void host_memory_publish(int64_t handle, uint64_t offset, uint64_t length);
// Next offset >= `offset` (up to `length`) that may contain non-zero data, skipping sparse holes
// where supported (POSIX SEEK_DATA). Returns `length` if [offset, length) is known to be all zero.
uint64_t host_memory_next_data(int64_t handle, uint64_t offset, uint64_t length);
// Actual backed byte size of the object (fstat st_size on POSIX), or UINT64_MAX if unknown.
uint64_t host_memory_size(int64_t handle);

#endif
