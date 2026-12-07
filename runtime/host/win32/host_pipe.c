#include "host_pipe.h"
#include "host_file.h"
#include "snapshot.h"
#include "../../core/errno_map.h"
#include "core/event/shared_pipe.h"
#include "core/fd/fd_events.h"
#include "core/instance/instance.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { PIPE_BUFFER_BYTES = 64 * 1024, NAME_ATTEMPTS = 8 };

// A single-instance byte pipe named \\.\pipe\LOCAL\elfrun-<pid>-<n> (LOCAL: usable inside an
// AppContainer), both ends overlapped and not inheritable, with room for at least `room` bytes.
// Its key (windows_file_set_pipe) is <pid, n>.
static int host_pipe(DWORD room, HANDLE *read_end, HANDLE *write_end, uint64_t *key) {
    static volatile LONG counter;
    for (int attempt = 0; attempt < NAME_ATTEMPTS; ++attempt) {
        wchar_t name[64];
        LONG number = InterlockedIncrement(&counter);
        _snwprintf(name, sizeof(name) / sizeof(*name), L"\\\\.\\pipe\\LOCAL\\elfrun-%lu-%ld",
                   GetCurrentProcessId(), number);
        name[sizeof(name) / sizeof(*name) - 1] = 0;
        HANDLE server = CreateNamedPipeW(name,
                                         PIPE_ACCESS_INBOUND | FILE_FLAG_OVERLAPPED | FILE_FLAG_FIRST_PIPE_INSTANCE,
                                         PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
                                         1, room, room, 0, NULL);
        if (server == INVALID_HANDLE_VALUE) {
            // A name another process with this pid left behind: take the next one.
            if (GetLastError() == ERROR_ACCESS_DENIED || GetLastError() == ERROR_PIPE_BUSY) continue;
            return -LINUX_ENFILE;
        }
        HANDLE client = CreateFileW(name, GENERIC_WRITE | FILE_READ_ATTRIBUTES, 0, NULL, OPEN_EXISTING,
                                    FILE_FLAG_OVERLAPPED, NULL);
        if (client == INVALID_HANDLE_VALUE) {
            CloseHandle(server);
            return -LINUX_ENFILE;
        }
        *read_end = server;
        *write_end = client;
        *key = (uint64_t)GetCurrentProcessId() << 32 | (uint32_t)number;
        return 0;
    }
    return -LINUX_ENFILE;
}

// The two ends of a new host pipe as guest files, the read end with open flags `read_flags` and
// the write end with `write_flags`. 0 or a negative Linux errno.
static int open_pipe(DWORD room, uint64_t read_flags, uint64_t write_flags, const KernelBlockHooks *block,
                     GuestFdResource ends[2], uint64_t *opened_key) {
    HANDLE read_end, write_end;
    uint64_t key;
    int err = host_pipe(room, &read_end, &write_end, &key);
    if (err) return err;
    err = windows_file_open(read_end, read_flags, WINDOWS_FILE_OVERLAPPED, NULL, block, &ends[0]);
    if (err) {
        CloseHandle(write_end);
        return err;
    }
    err = windows_file_open(write_end, write_flags, WINDOWS_FILE_OVERLAPPED, NULL, block, &ends[1]);
    if (err) {
        guest_resource_close(ends[0]);
        return err;
    }
    windows_file_set_pipe(&ends[0], key);
    windows_file_set_pipe(&ends[1], key);
    if (opened_key) *opened_key = key;
    return 0;
}

int windows_pipe_create(GuestFdTable *files, uint64_t flags, const KernelBlockHooks *block, int fds[2]) {
    if (flags & ~(uint64_t)(KOPEN_NONBLOCK | KOPEN_CLOEXEC)) return -LINUX_EINVAL;
    uint64_t nonblocking = flags & KOPEN_NONBLOCK;
    unsigned fd_flags = flags & KOPEN_CLOEXEC ? GUEST_FD_CLOEXEC : 0;
    GuestFdResource ends[2];
    int err = open_pipe(PIPE_BUFFER_BYTES, KOPEN_RDONLY | nonblocking, KOPEN_WRONLY | nonblocking, block, ends, NULL);
    if (err) return err;
    int read_fd = guest_fd_add(files, ends[0], fd_flags);
    if (read_fd < 0) {
        guest_resource_close(ends[1]);
        return read_fd;
    }
    int write_fd = guest_fd_add(files, ends[1], fd_flags);
    if (write_fd < 0) {
        guest_fd_close(files, read_fd);
        return write_fd;
    }
    fds[0] = read_fd;
    fds[1] = write_fd;
    return 0;
}

// ---- Snapshots (core/snapshot/snapshot.h) ----------------------------------------------------------------

// A pipe of the restore: its two ends, each until the snapshot's record of it takes it. An end the
// snapshot has no record of (the guest had closed it) closes as the restore ends
// (kernel_snapshot_restore_release).
typedef struct {
    GuestFdResource ends[2];
    int taken[2];
    uint32_t capacity;
    uint32_t uid, gid;
    int has_owner;
    int queue_filled;
    const void *held;
    uint32_t size;
} RestoredPipe;

static void pipe_release(void *object) {
    RestoredPipe *pipe = object;
    for (int end = 0; end < 2; ++end)
        if (!pipe->taken[end]) guest_resource_close(pipe->ends[end]);
    free(pipe);
}

// Writes `size` bytes into the pipe whose write end is `handle` (overlapped), which has room for
// them. 0 or a negative Linux errno.
static int fill(HANDLE handle, const void *bytes, DWORD size) {
    OVERLAPPED overlapped = {.hEvent = CreateEventW(NULL, TRUE, FALSE, NULL)};
    if (!overlapped.hEvent) return -LINUX_ENOMEM;
    DWORD written = 0;
    BOOL done = WriteFile(handle, bytes, size, &written, &overlapped);
    if (!done && GetLastError() == ERROR_IO_PENDING) done = GetOverlappedResult(handle, &overlapped, &written, TRUE);
    CloseHandle(overlapped.hEvent);
    return done && written == size ? 0 : -LINUX_EIO;
}

int windows_snapshot_session_pipe(KernelSnapshotRestore *restore, const KernelSnapshotHostPipe *record,
                                  GuestFdResource *out) {
    Instance *instance = restore->process->instance;
    uint64_t id = record->pipe & (UINT64_MAX >> 1);
    if (record->size || !id || id > restore->session->objects || restore->session->object[id - 1].type != SNAPSHOT_OBJECT_PIPE)
        return -LINUX_EINVAL;
    WindowsCheckpoint *checkpoint = restore->host; // the session's staging area (windows_snapshot_restore)
    if (!checkpoint) return -LINUX_EINVAL;
    WindowsCheckpointPipe *pipe = &checkpoint->pipes[id - 1];
    if (!pipe->restored_key) {
        SnapshotReader payload = restore->session->object[id - 1].record;
        uint32_t size = snapshot_get_u32(&payload);
        const void *bytes = snapshot_get_view(&payload, size);
        if (!bytes || snapshot_more(&payload)) return -LINUX_EINVAL;
        GuestFdResource ends[2];
        int error = open_pipe(size, KOPEN_RDONLY, KOPEN_WRONLY, restore->block, ends, &pipe->restored_key);
        if (error) return error;
        if (size) error = fill(windows_file_handle(&ends[1]), bytes, size);
        for (unsigned j = 0; j < 2 && !error; ++j)
            error = instance->hold_handle(instance, (intptr_t)windows_file_handle(&ends[j]), &pipe->lease[j]);
        guest_resource_close(ends[0]);
        guest_resource_close(ends[1]);
        if (error) return error;
    }
    int64_t handle;
    int error = instance->fetch_handle(instance, pipe->lease[record->write_end != 0], 0, &handle);
    if (!error) error = windows_file_open((HANDLE)(uintptr_t)handle, record->flags, WINDOWS_FILE_OVERLAPPED,
                                          NULL, restore->block, out);
    if (!error) windows_file_set_pipe(out, pipe->restored_key);
    return error;
}

int windows_pipe_snapshot_restore(KernelSnapshotRestore *restore, uint32_t version, SnapshotReader *in, GuestFdResource *out) {
    KernelSnapshotHostPipe record;
    if (kernel_snapshot_get_host_pipe(in, version, &record)) return -LINUX_EINVAL;
    if (restore->session) return windows_snapshot_session_pipe(restore, &record, out);
    RestoredPipe *pipe = kernel_snapshot_object(restore, record.pipe);
    if (!pipe) {
        if (!(pipe = calloc(1, sizeof(*pipe)))) return -LINUX_ENOMEM;
        uint32_t room = record.capacity;
        if (!room) room = record.size > PIPE_BUFFER_BYTES ? record.size : PIPE_BUFFER_BYTES;
        Instance *instance = restore->process->instance;
        // Each end gets the snapshot's open flags as its record takes it.
        int shared_queue = instance && instance->fifos && record.capacity >= KERNEL_PIPE_BUF &&
                           record.capacity <= KERNEL_PIPE_MAX_CAPACITY && !(record.capacity & (record.capacity - 1));
        if (record.has_owner && !shared_queue) {
            free(pipe);
            return -LINUX_EOPNOTSUPP;
        }
        pipe->has_owner = record.has_owner;
        // The older shared-pipe records had a fixed owner.
        pipe->uid = record.has_owner ? record.uid : 1000;
        pipe->gid = record.has_owner ? record.gid : 1000;
        int error = shared_queue ? kernel_shared_pipe_pair(instance, room, 0, pipe->uid, pipe->gid, pipe->ends)
                                 : open_pipe(room, KOPEN_RDONLY, KOPEN_WRONLY, restore->block, pipe->ends, NULL);
        if (error) {
            free(pipe);
            return error;
        }
        pipe->capacity = record.capacity;
        int64_t actual = pipe->ends[0].ops->pipe_capacity(pipe->ends[0].metadata, 0);
        if (actual < 0 || (record.capacity && actual != record.capacity)) {
            pipe_release(pipe);
            return kernel_snapshot_fail(restore->message, sizeof(restore->message),
                                        actual < 0 ? (int)actual : -LINUX_EOPNOTSUPP,
                                        "cannot restore pipe capacity %u", room);
        }
        if ((error = kernel_snapshot_keep(restore, record.pipe, pipe, pipe_release))) {
            pipe_release(pipe);
            return error;
        }
    }
    if (record.capacity != pipe->capacity || record.has_owner != pipe->has_owner ||
        (record.has_owner && (record.uid != pipe->uid || record.gid != pipe->gid)))
        return -LINUX_EINVAL;
    int end = record.write_end ? 1 : 0;
    if (!end) {
        if (pipe->queue_filled) {
            if (record.size != pipe->size || (record.size && memcmp(record.held, pipe->held, record.size)))
                return -LINUX_EINVAL;
        } else if (record.size) {
            const GuestFdResource *writer = &pipe->ends[1];
            int64_t actual = writer->ops->pipe_capacity(writer->metadata, 0);
            HANDLE handle = windows_file_handle(writer);
            int failed = actual < record.size;
            if (!failed)
                failed = handle ? fill(handle, record.held, record.size) != 0
                                : writer->ops->write(writer->metadata, record.held, record.size, 0) != record.size;
            if (failed)
                return kernel_snapshot_fail(restore->message, sizeof(restore->message), -LINUX_EIO,
                                            "cannot put back the %u bytes a pipe held", record.size);
        }
        pipe->queue_filled = 1;
        pipe->held = record.held;
        pipe->size = record.size;
    }
    if ((record.flags & KOPEN_ACCMODE) == KOPEN_RDWR || pipe->taken[end]) {
        const GuestFdResource *anchor = &pipe->ends[0];
        if (!anchor->ops->reopen) return -LINUX_EOPNOTSUPP;
        return anchor->ops->reopen(anchor->metadata, record.flags, out);
    }
    const GuestFdResource *file = &pipe->ends[end];
    int error = file->ops->set_flags ? file->ops->set_flags(file->metadata, record.flags) : 0;
    if (error) return error;
    pipe->taken[end] = 1;
    *out = *file;
    return 0;
}
