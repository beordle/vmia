#ifndef ELF_RUNTIME_WINDOWS_STREAM_H
#define ELF_RUNTIME_WINDOWS_STREAM_H

// A host stream handle as a guest fd (GUEST_FILE_STREAM): the standard handles a worker starts
// with and the pipes it makes (host_pipe.h). Its open flags are the access mode
// (WINDOWS_STREAM_WRITE: the write end) and GUEST_EVENT_NONBLOCK. I/O on an overlapped handle
// waits interruptibly: a signal the calling guest thread can take ends it with EINTR, or with the
// bytes already moved. Being a host handle, it can live in another process (windows_stream_inherit).

#include "../core/guest.h"
#include "../core/waiter.h"

enum {
    WINDOWS_STREAM_WRITE = 1, // open flag: the stream is written (O_WRONLY), else read
    // Properties of the handle.
    WINDOWS_STREAM_IMPORTED = 1,   // handed to the worker (standard handles): its pipe wait mode may be fixed
    WINDOWS_STREAM_OVERLAPPED = 2, // opened with FILE_FLAG_OVERLAPPED
};

// Takes `handle`: the fd resource for it, or a negative Linux errno (the handle is then closed).
int windows_stream_resource(void *handle, unsigned flags, unsigned properties, GuestFdResource *out);
int windows_stream_is(GuestFdResource resource);
int windows_stream_overlapped(GuestFdResource resource);

// Duplicates the worker's standard handles into guest fds 0, 1 and 2.
int windows_streams_install_standard(GuestFdTable *files);

// F_GETFL and F_SETFL (only O_NONBLOCK changes); other commands are EINVAL.
int64_t windows_stream_fcntl(GuestFdResource resource, unsigned command, uint64_t value);
int64_t windows_stream_set_flags(GuestFdResource resource, uint64_t flags);

// Guest I/O, staged through a host buffer so `hooks` can release the worker's locks while the
// transfer runs.
int64_t windows_stream_rw(const GuestMemory *memory, GuestFdResource resource, GuestAddress address,
                          size_t size, int writing, const KernelBlockHooks *hooks);
int64_t windows_stream_readv(const GuestMemory *memory, GuestFdResource resource, const GuestIOVec *vectors,
                             size_t count, const KernelBlockHooks *hooks);
int64_t windows_stream_writev(const GuestMemory *memory, GuestFdResource resource, const GuestIOVec *vectors,
                              size_t count, const KernelBlockHooks *hooks);

// Its readiness now: GUEST_EVENT_IN, _OUT, _HUP (read end, writers gone) or _ERR.
uint32_t windows_stream_poll(GuestFdResource resource);

// A stream as another process receives it.
typedef struct {
    uint64_t handle;
    uint32_t flags;      // the open flags
    uint32_t overlapped; // the handle is overlapped (WINDOWS_STREAM_OVERLAPPED)
    uint32_t imported;   // WINDOWS_STREAM_IMPORTED
    uint32_t reserved;
} WindowsStreamRecord;

// Fills `record` for an fd's resource that can live in another process (a native stream): returns
// 1 and an inheritable duplicate of its handle, which the caller lists in the child's handle list
// and closes after CreateProcess; 0 for resources that cannot cross (kernel objects, sockets,
// rootfs files); a negative Linux errno when the duplicate cannot be made.
int windows_stream_inherit(GuestFdResource resource, WindowsStreamRecord *record);

// In the child: the fd resource for a record (the handle value is valid there). 0 or a negative
// Linux errno.
int windows_stream_adopt(const WindowsStreamRecord *record, GuestFdResource *out);

#endif
