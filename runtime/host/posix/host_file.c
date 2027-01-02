// Host files of a POSIX host as guest open files (host_file.h).

#include "host_file.h"
#include "host/posix/errno_map.h"
#include "core/event/pipe.h"
#include "core/task/exec_record.h"
#include "core/fd/file_lock.h"
#include "../../core/fs/kernfs.h"
#include "../../core/fs/listing.h"
#include "../../core/guest.h"
#include "../../core/host_unnamed.h"
#include "core/fd/owner.h"
#include "core/task/cred.h"
#include "core/instance/instance.h"
#include "core/snapshot/snapshot.h"
#include "core/task/sys_signal.h"
#include "core/event/shared_pipe.h"
#include "core/fs/tmpfs.h"
#include "core/instance/instance.h"
#include "core/snapshot/session_coord.h"
#include "core/task/task.h"
#include "core/util/debug_options.h"
#include "ipc.h"
#include "waiting_call.h"

#include <assert.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/xattr.h>
#include <unistd.h>
#ifdef __linux__
#include <sys/sysmacros.h>
#include <sys/vfs.h>
#include <time.h>
#elif defined(__APPLE__)
#include <sys/mount.h>
#endif

typedef struct {
    int fd;
    const void *owner;
    int (*read_owner)(const void *, int, KernelOwner *);
    const HostFileGuard *guard; // its file system's (host_file_set_guard), or NULL
    KernelHostfs *hostfs; // a host directory's file: the hostfs over it (host_file_set_hostfs)
    // A pipe restored from a snapshot that recorded a guest inode owner.
    int has_pipe_owner;
    uint32_t pipe_uid, pipe_gid;
    const KernelBlockHooks *block;
    int kind; // atomic: file_kind's answer, 0 before it is asked
    uint64_t inode; // known with it
    // The instance's open file description, once it is one (bind_description), and this process's
    // wrapper of it (KernelFileOps.description_created), which the process's wrappers find by it.
    KernelObjects *objects;
    KernelObjectId poll_id;
    GuestDescriptionFiles *wrappers;
    GuestFileDescription *wrapper;
    KernelHostReadySource readiness;
    // A directory's listing (core/fs/listing.h), from the first getdents on.
    KernelListing listing;
    int listing_started;
#ifndef __linux__
    DIR *entries;
    int64_t entry_position, entries_seen;
    long *entry_checkpoints;
    size_t checkpoint_count, checkpoint_capacity;
#endif
    // Linux: which terminal it is (file_terminal), once looked at.
    int terminal_known, master;
    uint32_t terminal;
    // An unnamed file that keeps a staging name (core/host_unnamed.h), and the directory it was
    // made in, when this process made it.
    int unnamed;
    char *origin;
    // A serial port the instance gave the guest (host_serial_file): the guest's port, 0 for others.
    unsigned serial;
} HostFile;

// The instance's serial ports, by which a file another process hands over is told one (handoff_get).
static const HostSerialConfig *serial_ports;

static int64_t result_of(int64_t value) { return value < 0 ? -(int64_t)linux_errno_from_posix(errno) : value; }

static void block_begin(const HostFile *file) {
    if (file->block && file->block->unlock_before_sleep) file->block->unlock_before_sleep(file->block->ctx);
}

static void block_end(const HostFile *file) {
    if (file->block && file->block->lock_after_sleep) file->block->lock_after_sleep(file->block->ctx);
}

// A host call that may sleep for long (a read of an empty pipe, a lock that waits): one that a
// guest signal ends (waiting_call.h).
static long waiting_call(long number, uint64_t a0, uint64_t a1, uint64_t a2) {
    const uint64_t args[6] = {a0, a1, a2};
    return host_posix_waiting_call(number, args);
}

enum { WAIT_READ = SYS_read, WAIT_WRITE = SYS_write, WAIT_FLOCK = SYS_flock, WAIT_FCNTL = SYS_fcntl };

// What the FD is, which never changes: looked at once (one fstat), for every question an open
// file is asked about it (positioned I/O, its position's lock, a terminal, reads held).
enum {
    FILE_REGULAR = 1,
    FILE_DIRECTORY,
    FILE_POSITIONED, // anything else with a position: a device that is not a terminal
    FILE_STREAM,     // a FIFO or a socket
    FILE_TERMINAL,
};

// The FD's FILE_* kind, or a negative Linux errno from fstat. Asked by threads of a process at
// once (KernelFileOps.concurrent): each finds the same answer.
static int file_kind(HostFile *file) {
    int kind = __atomic_load_n(&file->kind, __ATOMIC_ACQUIRE);
    if (!kind) {
        struct stat status;
        if (fstat(file->fd, &status) < 0) return (int)result_of(-1);
        mode_t type = status.st_mode & S_IFMT;
        kind = type == S_IFREG                     ? FILE_REGULAR
               : type == S_IFDIR                   ? FILE_DIRECTORY
               : type == S_IFIFO || type == S_IFSOCK ? FILE_STREAM
               : type == S_IFCHR && isatty(file->fd) ? FILE_TERMINAL
                                                   : FILE_POSITIONED;
        __atomic_store_n(&file->inode, (uint64_t)status.st_ino, __ATOMIC_RELAXED);
        __atomic_store_n(&file->kind, kind, __ATOMIC_RELEASE);
    }
    return kind;
}

// ---- Guarded files (HostFileGuard) ---------------------------------------------------------------

// Guards by the owner of their files: a worker has one for each such mount.
enum { GUARDS = 64 };
static struct {
    const void *owner;
    const HostFileGuard *guard;
} guards[GUARDS];

void host_file_set_guard(const void *owner, const HostFileGuard *guard) {
    size_t at = 0;
    while (at < GUARDS && guards[at].owner && guards[at].owner != owner) ++at;
    assert(at < GUARDS);
    if (at < GUARDS) guards[at].owner = owner, guards[at].guard = guard;
}

static const HostFileGuard *guard_of(const void *owner) {
    for (size_t at = 0; owner && at < GUARDS && guards[at].owner; ++at)
        if (guards[at].owner == owner) return guards[at].guard;
    return NULL;
}

// A regular file with a guard: a FIFO's write may wait, and changes no file.
static int is_guarded(HostFile *file) { return file->guard && file_kind(file) == FILE_REGULAR; }

// Writes at `offset`, or at the file's position (-1), which it moves then. The guard says where that
// is, so that what it kept of the write is where the bytes go.
static int64_t guarded_write(HostFile *file, const void *buffer, size_t length, int64_t offset) {
    if (!length) return 0;
    HostFileChange change = {.kind = HOST_FILE_WRITE, .fd = file->fd};
    int64_t result;
    int error;
    do {
        change.offset = offset;
        change.length = length;
        if ((error = file->guard->begin(file->guard->context, &change))) return error;
        result = result_of(pwrite(file->fd, buffer, (size_t)change.length, (off_t)change.offset));
        if (offset < 0 && result > 0 && lseek(file->fd, (off_t)(change.offset + result), SEEK_SET) < 0) result = result_of(-1);
    } while (file->guard->end(file->guard->context, &change, result));
    if (change.synchronous && result > 0 && (error = file->guard->sync(file->guard->context, file->fd))) return error;
    return result;
}

// Reads at `offset`, or at the file's position (-1), which it moves then. -LINUX_EAGAIN, without `wait`, when
// the bytes are to be waited for: nothing was read.
static int64_t guarded_read(HostFile *file, void *buffer, size_t length, int64_t offset, int wait) {
    if (!length) return 0;
    const HostFileGuard *guard = file->guard;
    HostFileRead asked = {.fd = file->fd, .inode = __atomic_load_n(&file->inode, __ATOMIC_RELAXED), .wait = wait};
    for (;;) {
        asked.offset = offset >= 0 ? offset : lseek(file->fd, 0, SEEK_CUR);
        if (asked.offset < 0) return result_of(-1);
        asked.length = length;
        int error = guard->begin_read(guard->context, &asked);
        if (error) return error;
        int64_t result = result_of(offset >= 0 ? pread(file->fd, buffer, length, (off_t)offset) : read(file->fd, buffer, length));
        if (result <= 0 || !guard->end_read(guard->context, &asked)) return result;
        // The same bytes again: the position is past them.
        offset = asked.offset;
        length = (size_t)result;
        asked.wait = 1;
    }
}

// The same, letting the process's locks go only when there is something to wait for.
static int64_t waiting_read(HostFile *file, void *buffer, size_t length, int64_t offset) {
    int64_t result = guarded_read(file, buffer, length, offset, 0);
    if (result != -LINUX_EAGAIN) return result;
    block_begin(file);
    result = guarded_read(file, buffer, length, offset, 1);
    block_end(file);
    return result;
}

static int64_t file_read(void *object, void *buffer, size_t length, unsigned open_flags) {
    (void)open_flags;
    HostFile *file = object;
    if (is_guarded(file)) return waiting_read(file, buffer, length, -1);
    block_begin(file);
    ssize_t count = waiting_call(WAIT_READ, (uint64_t)file->fd, (uint64_t)(uintptr_t)buffer, length);
    int64_t result = result_of(count);
    block_end(file);
    if (result > 0) kernel_host_ready_refresh(&file->readiness);
    return result;
}

static int64_t file_write(void *object, const void *buffer, size_t length, unsigned open_flags) {
    (void)open_flags;
    HostFile *file = object;
    if (is_guarded(file)) {
        block_begin(file);
        int64_t written = guarded_write(file, buffer, length, -1);
        block_end(file);
        return written;
    }
    // The caller's open file reference keeps a registered readiness source alive across the
    // host call. Check the first registration under the process lock.
    int registered = file->readiness.local != NULL;
    block_begin(file);
    ssize_t count = waiting_call(WAIT_WRITE, (uint64_t)file->fd, (uint64_t)(uintptr_t)buffer, length);
    int64_t result = result_of(count);
    if (result > 0) {
        if (!registered) {
            // A concurrent epoll_ctl can register this file while the native write is in flight.
            block_end(file);
            if (!file->readiness.local) return result;
            block_begin(file);
        }
        kernel_host_ready_refresh(&file->readiness);
    }
    block_end(file);
    return result;
}

static int64_t file_pread_raw(HostFile *file, void *buffer, size_t length, int64_t offset) {
    return result_of(pread(file->fd, buffer, length, (off_t)offset));
}

static int64_t file_pread(void *object, void *buffer, size_t length, int64_t offset) {
    if (is_guarded(object)) return waiting_read(object, buffer, length, offset);
    HostFile *file = object;
    block_begin(file);
    int64_t result = file_pread_raw(file, buffer, length, offset);
    block_end(file);
    return result;
}

// Around a change of another kind: begin_change's 0 goes with one end_change.
static int begin_change(const HostFile *file, HostFileChangeKind kind, int64_t offset, HostFileChange *change) {
    *change = (HostFileChange){.kind = kind, .fd = file->fd, .offset = offset};
    return file->guard ? file->guard->begin(file->guard->context, change) : 0;
}

static int end_change(const HostFile *file, HostFileChange *change, int64_t result) {
    if (file->guard) (void)file->guard->end(file->guard->context, change, result);
    return (int)result;
}

int host_file_prepare_mapping(const GuestFdResource *resource, int writable) {
    if (!resource || resource->ops != &host_file_ops) return 0;
    HostFile *file = resource->metadata;
    return is_guarded(file) ? file->guard->map(file->guard->context, file->fd, writable) : 0;
}

#ifdef __linux__
// KernelFileOps.copy_range: the host's kernel copies (and on a file system that can, shares the
// blocks). What it will not copy between these two (other file systems, files it has no copy
// for) core/ copies itself (-EXDEV).
static int64_t file_copy_range(void *object, int64_t *in_offset, void *out, int64_t *out_offset, size_t length) {
#ifdef __ANDROID__
    // Android 10's untrusted_app seccomp filter kills processes with SIGSYS on SYS_copy_file_range (285).
    (void)object;
    (void)in_offset;
    (void)out;
    (void)out_offset;
    (void)length;
    return -LINUX_EXDEV;
#else
    const HostFile *from = object, *to = out;
    if (from->guard || to->guard) return -LINUX_EXDEV; // core/ reads and writes them, through the guard
    loff_t in_at = in_offset ? *in_offset : 0, out_at = out_offset ? *out_offset : 0;
    long copied = syscall(SYS_copy_file_range, from->fd, in_offset ? &in_at : NULL, to->fd, out_offset ? &out_at : NULL,
                          length, 0u);
    if (copied < 0) {
        int error = errno;
        return error == EXDEV || error == EINVAL || error == EOPNOTSUPP || error == ENOSYS || error == EBADF
                   ? -LINUX_EXDEV
                   : -linux_errno_from_posix(error);
    }
    if (in_offset) *in_offset = in_at;
    if (out_offset) *out_offset = out_at;
    return copied;
#endif
}
#endif

static int file_positioned_io(void *object) {
    int kind = file_kind(object);
    return kind < 0 ? kind : kind == FILE_STREAM || kind == FILE_TERMINAL ? -LINUX_ESPIPE : 0;
}

// A regular file's read does not wait for long: read straight into the caller's memory, holding
// its locks, as pread does (KernelFileOps.read_held). The host's read fails with EFAULT where it
// cannot write the buffer, having taken nothing, or returns what it read before it.
static int file_read_held(void *object, void *buffer, size_t length, int64_t offset, int64_t *result) {
    HostFile *file = object;
    if (is_guarded(file)) {
        *result = guarded_read(file, buffer, length, offset, 0);
        return *result != -LINUX_EAGAIN;
    }
    if (offset >= 0) {
        *result = file_pread_raw(file, buffer, length, offset);
        return 1;
    }
    if (file_kind(file) != FILE_REGULAR) return 0;
    *result = result_of(read(file->fd, buffer, length));
    return 1;
}

// The host keeps a regular file's offset, but core/ moves it in more than one host call (a read
// in chunks), and a directory's listing is this object's: both one at a time per description.
// A pipe, socket or terminal has no position.
static unsigned file_atomic_position(void *object) {
    int kind = file_kind(object);
    return kind < 0 || kind == FILE_REGULAR || kind == FILE_DIRECTORY ? KERNEL_POSITION_ATOMIC : 0;
}

// The page cache's pages, copy-on-write, of which the loader touches only those it reads: an
// ELF file's headers, segments and symbols, not its debugging sections.
static const unsigned char *file_view(void *object, size_t size) {
    if (is_guarded(object)) return NULL; // the loader reads it
    void *view = mmap(NULL, size, PROT_READ, MAP_PRIVATE, ((HostFile *)object)->fd, 0);
    return view == MAP_FAILED ? NULL : view;
}

static void file_unview(const unsigned char *view, size_t size) {
    munmap((void *)view, size);
}

static int64_t file_pwrite_raw(HostFile *file, const void *buffer, size_t length, int64_t offset) {
    return result_of(pwrite(file->fd, buffer, length, (off_t)offset));
}

static int64_t file_pwrite(void *object, const void *buffer, size_t length, int64_t offset) {
    if (is_guarded(object)) return guarded_write(object, buffer, length, offset);
    HostFile *file = object;
    block_begin(file);
    int64_t result = file_pwrite_raw(file, buffer, length, offset);
    block_end(file);
    return result;
}

static int file_write_held(void *object, const void *buffer, size_t length, int64_t offset, int64_t *result) {
    HostFile *file = object;
    if (offset >= 0) {
        *result = file_pwrite_raw(file, buffer, length, offset);
        return 1;
    }
    if (file_kind(file) != FILE_REGULAR) return 0;
    *result = file->guard ? guarded_write(file, buffer, length, -1) : result_of(write(file->fd, buffer, length));
    return 1;
}

// ---- Directories: the host's side of core/fs/listing.h ------------------------------------------

#ifdef __linux__
// getdents64 as it is: its records are Linux's, its d_off the file system's own cookies, which
// lseek on the descriptor takes.
static int64_t listing_read(void *object, void *buffer, size_t cap) {
    const HostFile *file = object;
    int64_t size = result_of(syscall(SYS_getdents64, file->fd, buffer, cap));
    enum { LENGTH_AT = 16 }; // of a record, whose first word is the inode number
    for (int64_t at = 0; file->guard && at < size;) {
        unsigned char *record = (unsigned char *)buffer + at;
        uint64_t inode;
        uint16_t length;
        memcpy(&inode, record, sizeof(inode));
        memcpy(&length, record + LENGTH_AT, sizeof(length));
        inode = file->guard->number(file->guard->context, inode);
        memcpy(record, &inode, sizeof(inode));
        at += length;
    }
    return size;
}

static int listing_seek(void *object, int64_t cookie) {
    return lseek(((HostFile *)object)->fd, (off_t)cookie, SEEK_SET) < 0 ? (int)result_of(-1) : 0;
}

static int64_t listing_tell(void *object) { return result_of(lseek(((HostFile *)object)->fd, 0, SEEK_CUR)); }
#else
// Darwin's telldir allocates a bookmark in libc. Keep one every 128 entries and
// use entry positions as guest cookies. A seek replays at most one interval.
enum {
    DIR_CHECKPOINT_INTERVAL = 128,
    DIR_MAX_RECORD = (19 + sizeof(((struct dirent *)0)->d_name) + 7) & ~7,
};
_Static_assert(DIR_MAX_RECORD <= KERNEL_LISTING_BATCH, "a directory record must fit in a batch");

static int listing_checkpoint(HostFile *file) {
    size_t index = (size_t)(file->entry_position / DIR_CHECKPOINT_INTERVAL);
    if (index < file->checkpoint_count) return 0;
    if (file->checkpoint_count == file->checkpoint_capacity) {
        size_t capacity = file->checkpoint_capacity ? file->checkpoint_capacity * 2 : 4;
        long *checkpoints = realloc(file->entry_checkpoints, capacity * sizeof(*checkpoints));
        if (!checkpoints) return -LINUX_ENOMEM;
        file->entry_checkpoints = checkpoints;
        file->checkpoint_capacity = capacity;
    }
    long bookmark = telldir(file->entries);
    if (bookmark < 0) return -LINUX_ENOMEM;
    file->entry_checkpoints[file->checkpoint_count++] = bookmark;
    return 0;
}

static int64_t listing_read_entries(void *object, void *buffer, size_t cap) {
    HostFile *file = object;
    if (!file->entries) {
        int copy = dup(file->fd);
        if (copy < 0) return result_of(-1);
        if (!(file->entries = fdopendir(copy))) {
            int error = errno;
            close(copy);
            return -linux_errno_from_posix(error);
        }
        rewinddir(file->entries);
    }
    size_t used = 0;
    // Leave enough space before advancing the host stream so no record needs
    // to be copied into a separate read-ahead slot.
    while (cap - used >= DIR_MAX_RECORD) {
        if (file->entry_position % DIR_CHECKPOINT_INTERVAL == 0) {
            int error = listing_checkpoint(file);
            if (error) {
                if (!used) return error;
                break;
            }
        }
        errno = 0;
        struct dirent *entry = readdir(file->entries);
        if (!entry) {
            if (errno && !used) return result_of(-1);
            break;
        }
        ++file->entry_position;
        used += kernel_dirent64((unsigned char *)buffer + used, cap - used, (uint64_t)entry->d_ino,
                                file->entry_position, entry->d_type, entry->d_name);
    }
    if (file->entries_seen < file->entry_position) file->entries_seen = file->entry_position;
    return (int64_t)used;
}

static int listing_seek(void *object, int64_t cookie) {
    HostFile *file = object;
    if (!cookie) {
        if (file->entries) rewinddir(file->entries);
        file->checkpoint_count = 0;
        file->entries_seen = file->entry_position = 0;
        return 0;
    }
    if (cookie > file->entries_seen) return -LINUX_EINVAL;
    if (cookie == file->entry_position) return 0;
    size_t index = (size_t)(cookie / DIR_CHECKPOINT_INTERVAL);
    // The last entry can end at a checkpoint that has yet to be recorded.
    if (index == file->checkpoint_count) --index;
    long previous = telldir(file->entries);
    if (previous < 0) return -LINUX_ENOMEM;
    seekdir(file->entries, file->entry_checkpoints[index]);
    for (int64_t position = (int64_t)index * DIR_CHECKPOINT_INTERVAL; position < cookie; ++position) {
        if (!readdir(file->entries)) {
            seekdir(file->entries, previous);
            return -LINUX_EINVAL;
        }
    }
    file->entry_position = cookie;
    return 0;
}
#endif

// A directory of a host directory file system (dir_fs.h): its entries' records, as core/fs/listing.h
// asks for marker files.
static int listing_record(void *object, const char *name, KernelOwner *out) {
    HostFile *file = object;
    if (!file->hostfs || (!*name && !kernel_hostfs_nonliteral_possible(file->hostfs))) return 0;
    return host_owner_read_at(file->fd, *name ? name : ".", out);
}

static const KernelListingSource listing_source = {
    .record = listing_record,
#ifdef __linux__
    .read = listing_read,
#else
    .read = listing_read_entries,
#endif
    .seek = listing_seek,
#ifdef __linux__
    .tell = listing_tell,
#endif
};

static int64_t file_lseek(void *object, int64_t offset, int whence) {
    HostFile *file = object;
    // A directory: positions are those getdents gave out.
    if (file->listing_started) {
#ifdef __linux__
        return kernel_listing_seek(&file->listing, &listing_source, file, offset, whence);
#else
        // An invalid guest cookie must leave the buffered entries available.
        KernelListing listing = file->listing;
        int64_t result = kernel_listing_seek(&listing, &listing_source, file, offset, whence);
        if (result >= 0) file->listing = listing;
        return result;
#endif
    }
    // SEEK_DATA and SEEK_HOLE are the host's, which knows the file's holes; their numbers are
    // Linux's (3, 4) on Linux, the other way round on Darwin.
    if ((whence == KERNEL_SEEK_DATA || whence == KERNEL_SEEK_HOLE) && is_guarded(file)) {
        // Some of its holes are bytes that are elsewhere: it is said to have none.
        struct stat status;
        if (fstat(file->fd, &status)) return result_of(-1);
        int64_t found = kernel_seek_data_hole((int64_t)status.st_size, offset, whence);
        return found < 0 ? found : result_of(lseek(file->fd, (off_t)found, SEEK_SET));
    }
    if (whence == KERNEL_SEEK_DATA || whence == KERNEL_SEEK_HOLE) {
#if defined(SEEK_DATA) && defined(SEEK_HOLE)
        whence = whence == KERNEL_SEEK_DATA ? SEEK_DATA : SEEK_HOLE;
#else
        struct stat status;
        if (fstat(file->fd, &status)) return result_of(-1);
        int64_t found = kernel_seek_data_hole((int64_t)status.st_size, offset, whence);
        return found < 0 ? found : result_of(lseek(file->fd, (off_t)found, SEEK_SET));
#endif
    } else if (whence > SEEK_END) {
        return -LINUX_EINVAL;
    }
    int64_t result = result_of(lseek(file->fd, (off_t)offset, whence));
#ifdef __linux__
    // Where a listing that starts later starts: the host's position, which is its cookie.
    if (result >= 0) file->listing.position = result;
#endif
    return result;
}

static int64_t file_getdents(void *object, void *buffer, size_t capacity) {
    HostFile *file = object;
    int64_t result = kernel_listing_read(&file->listing, &listing_source, file, buffer, capacity);
    // Not a directory (ENOTDIR, EBADF): lseek stays the host's.
    if (result >= 0 || result == -LINUX_EINVAL) file->listing_started = 1;
    return result;
}

static int file_ftruncate(void *object, int64_t length) {
    HostFile *file = object;
    if (!is_guarded(file)) return (int)result_of(ftruncate(file->fd, (off_t)length));
    HostFileChange change;
    int error = begin_change(file, HOST_FILE_RESIZE, length, &change);
    return error ? error : end_change(file, &change, result_of(ftruncate(file->fd, (off_t)length)));
}

// Terminal requests: Linux's own on a Linux host, where the argument layouts are the same. Other
// hosts translate termios in their terminal objects instead.
static int64_t file_ioctl(void *object, uint32_t request, void *argument) {
    HostFile *file = object;
    if (request == KERNEL_FIONREAD) {
        int available = 0;
        if (ioctl(file->fd, FIONREAD, &available)) return result_of(-1);
        memcpy(argument, &available, sizeof(available));
        return 0;
    }
#ifdef __linux__
    return result_of(ioctl(file->fd, request, argument));
#else
    return -LINUX_ENOTTY;
#endif
}

// A Linux host's terminals: the process table keeps their job control by the guest's groups and
// sessions (core/task/sys_process.h), the host's never change. A terminal's id is its device number as
// Linux encodes it (new_encode_dev), a pseudo-terminal master's its replica's, /dev/pts/N.
static uint32_t file_terminal(void *object, int *master) {
    HostFile *file = object;
    if (file->serial) {
        // The guest's device number for it, as /dev lists it: the host's may be another.
        KernelStat status;
        kernel_serial_stat(file->serial, &status);
        *master = 0;
        return (uint32_t)status.rdev;
    }
#ifdef __linux__
    if (!__atomic_load_n(&file->terminal_known, __ATOMIC_ACQUIRE)) {
        enum { PTMX_MAJOR = 5, PTMX_MINOR = 2, PTS_MAJOR = 136 };
        struct stat status;
        unsigned pty = 0;
        uint32_t id = 0;
        if (file_kind(file) == FILE_TERMINAL && !fstat(file->fd, &status)) {
            unsigned major_number = major(status.st_rdev), minor_number = minor(status.st_rdev);
            file->master = major_number == PTMX_MAJOR && minor_number == PTMX_MINOR;
            if (file->master && !ioctl(file->fd, TIOCGPTN, &pty)) major_number = PTS_MAJOR, minor_number = pty;
            id = (minor_number & 0xff) | (major_number << 8) | ((minor_number & ~0xffu) << 12);
        }
        file->terminal = id;
        __atomic_store_n(&file->terminal_known, 1, __ATOMIC_RELEASE);
    }
    *master = file->master;
    return file->terminal;
#else
    (void)file;
    *master = 0;
    return 0;
#endif
}

static int file_get_flags(void *object) {
    const HostFile *file = object;
    int flags = fcntl(file->fd, F_GETFL);
    if (flags < 0) return (int)result_of(-1);
#ifdef __linux__
    if (flags & O_PATH) return KOPEN_PATH | (flags & O_DIRECTORY ? KOPEN_DIRECTORY : 0) |
                               (flags & O_NOFOLLOW ? KOPEN_NOFOLLOW : 0);
#endif
    int access = flags & O_ACCMODE;
    unsigned largefile = 0, directory = 0;
#ifdef __linux__
    // Linux's F_GETFL keeps O_DIRECTORY of the open, as the host's does.
    if (flags & O_DIRECTORY) directory = KOPEN_DIRECTORY;
    // A path opened by a Linux filesystem keeps the kernel's large-file bit.
    // The libc's O_LARGEFILE macro may be zero on a 64-bit host.
#ifdef __x86_64__
    if (file->owner && (flags & X86_O_LARGEFILE)) largefile = KOPEN_LARGEFILE;
#else
    if (file->owner && (flags & KOPEN_LARGEFILE)) largefile = KOPEN_LARGEFILE;
#endif
#endif
    return (access == O_WRONLY ? KOPEN_WRONLY : access == O_RDWR ? KOPEN_RDWR : KOPEN_RDONLY) |
           largefile | directory | (flags & O_APPEND ? KOPEN_APPEND : 0) | (flags & O_NONBLOCK ? KOPEN_NONBLOCK : 0);
}

static int file_set_flags(void *object, unsigned open_flags) {
    HostFile *file = object;
    int flags = fcntl(file->fd, F_GETFL);
    if (flags < 0) return (int)result_of(-1);
    flags &= ~(O_APPEND | O_NONBLOCK);
    flags |= (open_flags & KOPEN_APPEND ? O_APPEND : 0) | (open_flags & KOPEN_NONBLOCK ? O_NONBLOCK : 0);
    return (int)result_of(fcntl(file->fd, F_SETFL, flags));
}

static KernelTimespec timespec_of(time_t sec, long nsec) { return (KernelTimespec){(int64_t)sec, nsec}; }

// The worker's host user and group, which never change while it runs: asked once, not with every
// stat. A race between two first callers writes the same values.
static uid_t host_uid(void) {
    static _Atomic long known = -1;
    long uid = known;
    if (uid < 0) known = uid = (long)getuid();
    return (uid_t)uid;
}

static gid_t host_gid(void) {
    static _Atomic long known = -1;
    long gid = known;
    if (gid < 0) known = gid = (long)getgid();
    return (gid_t)gid;
}

void host_stat_to_kernel(const struct stat *host, KernelStat *out) {
    *out = (KernelStat){
        .dev = (uint64_t)host->st_dev,
        .ino = (uint64_t)host->st_ino,
        .nlink = (uint64_t)host->st_nlink,
        .mode = (uint32_t)host->st_mode,
#ifdef __APPLE__
        .uid = host->st_uid == host_uid() ? kernel_identity()->uid : (host->st_uid < 500 ? (uint32_t)host->st_uid : 0),
        .gid = host->st_gid == host_gid() ? kernel_identity()->gid : (host->st_gid < 500 ? (uint32_t)host->st_gid : 0),
#else
        .uid = host->st_uid == host_uid() ? kernel_identity()->uid : 0,
        .gid = host->st_gid == host_gid() ? kernel_identity()->gid : 0,
#endif
        .rdev = (uint64_t)host->st_rdev,
        .size = (int64_t)host->st_size,
        .blksize = (int64_t)host->st_blksize,
        .blocks = (int64_t)host->st_blocks,
#ifdef __APPLE__
        .atime = timespec_of(host->st_atimespec.tv_sec, host->st_atimespec.tv_nsec),
        .mtime = timespec_of(host->st_mtimespec.tv_sec, host->st_mtimespec.tv_nsec),
        .ctime = timespec_of(host->st_ctimespec.tv_sec, host->st_ctimespec.tv_nsec),
        .btime = timespec_of(host->st_birthtimespec.tv_sec, host->st_birthtimespec.tv_nsec),
        .has_btime = 1,
#else
        .atime = timespec_of(host->st_atim.tv_sec, host->st_atim.tv_nsec),
        .mtime = timespec_of(host->st_mtim.tv_sec, host->st_mtim.tv_nsec),
        .ctime = timespec_of(host->st_ctim.tv_sec, host->st_ctim.tv_nsec),
#endif
        .dev_major = (uint32_t)major(host->st_dev),
        .dev_minor = (uint32_t)minor(host->st_dev),
        .rdev_major = (uint32_t)major(host->st_rdev),
        .rdev_minor = (uint32_t)minor(host->st_rdev),
    };
}

// ---- Owners (core/fd/owner.h) ------------------------------------------------------------------------
//
// The owner of a host file that the guest gave it is in the file's KERNEL_OWNER_XATTR attribute;
// a file without one is the standard user's. Linux and macOS keep user attributes on regular
// files and directories; a symbolic link or a special file has none.

const DebugOptionInfo host_file_debug_options[] = {
    {"test-owner-unsupported", NULL, "for tests: the host file system keeps no owner records"},
    {NULL, NULL, NULL},
};

static int host_file_caged;
static int (*fchmod_broker)(int fd, unsigned mode);
static int (*fchmodat_broker)(int dir, const char *name, unsigned mode);
static HostOwnerBroker owner_broker;
static HostXattrBroker xattr_broker;
static HostInternalXattrBroker internal_xattr_broker;
static int (*futimens_broker)(int fd, const struct timespec times[2]);
static ssize_t (*fd_locks_broker)(int fd, char *out, size_t cap);

void host_file_set_caged(int caged) { host_file_caged = caged; }
int host_file_is_caged(void) { return host_file_caged; }
// A cage whose worker opens no host path itself (Linux without Landlock): its broker opens a
// descriptor's file again for it (reopen_file).
static int (*reopen_broker)(int fd, int host_flags);
void host_file_set_reopen_broker(int (*fn)(int fd, int host_flags)) { reopen_broker = fn; }
void host_file_set_fchmod_broker(int (*fn)(int fd, unsigned mode)) { fchmod_broker = fn; }
void host_file_set_fchmodat_broker(int (*fn)(int dir, const char *name, unsigned mode)) { fchmodat_broker = fn; }
void host_file_set_owner_broker(HostOwnerBroker broker) { owner_broker = broker; }
void host_file_set_xattr_broker(HostXattrBroker broker) { xattr_broker = broker; }
void host_file_set_internal_xattr_broker(HostInternalXattrBroker broker) { internal_xattr_broker = broker; }
void host_file_set_futimens_broker(int (*fn)(int fd, const struct timespec times[2])) { futimens_broker = fn; }
void host_file_set_fd_locks_broker(ssize_t (*fn)(int fd, char *out, size_t cap)) { fd_locks_broker = fn; }

// No records are kept: --debug test-owner-unsupported (a host file system without attributes, for
// the tests of what a chown does there), or a caged worker that no broker keeps them for.
static int owner_unsupported(void) {
    if (host_file_caged && !owner_broker) return 1;
    static int known = -1;
    if (known < 0) known = debug_option("test-owner-unsupported") != NULL;
    return known;
}

static int no_attribute(int error) {
#ifdef ENOATTR
    if (error == ENOATTR) return 1;
#endif
    // ENOTSUP and EOPNOTSUPP are one number on Linux, two on macOS.
    return error == ENODATA || error == ENOTSUP || error == EOPNOTSUPP || error == EPERM || error == ENOENT; // NOLINT(misc-redundant-expression)
}

// A file named by directory `dir` and `name` (".": the directory itself, or any open file), as the
// host's path calls take it. Linux names it through /proc/self/fd, which also reaches a descriptor
// opened with O_PATH. -1 with errno.
typedef struct {
    char path[KERNEL_PATH_MAX + 64];
    int nofollow;
} OwnerName;

static int owner_name(int dir, const char *name, int nofollow, OwnerName *out) {
    out->nofollow = nofollow;
#ifdef __linux__
    int length = strcmp(name, ".") ? snprintf(out->path, sizeof(out->path), "/proc/thread-self/fd/%d/%s", dir, name)
                                   : snprintf(out->path, sizeof(out->path), "/proc/thread-self/fd/%d", dir);
    if (!strcmp(name, ".")) out->nofollow = 0; // the magic link is the file
#else
    char directory[PATH_MAX];
    if (fcntl(dir, F_GETPATH, directory)) return -1;
    int length = strcmp(name, ".") ? snprintf(out->path, sizeof(out->path), "%s/%s", directory, name)
                                   : snprintf(out->path, sizeof(out->path), "%s", directory);
#endif
    if (length < 0 || (size_t)length >= sizeof(out->path)) {
        errno = ENAMETOOLONG;
        return -1;
    }
    return 0;
}

// The attribute an op is on: the record, or, for HOST_OWNER_PROBE, one that no file has, removed.
static const char *attribute_of(HostOwnerOp op) { return op == HOST_OWNER_PROBE ? HOST_OWNER_PROBE_XATTR : KERNEL_OWNER_XATTR; }

static ssize_t path_attribute(const OwnerName *file, HostOwnerOp op, void *value, size_t size) {
    const char *attribute = attribute_of(op);
#ifdef __APPLE__
    int options = file->nofollow ? XATTR_NOFOLLOW : 0;
    if (op == HOST_OWNER_GET) return getxattr(file->path, attribute, value, size, 0, options);
    if (op == HOST_OWNER_SET) return setxattr(file->path, attribute, value, size, 0, options);
    return removexattr(file->path, attribute, options);
#else
    if (op == HOST_OWNER_GET)
        return file->nofollow ? lgetxattr(file->path, attribute, value, size) : getxattr(file->path, attribute, value, size);
    if (op == HOST_OWNER_SET)
        return file->nofollow ? lsetxattr(file->path, attribute, value, size, 0)
                              : setxattr(file->path, attribute, value, size, 0);
    return file->nofollow ? lremovexattr(file->path, attribute) : removexattr(file->path, attribute);
#endif
}

// The attribute of open file `fd` itself; EBADF for a descriptor opened with O_PATH.
static ssize_t fd_attribute(int fd, HostOwnerOp op, void *value, size_t size) {
    const char *attribute = attribute_of(op);
#ifdef __APPLE__
    if (op == HOST_OWNER_GET) return fgetxattr(fd, attribute, value, size, 0, 0);
    if (op == HOST_OWNER_SET) return fsetxattr(fd, attribute, value, size, 0, 0);
    return fremovexattr(fd, attribute, 0);
#else
    if (op == HOST_OWNER_GET) return fgetxattr(fd, attribute, value, size);
    if (op == HOST_OWNER_SET) return fsetxattr(fd, attribute, value, size, 0);
    return fremovexattr(fd, attribute);
#endif
}

// The host refuses the attribute of a file its user owns without read (or write) permission:
// core/ allowed the guest, so the owner's bit is lent for the call.
static int lend_permission(const OwnerName *file, mode_t bit, mode_t *restore) {
    struct stat status;
    if ((file->nofollow ? lstat(file->path, &status) : stat(file->path, &status)) || status.st_uid != geteuid() ||
        S_ISLNK(status.st_mode) || (status.st_mode & bit))
        return 0;
    *restore = status.st_mode & 07777;
    return !chmod(file->path, *restore | bit);
}

// HOST_OWNER_PROBE: whether a write of the record would be let, the host deciding (the attribute
// it removes is one no file has: ENODATA is "yes"). Where the host refuses a file its user owns,
// a write lends the owner's bit (lend_permission): that is a "yes" as well, and nothing is lent.
static int no_such_attribute(int error) {
#ifdef ENOATTR
    if (error == ENOATTR) return 1;
#endif
    return error == ENODATA;
}

static ssize_t probe_attribute(int dir, const char *name, int nofollow) {
    if (!strcmp(name, ".")) {
        if (!fd_attribute(dir, HOST_OWNER_PROBE, NULL, 0) || no_such_attribute(errno)) return 0;
        if (errno != EBADF && errno != EACCES) return -1;
    }
    OwnerName file;
    if (owner_name(dir, name, nofollow, &file)) return -1;
    if (!path_attribute(&file, HOST_OWNER_PROBE, NULL, 0) || no_such_attribute(errno)) return 0;
    if (errno != EACCES) return -1;
    struct stat status;
    if ((file.nofollow ? lstat(file.path, &status) : stat(file.path, &status)) || status.st_uid != geteuid() ||
        S_ISLNK(status.st_mode)) {
        errno = EACCES;
        return -1;
    }
    return 0;
}

#if defined(__linux__) && !defined(__ANDROID__) && (defined(__x86_64__) || defined(__aarch64__))
// getxattrat(2) (Linux 6.13): the attribute of `name` in `dir` in one call, where the path through
// /proc/self/fd costs a walk of procfs as well. Returns the attribute's size, or -1 with errno;
// ENOSYS once, on an older host, and the caller takes the other way from then on.
enum { SYS_GETXATTRAT = 464 };
static ssize_t getxattr_at(int dir, const char *name, int nofollow, void *value, size_t size) {
    static _Atomic int missing;
    if (missing) {
        errno = ENOSYS;
        return -1;
    }
    struct {
        uint64_t value;
        uint32_t size, flags;
    } arguments = {(uint64_t)(uintptr_t)value, (uint32_t)size, 0};
    int itself = !strcmp(name, ".");
    unsigned flags = (itself ? AT_EMPTY_PATH : 0) | (nofollow && !itself ? AT_SYMLINK_NOFOLLOW : 0);
    long result = syscall(SYS_GETXATTRAT, dir, itself ? "" : name, flags, KERNEL_OWNER_XATTR, &arguments,
                          sizeof(arguments));
    if (result < 0 && (errno == ENOSYS || errno == EINVAL || errno == EBADF)) {
        if (errno == ENOSYS) missing = 1;
        errno = ENOSYS; // EBADF: an O_PATH descriptor this host does not take; the path way does
    }
    return result;
}
#endif

#if defined(__linux__) && !defined(__ANDROID__) && (defined(__x86_64__) || defined(__aarch64__))
// setxattrat(2) (Linux 6.13): the attribute of `name` in `dir` in one call, as getxattr_at reads it.
// -1 with errno; ENOSYS once, on an older host, and the caller takes the other way from then on.
enum { SYS_SETXATTRAT = 463 };
static int setxattr_at(int dir, const char *name, const void *value, size_t size) {
    static _Atomic int missing;
    if (missing) {
        errno = ENOSYS;
        return -1;
    }
    struct {
        uint64_t value;
        uint32_t size, flags;
    } arguments = {(uint64_t)(uintptr_t)value, (uint32_t)size, 0};
    long result = syscall(SYS_SETXATTRAT, dir, name, AT_SYMLINK_NOFOLLOW, KERNEL_OWNER_XATTR, &arguments,
                          sizeof(arguments));
    if (result < 0 && (errno == ENOSYS || errno == EINVAL || errno == EBADF)) {
        if (errno == ENOSYS) missing = 1;
        errno = ENOSYS;
    }
    return (int)result;
}
#endif

ssize_t host_owner_attribute(int dir, const char *name, int nofollow, HostOwnerOp op, void *value, size_t size) {
    int itself = !strcmp(name, ".");
    if (op == HOST_OWNER_PROBE) return probe_attribute(dir, name, nofollow);
    if (op == HOST_OWNER_STAT) {
        if (size < sizeof(struct stat)) {
            errno = EINVAL;
            return -1;
        }
        int failed = itself ? fstat(dir, value) : fstatat(dir, name, value, nofollow ? AT_SYMLINK_NOFOLLOW : 0);
        return failed ? -1 : (ssize_t)sizeof(struct stat);
    }
    if (itself
#ifdef __linux__
        && !nofollow // O_PATH directory fds (nofollow=1) always fail fgetxattr with EBADF
#endif
    ) {
        // An O_PATH descriptor (EBADF) and a lent permission take the path way below.
        ssize_t result = fd_attribute(dir, op, value, size);
        if (result >= 0 || (errno != EBADF && errno != EACCES)) return result;
    }
#if defined(__linux__) && !defined(__ANDROID__) && (defined(__x86_64__) || defined(__aarch64__))
    // One call where the host has it; a lent permission and an older host take the path way below.
    else if (op == HOST_OWNER_GET) {
        ssize_t got = getxattr_at(dir, name, nofollow, value, size);
        if (got >= 0 || (errno != ENOSYS && errno != EACCES)) return got;
    } else if (op == HOST_OWNER_SET && !itself && nofollow) {
        if (!setxattr_at(dir, name, value, size)) return 0;
        if (errno != ENOSYS && errno != EACCES) return -1;
    }
#endif
    OwnerName file;
    if (owner_name(dir, name, nofollow, &file)) return -1;
    ssize_t result = path_attribute(&file, op, value, size);
    mode_t restore;
    if (result < 0 && errno == EACCES && lend_permission(&file, op == HOST_OWNER_GET ? S_IRUSR : S_IWUSR, &restore)) {
        result = path_attribute(&file, op, value, size);
        int saved = errno;
        (void)chmod(file.path, restore);
        errno = saved;
    }
    return result;
}

// ---- A guest's extended attributes (host_xattr_at) ------------------------------------------------

static ssize_t fd_xattr(int fd, KernelXattrOperation op, const char *attribute, void *value, size_t size, int flags) {
#ifdef __APPLE__
    if (op == KXATTR_GET) return fgetxattr(fd, attribute, size ? value : NULL, size, 0, 0);
    if (op == KXATTR_SET) return fsetxattr(fd, attribute, size ? value : "", size, 0, flags);
    if (op == KXATTR_LIST) return flistxattr(fd, size ? value : NULL, size, 0);
    return fremovexattr(fd, attribute, 0);
#else
    if (op == KXATTR_GET) return fgetxattr(fd, attribute, size ? value : NULL, size);
    if (op == KXATTR_SET) return fsetxattr(fd, attribute, size ? value : "", size, flags);
    if (op == KXATTR_LIST) return flistxattr(fd, size ? value : NULL, size);
    return fremovexattr(fd, attribute);
#endif
}

static ssize_t path_xattr(const OwnerName *file, KernelXattrOperation op, const char *attribute, void *value,
                          size_t size, int flags) {
    void *out = size ? value : NULL;
#ifdef __APPLE__
    int options = (file->nofollow ? XATTR_NOFOLLOW : 0) | flags;
    if (op == KXATTR_GET) return getxattr(file->path, attribute, out, size, 0, options);
    if (op == KXATTR_SET) return setxattr(file->path, attribute, size ? value : "", size, 0, options);
    if (op == KXATTR_LIST) return listxattr(file->path, out, size, options);
    return removexattr(file->path, attribute, options);
#else
    int link = file->nofollow;
    if (op == KXATTR_GET)
        return link ? lgetxattr(file->path, attribute, out, size) : getxattr(file->path, attribute, out, size);
    if (op == KXATTR_SET)
        return link ? lsetxattr(file->path, attribute, size ? value : "", size, flags)
                    : setxattr(file->path, attribute, size ? value : "", size, flags);
    if (op == KXATTR_LIST) return link ? llistxattr(file->path, out, size) : listxattr(file->path, out, size);
    return link ? lremovexattr(file->path, attribute) : removexattr(file->path, attribute);
#endif
}

ssize_t host_xattr_at(int dir, const char *name, int nofollow, KernelXattrOperation op, const char *attribute,
                      void *value, size_t size, unsigned flags) {
    if (op != KXATTR_GET && op != KXATTR_SET && op != KXATTR_LIST && op != KXATTR_REMOVE) {
        errno = EINVAL;
        return -1;
    }
    if (op != KXATTR_LIST && (!attribute || !*attribute)) {
        errno = EINVAL;
        return -1;
    }
    if (op == KXATTR_SET && (flags & ~(unsigned)(KXATTR_CREATE | KXATTR_REPLACE))) {
        errno = EINVAL;
        return -1;
    }
    int host_flags = op == KXATTR_SET ? ((flags & KXATTR_CREATE) ? XATTR_CREATE : 0) |
                                            ((flags & KXATTR_REPLACE) ? XATTR_REPLACE : 0)
                                      : 0;
    if (!name) {
        ssize_t result = fd_xattr(dir, op, attribute, value, size, host_flags);
        return op == KXATTR_SET || op == KXATTR_REMOVE ? (result ? -1 : 0) : result;
    }
    if (!strcmp(name, ".")
#ifdef __linux__
        && !nofollow // O_PATH descriptors (nofollow=1) always fail fgetxattr with EBADF
#endif
    ) {
        // An O_PATH descriptor (EBADF) takes the path way below.
        ssize_t result = fd_xattr(dir, op, attribute, value, size, host_flags);
        if (result >= 0 || errno != EBADF) return op == KXATTR_SET || op == KXATTR_REMOVE ? (result ? -1 : 0) : result;
    }
    OwnerName file;
    if (owner_name(dir, name, nofollow, &file)) return -1;
    ssize_t result = path_xattr(&file, op, attribute, value, size, host_flags);
    return op == KXATTR_SET || op == KXATTR_REMOVE ? (result ? -1 : 0) : result;
}

int64_t host_file_xattr_at(int dir, const char *name, int nofollow, KernelXattrOperation op, const char *attribute,
                           void *value, size_t size, unsigned flags) {
    if (host_file_caged && !xattr_broker) return -LINUX_EOPNOTSUPP;
    ssize_t result = host_file_caged ? xattr_broker(dir, name, nofollow, op, attribute, value, size, flags)
                                     : host_xattr_at(dir, name, nofollow, op, attribute, value, size, flags);
    return result < 0 ? -linux_errno_from_posix(errno) : (int64_t)result;
}

ssize_t host_file_internal_xattr(int fd, KernelXattrOperation op, const char *attribute, void *value, size_t size) {
    if (host_file_caged) {
        if (!internal_xattr_broker) {
            errno = EOPNOTSUPP;
            return -1;
        }
        return internal_xattr_broker(fd, op, attribute, value, size);
    }
    return host_xattr_at(fd, ".", 0, op, attribute, value, size, 0);
}

ssize_t host_file_internal_xattr_opath(int fd, KernelXattrOperation op, const char *attribute, void *value,
                                       size_t size) {
    if (host_file_caged) {
        if (!internal_xattr_broker) {
            errno = EOPNOTSUPP;
            return -1;
        }
        return internal_xattr_broker(fd, op, attribute, value, size);
    }
    return host_xattr_at(fd, ".", 1, op, attribute, value, size, 0);
}

// The owner calls, made where this process may: by itself, or by the broker for a caged worker,
// which has no attribute calls and, without Landlock, no path calls. An open file's own stat is
// always its own.
static ssize_t owner_call(int dir, const char *name, int nofollow, HostOwnerOp op, void *value, size_t size) {
    int own = !host_file_caged || !owner_broker || (op == HOST_OWNER_STAT && !strcmp(name, "."));
    return own ? host_owner_attribute(dir, name, nofollow, op, value, size)
               : owner_broker(dir, name, nofollow, op, value, size);
}

static int owner_stat(int dir, const char *name, int nofollow, struct stat *status) {
    return owner_call(dir, name, nofollow, HOST_OWNER_STAT, status, sizeof(*status)) < 0 ? -linux_errno_from_posix(errno)
                                                                                         : 0;
}

// The record of the file: 1 with *out, 0 when it has none, or a negative Linux errno.
static int read_owner(int dir, const char *name, int nofollow, KernelOwner *out) {
    *out = (KernelOwner){0}; // no record: an empty one, whatever the answer
    if (owner_unsupported()) return 0;
    unsigned char bytes[KERNEL_OWNER_MAX];
    ssize_t size = owner_call(dir, name, nofollow, HOST_OWNER_GET, bytes, sizeof(bytes));
    if (size < 0) return no_attribute(errno) ? 0 : -linux_errno_from_posix(errno);
    return kernel_owner_decode(bytes, (size_t)size, out) ? 0 : 1;
}

// The record written, or removed with NULL.
static int write_owner(int dir, const char *name, int nofollow, const KernelOwner *owner) {
    if (owner_unsupported()) return owner ? -LINUX_EPERM : 0;
    unsigned char bytes[KERNEL_OWNER_MAX];
    size_t length = owner ? kernel_owner_encode(owner, bytes) : 0;
    ssize_t result = owner_call(dir, name, nofollow, owner ? HOST_OWNER_SET : HOST_OWNER_REMOVE, bytes, length);
    if (result >= 0 || (!owner && no_attribute(errno))) return 0;
    // A host file system without user attributes cannot record another owner.
    return errno == ENOTSUP || errno == EOPNOTSUPP || errno == EPERM ? -LINUX_EPERM : -linux_errno_from_posix(errno);
}

static int keeps_owner(mode_t mode) { return S_ISREG(mode) || S_ISDIR(mode); }

int host_file_fchmod(int fd, unsigned mode) {
    int result = fchmod(fd, (mode_t)mode);
#ifdef __linux__
    if (result && errno == EBADF) {
        char link[48];
        snprintf(link, sizeof(link), "/proc/thread-self/fd/%d", fd);
        result = chmod(link, (mode_t)mode);
        if (result && errno == ENOENT) errno = EBADF; // no such descriptor
    }
#endif
    return result;
}

int host_file_fchmodat(int dir, const char *name, unsigned mode, int nofollow) {
    if (fchmodat_broker) return fchmodat_broker(dir, name, mode);
    int r = fchmodat(dir, name, (mode_t)mode, nofollow ? AT_SYMLINK_NOFOLLOW : 0);
    if (r && nofollow && (errno == ENOTSUP || errno == EOPNOTSUPP)) {
        struct stat st;
        if (fstatat(dir, name, &st, AT_SYMLINK_NOFOLLOW) != 0) return -1;
        if (S_ISLNK(st.st_mode)) {
            errno = EOPNOTSUPP;
            return -1;
        }
        return fchmodat(dir, name, (mode_t)mode, 0);
    }
    return r;
}

// The host's permission bits of the file (never a set-ID or sticky bit: host_file.h).
static int chmod_at(int dir, const char *name, int nofollow, mode_t mode) {
    mode &= HOST_FILE_PERMISSIONS;
    if (!strcmp(name, ".")) return fchmod_broker ? fchmod_broker(dir, mode) : host_file_fchmod(dir, mode);
    return host_file_fchmodat(dir, name, mode, nofollow);
}

// The owner record of the file named by `dir` and `name` (KernelOwnerReader): what the cache
// in core/fd/owner.h reads when it cannot answer from the change time.
typedef struct {
    int dir;
    const char *name;
    int nofollow;
} OwnerAt;

static int read_owner_at(void *context, KernelOwner *out) {
    const OwnerAt *at = context;
    return read_owner(at->dir, at->name, at->nofollow, out);
}

void host_owner_apply_at(int dir, const char *name, int nofollow, KernelStat *status) {
    if (!keeps_owner((mode_t)status->mode)) return;
    OwnerAt at = {dir, name, nofollow};
    kernel_owner_resolve(status, 1, read_owner_at, &at);
}

int host_owner_chown_at(int dir, const char *name, int nofollow, uint32_t uid, uint32_t gid, uint32_t mode) {
    struct stat status;
    int error = owner_stat(dir, name, nofollow, &status);
    if (error) return error;
    KernelOwner owner;
    int needed = kernel_owner_record(uid, gid, mode, 0, &owner);
    // A symbolic link keeps no owner: it stays the standard user's, as Linux's chown of a link
    // would succeed.
    if (S_ISLNK(status.st_mode)) return 0;
    if (!keeps_owner(status.st_mode)) return needed ? -LINUX_EPERM : 0;
    KernelOwner current;
    int has = read_owner(dir, name, nofollow, &current) > 0;
    needed = kernel_owner_update(has ? &current : NULL, uid, gid, mode, 0, &owner);
    // A chown takes the file's capabilities but a directory's (Linux's ATTR_KILL_PRIV).
    if (has && current.fcaps_size && S_ISDIR(status.st_mode)) {
        owner.fcaps_size = current.fcaps_size;
        memcpy(owner.fcaps, current.fcaps, current.fcaps_size);
        needed = 1;
    }
    error = write_owner(dir, name, nofollow, needed ? &owner : NULL);
    kernel_owner_forget((uint64_t)status.st_dev, (uint64_t)status.st_ino);
    // The host's bits: the permissions alone, which also takes away set-ID bits a file made before
    // the record held them still has on the host.
    if (!error && (status.st_mode & 07777) != (mode & HOST_FILE_PERMISSIONS) &&
        chmod_at(dir, name, nofollow, (mode_t)mode))
        error = -linux_errno_from_posix(errno);
    return error;
}

int64_t host_owner_fcaps_at(int dir, const char *name, int nofollow, KernelXattrOperation op, void *value, size_t size,
                            unsigned flags) {
    if (owner_unsupported()) return op == KXATTR_GET ? -LINUX_ENODATA : -LINUX_EOPNOTSUPP;
    struct stat status;
    int error = owner_stat(dir, name, nofollow, &status);
    if (error) return error;
    if (!keeps_owner(status.st_mode)) return op == KXATTR_GET ? -LINUX_ENODATA : -LINUX_EPERM;
    KernelOwner current;
    int has = read_owner(dir, name, nofollow, &current);
    if (has < 0) return has;
    int present = has && current.fcaps_size;
    if (op == KXATTR_GET) {
        if (!present) return -LINUX_ENODATA;
        if (size && size < current.fcaps_size) return -LINUX_ERANGE;
        if (size) memcpy(value, current.fcaps, current.fcaps_size);
        return current.fcaps_size;
    }
    KernelOwner owner;
    if (op == KXATTR_SET) {
        if (present && (flags & KXATTR_CREATE)) return -LINUX_EEXIST;
        if (!present && (flags & KXATTR_REPLACE)) return -LINUX_ENODATA;
        if (size != 20 && size != 24) return -LINUX_EINVAL;
        // A file without a record is the standard user's, with no special bits.
        (void)kernel_owner_chmod(has ? &current : NULL, has ? current.mode : (uint32_t)status.st_mode & 0777, 0, &owner);
        owner.fcaps_size = (uint32_t)size;
        memcpy(owner.fcaps, value, size);
    } else if (op == KXATTR_REMOVE) {
        if (!present) return -LINUX_ENODATA;
        owner = current;
        owner.fcaps_size = 0;
        memset(owner.fcaps, 0, sizeof(owner.fcaps));
    } else {
        return -LINUX_EINVAL;
    }
    error = write_owner(dir, name, nofollow, kernel_owner_needed(&owner, 0) ? &owner : NULL);
    kernel_owner_forget((uint64_t)status.st_dev, (uint64_t)status.st_ino);
    return error;
}

int host_owner_has_fcaps_at(int dir, const char *name, int nofollow) {
    KernelOwner current;
    return read_owner(dir, name, nofollow, &current) > 0 && current.fcaps_size;
}

int host_owner_write_fd(int fd, const KernelOwner *record) {
    if (owner_unsupported()) return -LINUX_EPERM;
    return write_owner(fd, ".", 0, record);
}

int host_owner_read_at(int dir, const char *name, KernelOwner *out) { return read_owner(dir, name, 1, out); }

int host_owner_may_write_at(int dir, const char *name) {
    if (owner_unsupported()) return -LINUX_EOPNOTSUPP;
    if (owner_call(dir, name, 1, HOST_OWNER_PROBE, NULL, 0) >= 0) return 0;
    return errno == ENOTSUP || errno == EOPNOTSUPP ? -LINUX_EOPNOTSUPP : -linux_errno_from_posix(errno);
}

int host_owner_write_at(int dir, const char *name, const KernelOwner *record) {
    struct stat status;
    int error = owner_stat(dir, name, 1, &status);
    if (error) return error;
    if (!keeps_owner(status.st_mode)) return -LINUX_EPERM;
    error = write_owner(dir, name, 1, record);
    kernel_owner_forget((uint64_t)status.st_dev, (uint64_t)status.st_ino);
    return error;
}

int host_owner_write_new(int dir, const char *name, const KernelOwner *record) {
    // Nothing knows the file yet: no stat to check it or to forget it by.
    return write_owner(dir, name, 1, record);
}

// The record a chmod to `mode` leaves (host_owner_chmod_at): written, removed, or, for a file
// without one that needs none, left alone. `status` is the file's host stat.
static int chmod_record(int dir, const char *name, int nofollow, const struct stat *status, uint32_t mode) {
    int special = (mode & KERNEL_OWNER_SPECIAL_BITS) != 0;
    if (!keeps_owner(status->st_mode)) return special ? -LINUX_EPERM : 0;
    KernelOwner current, owner;
    int has = read_owner(dir, name, nofollow, &current);
    if (has < 0) return has;
    int needed = kernel_owner_chmod(has ? &current : NULL, mode, 0, &owner);
    if (!needed && !has) return 0;
    if (needed && has && !memcmp(&owner, &current, sizeof(owner))) return 0;
    int error = write_owner(dir, name, nofollow, needed ? &owner : NULL);
    kernel_owner_forget((uint64_t)status->st_dev, (uint64_t)status->st_ino);
    return error;
}

int host_owner_chmod_at(int dir, const char *name, int nofollow, uint32_t mode) {
    struct stat status;
    int error = owner_stat(dir, name, nofollow, &status);
    if (error) return error;
    // A symbolic link's mode does not change (core/ refuses it; a host that follows one changes the target's).
    if (S_ISLNK(status.st_mode)) return 0;
    error = chmod_record(dir, name, nofollow, &status, mode);
    if (error) return error;
    if ((status.st_mode & 07777) == (mode & HOST_FILE_PERMISSIONS)) return 0;
    return chmod_at(dir, name, nofollow, (mode_t)mode) ? -linux_errno_from_posix(errno) : 0;
}

static int file_read_owner(void *object, KernelOwner *owner) {
    const HostFile *file = object;
    return file->read_owner(file->owner, file->fd, owner);
}

static int file_stat(void *object, KernelStat *out) {
    const HostFile *file = object;
    int fd = file->fd;
    struct stat host;
    if (fstat(fd, &host)) return (int)result_of(-1);
    if (file->serial) {
        // A serial port is the guest's device of its name (core/fd/serial.h), as /dev says.
        kernel_serial_stat(file->serial, out);
        return 0;
    }
    host_stat_to_kernel(&host, out);
    if (file->unnamed && out->nlink && host_unnamed_staged(fd)) --out->nlink; // the staging name
    if (file->has_pipe_owner) {
        out->uid = file->pipe_uid;
        out->gid = file->pipe_gid;
    } else if (file->read_owner && keeps_owner(host.st_mode)) {
        kernel_owner_resolve(out, 1, file_read_owner, (void *)file);
    } else {
        host_owner_apply_at(fd, ".", 0, out);
    }
    if (file->guard) file->guard->stat(file->guard->context, out);
    return 0;
}

#ifdef __linux__
static int file_is_anon_pipe(const HostFile *file) {
    struct statfs filesystem;
    return !file->owner && !fstatfs(file->fd, &filesystem) && filesystem.f_type == KERNEL_PIPEFS_MAGIC;
}

// The host's open of its own descriptor's file. The source is a live host FD owned by the
// resource, and the guest pathname never reaches here: a pipe needs no rendezvous so.
static int reopen_fd(int source, uint64_t flags) {
    if (reopen_broker) return reopen_broker(source, host_open_flags(flags));
    char path[48];
    snprintf(path, sizeof(path), "/proc/thread-self/fd/%d", source);
    return open(path, host_open_flags(flags));
}

// A new open file description of the same file, as Linux's open of a magic link
// (/proc/PID/fd/N, /proc/PID/exe) makes one: an anonymous pipe's other end of the same pipe, or a
// regular file opened again with these flags at offset 0. The host names its descriptor's file
// itself (/proc/self/fd), so a rename or unlink since the open changes nothing; Landlock lets a
// caged worker open it as it opened the file, and a worker whose broker opens its paths asks the
// broker (host_file_set_reopen_broker), which opens the file it is sent the same way.
static int reopen_file(void *object, uint64_t flags, GuestFdResource *out) {
    if (flags & KOPEN_PATH) return -LINUX_ENOSYS;
    const HostFile *source = object;
    struct stat status;
    int pipe = file_is_anon_pipe(source);
    if (!pipe && (fstat(source->fd, &status) || !S_ISREG(status.st_mode))) return -LINUX_ENOSYS;
    if (flags & KOPEN_NOFOLLOW) return -LINUX_ELOOP;
    // A guard hears of a truncation as of any other.
    int truncates = source->guard && (flags & KOPEN_TRUNC);
    if (truncates) flags &= ~(uint64_t)KOPEN_TRUNC;
    int fd = reopen_fd(source->fd, pipe ? flags : flags & ~(uint64_t)(KOPEN_CREAT | KOPEN_EXCL));
    if (fd < 0) return (int)result_of(-1);
    int error = host_file_open(fd, pipe ? NULL : source->owner, source->block, out);
    if (!error) {
        HostFile *reopened = out->metadata;
        reopened->has_pipe_owner = source->has_pipe_owner;
        reopened->pipe_uid = source->pipe_uid;
        reopened->pipe_gid = source->pipe_gid;
        reopened->read_owner = source->read_owner;
        reopened->hostfs = source->hostfs;
        if (truncates) error = file_ftruncate(reopened, 0);
        if (error) out->close(*out);
    }
    return error;
}
#endif

void host_statfs_to_kernel(const struct statvfs *host, KernelStatfs *out) {
    *out = (KernelStatfs){
        .f_type = 0xef53, // ext4: what programs expect of an ordinary disk file system
        .f_bsize = (int64_t)host->f_bsize,
        .f_blocks = (uint64_t)host->f_blocks,
        .f_bfree = (uint64_t)host->f_bfree,
        .f_bavail = (uint64_t)host->f_bavail,
        .f_files = (uint64_t)host->f_files,
        .f_ffree = (uint64_t)host->f_ffree,
        .f_namelen = (int64_t)host->f_namemax,
        .f_frsize = (int64_t)host->f_frsize,
    };
}

// How coarse the host file system keeps change times (KernelFileOps.time_granularity): its own
// resolution, or the clock tick for those that stamp times from the kernel's coarse clock (Linux's
// local ones), whichever is coarser. -1 for a file system not known here (a network one, FUSE),
// for which core/ assumes the coarsest.
int64_t host_file_fd_time_granularity(int fd) {
    enum { MICROSECOND = 1000, MILLISECOND = 1000000 };
    const int64_t second = 1000000000;
#ifdef __linux__
    struct statfs fs;
    struct timespec resolution;
    if (fstatfs(fd, &fs)) return -1;
    int64_t tick = clock_getres(CLOCK_REALTIME_COARSE, &resolution) ? 10 * MILLISECOND
                                                                   : resolution.tv_sec * second + resolution.tv_nsec;
    switch ((uint32_t)fs.f_type) {
    case 0xEF53u:     // ext2, ext3, ext4
    case 0x58465342u: // xfs
    case 0x9123683Eu: // btrfs
    case 0xF2F52010u: // f2fs
    case 0x01021994u: // tmpfs
    case 0x2FC12FC1u: // zfs
    case 0x7366746Eu: // ntfs3 (100 ns)
        return tick > 100 ? tick : 100;
    case 0x2011BAB0u: return tick > 10 * MILLISECOND ? tick : 10 * MILLISECOND; // exfat
    case 0x4D44u: return 2 * second;                                             // msdos, vfat
    case 0x482Bu: case 0x9660u: return second;                                   // hfsplus, iso9660
    default: return -1;
    }
#elif defined(__APPLE__)
    struct statfs fs;
    if (fstatfs(fd, &fs)) return -1;
    if (!strcmp(fs.f_fstypename, "apfs")) return MICROSECOND; // stamped from the microsecond clock
    if (!strcmp(fs.f_fstypename, "exfat")) return 10 * MILLISECOND;
    if (!strcmp(fs.f_fstypename, "hfs")) return second;
    if (!strcmp(fs.f_fstypename, "msdos")) return 2 * second;
    return -1;
#else
    (void)file, (void)second;
    return -1;
#endif
}

static int64_t file_time_granularity(void *object) { return host_file_fd_time_granularity(((const HostFile *)object)->fd); }

static int file_statfs(void *object, KernelStatfs *out) {
    const HostFile *file = object;
#ifdef __linux__
    if (file_is_anon_pipe(file)) {
        kernel_pipefs_stat(out);
        return 0;
    }
#endif
    struct statvfs host;
    if (fstatvfs(file->fd, &host)) return (int)result_of(-1);
    host_statfs_to_kernel(&host, out);
    if (file->guard) file->guard->statfs(file->guard->context, out);
    return 0;
}

static int file_fsync(void *object, int data_only) {
    HostFile *file = object;
    block_begin(file);
    if (file->guard) {
        int error = file->guard->sync(file->guard->context, file->fd);
        block_end(file);
        return error;
    }
#if defined(__linux__)
    int result = data_only ? fdatasync(file->fd) : fsync(file->fd);
#else
    (void)data_only;
    int result = fsync(file->fd);
#endif
    int64_t value = result_of(result);
    block_end(file);
    return (int)value;
}

// An open file's mode and owner: as host_owner_chmod_at and host_owner_chown_at, whose chmod of "."
// is the fchmod broker's for a caged worker (chmod_at).
static int file_chmod(void *object, uint32_t mode) {
    const HostFile *file = object;
    HostFileChange change;
    int error = begin_change(file, HOST_FILE_ATTRIBUTES, 0, &change);
    return error ? error : end_change(file, &change, host_owner_chmod_at(file->fd, ".", 0, mode));
}

static int file_chown(void *object, uint32_t uid, uint32_t gid, uint32_t mode) {
    const HostFile *file = object;
    HostFileChange change;
    int error = begin_change(file, HOST_FILE_ATTRIBUTES, 0, &change);
    return error ? error : end_change(file, &change, host_owner_chown_at(file->fd, ".", 0, uid, gid, mode));
}

void host_times_from_kernel(const KernelTimespec times[2], struct timespec out[2]) {
    for (int i = 0; i < 2; ++i)
        out[i] = (struct timespec){.tv_sec = (time_t)times[i].sec,
                                   .tv_nsec = times[i].nsec == KERNEL_UTIME_OMIT ? UTIME_OMIT : (long)times[i].nsec};
}

static int file_utimens(void *object, const KernelTimespec times[2]) {
    struct timespec host[2];
    host_times_from_kernel(times, host);
    const HostFile *file = object;
    HostFileChange change;
    int error = begin_change(file, HOST_FILE_ATTRIBUTES, 0, &change);
    if (error) return error;
    return end_change(file, &change, result_of(futimens_broker ? futimens_broker(file->fd, host) : futimens(file->fd, host)));
}

// A lock that may wait: not begun when the calling thread can take a signal already, and ended by
// one that comes meanwhile, whose host handler interrupts the host call (EINTR).
static int may_wait(void) { return !(kernel_current && kernel_signal_deliverable(kernel_current)); }

// flock(2) of the host, on the host's open file description, which a forked process shares.
static int file_flock(void *object, int operation) {
    HostFile *file = object;
    int kind = operation & ~LINUX_LOCK_NB;
    int host = (kind == LINUX_LOCK_SH ? LOCK_SH : kind == LINUX_LOCK_EX ? LOCK_EX : LOCK_UN) |
               (operation & LINUX_LOCK_NB ? LOCK_NB : 0);
    int waits = kind != LINUX_LOCK_UN && !(operation & LINUX_LOCK_NB);
    if (waits && !may_wait()) return -LINUX_EINTR;
    if (waits) block_begin(file);
    int result = (int)result_of(waits ? waiting_call(WAIT_FLOCK, (uint64_t)file->fd, (uint64_t)host, 0)
                                      : flock(file->fd, host));
    if (waits) block_end(file);
    return result;
}

// fcntl record locks of the host: F_SETLK and the like belong to the host process, which is the
// guest process, and the F_OFD_ forms to the host's open file description. A host without OFD
// locks leaves those to core/ (-LINUX_ENOSYS).
static int file_lock(void *object, int command, void *argument) {
    HostFile *file = object;
    LinuxFlock *request = argument;
    int host_command;
    switch (command) {
    case LINUX_F_GETLK: host_command = F_GETLK; break;
    case LINUX_F_SETLK: host_command = F_SETLK; break;
    case LINUX_F_SETLKW: host_command = F_SETLKW; break;
#ifdef F_OFD_SETLK
    case LINUX_F_OFD_GETLK: host_command = F_OFD_GETLK; break;
    case LINUX_F_OFD_SETLK: host_command = F_OFD_SETLK; break;
    case LINUX_F_OFD_SETLKW: host_command = F_OFD_SETLKW; break;
#endif
    default: return -LINUX_ENOSYS;
    }
    struct flock host = {
        .l_type = (short)(request->type == LINUX_F_RDLCK ? F_RDLCK : request->type == LINUX_F_WRLCK ? F_WRLCK : F_UNLCK),
        .l_whence = (short)request->whence, // SEEK_SET, SEEK_CUR and SEEK_END are 0, 1 and 2 everywhere
        .l_start = (off_t)request->start,
        .l_len = (off_t)request->len,
        .l_pid = (pid_t)request->pid,
    };
    int waits = command == LINUX_F_SETLKW || command == LINUX_F_OFD_SETLKW;
    if (waits && !may_wait()) return -LINUX_EINTR;
    if (waits) block_begin(file);
    int result = (int)result_of(waits ? waiting_call(WAIT_FCNTL, (uint64_t)file->fd, (uint64_t)host_command,
                                                     (uint64_t)(uintptr_t)&host)
                                      : fcntl(file->fd, host_command, &host));
    if (waits) block_end(file);
    if (!result && (command == LINUX_F_GETLK || command == LINUX_F_OFD_GETLK)) {
        *request = (LinuxFlock){
            .type = (int16_t)(host.l_type == F_RDLCK ? LINUX_F_RDLCK : host.l_type == F_WRLCK ? LINUX_F_WRLCK : LINUX_F_UNLCK),
            .whence = host.l_whence, .start = host.l_start, .len = host.l_len, .pid = host.l_pid};
    }
    return result;
}

#ifdef __linux__
// One "lock:" line of /proc/self/fdinfo: "lock:\t1: FLOCK  ADVISORY  WRITE 42 fe:00:714858 0 EOF".
// Waiters ("1: -> FLOCK ...") and leases are not held locks: 0. Else 1, with *lock.
static int parse_held_lock(const char *line, KernelHeldLock *lock) {
    char kind[16], mode[16], access[16], range_end[24];
    long long start;
    int used = 0;
    if (sscanf(line, "lock: %*d: %15s %15s %15s %*d %*s %lld %23s%n", kind, mode, access, &start, range_end, &used) <
            5 ||
        !used)
        return 0;
    if (!strcmp(kind, "FLOCK")) lock->kind = KERNEL_LOCK_FLOCK;
    else if (!strcmp(kind, "OFDLCK")) lock->kind = KERNEL_LOCK_OFD;
    else if (!strcmp(kind, "POSIX")) lock->kind = KERNEL_LOCK_POSIX;
    else return 0;
    if (strcmp(access, "READ") && strcmp(access, "WRITE")) return 0;
    lock->write = !strcmp(access, "WRITE");
    lock->start = start;
    lock->end = !strcmp(range_end, "EOF") ? INT64_MAX : strtoll(range_end, NULL, 10);
    return start >= 0 && lock->end >= start;
}
#endif

// The host lists the locks of an open file in its fdinfo: the flock and OFD locks of the open
// file description and the POSIX locks of the process taken through it (fs/locks.c,
// show_fd_locks). Another host cannot tell.
static int file_held_locks(void *object, KernelHeldLock *held, size_t capacity) {
#ifdef __linux__
    HostFile *file = object;
    // The descriptor's fdinfo: from the broker for a caged worker, else read here.
    char text[4096];
    if (fd_locks_broker) {
        if (fd_locks_broker(file->fd, text, sizeof(text)) < 0) return (int)result_of(-1);
    } else {
        char path[64];
        snprintf(path, sizeof(path), "/proc/thread-self/fdinfo/%d", file->fd);
        int info = open(path, O_RDONLY | O_CLOEXEC);
        if (info < 0) return (int)result_of(-1);
        size_t size = 0;
        int failed = 0;
        while (size < sizeof(text) - 1) {
            ssize_t got = read(info, text + size, sizeof(text) - 1 - size);
            if (got < 0 && errno == EINTR) continue;
            if (got < 0) failed = errno;
            if (got <= 0) break;
            size += (size_t)got;
        }
        char extra;
        int whole = size < sizeof(text) - 1 || read(info, &extra, 1) == 0;
        close(info);
        if (failed) return -linux_errno_from_posix(failed);
        if (!whole) return -LINUX_ENOSPC; // more locks than are read: never a short list
        text[size] = 0;
    }
    int count = 0;
    for (char *line = text; *line;) {
        char *end = strchr(line, '\n');
        if (end) *end = 0;
        KernelHeldLock lock;
        if (!strncmp(line, "lock:", 5) && parse_held_lock(line, &lock)) {
            if ((size_t)count < capacity) held[count] = lock;
            ++count;
        }
        if (!end) break;
        line = end + 1;
    }
    return count;
#else
    (void)object, (void)held, (void)capacity;
    return -LINUX_ENOSYS;
#endif
}

static int64_t pipe_capacity_at(int fd, uint32_t size) {
#ifdef __linux__
    return result_of(size ? fcntl(fd, F_SETPIPE_SZ, (unsigned long)size) : fcntl(fd, F_GETPIPE_SZ));
#else
    struct stat status;
    if (fstat(fd, &status)) return result_of(-1);
    // Darwin reports the anonymous pipe's buffer in st_blksize. A named FIFO reports a
    // filesystem block size instead.
    if (status.st_dev || status.st_blksize <= 0) return -LINUX_EOPNOTSUPP;
    return kernel_pipe_fixed_capacity((uint32_t)status.st_blksize, size);
#endif
}

static int64_t file_pipe_capacity(void *object, uint32_t size) {
    HostFile *file = object;
    int64_t capacity = pipe_capacity_at(file->fd, size);
#ifdef __linux__
    // The host wakes its writers after a resize, regardless of which end issued it.
    KernelTask *task = kernel_current;
    if (size && capacity >= 0 && task && task->process && task->process->instance) {
        struct stat status;
        if (!fstat(file->fd, &status))
            kernel_host_ready_pipe_resized(task->process->instance, status.st_dev, status.st_ino);
    }
#endif
    return capacity;
}

// The file's description is the instance's description `id` from now on, which this process holds.
static void bind_description(HostFile *file, Instance *instance, KernelObjectId id) {
    file->objects = instance->objects;
    file->poll_id = id;
    file->wrappers = instance->description_files;
    if (file->wrapper && file->wrappers) guest_description_publish(file->wrappers, id.index, file->wrapper);
}

static void file_description_created(void *object, GuestFileDescription *wrapper) {
    HostFile *file = object;
    file->wrapper = wrapper;
    if (file->wrappers && kernel_object_valid(file->poll_id))
        guest_description_publish(file->wrappers, file->poll_id.index, wrapper);
}

static int file_poll_description(void *object, int create, KernelObjectId *id) {
    HostFile *file = object;
    // An unnamed file that keeps a staging name: the description's holders say when its last
    // reference goes (file_close).
    if (create && !kernel_object_valid(file->poll_id) && file->unnamed) {
        Instance *instance = kernel_current && kernel_current->process ? kernel_current->process->instance : NULL;
        KernelDescriptionStatus *state;
        KernelObjectId made;
        if (instance && instance->objects) {
            int error = kernel_description_status_create(instance->objects, 0, 0, &made, &state);
            if (error) return error;
            bind_description(file, instance, made);
        }
    }
    if (create && !kernel_object_valid(file->poll_id) && !file->owner) {
        Instance *instance = kernel_current && kernel_current->process ? kernel_current->process->instance : NULL;
        struct stat status;
        if (instance && instance->objects && !fstat(file->fd, &status) && S_ISFIFO(status.st_mode)) {
            KernelDescriptionStatus *state;
            KernelObjectId made;
            int error = kernel_description_status_create(instance->objects, 0, 0, &made, &state);
            if (error) return error;
            bind_description(file, instance, made);
            kernel_host_ready_register(instance, &file->readiness, file->poll_id, (uintptr_t)file->fd,
                                       KERNEL_HOST_READY_FILE, NULL, NULL);
#ifdef __linux__
            int flags = file_get_flags(file);
            if (flags >= 0 && (flags & KOPEN_ACCMODE) != KOPEN_RDONLY)
                kernel_host_ready_set_pipe_writer(instance, file->poll_id, status.st_dev, status.st_ino);
#endif
        }
    }
    *id = file->poll_id;
    return kernel_object_valid(*id);
}

// A file another process sent (SCM_RIGHTS), of the instance's description `id`: what that
// description is to every holder, its readiness for a pipe or FIFO, and an unnamed file's last
// reference.
static int file_join_description(void *object, Instance *instance, KernelObjectId id) {
    HostFile *file = object;
    if (!instance || !instance->objects || kernel_object_valid(file->poll_id)) return -LINUX_EINVAL;
    bind_description(file, instance, id);
    struct stat status;
    if (!file->unnamed && !fstat(file->fd, &status) && S_ISFIFO(status.st_mode))
        kernel_host_ready_register(instance, &file->readiness, id, (uintptr_t)file->fd, KERNEL_HOST_READY_FILE, NULL,
                                   NULL);
    return 0;
}

static int file_fork_prepare(void *object, int32_t child, int undo) {
    HostFile *file = object;
    KernelObjectId id = {0}; // none, unless the description is there
    int result = file_poll_description(file, !undo, &id);
    return result <= 0 ? result : kernel_object_hold(file->objects, id, child, undo);
}

static void file_close(void *object) {
    HostFile *file = object;
    Instance *instance = kernel_host_ready_unregister(&file->readiness);
    kernel_listing_release(&file->listing);
#ifndef __linux__
    if (file->entries) closedir(file->entries);
    free(file->entry_checkpoints);
#endif
    if (file->unnamed && (!kernel_object_valid(file->poll_id) || kernel_object_exclusive(file->objects, file->poll_id)))
        host_unnamed_release(file->fd);
    free(file->origin);
    close(file->fd);
    // Not before the host descriptor is closed: the last wrapper's put lets the description go.
    guest_description_put(file->wrapper ? file->wrappers : NULL, file->objects, file->poll_id, file->wrapper);
    kernel_shared_epoll_host_closed(instance, file->poll_id);
    free(file);
}

static int file_describe(void *obj, char *out, size_t cap) {
    return kernel_file_inode_name(file_stat, obj, out, cap);
}

// ---- Snapshots (core/snapshot/snapshot.h) ----------------------------------------------------------------
//
// A host file a mount opened is recorded by its path (KernelFsOps.describe_file). The others are
// the worker's standard streams and the guest's pipes. A standard stream is recorded as which one
// it is: a restore gives the guest the restoring worker's stream instead (its output goes where
// that worker's goes). A pipe is recorded with what it holds, read without taking it (tee), and
// its two ends by the pipe they belong to, so that a restore makes one pipe for both.

enum { PIPE_MOST_HELD = 1 << 20 };

static int same_file(const struct stat *a, const struct stat *b) { return a->st_dev == b->st_dev && a->st_ino == b->st_ino; }

// What the pipe that `fd` reads holds, into `out` (malloc'd), without taking it.
static int64_t pipe_contents(int fd, unsigned char **out) {
    *out = NULL;
    int available = 0;
    if (ioctl(fd, FIONREAD, &available)) return result_of(-1);
    if (available <= 0) return 0;
#ifdef __linux__
    if (available > PIPE_MOST_HELD) return -LINUX_ENOTSUP;
    int copy[2];
    if (pipe2(copy, O_CLOEXEC | O_NONBLOCK)) return result_of(-1);
    fcntl(copy[1], F_SETPIPE_SZ, available);
    unsigned char *bytes = malloc((size_t)available);
    int64_t taken = bytes ? result_of(tee(fd, copy[1], (size_t)available, SPLICE_F_NONBLOCK)) : -LINUX_ENOMEM;
    if (taken > 0) taken = result_of(read(copy[0], bytes, (size_t)taken));
    close(copy[0]);
    close(copy[1]);
    if (taken != available) {
        free(bytes);
        return taken < 0 ? taken : -LINUX_EIO;
    }
    *out = bytes;
    return taken;
#else
    return -LINUX_ENOTSUP; // no host call reads a pipe without taking what it reads
#endif
}

static int file_snapshot(void *object, struct SnapshotWriter *out) {
    HostFile *file = object;
    struct stat status, stream;
    int flags = file_get_flags(file);
    if (fstat(file->fd, &status) || flags < 0) return -LINUX_ENOTSUP;
    for (int fd = 0; fd < 3; ++fd) {
        if (file->has_pipe_owner || fstat(fd, &stream) || !same_file(&status, &stream)) continue;
        kernel_snapshot_put_host_stream(out, &(KernelSnapshotHostStream){(uint32_t)fd, (uint32_t)flags});
        return 0;
    }
    if (!S_ISFIFO(status.st_mode) || file->owner) return -LINUX_ENOTSUP;
    int64_t capacity = pipe_capacity_at(file->fd, 0);
    if (capacity < 0) return (int)capacity;
    int write_end = (flags & KOPEN_ACCMODE) == KOPEN_WRONLY;
    unsigned char *held = NULL;
    int64_t size = write_end ? 0 : pipe_contents(file->fd, &held);
    if (size < 0) return (int)size;
    // The inode is the same for both ends.
    if (size > capacity) {
        free(held);
        return -LINUX_EIO;
    }
    kernel_snapshot_put_host_pipe(out, &(KernelSnapshotHostPipe){
        .pipe = (uint64_t)status.st_ino, .write_end = write_end, .flags = (uint32_t)flags,
        .held = held, .size = (uint32_t)size, .capacity = (uint32_t)capacity,
        .has_owner = file->has_pipe_owner, .uid = file->pipe_uid, .gid = file->pipe_gid,
    });
    free(held);
    return 0;
}

static int restore_flags(int fd, uint32_t flags) {
    int host = fcntl(fd, F_GETFL);
    if (host < 0) return (int)result_of(-1);
    host = (host & ~(O_APPEND | O_NONBLOCK)) | (flags & KOPEN_APPEND ? O_APPEND : 0) |
           (flags & KOPEN_NONBLOCK ? O_NONBLOCK : 0);
    return (int)result_of(fcntl(fd, F_SETFL, host));
}

static int stream_restore(KernelSnapshotRestore *restore, uint32_t version, SnapshotReader *in, GuestFdResource *out) {
    KernelSnapshotHostStream stream;
    if (kernel_snapshot_get_host_stream(in, version, &stream)) return -LINUX_EINVAL;
    int fd = fcntl((int)stream.stream, F_DUPFD_CLOEXEC, 3);
    if (fd < 0)
        return kernel_snapshot_fail(restore->message, sizeof(restore->message), -LINUX_EBADF,
                                    "the guest had standard stream %u open, and this worker has it closed", stream.stream);
    // The stream's own flags stay as they are unless the guest made it non-blocking.
    if (stream.flags & KOPEN_NONBLOCK) restore_flags(fd, stream.flags);
    return host_file_open(fd, NULL, restore->block, out);
}

// A pipe of the restore: both ends, until the restore ends (kernel_snapshot_restore_release).
typedef struct {
    int fds[2];
    uint32_t capacity;
    uint32_t uid, gid;
    int has_owner;
    const void *held;
    uint32_t size;
    int taken[2], queue_filled;
} RestoredPipe;

static int make_pipe(int fds[2]) {
    if (pipe(fds)) return -1;
    fcntl(fds[0], F_SETFD, FD_CLOEXEC);
    fcntl(fds[1], F_SETFD, FD_CLOEXEC);
    return 0;
}

static void pipe_release(void *object) {
    RestoredPipe *pipe = object;
    close(pipe->fds[0]);
    close(pipe->fds[1]);
    free(pipe);
}

static int restore_pipe_capacity(int fd, uint32_t capacity, uint32_t held) {
    int64_t current = pipe_capacity_at(fd, 0);
    if (current < 0) return (int)current;
    if (capacity) {
        if (current == capacity) return 0;
        int64_t actual = pipe_capacity_at(fd, capacity);
        return actual < 0 ? (int)actual : actual == capacity ? 0 : -LINUX_EOPNOTSUPP;
    }
    // The legacy record only specifies how many bytes to put back.
    if (current >= held) return 0;
#ifdef __linux__
    int64_t actual = pipe_capacity_at(fd, held);
    return actual < 0 ? (int)actual : actual >= held ? 0 : -LINUX_EOPNOTSUPP;
#else
    return 0; // Darwin grows the anonymous pipe on write.
#endif
}

static int restore_pipe_bytes(int fd, const void *bytes, uint32_t count) {
    int flags = fcntl(fd, F_GETFL);
    if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK)) return (int)result_of(-1);
    int64_t written = result_of(write(fd, bytes, count));
    if (fcntl(fd, F_SETFL, flags)) return (int)result_of(-1);
    return written == count ? 0 : written < 0 ? (int)written : -LINUX_EIO;
}

static int pipe_restore(KernelSnapshotRestore *restore, uint32_t version, SnapshotReader *in, GuestFdResource *out) {
    KernelSnapshotHostPipe record;
    if (kernel_snapshot_get_host_pipe(in, version, &record)) return -LINUX_EINVAL;
    RestoredPipe *pipe = kernel_snapshot_object(restore, record.pipe);
    if (!pipe) {
        if (!(pipe = calloc(1, sizeof(*pipe)))) return -LINUX_ENOMEM;
        if (make_pipe(pipe->fds)) {
            free(pipe);
            return (int)result_of(-1);
        }
        pipe->capacity = record.capacity;
        pipe->has_owner = record.has_owner;
        pipe->uid = record.uid;
        pipe->gid = record.gid;
        int error = restore_pipe_capacity(pipe->fds[1], record.capacity, record.size);
        if (error) {
            pipe_release(pipe);
            return kernel_snapshot_fail(restore->message, sizeof(restore->message), error,
                                        "cannot restore pipe capacity %u for %u queued bytes", record.capacity, record.size);
        }
        error = kernel_snapshot_keep(restore, record.pipe, pipe, pipe_release);
        if (error) {
            pipe_release(pipe);
            return error;
        }
    }
    if (record.capacity != pipe->capacity || record.has_owner != pipe->has_owner ||
        (record.has_owner && (record.uid != pipe->uid || record.gid != pipe->gid)))
        return -LINUX_EINVAL;
    int end = record.write_end;
    if (!end) {
        if (pipe->queue_filled) {
            if (record.size != pipe->size || (record.size && memcmp(record.held, pipe->held, record.size)))
                return -LINUX_EINVAL;
        } else if (record.size) {
            // A legacy read-end record might follow a write-end record with zero bytes.
            int error = record.capacity ? 0 : restore_pipe_capacity(pipe->fds[1], 0, record.size);
            if (!error) error = restore_pipe_bytes(pipe->fds[1], record.held, record.size);
            if (error)
                return kernel_snapshot_fail(restore->message, sizeof(restore->message), error,
                                            "cannot put back the %u bytes a pipe held", record.size);
        }
        pipe->queue_filled = 1;
        pipe->held = record.held;
        pipe->size = record.size;
    }
    unsigned access = record.flags & KOPEN_ACCMODE;
    int fd;
    int independent = pipe->taken[end] || access == KOPEN_RDWR;
    if (independent) {
#ifdef __linux__
        fd = reopen_fd(pipe->fds[0], record.flags & (KOPEN_ACCMODE | KOPEN_NONBLOCK | KOPEN_APPEND));
#else
        return -LINUX_EOPNOTSUPP;
#endif
    } else {
        fd = fcntl(pipe->fds[end], F_DUPFD_CLOEXEC, 3);
    }
    if (fd < 0) return (int)result_of(-1);
    int error = restore_flags(fd, record.flags);
    if (error) {
        close(fd);
        return error;
    }
    error = host_file_open(fd, NULL, restore->block, out);
    if (!error && pipe->has_owner) {
        HostFile *file = out->metadata;
        file->has_pipe_owner = 1;
        file->pipe_uid = pipe->uid;
        file->pipe_gid = pipe->gid;
    }
    if (!error && !independent) pipe->taken[end] = 1;
    return error;
}

const KernelSnapshotFileKind host_file_snapshot_kinds[2] = {
    {KERNEL_SNAPSHOT_FILE_HOST_STREAM, KERNEL_SNAPSHOT_HOST_STREAM_VERSION, stream_restore, NULL},
    {KERNEL_SNAPSHOT_FILE_HOST_PIPE, KERNEL_SNAPSHOT_HOST_PIPE_VERSION, pipe_restore, NULL},
};

// A host file's bytes are its own, from its start (KernelFileOps.backing).
static int file_backing(void *obj, int64_t *host_file, uint64_t *offset, uint64_t *size) {
    struct stat status;
    HostFile *file = obj;
    int fd = file->fd, error = is_guarded(file) ? file->guard->map(file->guard->context, fd, 0) : 0;
    if (error) return error;
    if (fstat(fd, &status) || !S_ISREG(status.st_mode)) return -LINUX_ENODEV;
    *host_file = fd;
    *offset = 0;
    *size = (uint64_t)status.st_size;
    return 0;
}

static const char ROOTLESS_XATTR[] = "com.apple.rootless";
static const char INTERNAL_ROOTLESS_XATTR[] = "user.vmia.rootless";

int host_xattr_is_internal(const char *name) {
    return !strncmp(name, HOST_INTERNAL_XATTR_PREFIX, sizeof(HOST_INTERNAL_XATTR_PREFIX) - 1);
}

static int64_t list_fd_xattrs(int fd, char *out, size_t size) {
    // The host's names may be none at all (a broker leaves out vmia's own) while the owner record
    // still holds a file capability, listed after them.
    int64_t total = host_file_xattr_at(fd, NULL, 0, KXATTR_LIST, NULL, NULL, 0, 0);
    if (total < 0) return total;
    char *raw = malloc((size_t)total + 1);
    if (!raw) return -LINUX_ENOMEM;
    int64_t got = total ? host_file_xattr_at(fd, NULL, 0, KXATTR_LIST, NULL, raw, (size_t)total, 0) : 0;
    if (got < 0) {
        free(raw);
        return got;
    }
    int has_rootless = 0;
    for (ssize_t at = 0; at < got;) {
        size_t len = strnlen(raw + at, (size_t)(got - at));
        if (at + (ssize_t)len >= got) break;
        if (!strcmp(raw + at, ROOTLESS_XATTR)) has_rootless = 1;
        at += (ssize_t)(len + 1);
    }
    size_t kept = 0;
    for (ssize_t at = 0; at < got;) {
        size_t len = strnlen(raw + at, (size_t)(got - at));
        if (at + (ssize_t)len >= got) break;
        size_t entry = len + 1;
        const char *emit = NULL;
        size_t emit_len = 0;
        if (!strcmp(raw + at, INTERNAL_ROOTLESS_XATTR)) {
            if (!has_rootless) {
                emit = ROOTLESS_XATTR;
                emit_len = sizeof(ROOTLESS_XATTR);
            }
        } else if (!host_xattr_is_internal(raw + at) && strcmp(raw + at, KERNEL_FCAPS_XATTR)) {
            // The host's own security.capability is the host's; the guest's is in the owner record.
            emit = raw + at;
            emit_len = entry;
        }
        if (emit) {
            if (out && size) {
                if (kept + emit_len > size) {
                    free(raw);
                    return -LINUX_ERANGE;
                }
                memcpy(out + kept, emit, emit_len);
            }
            kept += emit_len;
        }
        at += (ssize_t)entry;
    }
    free(raw);
    if (host_owner_has_fcaps_at(fd, ".", 0)) {
        if (out && size && kept + sizeof(KERNEL_FCAPS_XATTR) > size) return -LINUX_ERANGE;
        if (out && size) memcpy(out + kept, KERNEL_FCAPS_XATTR, sizeof(KERNEL_FCAPS_XATTR));
        kept += sizeof(KERNEL_FCAPS_XATTR);
    }
    return (int64_t)kept;
}

int64_t host_file_fd_xattr(int fd, KernelXattrOperation op, const char *name, void *value, size_t size, unsigned flags) {
    if (fd < 0) return -LINUX_EBADF;
    if (op == KXATTR_LIST) return list_fd_xattrs(fd, value, size);
    if (!name || !*name) return -LINUX_EINVAL;
    if (!strcmp(name, KERNEL_FCAPS_XATTR)) return host_owner_fcaps_at(fd, ".", 0, op, value, size, flags);
    if (host_xattr_is_internal(name)) return op == KXATTR_SET ? -LINUX_EPERM : -LINUX_ENODATA;
    if (!strcmp(name, ROOTLESS_XATTR)) {
        if (op == KXATTR_SET || op == KXATTR_REMOVE) return -LINUX_EPERM;
        if (op == KXATTR_GET) {
            ssize_t got = host_file_internal_xattr(fd, KXATTR_GET, INTERNAL_ROOTLESS_XATTR, value, size);
            if (got >= 0) return (int64_t)got;
            int err = linux_errno_from_posix(errno);
            if (err != LINUX_ENODATA && err != LINUX_EOPNOTSUPP) return -err;
        }
    }
    if (op != KXATTR_GET && op != KXATTR_SET && op != KXATTR_REMOVE) return -LINUX_EINVAL;
    return host_file_xattr_at(fd, NULL, 0, op, name, value, size, flags);
}

static int64_t file_getxattr(void *obj, const char *name, void *out, size_t size) {
    return host_file_fd_xattr(((const HostFile *)obj)->fd, KXATTR_GET, name, out, size, 0);
}

static int64_t file_xattr(void *obj, KernelXattrOperation op, const char *name, void *value, size_t size,
                          unsigned flags) {
    const HostFile *file = obj;
    HostFileChange change;
    int changes = op == KXATTR_SET || op == KXATTR_REMOVE;
    int error = changes ? begin_change(file, HOST_FILE_ATTRIBUTES, 0, &change) : 0;
    if (error) return error;
    int64_t result = host_file_fd_xattr(file->fd, op, name, value, size, flags);
    if (changes) end_change(file, &change, result);
    return result;
}

const KernelFileOps host_file_ops = {
#ifdef __linux__
    .reopen = reopen_file,
#endif
    .concurrent = 1,
    .host_identity = 1,
    .scope = KSCOPE_DESCRIPTION,
    .waits = 1,
    .snapshot = file_snapshot,
    .read = file_read,
    .write = file_write,
    .pread = file_pread,
#ifdef __linux__
    .copy_range = file_copy_range,
#endif
    .read_held = file_read_held,
    .pwrite = file_pwrite,
    .write_held = file_write_held,
    .positioned_io = file_positioned_io,
    .atomic_position = file_atomic_position,
    .lseek = file_lseek,
    .getdents = file_getdents,
    .ftruncate = file_ftruncate,
    .ioctl = file_ioctl,
    .terminal = file_terminal,
    .set_flags = file_set_flags,
    .get_flags = file_get_flags,
    .stat = file_stat,
    .time_granularity = file_time_granularity,
    .pipe_capacity = file_pipe_capacity,
    .statfs = file_statfs,
    .xattr = file_xattr,
    .getxattr = file_getxattr,
    .fsync = file_fsync,
    .chmod = file_chmod,
    .chown = file_chown,
    .utimens = file_utimens,
    .flock = file_flock,
    .lock = file_lock,
    .held_locks = file_held_locks,
    .poll_description = file_poll_description,
    .description = file_poll_description,
    .join_description = file_join_description,
    .description_created = file_description_created,
    .fork_prepare = file_fork_prepare,
    .describe = file_describe,
    .view = file_view,
    .unview = file_unview,
    .backing = file_backing,
    .close = file_close,
};

static void close_resource(GuestFdResource resource) { file_close(resource.metadata); }

int host_file_open(int fd, const void *owner, const KernelBlockHooks *block, GuestFdResource *out) {
    HostFile *file = calloc(1, sizeof(*file));
    if (!file) {
        close(fd);
        return -LINUX_ENOMEM;
    }
    *file = (HostFile){.fd = fd, .owner = owner, .guard = guard_of(owner), .block = block};
    *out = (GuestFdResource){
        .handle = (uintptr_t)fd,
        .metadata = file,
        .kind = GUEST_FILE_NATIVE,
        .close = close_resource,
        .ops = &host_file_ops,
    };
    return 0;
}

void host_file_set_hostfs(GuestFdResource *resource, KernelHostfs *hostfs) {
    if (resource->ops == &host_file_ops) ((HostFile *)resource->metadata)->hostfs = hostfs;
}

void host_file_set_owner_reader(GuestFdResource *resource, int (*read)(const void *, int, KernelOwner *)) {
    if (resource->ops == &host_file_ops) ((HostFile *)resource->metadata)->read_owner = read;
}

const void *host_file_owner(const GuestFdResource *resource) {
    return resource->ops == &host_file_ops ? ((const HostFile *)resource->metadata)->owner : NULL;
}

int host_file_fd(const GuestFdResource *resource) {
    return resource && resource->ops == &host_file_ops ? ((const HostFile *)resource->metadata)->fd : -1;
}

uint64_t posix_snapshot_description_key(const GuestFdResource *file) {
    if (!file || !file->ops) return 0;
    KernelObjectId id = {0};
    if (kernel_tmpfs_share_file(file, NULL, 0, &id) > 0)
        return ((uint64_t)id.generation << 32) | id.index;
    if (kernel_shared_fifo_file_id(file, &id))
        return ((uint64_t)id.generation << 32) | id.index;
    uint64_t ident = 0;
    if (file->ops->share && file->ops->share(file->metadata, 0, &id, &ident) > 0 && id.index)
        return ((uint64_t)id.generation << 32) | id.index;
    if (file->ops == &host_file_ops) {
        const HostFile *hf = file->metadata;
        if (hf->fd <= 2 && !hf->origin) return 0;
        return (UINT64_C(0x4846) << 48) | ((uint64_t)(uintptr_t)hf & UINT64_C(0x0000ffffffffffff));
    }
    return 0;
}

int posix_snapshot_share_file(KernelSnapshotRestore *restore, unsigned id, GuestFileDescription **file) {
    Instance *inst = restore && restore->process ? restore->process->instance : NULL;
    KernelSnapshotCoord *coord = inst ? inst->snapshot_coord : NULL;
    if (!coord || !id || id > SNAPSHOT_SESSION_OBJECT_LIMIT) return 0;
    KernelSnapshotSharedEntry *e = &coord->shared_files[id];
    if (!*file) {
        if (e->kind == SNAPSHOT_SHARED_HANDLE && inst->fetch_handle && inst->open_handle) {
            int64_t fd64 = -1;
            if (inst->fetch_handle(inst, e->handle_id, 0, &fd64) == 0 && fd64 >= 0) {
                GuestFdResource res;
                if (inst->open_handle(inst, fd64, e->flags, &res) == 0) {
                    *file = guest_file_create(restore->files->table, res);
                    return *file ? 1 : -LINUX_ENOMEM;
                }
                close((int)fd64);
            }
        }
        return 0;
    }
    if (e->kind == SNAPSHOT_SHARED_NONE && inst->hold_handle) {
        const GuestFdResource *res = guest_file_resource(*file);
        int fd = host_file_fd(res);
        if (fd >= 0) {
            const HostFile *hf = res->metadata;
            if (hf->fd > 2 || hf->origin) {
                int64_t hid = -1;
                if (inst->hold_handle(inst, fd, &hid) == 0) {
                    int64_t fl = res->ops->get_flags ? res->ops->get_flags(res->metadata) : KOPEN_RDWR;
                    e->handle_id = hid;
                    e->flags = fl < 0 ? KOPEN_RDWR : (uint32_t)fl;
                    e->kind = SNAPSHOT_SHARED_HANDLE;
                }
            }
        }
    }
    return 0;
}

void posix_snapshot_release_shared_files(Instance *inst) {
    KernelSnapshotCoord *coord = inst ? inst->snapshot_coord : NULL;
    if (!coord || !inst->release_handle) return;
    for (unsigned i = 1; i <= SNAPSHOT_SESSION_OBJECT_LIMIT; ++i) {
        if (coord->shared_files[i].kind == SNAPSHOT_SHARED_HANDLE) {
            (void)inst->release_handle(inst, coord->shared_files[i].handle_id);
            coord->shared_files[i].kind = SNAPSHOT_SHARED_NONE;
            coord->shared_files[i].handle_id = -1;
        }
    }
}

void host_file_note_unnamed(GuestFdResource *resource, const char *origin) {
    if (resource->ops != &host_file_ops) return;
    HostFile *file = resource->metadata;
    file->unnamed = host_unnamed_staged(file->fd);
    if (file->unnamed && origin && strcmp(origin, "/")) file->origin = strdup(origin);
}

int host_file_unnamed_describe(const GuestFdResource *resource, char *out, size_t cap) {
    if (resource->ops != &host_file_ops) return 0;
    const HostFile *file = resource->metadata;
    struct stat status;
    if (!file->unnamed || !host_unnamed_staged(file->fd) || fstat(file->fd, &status)) return 0;
    int length = snprintf(out, cap, "%s/#%llu (deleted)", file->origin ? file->origin : "",
                          (unsigned long long)status.st_ino);
    return length > 0 && (size_t)length < cap ? 1 : -LINUX_ENAMETOOLONG;
}

static int handoff_put(const KernelFiles *files, const GuestFdResource *resource, int share_description,
                       int64_t *handle, SnapshotWriter *out) {
    if (resource->ops != &host_file_ops) return 0;
    const HostFile *file = resource->metadata;
    const char *mount = "";
    for (unsigned index = 0; file->owner && !*mount && index < files->fs->mount_count; ++index)
        if (files->fs->mounts[index].fs == file->owner) mount = files->fs->mounts[index].prefix;
    if (file->owner && !*mount) return 0;
    *handle = file->fd;
    snapshot_put_string(out, mount);
    KernelObjectId id = {0};
    if (share_description) {
        int result = file_poll_description(resource->metadata, 1, &id);
        if (result < 0) return result;
    }
    snapshot_put_u32(out, id.index);
    snapshot_put_u32(out, id.generation);
    if (file->has_pipe_owner) {
        snapshot_put_u32(out, file->pipe_uid);
        snapshot_put_u32(out, file->pipe_gid);
    }
    return 1;
}

static int handoff_get(KernelFiles *files, struct Instance *instance, int64_t handle, SnapshotReader *in,
                       GuestFdResource *out) {
    char prefix[sizeof(files->fs->mounts[0].prefix)];
    snapshot_get_string(in, prefix, sizeof(prefix));
    KernelObjectId id;
    id.index = snapshot_get_u32(in);
    id.generation = snapshot_get_u32(in);
    int has_pipe_owner = in->position < in->size;
    uint32_t pipe_uid = 0, pipe_gid = 0;
    if (has_pipe_owner) {
        pipe_uid = snapshot_get_u32(in);
        pipe_gid = snapshot_get_u32(in);
    }
    const void *owner = NULL;
    for (unsigned index = 0; *prefix && !owner && index < files->fs->mount_count; ++index)
        if (!strcmp(files->fs->mounts[index].prefix, prefix)) owner = files->fs->mounts[index].fs;
    if (in->error || (*prefix && !owner)) {
        close((int)handle);
        return in->error ? in->error : -LINUX_ENOENT;
    }
    if (kernel_object_valid(id) && (!instance || !instance->objects ||
        !kernel_object_held(instance->objects, id, instance->processes->self))) {
        close((int)handle);
        return -LINUX_ESTALE;
    }
    int error = host_file_open((int)handle, owner, files->block, out);
    if (error) return error;
    host_file_note_unnamed(out, NULL);
    HostFile *file = out->metadata;
    if (!owner) file->serial = host_serial_identify(serial_ports, file->fd);
    file->has_pipe_owner = has_pipe_owner;
    file->pipe_uid = pipe_uid;
    file->pipe_gid = pipe_gid;
    if (kernel_object_valid(id)) {
        bind_description(file, instance, id);
        if (!file->unnamed) // a regular file has no readiness to watch
            kernel_host_ready_register(instance, &file->readiness, id, (uintptr_t)file->fd,
                                       KERNEL_HOST_READY_FILE, NULL, NULL);
    }
    return 0;
}

int host_serial_file(int fd, unsigned port, const KernelBlockHooks *block, GuestFdResource *out) {
    int error = host_file_open(fd, NULL, block, out);
    if (!error) ((HostFile *)out->metadata)->serial = port;
    return error;
}

void host_file_set_serials(const HostSerialConfig *config) { serial_ports = config; }

const KernelHandoffFiles host_file_handoff = {.put = handoff_put, .get = handoff_get, .handle_limit = IPC_FD_LIMIT - 1};

int host_open_flags(uint64_t kflags) {
    if ((kflags & KOPEN_TMPFILE) == KOPEN_TMPFILE) return -1;
    uint64_t access = kflags & KOPEN_ACCMODE;
    int flags = (access == KOPEN_WRONLY ? O_WRONLY : access == KOPEN_RDWR ? O_RDWR : O_RDONLY) | O_CLOEXEC;
    if (kflags & KOPEN_CREAT) flags |= O_CREAT;
    if (kflags & KOPEN_EXCL) flags |= O_EXCL;
    if (kflags & KOPEN_NOCTTY) flags |= O_NOCTTY;
#ifdef __linux__
    // Which session a terminal controls is the process table's (core/task/sys_process.h, "Terminals"):
    // the host's sessions never get one from the guest.
    flags |= O_NOCTTY;
#endif
    if (kflags & KOPEN_TRUNC) flags |= O_TRUNC;
    if (kflags & KOPEN_APPEND) flags |= O_APPEND;
    if (kflags & KOPEN_NONBLOCK) flags |= O_NONBLOCK;
    if (kflags & KOPEN_DIRECTORY) flags |= O_DIRECTORY;
    if (kflags & KOPEN_NOFOLLOW) flags |= O_NOFOLLOW;
    if ((kflags & KOPEN_SYNC) == KOPEN_SYNC) flags |= O_SYNC;
    else if (kflags & KOPEN_DSYNC) flags |= O_DSYNC;
#ifdef O_PATH
    if (kflags & KOPEN_PATH) flags = O_PATH | O_CLOEXEC | (flags & (O_DIRECTORY | O_NOFOLLOW));
#endif
    return flags;
}
