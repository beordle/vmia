// Windows handles as guest open files (host_file.h).

#include "host_file.h"
#include "core/host_unnamed.h"
#include "file_locks.h"
#include "host_pipe.h"
#include "nt.h"
#include "serial.h"
#include "threads.h"
#include "host/win32/errno_map.h"
#include "core/event/pipe.h"
#include "core/instance/instance.h"
#include "core/task/exec_record.h"
#include "core/task/sys_signal.h"
#include "core/fd/fd_events.h"
#include "core/fd/files.h"
#include "../../core/fs/kernfs.h"
#include "../../core/fs/listing.h"
#include "core/snapshot/snapshot.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
    LISTING_BYTES = 16 * 1024,
    TYPE_DIRECTORY = 4, // d_type: DT_DIR
    TYPE_REGULAR = 8,   // DT_REG
    TYPE_LINK = 10,     // DT_LNK
    DEVPTS_MAGIC = 0x1cd1,
    // Where a disk transfer goes (disk_io): the file pointer, or the end of the file.
    AT_POINTER = -1,
    AT_END = -2,
};

// A directory entry as getdents returns it.
typedef struct {
    uint64_t ino;
    uint8_t type;
    char name[256];
} Entry;

typedef struct {
    HANDLE handle;
    const void *owner;
    KernelHostfs *hostfs; // a host directory's file: the hostfs over it (windows_file_set_hostfs)
    const KernelBlockHooks *block;
    volatile LONG flags; // the open flags, KOPEN_*
    _Atomic(KernelDescriptionStatus *) shared_status;
    Instance *status_instance;
    KernelObjectId status_id;
    GuestFileDescription *wrapper; // this process's (KernelFileOps.description_created)
    KernelHostReadySource readiness;
    unsigned properties; // WINDOWS_FILE_*
    DWORD type;          // FILE_TYPE_DISK, FILE_TYPE_PIPE or FILE_TYPE_CHAR
    // A directory's listing (core/fs/listing.h), whose source reads the host a batch at a time.
    // `position` counts the entries the source made records of, which is what d_off and a seek
    // name: "." and ".." first, then the host's entries whose names are guest names. An entry
    // read but not yet made a record of (it did not fit) waits in `pending`.
    KernelListing listing;
    unsigned char *batch;
    DWORD cursor;   // where the next entry of `batch` is
    int batch_left; // `batch` has entries at `cursor`
    int restart;    // the next batch starts the host's enumeration again
    int exhausted;
    int has_pending;
    int64_t position;
    Entry pending;
    WindowsFileLocks locks; // a disk file's advisory locks (file_locks.h)
    uint64_t pipe;          // the host pipe it is an end of (windows_file_set_pipe), or 0
    unsigned serial_port;
} WindowsFile;

static int flags_of(WindowsFile *file) {
    KernelDescriptionStatus *status = atomic_load(&file->shared_status);
    return status ? (int)atomic_load(&status->flags) : InterlockedCompareExchange(&file->flags, 0, 0);
}

// The shared record is published after its owner and ID. Each process has one wrapper for the
// inherited description, including all its dup'd descriptors.
static void bind_status(WindowsFile *file, Instance *instance, KernelObjectId id,
                        KernelDescriptionStatus *status) {
    file->status_instance = instance;
    file->status_id = id;
    atomic_store(&file->shared_status, status);
    if (file->wrapper && instance->description_files)
        guest_description_publish(instance->description_files, id.index, file->wrapper);
    if (file->serial_port || file->type == FILE_TYPE_PIPE) {
        unsigned kind = file->serial_port ? KERNEL_HOST_READY_SERIAL :
                        (flags_of(file) & KOPEN_ACCMODE) == KOPEN_WRONLY ?
                        KERNEL_HOST_READY_PIPE_WRITER : KERNEL_HOST_READY_FILE;
        kernel_host_ready_register(instance, &file->readiness, id, (uintptr_t)file->handle, kind, NULL, NULL);
    }
}

static int promote_status_in(WindowsFile *file, Instance *instance) {
    if (atomic_load(&file->shared_status)) return 0;
    KernelObjects *objects = instance ? instance->objects : NULL;
    if (!objects) return 0;
    KernelObjectId id;
    KernelDescriptionStatus *status;
    int error = kernel_description_status_create(objects, (uint32_t)flags_of(file), 0, &id, &status);
    if (!error) bind_status(file, instance, id, status);
    return error;
}

static int promote_status(WindowsFile *file) {
    KernelTask *task = kernel_current;
    return promote_status_in(file, task && task->process ? task->process->instance : NULL);
}

static void file_description_created(void *object, GuestFileDescription *wrapper) {
    WindowsFile *file = object;
    file->wrapper = wrapper;
    if (file->status_instance && file->status_instance->description_files)
        guest_description_publish(file->status_instance->description_files, file->status_id.index, wrapper);
}

// SCM_RIGHTS (KernelFileOps.description): the description every holder shares, flags and locks.
static int file_description(void *object, int create, KernelObjectId *id) {
    WindowsFile *file = object;
    int error = create ? promote_status(file) : 0;
    if (error) return error;
    if (!file->status_instance) return 0;
    *id = file->status_id;
    return 1;
}

static int file_join_description(void *object, Instance *instance, KernelObjectId id) {
    WindowsFile *file = object;
    KernelDescriptionStatus *status = instance ? kernel_description_status(instance->objects, id) : NULL;
    if (!status || atomic_load(&file->shared_status)) return -LINUX_ESTALE;
    bind_status(file, instance, id, status);
    return 0;
}

static int file_fork_prepare(void *object, int32_t child, int undo) {
    WindowsFile *file = object;
    int error = undo ? 0 : promote_status(file);
    if (!error && file->status_instance)
        error = kernel_object_hold(file->status_instance->objects, file->status_id, child, undo);
    return error;
}

static int readable(int flags) { return !(flags & KOPEN_PATH) && (flags & KOPEN_ACCMODE) != KOPEN_WRONLY; }
static int writable(int flags) { return !(flags & KOPEN_PATH) && (flags & KOPEN_ACCMODE) != KOPEN_RDONLY; }

static int last_error(void) { return -linux_errno_from_win32(GetLastError()); }

static void block_begin(const WindowsFile *file) {
    if (file->block && file->block->unlock_before_sleep) file->block->unlock_before_sleep(file->block->ctx);
}

static void block_end(const WindowsFile *file) {
    if (file->block && file->block->lock_after_sleep) file->block->lock_after_sleep(file->block->ctx);
}

// ---- Transfers --------------------------------------------------------------------------------

static int64_t failure(DWORD error, int writing) {
    if (error == ERROR_BROKEN_PIPE || error == ERROR_NO_DATA || error == ERROR_PIPE_NOT_CONNECTED)
        return writing ? -LINUX_EPIPE : 0;
    if (error == ERROR_HANDLE_EOF && !writing) return 0;
    if (error == ERROR_INVALID_HANDLE || error == ERROR_ACCESS_DENIED) return -LINUX_EBADF;
    if (error == ERROR_OPERATION_ABORTED) return -LINUX_EINTR;
    int linux_error = linux_errno_from_win32(error);
    return -(int64_t)(linux_error ? linux_error : LINUX_EIO);
}

// A synchronous transfer of a disk file at `offset`, AT_POINTER or AT_END.
static int64_t disk_io(HANDLE handle, void *buffer, size_t size, int writing, int64_t offset) {
    OVERLAPPED at = {.Offset = (DWORD)offset, .OffsetHigh = (DWORD)((uint64_t)offset >> 32)};
    if (offset == AT_END) at.Offset = at.OffsetHigh = MAXDWORD; // FILE_WRITE_TO_END_OF_FILE
    OVERLAPPED *place = offset == AT_POINTER ? NULL : &at;
    DWORD count = 0, chunk = size > MAXDWORD ? MAXDWORD : (DWORD)size;
    BOOL ok = writing ? WriteFile(handle, buffer, chunk, &count, place) : ReadFile(handle, buffer, chunk, &count, place);
    return ok ? (int64_t)count : failure(GetLastError(), writing);
}

// The host's own wait mode decides whether it blocks (set_wait_mode).
static int64_t waiting_io(HANDLE handle, void *buffer, DWORD size, int writing, int nonblocking) {
    DWORD count;
    BOOL ok = writing ? WriteFile(handle, buffer, size, &count, NULL) : ReadFile(handle, buffer, size, &count, NULL);
    if (ok) return count;
    DWORD error = GetLastError();
    // A PIPE_NOWAIT write end reports a full pipe as no data.
    if (error == ERROR_NO_DATA && nonblocking) return -LINUX_EAGAIN;
    return failure(error, writing);
}

// Waits for the transfer unless the file is nonblocking, and until a signal the thread takes.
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

// A transfer of a pipe or a console, which can wait: the worker's locks are dropped meanwhile.
static int64_t stream_io(WindowsFile *file, void *buffer, size_t size, int writing, int flags) {
    int nonblocking = (flags & KOPEN_NONBLOCK) != 0;
    if (nonblocking && !writing && file->serial_port) {
        COMSTAT status;
        int error = windows_serial_status(file->handle, &status);
        if (error) return error;
        if (!status.cbInQue) return -LINUX_EAGAIN;
        if (size > status.cbInQue) size = status.cbInQue;
    } else if (nonblocking && !writing && file->type == FILE_TYPE_PIPE) {
        DWORD available;
        if (PeekNamedPipe(file->handle, NULL, 0, NULL, &available, NULL)) {
            if (!available) return -LINUX_EAGAIN;
            if (size > available) size = available;
        }
    }
    if (size > MAXDWORD) size = MAXDWORD;
    block_begin(file);
    int64_t result = file->properties & WINDOWS_FILE_OVERLAPPED
                         ? overlapped_io(file->handle, buffer, (DWORD)size, writing, nonblocking)
                         : waiting_io(file->handle, buffer, (DWORD)size, writing, nonblocking);
    block_end(file);
    if (file->serial_port && nonblocking && !writing && !result) return -LINUX_EAGAIN;
    return result;
}

static int64_t transfer(WindowsFile *file, void *buffer, size_t size, int writing) {
    int flags = flags_of(file);
    if (!(writing ? writable(flags) : readable(flags))) return -LINUX_EBADF;
    if (flags & KOPEN_DIRECTORY) return -LINUX_EISDIR;
    if (!size) return 0;
    if (file->type != FILE_TYPE_DISK) return stream_io(file, buffer, size, writing, flags);
    return disk_io(file->handle, buffer, size, writing, writing && (flags & KOPEN_APPEND) ? AT_END : AT_POINTER);
}

static int64_t file_read(void *object, void *buffer, size_t length, unsigned open_flags) {
    (void)open_flags;
    WindowsFile *file = object;
    int64_t result = transfer(file, buffer, length, 0);
    if (result > 0) kernel_host_ready_refresh(&file->readiness);
    return result;
}

static int64_t file_write(void *object, const void *buffer, size_t length, unsigned open_flags) {
    (void)open_flags;
    WindowsFile *file = object;
    int64_t result = transfer(file, (void *)buffer, length, 1);
    if (result > 0) kernel_host_ready_refresh(&file->readiness);
    if (result == -LINUX_EPIPE && file->type == FILE_TYPE_PIPE) kernel_signal_broken_pipe(kernel_current);
    return result;
}

// pread and pwrite. On a synchronous handle a transfer at an offset moves the file pointer as
// well, so it is put back afterwards: a process sharing the handle (fork) that reads, writes or
// seeks in between sees the pointer where this transfer left it.
static int64_t positional(WindowsFile *file, void *buffer, size_t length, int64_t offset, int writing) {
    int flags = flags_of(file);
    if (!(writing ? writable(flags) : readable(flags))) return -LINUX_EBADF;
    if (flags & KOPEN_DIRECTORY) return -LINUX_EISDIR;
    if (file->type != FILE_TYPE_DISK) return -LINUX_ESPIPE;
    if (offset < 0) return -LINUX_EINVAL;
    if (!length) return 0;
    LARGE_INTEGER saved;
    if (!SetFilePointerEx(file->handle, (LARGE_INTEGER){.QuadPart = 0}, &saved, FILE_CURRENT)) return last_error();
    // Linux appends whatever the offset when the file is open for appending.
    int64_t result = disk_io(file->handle, buffer, length, writing, writing && (flags & KOPEN_APPEND) ? AT_END : offset);
    SetFilePointerEx(file->handle, saved, NULL, FILE_BEGIN);
    return result;
}

// A disk file's pointer and a directory's listing are moved in more than one step (a read in
// chunks; pread and pwrite save and restore the pointer, see positional): one at a time per
// description. Pipes and consoles have no position.
static unsigned file_atomic_position(void *object) {
    WindowsFile *file = object;
    return file->type == FILE_TYPE_DISK ? KERNEL_POSITION_ATOMIC | KERNEL_POSITION_PREAD : 0;
}

static int64_t file_pread(void *object, void *buffer, size_t length, int64_t offset) {
    return positional(object, buffer, length, offset, 0);
}

static int64_t file_pwrite(void *object, const void *buffer, size_t length, int64_t offset) {
    return positional(object, (void *)buffer, length, offset, 1);
}

static int file_positioned_io(void *object) {
    return ((const WindowsFile *)object)->type == FILE_TYPE_DISK ? 0 : -LINUX_ESPIPE;
}

// ---- Directories ------------------------------------------------------------------------------

static int entry_owner(WindowsFile *file, const char *name, KernelOwner *out) {
    KernelHostfs *fs = file->hostfs;
    if (fs && fs->lower->read_record)
        return fs->lower->read_record(fs->fs, (KernelFsNode){.handle = (uintptr_t)file->handle}, name, out);
    NtDirectory parent = {file->handle, !!(file->properties & WINDOWS_FILE_PROJECT)};
    return nt_owner_read_at(parent, name, out);
}

// The next host entry the guest sees: 1, 0 at the end of the directory, or a negative errno.
static int listing_next(WindowsFile *file, Entry *out) {
    for (;;) {
        if (!file->batch_left) {
            if (file->exhausted) return 0;
            if (!file->batch && !(file->batch = malloc(LISTING_BYTES))) return -LINUX_ENOMEM;
            FILE_INFO_BY_HANDLE_CLASS class = file->restart ? FileIdBothDirectoryRestartInfo : FileIdBothDirectoryInfo;
            if (!GetFileInformationByHandleEx(file->handle, class, file->batch, LISTING_BYTES)) {
                if (GetLastError() != ERROR_NO_MORE_FILES) return last_error();
                file->exhausted = 1;
                return 0;
            }
            file->restart = 0;
            file->cursor = 0;
            file->batch_left = 1;
        }
        const FILE_ID_BOTH_DIR_INFO *info = (const void *)(file->batch + file->cursor);
        if (info->NextEntryOffset) file->cursor += info->NextEntryOffset;
        else file->batch_left = 0;
        // The host's "." and "..", and names that are no guest name, are not listed.
        int size = nt_decode_name(file->properties & WINDOWS_FILE_PROJECT, info->FileName,
                                  info->FileNameLength / sizeof(WCHAR), out->name);
        if (size <= 0 || strlen(out->name) != (size_t)size || strchr(out->name, '/') || !strcmp(out->name, ".") ||
            !strcmp(out->name, ".."))
            continue;
        out->ino = (uint64_t)info->FileId.QuadPart;
        out->type = info->FileAttributes & FILE_ATTRIBUTE_DIRECTORY ? TYPE_DIRECTORY : TYPE_REGULAR;
        // Link markers can be moved between directories by the host. EaSize
        // lets the common case of a plain host file avoid an extra open.
        KernelOwner owner;
        if (out->type == TYPE_REGULAR && info->EaSize && entry_owner(file, out->name, &owner) > 0 &&
            owner.type == KERNEL_S_IFLNK) out->type = TYPE_LINK;
        return 1;
    }
}

// Makes the entry at `position` pending: 1, 0 at the end, or a negative errno. The listing's "."
// and ".." are the directory itself, as a root's ".." is.
static int listing_peek(WindowsFile *file) {
    if (file->has_pending) return 1;
    if (file->position < 2) {
        BY_HANDLE_FILE_INFORMATION identity;
        if (!GetFileInformationByHandle(file->handle, &identity)) return last_error();
        file->pending = (Entry){.ino = (uint64_t)identity.nFileIndexHigh << 32 | identity.nFileIndexLow,
                                .type = TYPE_DIRECTORY};
        strcpy(file->pending.name, file->position ? ".." : ".");
    } else {
        int found = listing_next(file, &file->pending);
        if (found <= 0) return found;
    }
    file->has_pending = 1;
    return 1;
}

static void listing_consume(WindowsFile *file) {
    file->has_pending = 0;
    ++file->position;
}

// The source of core/fs/listing.h: records of the host's entries, numbered from 1 (d_off).
static int64_t listing_read(void *object, void *buffer, size_t capacity) {
    WindowsFile *file = object;
    size_t used = 0;
    for (;;) {
        int found = listing_peek(file);
        if (found < 0) return used ? (int64_t)used : found;
        if (!found) break;
        size_t size = kernel_dirent64((unsigned char *)buffer + used, capacity - used, file->pending.ino,
                                      file->position + 1, file->pending.type, file->pending.name);
        if (!size) {
            if (!used) return -LINUX_EINVAL; // the buffer cannot hold one record
            break;
        }
        used += size;
        listing_consume(file);
    }
    return (int64_t)used;
}

// To position `cookie`: the host's enumeration starts again and skips as many entries.
static int listing_seek(void *object, int64_t cookie) {
    WindowsFile *file = object;
    file->restart = 1;
    file->exhausted = file->batch_left = file->has_pending = 0;
    file->position = 0;
    while (file->position < cookie) {
        int found = listing_peek(file);
        if (found < 0) return found;
        if (!found) break;
        listing_consume(file);
    }
    return 0;
}

// A directory of a host directory file system (dir_fs.h): its entries' records, as core/fs/listing.h
// asks for marker files.
static int listing_record(void *object, const char *name, KernelOwner *out) {
    WindowsFile *file = object;
    if (!file->hostfs || (!*name && !kernel_hostfs_nonliteral_possible(file->hostfs))) return 0;
    return entry_owner(file, name, out);
}

static const KernelListingSource listing_source = {.read = listing_read, .seek = listing_seek, .record = listing_record};

static int64_t file_getdents(void *object, void *buffer, size_t capacity) {
    WindowsFile *file = object;
    int flags = flags_of(file);
    if (!(flags & KOPEN_DIRECTORY)) return -LINUX_ENOTDIR;
    if (flags & KOPEN_PATH) return -LINUX_EBADF;
    return kernel_listing_read(&file->listing, &listing_source, file, buffer, capacity);
}

static int64_t file_lseek(void *object, int64_t offset, int whence) {
    WindowsFile *file = object;
    if (flags_of(file) & KOPEN_DIRECTORY) return kernel_listing_seek(&file->listing, &listing_source, file, offset, whence);
    if (file->type != FILE_TYPE_DISK) return -LINUX_ESPIPE;
    LARGE_INTEGER position;
    if (whence > 2) {
        // SEEK_DATA and SEEK_HOLE: a sparse file's ranges are not asked of NTFS yet.
        FILE_STANDARD_INFO standard;
        if (!GetFileInformationByHandleEx(file->handle, FileStandardInfo, &standard, sizeof(standard))) return last_error();
        int64_t found = kernel_seek_data_hole(standard.EndOfFile.QuadPart, offset, whence);
        if (found >= 0 && !SetFilePointerEx(file->handle, (LARGE_INTEGER){.QuadPart = found}, &position, FILE_BEGIN))
            return last_error();
        return found;
    }
    if (!SetFilePointerEx(file->handle, (LARGE_INTEGER){.QuadPart = offset}, &position, (DWORD)whence))
        return last_error();
    return position.QuadPart;
}

// ---- Attributes -------------------------------------------------------------------------------

static int file_stat(void *object, KernelStat *out) {
    WindowsFile *file = object;
    if (file->serial_port) {
        kernel_serial_stat(file->serial_port, out);
        return 0;
    }
    int error = nt_stat(file->handle, file->type, out);
    // Only a handle created by O_TMPFILE can carry a staging link. User names
    // beginning with .vu~ on a shared directory have ordinary link counts.
    if (!error && (file->properties & WINDOWS_FILE_TMPFILE) && out->nlink &&
        host_unnamed_staged((int64_t)(intptr_t)file->handle)) --out->nlink;
    return error;
}

// How coarse the volume keeps change times (KernelFileOps.time_granularity): NTFS and ReFS stamp
// them from the system time, which moves in steps of the clock interrupt; FAT's are 2 s. -1 for
// another file system (a network share): core/ assumes the coarsest.
static int64_t file_time_granularity(void *object) {
    WindowsFile *file = object;
    const int64_t millisecond = 1000000, second = 1000000000;
    wchar_t name[MAX_PATH + 1];
    if (file->type != FILE_TYPE_DISK || file->serial_port ||
        !GetVolumeInformationByHandleW(file->handle, NULL, 0, NULL, NULL, NULL, name, MAX_PATH + 1))
        return -1;
    if (!wcscmp(name, L"NTFS") || !wcscmp(name, L"ReFS")) {
        DWORD adjustment, increment;
        BOOL disabled;
        int64_t tick = GetSystemTimeAdjustment(&adjustment, &increment, &disabled) ? (int64_t)increment * 100
                                                                                  : 16 * millisecond;
        return tick > 100 ? tick : 100;
    }
    if (!wcscmp(name, L"exFAT")) return 10 * millisecond;
    if (!wcscmp(name, L"FAT") || !wcscmp(name, L"FAT32")) return 2 * second;
    return -1;
}

static int file_statfs(void *object, KernelStatfs *out) {
    WindowsFile *file = object;
    if (file->type == FILE_TYPE_DISK) return nt_statfs(file->handle, out);
    if (file->type == FILE_TYPE_PIPE) kernel_pipefs_stat(out);
    else out->f_type = DEVPTS_MAGIC;
    return 0;
}

static int file_fsync(void *object, int data_only) {
    (void)data_only;
    WindowsFile *file = object;
    int flags = flags_of(file);
    if (file->type != FILE_TYPE_DISK) return -LINUX_EINVAL;
    // The host flushes through a handle that may write; Linux flushes the file whatever the
    // descriptor's access, and a file this one cannot write has nothing of its own to flush.
    if (!writable(flags) || (flags & KOPEN_DIRECTORY)) return 0;
    block_begin(file);
    int error = FlushFileBuffers(file->handle) ? 0 : last_error();
    block_end(file);
    return error;
}

static int file_ftruncate(void *object, int64_t length) {
    WindowsFile *file = object;
    int flags = flags_of(file);
    if (file->type != FILE_TYPE_DISK || !writable(flags) || (flags & KOPEN_DIRECTORY)) return -LINUX_EINVAL;
    FILE_END_OF_FILE_INFO end = {.EndOfFile.QuadPart = length};
    return SetFileInformationByHandle(file->handle, FileEndOfFileInfo, &end, sizeof(end)) ? 0 : last_error();
}

static int file_chmod(void *object, uint32_t mode) {
    WindowsFile *file = object;
    if (flags_of(file) & KOPEN_PATH) return -LINUX_EBADF;
    return file->type == FILE_TYPE_DISK ? nt_chmod(file->handle, mode) : 0;
}

static int file_chown(void *object, uint32_t uid, uint32_t gid, uint32_t mode) {
    WindowsFile *file = object;
    KernelOwner record;
    if (file->type == FILE_TYPE_DISK) return nt_set_owner(file->handle, uid, gid, mode);
    // A pipe or a terminal is the standard user's, which nothing records.
    return kernel_owner_record(uid, gid, mode, 0, &record) ? -LINUX_EPERM : 0;
}

static int file_utimens(void *object, const KernelTimespec times[2]) {
    WindowsFile *file = object;
    if (flags_of(file) & KOPEN_PATH) return -LINUX_EBADF;
    return file->type == FILE_TYPE_DISK ? nt_set_times(file->handle, times) : 0;
}

static int64_t file_ioctl(void *object, uint32_t request, void *argument) {
    WindowsFile *file = object;
    if (file->serial_port) {
        if (request == KERNEL_TCSETSW || request == KERNEL_TCSETSF) {
            // Wait for the transmit queue with the syscall locks released and signals enabled.
            for (;;) {
                COMSTAT status;
                int error = windows_serial_status(file->handle, &status);
                if (error) return error;
                if (!status.cbOutQue) break;
                HANDLE unused = NULL;
                block_begin(file);
                error = windows_wait_interruptible(&unused, 0, 5);
                block_end(file);
                if (error != -LINUX_ETIMEDOUT) return error;
            }
        }
        int result = windows_serial_ioctl(file->handle, request, argument);
        if (!result && request == KERNEL_TCFLSH) kernel_host_ready_refresh(&file->readiness);
        return result;
    }
    DWORD available;
    if (request != KERNEL_FIONREAD || file->type != FILE_TYPE_PIPE) return -LINUX_ENOTTY;
    if (!PeekNamedPipe(file->handle, NULL, 0, NULL, &available, NULL)) available = 0;
    int32_t count = available > INT32_MAX ? INT32_MAX : (int32_t)available;
    memcpy(argument, &count, sizeof(count));
    return 0;
}

static int64_t file_pipe_capacity(void *object, uint32_t size) {
    WindowsFile *file = object;
    DWORD side, inbound, outbound;
    if (!GetNamedPipeInfo(file->handle, &side, &outbound, &inbound, NULL))
        return -linux_errno_from_win32(GetLastError());
    unsigned access = flags_of(file) & KOPEN_ACCMODE;
    if (access == KOPEN_RDWR) return -LINUX_EOPNOTSUPP;
    int server = (side & PIPE_SERVER_END) != 0;
    DWORD capacity = (server == (access == KOPEN_RDONLY)) ? inbound : outbound;
    if (!capacity) return -LINUX_EOPNOTSUPP;
    return kernel_pipe_fixed_capacity(capacity, size);
}

uint32_t windows_pipe_ready(void *handle, int writer) {
    // A write-only handle cannot peek into the buffer. Its connection state still
    // tracks whether the last copy of the read end has been closed.
    int connected;
    if (writer && nt_pipe_connected(handle, &connected))
        return GUEST_EVENT_OUT | (connected ? 0 : GUEST_EVENT_ERR);
    DWORD available = 0;
    if (PeekNamedPipe(handle, NULL, 0, NULL, &available, NULL))
        return writer ? GUEST_EVENT_OUT : available ? GUEST_EVENT_IN : 0;
    DWORD error = GetLastError();
    if (error == ERROR_BROKEN_PIPE || error == ERROR_PIPE_NOT_CONNECTED)
        return writer ? GUEST_EVENT_OUT | GUEST_EVENT_ERR : GUEST_EVENT_HUP;
    // A write end usually lacks the read access peeking needs.
    return writer || error == ERROR_ACCESS_DENIED ? GUEST_EVENT_OUT : GUEST_EVENT_ERR;
}

static uint32_t file_poll_mask(void *object) {
    WindowsFile *file = object;
    if (file->serial_port) return windows_serial_ready(file->handle);
    if (file->type != FILE_TYPE_PIPE) return GUEST_EVENT_IN | GUEST_EVENT_OUT;
    return windows_pipe_ready(file->handle, (flags_of(file) & KOPEN_ACCMODE) == KOPEN_WRONLY);
}

// An overlapped pipe is nonblocking by how its transfers wait; another pipe's write end by the
// host's wait mode, which a read end does not need (stream_io peeks first). An imported handle may
// lack the right to change its wait mode: it keeps the mode it has, and stays usable.
static int set_wait_mode(const WindowsFile *file, int before, int after) {
    if (!((before ^ after) & KOPEN_NONBLOCK) || !writable(after) || file->type != FILE_TYPE_PIPE ||
        (file->properties & WINDOWS_FILE_OVERLAPPED))
        return 0;
    DWORD mode = after & KOPEN_NONBLOCK ? PIPE_NOWAIT : PIPE_WAIT;
    if (!SetNamedPipeHandleState(file->handle, &mode, NULL, NULL) && !(file->properties & WINDOWS_FILE_IMPORTED))
        return -LINUX_EINVAL;
    return 0;
}

static int file_get_flags(void *object) { return flags_of(object); }

static int file_set_flags(void *object, unsigned open_flags) {
    WindowsFile *file = object;
    enum { CHANGEABLE = KOPEN_APPEND | KOPEN_NONBLOCK };
    KernelDescriptionStatus *status = atomic_load(&file->shared_status);
    if (status) kernel_ptable_lock_word(file->status_instance->processes, &status->lock);
    int before = flags_of(file);
    int after = (before & ~CHANGEABLE) | (int)(open_flags & CHANGEABLE);
    int error = set_wait_mode(file, before, after);
    if (!error) {
        if (status) atomic_store(&status->flags, (uint32_t)after);
        else InterlockedExchange(&file->flags, after);
    }
    if (status) kernel_ptable_unlock_word(&status->lock);
    return error;
}

// ---- Advisory locks -----------------------------------------------------------------------------
//
// A disk file's locks hold between all the processes that use the file (file_locks.h); other
// files leave their locks to core/, which keeps them for the process (-LINUX_ENOSYS).

static int file_lock_description(void *object, KernelObjectId *id) {
    WindowsFile *file = object;
    if (file->type != FILE_TYPE_DISK) return 0;
    if (flags_of(file) & KOPEN_PATH) return -LINUX_EBADF;
    if (!id) return 1;
    int error = promote_status(file);
    if (error) return error;
    if (!kernel_object_valid(file->status_id)) return 0;
    *id = file->status_id;
    return 1;
}

static int file_poll_description(void *object, int create, KernelObjectId *id) {
    WindowsFile *file = object;
    if (!file->serial_port && file->type != FILE_TYPE_PIPE) return 0;
    if (create) {
        int error = promote_status(file);
        if (error) return error;
    }
    *id = file->status_id;
    return kernel_object_valid(*id);
}

static int file_flock(void *object, int operation) {
    WindowsFile *file = object;
    if (file->type != FILE_TYPE_DISK) return -LINUX_ENOSYS;
    if (flags_of(file) & KOPEN_PATH) return -LINUX_EBADF;
    KernelLockMode mode = operation & LINUX_LOCK_NB ? KERNEL_LOCK_TRY : KERNEL_LOCK_WAIT;
    return windows_file_lock(file->handle, &file->locks, KERNEL_LOCK_FLOCK, mode, kernel_flock_type(operation), 0,
                             INT64_MAX, NULL, file->block);
}

static int file_lock(void *object, int command, void *argument) {
    WindowsFile *file = object;
    LinuxFlock *request = argument;
    if (file->type != FILE_TYPE_DISK) return -LINUX_ENOSYS;
    if (flags_of(file) & KOPEN_PATH) return -LINUX_EBADF;
    int64_t base = 0;
    if (request->whence == 1) { // SEEK_CUR
        base = file_lseek(file, 0, 1);
        if (base < 0) return (int)base;
    } else if (request->whence == 2) { // SEEK_END
        LARGE_INTEGER size;
        if (!GetFileSizeEx(file->handle, &size)) return last_error();
        base = size.QuadPart;
    }
    int64_t start, end;
    int error = kernel_lock_range(request, base, &start, &end);
    if (error) return error;
    KernelLockKind kind = command >= LINUX_F_OFD_GETLK ? KERNEL_LOCK_OFD : KERNEL_LOCK_POSIX;
    KernelLockMode mode = kernel_lock_mode(command);
    KernelLockRecord conflict;
    int result = windows_file_lock(file->handle, &file->locks, kind, mode, request->type, start, end, &conflict,
                                   file->block);
    if (result < 0) return result;
    if (mode == KERNEL_LOCK_TEST) kernel_lock_report(request, result ? &conflict : NULL);
    return 0;
}

static void file_close(void *object) {
    WindowsFile *file = object;
    Instance *poll_instance = kernel_host_ready_unregister(&file->readiness);
    windows_file_locks_close(&file->locks);
    CloseHandle(file->handle);
    kernel_listing_release(&file->listing);
    free(file->batch);
    if (file->status_instance) {
        if (file->wrapper && file->status_instance->description_files)
            guest_description_forget(file->status_instance->description_files, file->status_id.index, file->wrapper);
        kernel_object_put(file->status_instance->objects, file->status_id);
        kernel_shared_epoll_host_closed(poll_instance, file->status_id);
        kernel_instance_file_locks_reap(file->status_instance, 0);
    }
    free(file);
}

static int file_describe(void *obj, char *out, size_t cap) {
    WindowsFile *file = obj;
    if (file->serial_port) {
        char name[KERNEL_SERIAL_NAME];
        kernel_serial_name(file->serial_port, name);
        int length = snprintf(out, cap, "/dev/%s", name);
        return length < 0 || (size_t)length >= cap ? -LINUX_ENAMETOOLONG : 0;
    }
    return kernel_file_inode_name(file_stat, obj, out, cap);
}

// ---- Snapshots (core/snapshot/snapshot.h) ----------------------------------------------------------------

static int file_snapshot(void *obj, SnapshotWriter *out) {
    WindowsFile *file = obj;
    uint32_t flags = (uint32_t)flags_of(file);
    for (uint32_t stream = 0; stream < 3; ++stream) {
        if (!(file->properties & (WINDOWS_FILE_STDIN << stream))) continue;
        kernel_snapshot_put_host_stream(out, &(KernelSnapshotHostStream){stream, flags});
        return 0;
    }
    if (!file->pipe) return -LINUX_ENOTSUP;
    int64_t capacity = file_pipe_capacity(file, 0);
    if (capacity < 0) return (int)capacity;
    int write_end = (flags & KOPEN_ACCMODE) == KOPEN_WRONLY;
    // What the pipe holds, from its read end, without taking it.
    DWORD available = 0, peeked = 0;
    if (!write_end && !PeekNamedPipe(file->handle, NULL, 0, NULL, &available, NULL)) return last_error();
    if (available > capacity) return -LINUX_EOPNOTSUPP;
    unsigned char *held = available ? malloc(available) : NULL;
    if (available && !held) return -LINUX_ENOMEM;
    if (available && (!PeekNamedPipe(file->handle, held, available, &peeked, NULL, NULL) || peeked != available)) {
        free(held);
        return -LINUX_EIO;
    }
    kernel_snapshot_put_host_pipe(out, &(KernelSnapshotHostPipe){
        .pipe = file->pipe, .write_end = write_end, .flags = flags,
        .held = held, .size = available, .capacity = (uint32_t)capacity,
    });
    free(held);
    return 0;
}

static const DWORD standard_names[] = {STD_INPUT_HANDLE, STD_OUTPUT_HANDLE, STD_ERROR_HANDLE};

// The worker's standard stream `stream` as a guest file with open flags `kflags`. 0, a negative
// Linux errno, or 1 when the worker has none.
static int open_standard(uint32_t stream, uint64_t kflags, const KernelBlockHooks *block, GuestFdResource *out) {
    HANDLE process = GetCurrentProcess(), handle = GetStdHandle(standard_names[stream]), copy;
    if (!handle || handle == INVALID_HANDLE_VALUE) return 1;
    if (!DuplicateHandle(process, handle, process, &copy, 0, FALSE, DUPLICATE_SAME_ACCESS)) return -LINUX_EMFILE;
    return windows_file_open(copy, kflags, WINDOWS_FILE_IMPORTED | (WINDOWS_FILE_STDIN << stream), NULL, block, out);
}

static int stream_restore(KernelSnapshotRestore *restore, uint32_t version, SnapshotReader *in, GuestFdResource *out) {
    KernelSnapshotHostStream stream;
    if (kernel_snapshot_get_host_stream(in, version, &stream)) return -LINUX_EINVAL;
    int error = open_standard(stream.stream, stream.flags, restore->block, out);
    if (error > 0)
        return kernel_snapshot_fail(restore->message, sizeof(restore->message), -LINUX_EBADF,
                                    "the guest had standard stream %u open, and this worker has it closed", stream.stream);
    return error;
}

const KernelSnapshotFileKind windows_file_snapshot_kinds[2] = {
    {KERNEL_SNAPSHOT_FILE_HOST_STREAM, KERNEL_SNAPSHOT_HOST_STREAM_VERSION, stream_restore, NULL},
    {KERNEL_SNAPSHOT_FILE_HOST_PIPE, KERNEL_SNAPSHOT_HOST_PIPE_VERSION, windows_pipe_snapshot_restore, NULL},
};

const KernelFileOps windows_file_ops = {
    .concurrent = 1,
    .host_identity = 1,
    .atomic_position = file_atomic_position,
    .scope = KSCOPE_DESCRIPTION,
    .fork_prepare = file_fork_prepare,
    .snapshot = file_snapshot,
    .read = file_read,
    .write = file_write,
    .pread = file_pread,
    .pwrite = file_pwrite,
    .positioned_io = file_positioned_io,
    .lseek = file_lseek,
    .getdents = file_getdents,
    .ftruncate = file_ftruncate,
    .ioctl = file_ioctl,
    .poll_mask = file_poll_mask,
    .set_flags = file_set_flags,
    .get_flags = file_get_flags,
    .stat = file_stat,
    .time_granularity = file_time_granularity,
    .pipe_capacity = file_pipe_capacity,
    .statfs = file_statfs,
    .fsync = file_fsync,
    .chmod = file_chmod,
    .chown = file_chown,
    .utimens = file_utimens,
    .describe = file_describe,
    .flock = file_flock,
    .lock = file_lock,
    .lock_description = file_lock_description,
    .poll_description = file_poll_description,
    .description = file_description,
    .join_description = file_join_description,
    .description_created = file_description_created,
    .close = file_close,
};

// ---- Making files -----------------------------------------------------------------------------

int windows_file_open(void *handle, uint64_t kflags, unsigned properties, const void *owner,
                      const KernelBlockHooks *block, GuestFdResource *out) {
    WindowsFile *file = calloc(1, sizeof(*file));
    if (!file) {
        CloseHandle(handle);
        return -LINUX_ENOMEM;
    }
    // What a file system opens is on a disk. Asking the host costs a call, and Wine updates the
    // file's access time when asked.
    DWORD type = owner ? FILE_TYPE_DISK : GetFileType(handle) & ~FILE_TYPE_REMOTE, attributes = 0;
    int directory = type == FILE_TYPE_DISK && !nt_attributes(handle, &attributes) &&
                    (attributes & FILE_ATTRIBUTE_DIRECTORY);
    // What an open file keeps of its open flags: its access, status flags and O_DIRECTORY.
    uint64_t kept = ~(uint64_t)(KOPEN_CREAT | KOPEN_EXCL | KOPEN_NOCTTY | KOPEN_TRUNC | KOPEN_CLOEXEC | KOPEN_DIRECTORY);
    int flags = (int)(kflags & kept) | (directory ? KOPEN_DIRECTORY : 0);
    *file = (WindowsFile){.handle = handle, .owner = owner, .block = block, .flags = flags,
                          .properties = properties, .type = type, .restart = 1};
    atomic_init(&file->shared_status, NULL);
    int error = set_wait_mode(file, flags & ~KOPEN_NONBLOCK, flags);
    if (error) {
        file_close(file);
        return error;
    }
    *out = (GuestFdResource){.handle = (uintptr_t)handle, .metadata = file, .kind = GUEST_FILE_NATIVE,
                             .ops = &windows_file_ops};
    return 0;
}

void windows_file_set_hostfs(GuestFdResource *resource, KernelHostfs *hostfs) {
    if (resource->ops == &windows_file_ops) ((WindowsFile *)resource->metadata)->hostfs = hostfs;
}

const void *windows_file_owner(const GuestFdResource *resource) {
    return resource->ops == &windows_file_ops ? ((const WindowsFile *)resource->metadata)->owner : NULL;
}

int windows_serial_file(void *handle, unsigned port, uint64_t flags, const KernelBlockHooks *block,
                        GuestFdResource *out) {
    int error = windows_file_open(handle, flags, WINDOWS_FILE_OVERLAPPED, NULL, block, out);
    if (!error) ((WindowsFile *)out->metadata)->serial_port = port;
    return error;
}

int windows_file_is_serial(const GuestFdResource *resource) {
    return resource->ops == &windows_file_ops && ((const WindowsFile *)resource->metadata)->serial_port;
}

void *windows_file_handle(const GuestFdResource *resource) {
    return resource->ops == &windows_file_ops ? ((const WindowsFile *)resource->metadata)->handle : NULL;
}

int windows_files_install_standard(GuestFdTable *files, const KernelBlockHooks *block) {
    for (int fd = 0; fd < 3; ++fd) {
        GuestFdResource resource;
        int error = open_standard((uint32_t)fd, fd ? KOPEN_WRONLY : KOPEN_RDONLY, block, &resource);
        if (error > 0) continue;
        if (error) return error;
        error = guest_fd_install(files, fd, resource, 0);
        if (error < 0) return error;
    }
    return 0;
}

void windows_file_set_pipe(const GuestFdResource *resource, uint64_t pipe) {
    if (resource->ops == &windows_file_ops) ((WindowsFile *)resource->metadata)->pipe = pipe;
}

uint64_t windows_file_snapshot_key(const GuestFdResource *resource) {
    if (resource->ops != &windows_file_ops) return 0;
    WindowsFile *file = resource->metadata;
    return (uint64_t)file->status_id.generation << 32 | file->status_id.index;
}

int windows_file_tmpfile(const GuestFdResource *resource) {
    return resource->ops == &windows_file_ops && (((WindowsFile *)resource->metadata)->properties & WINDOWS_FILE_TMPFILE);
}

int windows_file_inherited_disk(const GuestFdResource *resource) {
    if (resource->ops != &windows_file_ops) return 0;
    WindowsFile *file = resource->metadata;
    return !file->owner && file->type == FILE_TYPE_DISK && kernel_object_valid(file->status_id) &&
           !(file->properties & (WINDOWS_FILE_STDIN | WINDOWS_FILE_STDIN << 1 | WINDOWS_FILE_STDIN << 2));
}

int windows_file_inherit(const GuestFdResource *resource, WindowsFileRecord *record) {
    if (resource->ops != &windows_file_ops) return 0;
    WindowsFile *file = resource->metadata;
    HANDLE process = GetCurrentProcess(), copy;
    if (!DuplicateHandle(process, file->handle, process, &copy, 0, TRUE, DUPLICATE_SAME_ACCESS)) return -LINUX_EMFILE;
    *record = (WindowsFileRecord){.handle = (uint64_t)(uintptr_t)copy, .flags = (uint64_t)flags_of(file),
                                  .properties = file->properties, .serial_port = file->serial_port,
                                  .description = file->type == FILE_TYPE_DISK ? windows_file_locks_share(&file->locks) : 0,
                                  .pipe = file->pipe};
    return 1;
}

// What a record says of the file besides its handle: its description to locks, its pipe.
static void adopt_rest(const WindowsFileRecord *record, GuestFdResource *out) {
    ((WindowsFile *)out->metadata)->properties |= record->properties & (WINDOWS_FILE_TMPFILE | WINDOWS_FILE_PROJECT);
    if (record->description) windows_file_locks_adopt(&((WindowsFile *)out->metadata)->locks, record->description);
    windows_file_set_pipe(out, record->pipe);
}

int windows_file_adopt(const WindowsFileRecord *record, const KernelBlockHooks *block, GuestFdResource *out) {
    if (record->serial_port)
        return windows_serial_file((HANDLE)(uintptr_t)record->handle, record->serial_port, record->flags, block, out);
    int error = windows_file_open((HANDLE)(uintptr_t)record->handle, record->flags, record->properties, NULL, block, out);
    if (!error) adopt_rest(record, out);
    return error;
}

// A handoff's file in the child: its mount's file again where the record names one (a directory
// of a host directory, which openat and fchdir use, as on a POSIX host), else an ownerless one.
static int adopt_handoff(const KernelFiles *files, const WindowsFileRecord *record, GuestFdResource *out) {
    int error = record->mount ? kernel_files_adopt(files, record->mount, (int64_t)record->handle, record->flags, out)
                              : -LINUX_ENOENT;
    if (error == -LINUX_ENOENT) return windows_file_adopt(record, files->block, out);
    if (!error) adopt_rest(record, out);
    return error;
}

int windows_file_snapshot_export(Instance *instance, const GuestFdResource *resource, WindowsFileRecord *record) {
    if (resource->ops != &windows_file_ops) return 0;
    WindowsFile *file = resource->metadata;
    int error = promote_status_in(file, instance);
    if (error) return error;
    int result = windows_file_inherit(resource, record);
    if (result > 0) record->status = file->status_id;
    return result;
}

int windows_file_snapshot_import(Instance *instance, const WindowsFileRecord *record,
                                 const KernelBlockHooks *block, GuestFdResource *out) {
    int32_t pid = instance->objects->processes->self;
    int error = kernel_object_hold(instance->objects, record->status, pid, 0);
    if (error) {
        CloseHandle((HANDLE)(uintptr_t)record->handle);
    } else {
        KernelDescriptionStatus *status = kernel_description_status(instance->objects, record->status);
        if (!status) {
            CloseHandle((HANDLE)(uintptr_t)record->handle);
            (void)kernel_object_hold(instance->objects, record->status, pid, 1);
            return -LINUX_ESTALE;
        }
        error = windows_file_adopt(record, block, out);
        if (!error) bind_status(out->metadata, instance, record->status, status);
        else (void)kernel_object_hold(instance->objects, record->status, pid, 1);
    }
    return error;
}

static int handoff_put(const KernelFiles *files, const GuestFdResource *resource, int share_description,
                       int64_t *handle, SnapshotWriter *out) {
    if (resource->ops != &windows_file_ops) return 0;
    WindowsFile *file = resource->metadata;
    // vfork+exec writes its handoff before reserving the child's hold. Publish the description ID
    // for the stream here, then file_fork_prepare reserves the hold before starting the child.
    if (share_description) {
        int error = promote_status(file);
        if (error) return error;
    }
    WindowsFileRecord record;
    int inherited = windows_file_inherit(resource, &record);
    if (inherited <= 0) return inherited;
    if (share_description) record.status = file->status_id;
    record.mount = file->owner && !record.serial_port ? kernel_files_mount_key(files, resource) : 0;
    *handle = (int64_t)record.handle;
    snapshot_put_bytes(out, &record, sizeof(record)); // read by the same build
    return 1;
}

static int handoff_get(KernelFiles *files, Instance *instance, int64_t handle, SnapshotReader *in,
                       GuestFdResource *out) {
    WindowsFileRecord record;
    snapshot_get_bytes(in, &record, sizeof(record));
    if (in->error) return in->error;
    record.handle = (uint64_t)handle;
    if (!kernel_object_valid(record.status)) return adopt_handoff(files, &record, out);
    KernelObjects *objects = instance ? instance->objects : NULL;
    KernelDescriptionStatus *status = kernel_description_status(objects, record.status);
    if (!status) {
        CloseHandle((HANDLE)(uintptr_t)record.handle);
        return -LINUX_ESTALE;
    }
    // A parent may change the flags while the child starts. Use the live flags when opening its
    // wrapper, including for a pipe handle whose wait mode Windows configures from those flags.
    kernel_ptable_lock_word(objects->processes, &status->lock);
    record.flags = atomic_load(&status->flags);
    int error = adopt_handoff(files, &record, out);
    if (!error) bind_status(out->metadata, instance, record.status, status);
    kernel_ptable_unlock_word(&status->lock);
    return error;
}

static void handoff_drop(int64_t handle) { CloseHandle((HANDLE)(uintptr_t)handle); }

const KernelHandoffFiles windows_file_handoff = {.put = handoff_put, .get = handoff_get, .drop = handoff_drop};
