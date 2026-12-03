#include "stream.h"
#include "threads.h"
#include "../core/errno_map.h"
#include "../core/fd_events.h"
#include "../core/file_io.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <stdlib.h>

typedef struct {
    volatile LONG flags; // the open flags: WINDOWS_STREAM_WRITE and GUEST_EVENT_NONBLOCK
    unsigned properties;
} NativeStream;

static NativeStream *stream_of(GuestFdResource resource) {
    return resource.metadata;
}

static int stream_flags(GuestFdResource resource) {
    return InterlockedCompareExchange(&stream_of(resource)->flags, 0, 0);
}

static void close_stream(GuestFdResource resource) {
    CloseHandle((HANDLE)resource.handle);
    free(resource.metadata);
}

int windows_stream_resource(void *handle, unsigned flags, unsigned properties, GuestFdResource *out) {
    NativeStream *stream = malloc(sizeof(*stream));
    if (!stream) {
        CloseHandle(handle);
        return -LINUX_ENOMEM;
    }
    *stream = (NativeStream){(LONG)(flags & (WINDOWS_STREAM_WRITE | GUEST_EVENT_NONBLOCK)), properties};
    *out = (GuestFdResource){.handle = (uintptr_t)handle, .metadata = stream,
                            .kind = GUEST_FILE_STREAM, .close = close_stream};
    return 0;
}

int windows_stream_is(GuestFdResource resource) {
    return resource.kind == GUEST_FILE_STREAM;
}

int windows_stream_overlapped(GuestFdResource resource) {
    return (stream_of(resource)->properties & WINDOWS_STREAM_OVERLAPPED) != 0;
}

int windows_streams_install_standard(GuestFdTable *files) {
    static const DWORD names[] = {STD_INPUT_HANDLE, STD_OUTPUT_HANDLE, STD_ERROR_HANDLE};
    HANDLE process = GetCurrentProcess();
    for (int fd = 0; fd < 3; ++fd) {
        HANDLE handle = GetStdHandle(names[fd]), copy;
        if (!handle || handle == INVALID_HANDLE_VALUE) continue;
        if (!DuplicateHandle(process, handle, process, &copy, 0, FALSE, DUPLICATE_SAME_ACCESS)) return -LINUX_EMFILE;
        GuestFdResource resource;
        int err = windows_stream_resource(copy, fd ? WINDOWS_STREAM_WRITE : 0, WINDOWS_STREAM_IMPORTED, &resource);
        if (err) return err;
        err = guest_fd_install(files, fd, resource, 0);
        if (err < 0) return err;
    }
    return 0;
}

int64_t windows_stream_set_flags(GuestFdResource resource, uint64_t flags) {
    NativeStream *stream = stream_of(resource);
    LONG before = stream_flags(resource);
    LONG after = (before & WINDOWS_STREAM_WRITE) | (flags & GUEST_EVENT_NONBLOCK);
    HANDLE handle = (HANDLE)resource.handle;
    // An overlapped stream is nonblocking by how its I/O waits; the others by the host wait mode.
    if (before != after && (after & WINDOWS_STREAM_WRITE) && !(stream->properties & WINDOWS_STREAM_OVERLAPPED) &&
        GetFileType(handle) == FILE_TYPE_PIPE) {
        DWORD mode = after & GUEST_EVENT_NONBLOCK ? PIPE_NOWAIT : PIPE_WAIT;
        // Standard output may be an imported handle without permission to change its host wait
        // mode. Keep the imported transport usable.
        if (!SetNamedPipeHandleState(handle, &mode, NULL, NULL) && !(stream->properties & WINDOWS_STREAM_IMPORTED))
            return -LINUX_EINVAL;
    }
    InterlockedExchange(&stream->flags, after);
    return 0;
}

int64_t windows_stream_fcntl(GuestFdResource resource, unsigned command, uint64_t value) {
    enum { F_GETFL = 3, F_SETFL = 4 };
    if (command == F_GETFL) return stream_flags(resource);
    if (command == F_SETFL) return windows_stream_set_flags(resource, value);
    return -LINUX_EINVAL;
}

static int64_t failure(DWORD error, int writing) {
    if (error == ERROR_BROKEN_PIPE || error == ERROR_NO_DATA || error == ERROR_PIPE_NOT_CONNECTED)
        return writing ? -LINUX_EPIPE : 0;
    if (error == ERROR_HANDLE_EOF && !writing) return 0;
    if (error == ERROR_INVALID_HANDLE || error == ERROR_ACCESS_DENIED) return -LINUX_EBADF;
    if (error == ERROR_OPERATION_ABORTED) return -LINUX_EINTR;
    return -LINUX_EIO;
}

// The host's own wait mode decides whether it blocks (windows_stream_set_flags).
static int64_t waiting_io(HANDLE handle, void *buffer, DWORD size, int writing, int nonblocking) {
    DWORD count;
    BOOL ok = writing ? WriteFile(handle, buffer, size, &count, NULL) : ReadFile(handle, buffer, size, &count, NULL);
    if (ok) return count;
    DWORD error = GetLastError();
    // A PIPE_NOWAIT write end reports a full pipe as no data.
    if (error == ERROR_NO_DATA && nonblocking) return -LINUX_EAGAIN;
    return failure(error, writing);
}

// Waits for the transfer unless the stream is nonblocking, and until a signal the thread takes.
// A transfer that stops early is cancelled and ends with what it moved.
static int64_t overlapped_io(HANDLE handle, void *buffer, DWORD size, int writing, int nonblocking) {
    HANDLE fresh = NULL, event = windows_thread_io_event();
    if (!event && !(event = fresh = CreateEventW(NULL, TRUE, FALSE, NULL))) return -LINUX_ENOMEM;
    OVERLAPPED overlapped = {.hEvent = event};
    BOOL ok = writing ? WriteFile(handle, buffer, size, NULL, &overlapped)
                      : ReadFile(handle, buffer, size, NULL, &overlapped);
    int64_t result;
    if (ok || GetLastError() == ERROR_IO_PENDING) {
        int waited = 0;
        if (!ok) {
            waited = nonblocking ? -LINUX_EAGAIN : windows_wait_interruptible(&event, 1, INFINITE);
            if (waited < 0) CancelIoEx(handle, &overlapped);
        }
        DWORD count = 0;
        if (GetOverlappedResult(handle, &overlapped, &count, TRUE))
            result = count || !nonblocking || !writing ? (int64_t)count : -LINUX_EAGAIN;
        else if (GetLastError() == ERROR_OPERATION_ABORTED && waited < 0)
            result = count ? (int64_t)count : waited;
        else
            result = failure(GetLastError(), writing);
    } else {
        result = failure(GetLastError(), writing);
    }
    if (fresh) CloseHandle(fresh);
    return result;
}

static int64_t stream_io(GuestFdResource resource, void *buffer, size_t size, int writing) {
    int flags = stream_flags(resource);
    if (writing != (flags & WINDOWS_STREAM_WRITE)) return -LINUX_EBADF;
    HANDLE handle = (HANDLE)resource.handle;
    int nonblocking = (flags & GUEST_EVENT_NONBLOCK) != 0;
    if (nonblocking && !writing && GetFileType(handle) == FILE_TYPE_PIPE) {
        DWORD available;
        if (PeekNamedPipe(handle, NULL, 0, NULL, &available, NULL)) {
            if (!available) return -LINUX_EAGAIN;
            if (size > available) size = available;
        }
    }
    if (size > MAXDWORD) size = MAXDWORD;
    return windows_stream_overlapped(resource) ? overlapped_io(handle, buffer, (DWORD)size, writing, nonblocking)
                                               : waiting_io(handle, buffer, (DWORD)size, writing, nonblocking);
}

static int64_t staged_io(const void *context, GuestFdResource resource, void *buffer, size_t size, int writing) {
    const KernelBlockHooks *hooks = context;
    hooks->unlock_before_sleep(hooks->ctx);
    int64_t count = stream_io(resource, buffer, size, writing);
    hooks->lock_after_sleep(hooks->ctx);
    return count;
}

int64_t windows_stream_rw(const GuestMemory *memory, GuestFdResource resource, GuestAddress address,
                          size_t size, int writing, const KernelBlockHooks *hooks) {
    return guest_stream_rw(memory, resource, address, size, writing, staged_io, hooks);
}

int64_t windows_stream_readv(const GuestMemory *memory, GuestFdResource resource, const GuestIOVec *vectors,
                             size_t count, const KernelBlockHooks *hooks) {
    return guest_stream_readv(memory, resource, vectors, count, staged_io, hooks);
}

int64_t windows_stream_writev(const GuestMemory *memory, GuestFdResource resource, const GuestIOVec *vectors,
                              size_t count, const KernelBlockHooks *hooks) {
    return guest_stream_writev(memory, resource, vectors, count, staged_io, hooks);
}

uint32_t windows_stream_poll(GuestFdResource resource) {
    HANDLE handle = (HANDLE)resource.handle;
    if (GetFileType(handle) != FILE_TYPE_PIPE) return GUEST_EVENT_IN | GUEST_EVENT_OUT;
    int writable = stream_flags(resource) & WINDOWS_STREAM_WRITE;
    DWORD available = 0;
    if (PeekNamedPipe(handle, NULL, 0, NULL, &available, NULL))
        return writable ? GUEST_EVENT_OUT : available ? GUEST_EVENT_IN : 0;
    DWORD error = GetLastError();
    if (error == ERROR_BROKEN_PIPE || error == ERROR_PIPE_NOT_CONNECTED)
        return writable ? GUEST_EVENT_ERR : GUEST_EVENT_HUP;
    // A write end usually lacks the read access peeking needs.
    return writable || error == ERROR_ACCESS_DENIED ? GUEST_EVENT_OUT : GUEST_EVENT_ERR;
}

int windows_stream_inherit(GuestFdResource resource, WindowsStreamRecord *record) {
    if (!windows_stream_is(resource)) return 0;
    HANDLE process = GetCurrentProcess(), copy;
    if (!DuplicateHandle(process, (HANDLE)resource.handle, process, &copy, 0, TRUE, DUPLICATE_SAME_ACCESS))
        return -LINUX_EMFILE;
    unsigned properties = stream_of(resource)->properties;
    *record = (WindowsStreamRecord){
        .handle = (uint64_t)(uintptr_t)copy,
        .flags = (uint32_t)stream_flags(resource),
        .overlapped = (properties & WINDOWS_STREAM_OVERLAPPED) != 0,
        .imported = (properties & WINDOWS_STREAM_IMPORTED) != 0,
    };
    return 1;
}

int windows_stream_adopt(const WindowsStreamRecord *record, GuestFdResource *out) {
    unsigned properties = (record->overlapped ? WINDOWS_STREAM_OVERLAPPED : 0) |
                          (record->imported ? WINDOWS_STREAM_IMPORTED : 0);
    return windows_stream_resource((HANDLE)(uintptr_t)record->handle, record->flags, properties, out);
}
