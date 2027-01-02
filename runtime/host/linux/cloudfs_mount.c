// The members' side of a cloudfs volume (cloudfs.h): every change to its files, logged and counted
// before it is made. The changes of open files come through host_file.h's guard; those by path through the
// operations here, which are dir_fs.h's between two calls.

#include "core/linux_errno.h"
#include "host/linux/cloudfs_tree.h"
#include "host/linux/cloudfs_volume.h"
#include "host/posix/errno_map.h"

#include <errno.h>
#include <fcntl.h>
#include <linux/futex.h>
#include <sched.h>
#include <stdio.h>
#include <string.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
#include <time.h>
#include <unistd.h>

static int failure(void) { return -(int)linux_errno_from_posix(errno); }

// ---- The lock and the bells ----------------------------------------------------------------------

void cloudfs_wait(_Atomic uint32_t *word, uint32_t seen, int ms) {
    struct timespec timeout = {ms / 1000, (long)(ms % 1000) * 1000000};
    syscall(SYS_futex, (uint32_t *)word, FUTEX_WAIT, seen, ms < 0 ? NULL : &timeout, NULL, 0);
}

uint32_t cloudfs_ring(_Atomic uint32_t *word) {
    uint32_t now = atomic_fetch_add(word, 1) + 1;
    syscall(SYS_futex, (uint32_t *)word, FUTEX_WAKE, INT_MAX, NULL, NULL, 0);
    return now;
}

void cloudfs_lock(LinuxCloudfs *volume) {
    _Atomic uint32_t *word = &volume->shared->lock;
    // A change takes microseconds, and a cut may take many milliseconds: look, then sleep between
    // looks. The holder wakes nobody, so that a change without contention makes no system call.
    enum { LOOKS = 64, SLEEPS = 1000, SLEEP_MS = 2 };
    for (int i = 0; i < LOOKS + SLEEPS; ++i) {
        if (kernel_ptable_try_lock_member_word(volume->processes, word)) return;
        uint32_t holder = atomic_load_explicit(word, memory_order_relaxed);
        if (i < LOOKS) sched_yield();
        else if (holder) cloudfs_wait(word, holder, SLEEP_MS);
    }
    // A holder that is gone for good is found by the table's own way of waiting.
    kernel_ptable_wait_member_word(volume->processes, word);
}

void cloudfs_unlock(LinuxCloudfs *volume) { kernel_ptable_unlock_member_word(&volume->shared->lock); }

// The volume's lock is inside the process's: a system call that holds those waits for it (guard_begin). So what sleeps
// without the process's locks, and takes them again, does neither while it holds the volume's. The opens below it are
// such a sleep for dir_fs, which cannot tell that they find no FIFO: they make a new file, or cut one that is regular.
static void unlock_before_sleep(void *context) {
    const KernelBlockHooks *locks = ((LinuxCloudfs *)context)->process_locks;
    if (!kernel_ptable_holds_member_word()) locks->unlock_before_sleep(locks->ctx);
}

static void lock_after_sleep(void *context) {
    const KernelBlockHooks *locks = ((LinuxCloudfs *)context)->process_locks;
    if (!kernel_ptable_holds_member_word()) locks->lock_after_sleep(locks->ctx);
}

// ---- Changes ---------------------------------------------------------------------------------------

// With the lock held: logs `change`, and starts the interval at whose end it is committed.
static void note(LinuxCloudfs *volume, CloudfsChangeKind kind, uint64_t file, uint64_t offset, uint64_t length,
                 const void *data) {
    CloudfsShared *shared = volume->shared;
    volume->log.append(volume->log.context, &(CloudfsChange){kind, file, offset, length}, data);
    uint64_t dirty = atomic_fetch_add_explicit(&shared->dirty, length, memory_order_relaxed);
    if (!atomic_exchange_explicit(&shared->changed, 1, memory_order_relaxed) ||
        (dirty < CLOUDFS_DIRTY_MOST && dirty + length >= CLOUDFS_DIRTY_MOST))
        cloudfs_ring(&shared->bell);
}

static int enter(LinuxCloudfs *volume) {
    cloudfs_lock(volume);
    if (!atomic_load_explicit(&volume->shared->stopped, memory_order_relaxed)) return 0;
    cloudfs_unlock(volume);
    return -LINUX_EIO;
}

// Has the files counted again, which finds what was freed, and room made for `bytes` more: `what` is shared->room or
// ->host_room. Without the lock. The broker's process may be ending: then nobody counts, and what is known stands.
static void count_again(LinuxCloudfs *volume, _Atomic uint64_t *what, uint64_t bytes) {
    CloudfsShared *shared = volume->shared;
    uint64_t room = atomic_load(what);
    while (room < bytes && !atomic_compare_exchange_weak(what, &room, bytes)) {}
    uint32_t mine = cloudfs_ring(&shared->count_bell), done;
    enum { TRIES = CLOUDFS_ROOM_MS / 20 + 100, TRY_MS = 20 };
    for (int i = 0; i < TRIES && (int32_t)((done = atomic_load(&shared->counts_done)) - mine) < 0; ++i) {
        if (kernel_current && kernel_signal_fatal_pending(kernel_current)) return;
        cloudfs_wait(&shared->counts_done, done, TRY_MS);
    }
}

// Whether a change that failed with `error` is to be made once more: the host's disk was full, and what is uploaded of
// this volume may have made room there. *again: whether this is the second time. Without the lock.
static int host_was_full(LinuxCloudfs *volume, int64_t error, uint64_t bytes, int *again) {
    if ((error != -LINUX_ENOSPC && error != -LINUX_EDQUOT) || *again) return 0;
    *again = 1;
    count_again(volume, &volume->shared->host_room, bytes);
    return 1;
}

// ---- Pieces that are elsewhere (cloudfs_absent.h) ---------------------------------------------------

static void mark_recent(LinuxCloudfs *volume, uint64_t inode, uint64_t piece) {
    _Atomic unsigned char *recent = cloudfs_recent(volume->shared, inode, piece);
    if (!atomic_load_explicit(recent, memory_order_relaxed)) atomic_store_explicit(recent, 1, memory_order_relaxed);
}

// Brings pieces [first, last] of a file: 0 once a look found each of them there. Without the lock, so one may be gone
// again. The store may be away, and then this waits for it; a guest thread that is being killed does not.
static int bring(LinuxCloudfs *volume, uint64_t inode, uint64_t first, uint64_t last) {
    CloudfsShared *shared = volume->shared;
    CloudfsAbsent *map = volume->absent;
    for (uint64_t piece = first; piece <= last; ++piece) mark_recent(volume, inode, piece);
    for (int asked = 0;; asked = 1) {
        int news = 0;
        const uint32_t seen = atomic_load(&shared->fetched);
        CloudfsSpan *span;
        cloudfs_lock(volume);
        uint64_t piece = first, next = cloudfs_absent_next(map, inode, first, last, &span);
        int error = next == CLOUDFS_NO_PIECE ? 0 : atomic_load(&shared->stopped) ? -LINUX_EIO : 1;
        for (; error > 0 && next != CLOUDFS_NO_PIECE; piece = next + 1, next = piece > last ? CLOUDFS_NO_PIECE : cloudfs_absent_next(map, inode, piece, last, &span)) {
            const int failed = cloudfs_piece_get(span->failed, next);
            if (failed && asked) error = -atomic_load(&shared->fetch_error);
            if (failed) cloudfs_piece_set(span->failed, next, 0);
            if (error <= 0 || cloudfs_piece_get(span->wanted, next)) continue;
            cloudfs_piece_set(span->wanted, next, 1);
            news = 1;
        }
        cloudfs_unlock(volume);
        if (error <= 0) return error;
        if (kernel_current && kernel_signal_fatal_pending(kernel_current)) return -LINUX_EINTR;
        enum { LOOK_MS = 200 };
        if (news) cloudfs_ring(&shared->fetch_bell);
        cloudfs_wait(&shared->fetched, seen, LOOK_MS);
    }
}

// With the lock held, before a change of bytes from `from` on in a file of `size`: the pieces it touches, of those the
// file has. 0 when they are there; 1 when the lock was let go of to bring them, and the caller looks again at what it
// knew; or an error.
static int have_pieces(LinuxCloudfs *volume, uint64_t inode, uint64_t size, uint64_t from, uint64_t end) {
    if (from >= size || end <= from) return 0;
    const uint64_t first = cloudfs_piece(from), last = cloudfs_piece((end < size ? end : size) - 1);
    if (cloudfs_absent_next(volume->absent, inode, first, last, NULL) == CLOUDFS_NO_PIECE) return 0;
    cloudfs_unlock(volume);
    int error = bring(volume, inode, first, last);
    cloudfs_lock(volume);
    return error ? error : atomic_load(&volume->shared->stopped) ? -LINUX_EIO : 1;
}

// A file of `size` bytes grows to `end`. The new pieces are zeros; a process that was killed as it cut the file
// shorter may have left them marked.
static void grown(LinuxCloudfs *volume, uint64_t inode, uint64_t size, uint64_t end) {
    const uint64_t last = cloudfs_piece(end - 1);
    for (uint64_t piece = size ? cloudfs_piece(size - 1) + 1 : 0;
         piece <= last && (piece = cloudfs_absent_next(volume->absent, inode, piece, last, NULL)) != CLOUDFS_NO_PIECE; ++piece)
        cloudfs_absent_clear(volume->absent, inode, piece);
}

static uint64_t charge(uint64_t size) { return cloudfs_charge(S_IFREG, size); }

// What a file of `size` bytes, all of whose pieces from `to` on go, gives back.
static uint64_t cut_shorter(LinuxCloudfs *volume, uint64_t inode, uint64_t size, uint64_t to) {
    const uint64_t absent = cloudfs_absent_bytes(volume->absent, inode, size);
    if (absent) cloudfs_absent_forget(volume->absent, inode, to ? cloudfs_piece(to - 1) + 1 : 0);
    return charge(size) - charge(to) - (absent - cloudfs_absent_bytes(volume->absent, inode, to));
}

// Pieces [first, last] of a file are read: whether what follows them is to be brought now.
static void reach_marks(CloudfsShared *shared, uint64_t inode, uint64_t first, uint64_t last) {
    for (unsigned i = 0; i < CLOUDFS_STREAMS; ++i) {
        CloudfsMark *mark = &shared->marks[i];
        if (atomic_load_explicit(&mark->inode, memory_order_acquire) != inode || first > atomic_load(&mark->last) ||
            last < atomic_load(&mark->first) || !atomic_compare_exchange_strong(&mark->inode, &(uint64_t){inode}, 0))
            continue;
        atomic_store(&mark->reached, 1);
        cloudfs_ring(&shared->fetch_bell);
    }
}

static int guard_begin_read(void *context, HostFileRead *read) {
    LinuxCloudfs *volume = context;
    const uint64_t first = cloudfs_piece((uint64_t)read->offset);
    const uint64_t last = read->length > (uint64_t)INT64_MAX - (uint64_t)read->offset
                              ? cloudfs_piece(INT64_MAX)
                              : cloudfs_piece((uint64_t)read->offset + read->length - 1);
    mark_recent(volume, read->inode, first);
    for (;;) {
        read->seen = atomic_load(&volume->absent->moves);
        if (!atomic_load_explicit(&volume->absent->count, memory_order_acquire)) return 0;
        struct stat status;
        if (fstat(read->fd, &status)) return failure();
        if (status.st_size <= read->offset) return 0;
        uint64_t end = cloudfs_piece((uint64_t)status.st_size - 1);
        if (end > last) end = last;
        if (cloudfs_absent_next(volume->absent, read->inode, first, end, NULL) == CLOUDFS_NO_PIECE) {
            reach_marks(volume->shared, read->inode, first, end);
            return 0;
        }
        if (!read->wait) return -LINUX_EAGAIN;
        int error = bring(volume, read->inode, first, end);
        if (error) return error;
    }
}

static int guard_end_read(void *context, const HostFileRead *read) {
    return atomic_load(&((LinuxCloudfs *)context)->absent->moves) != read->seen;
}

static int guard_map(void *context, int fd, int writable) {
    LinuxCloudfs *volume = context;
    CloudfsShared *shared = volume->shared;
    struct stat status;
    if (fstat(fd, &status)) return failure();
    const uint64_t inode = status.st_ino;
    // First pinned, so that what is brought stays.
    cloudfs_lock(volume);
    const uint32_t count = atomic_load(&shared->pinned_count);
    uint32_t at = 0;
    while (at < count && at < CLOUDFS_PINNED_MOST && shared->pinned[at] != inode) ++at;
    if (at == count) {
        if (at < CLOUDFS_PINNED_MOST) shared->pinned[at] = inode;
        atomic_store(&shared->pinned_count, count + 1);
    }
    if (writable) note(volume, CLOUDFS_CHANGE_MAPPED, inode, 0, 0, NULL);
    cloudfs_unlock(volume);
    return status.st_size ? bring(volume, inode, 0, cloudfs_piece((uint64_t)status.st_size - 1)) : 0;
}

// Takes `bytes` of the volume's space, or less when `partly`: what it got. With the lock held, which it
// lets go of to have the files counted again when there is not enough; the caller looks again at
// what it knew.
static uint64_t take_space(LinuxCloudfs *volume, uint64_t bytes, int partly, int *counted) {
    CloudfsShared *shared = volume->shared;
    uint64_t used = atomic_load_explicit(&shared->used, memory_order_relaxed);
    const uint64_t limit = atomic_load_explicit(&shared->limit, memory_order_relaxed);
    uint64_t left = used < limit ? limit - used : 0;
    if (bytes > left && !*counted) {
        cloudfs_unlock(volume);
        count_again(volume, &shared->room, bytes);
        cloudfs_lock(volume);
        *counted = 1;
        return UINT64_MAX;
    }
    uint64_t taken = bytes <= left ? bytes : partly ? left / CLOUDFS_BLOCK * CLOUDFS_BLOCK : 0;
    atomic_store_explicit(&shared->used, used + taken, memory_order_relaxed);
    return taken;
}

static void give_space(LinuxCloudfs *volume, uint64_t bytes) {
    _Atomic uint64_t *used = &volume->shared->used;
    uint64_t now = atomic_load_explicit(used, memory_order_relaxed);
    atomic_store_explicit(used, now > bytes ? now - bytes : 0, memory_order_relaxed);
}

// ---- Open files (HostFileGuard) ------------------------------------------------------------------

static int begin_write(LinuxCloudfs *volume, HostFileChange *change, int *counted) {
    int flags = fcntl(change->fd, F_GETFL);
    struct stat status;
    if (flags < 0 || fstat(change->fd, &status)) return failure();
    uint64_t size = (uint64_t)status.st_size;
    int64_t at = flags & O_APPEND ? status.st_size : change->offset >= 0 ? change->offset : lseek(change->fd, 0, SEEK_CUR);
    if (at < 0) return failure();
    if (change->length > (uint64_t)(INT64_MAX - at)) return -LINUX_EFBIG;
    // A write past the end changes the piece the end is in.
    const uint64_t from = (uint64_t)at >= size && size % CLOUDFS_PIECE ? size - 1 : (uint64_t)at;
    int moved = have_pieces(volume, status.st_ino, size, from, (uint64_t)at + change->length);
    if (moved) return moved;
    uint64_t end = (uint64_t)at + change->length, growth = end > size ? charge(end) - charge(size) : 0;
    if (growth) {
        uint64_t taken = take_space(volume, growth, 1, counted);
        if (taken == UINT64_MAX) return 1;
        if (taken < growth) {
            // What still fits: the rest of the last block the file has, and the blocks taken.
            end = charge(size) - CLOUDFS_BLOCK + taken;
            growth = taken;
            if (end <= (uint64_t)at) {
                give_space(volume, taken);
                return -LINUX_ENOSPC;
            }
            change->length = end - (uint64_t)at;
        }
    }
    if (end > size) grown(volume, status.st_ino, size, end);
    mark_recent(volume, status.st_ino, cloudfs_piece((uint64_t)at));
    change->offset = at;
    change->synchronous = (flags & O_DSYNC) != 0; // O_SYNC has it too
    change->size = size;
    change->reserved = growth;
    note(volume, CLOUDFS_CHANGE_DATA, status.st_ino, (uint64_t)at, change->length, NULL);
    // The bytes between the old end and a write beyond it are zeros now, whatever a version had there.
    if ((uint64_t)at > size) note(volume, CLOUDFS_CHANGE_SIZE, status.st_ino, size, 0, NULL);
    return 0;
}

static int begin_resize(LinuxCloudfs *volume, HostFileChange *change, int *counted) {
    struct stat status;
    if (fstat(change->fd, &status)) return failure();
    uint64_t size = (uint64_t)status.st_size, to = (uint64_t)change->offset;
    // The piece that is cut, or that zeros follow now, changes.
    uint64_t edge = to < size ? to : size;
    int moved = edge % CLOUDFS_PIECE ? have_pieces(volume, status.st_ino, size, edge - 1, edge) : 0;
    if (moved) return moved;
    uint64_t growth = to > size ? charge(to) - charge(size) : 0;
    if (growth) {
        uint64_t taken = take_space(volume, growth, 0, counted);
        if (taken == UINT64_MAX) return 1;
        if (taken < growth) return -LINUX_ENOSPC;
        grown(volume, status.st_ino, size, to);
    }
    change->size = size;
    change->reserved = growth;
    note(volume, CLOUDFS_CHANGE_SIZE, status.st_ino, to < size ? to : size, 0, NULL);
    return 0;
}

static int guard_begin(void *context, HostFileChange *change) {
    LinuxCloudfs *volume = context;
    int error = enter(volume), counted = 0;
    if (error) return error;
    switch (change->kind) {
    case HOST_FILE_WRITE:
        while ((error = begin_write(volume, change, &counted)) > 0) {}
        break;
    case HOST_FILE_RESIZE:
        while ((error = begin_resize(volume, change, &counted)) > 0) {}
        break;
    case HOST_FILE_ATTRIBUTES: note(volume, CLOUDFS_CHANGE_NAMES, 0, 0, 0, NULL); break;
    }
    if (error) cloudfs_unlock(volume);
    return error;
}

static int guard_end(void *context, HostFileChange *change, int64_t result) {
    LinuxCloudfs *volume = context;
    if (change->kind == HOST_FILE_WRITE && change->reserved) {
        uint64_t end = result > 0 ? (uint64_t)(change->offset + result) : 0;
        uint64_t kept = end > change->size ? charge(end) - charge(change->size) : 0;
        if (kept < change->reserved) give_space(volume, change->reserved - kept);
    } else if (change->kind == HOST_FILE_RESIZE) {
        uint64_t to = (uint64_t)change->offset;
        struct stat status;
        if (result < 0) give_space(volume, change->reserved);
        else if (to < change->size && !fstat(change->fd, &status))
            give_space(volume, cut_shorter(volume, status.st_ino, change->size, to));
    }
    cloudfs_unlock(volume);
    return host_was_full(volume, result, change->length, &change->again);
}

// Every change made before this is committed when it returns 0. A guest thread that is being killed does
// not wait for a store that is away.
static int commit_now(LinuxCloudfs *volume) {
    CloudfsShared *shared = volume->shared;
    if (volume->log.durability == CLOUDFS_SURVIVES_MACHINE) {
        uint64_t position;
        cloudfs_lock(volume);
        int error = volume->log.cut(volume->log.context, &position);
        cloudfs_unlock(volume);
        if (!error) error = volume->log.wait(volume->log.context, position);
        return atomic_load(&shared->stopped) ? -LINUX_EIO : error;
    }
    uint32_t mine = atomic_fetch_add(&shared->commits_wanted, 1) + 1;
    cloudfs_ring(&shared->bell);
    for (;;) {
        uint32_t done = atomic_load(&shared->commits_done);
        if (atomic_load(&shared->stopped)) return -LINUX_EIO;
        if ((int32_t)(done - mine) >= 0) return 0;
        if (kernel_current && kernel_signal_fatal_pending(kernel_current)) return -LINUX_EINTR;
        enum { LOOK_MS = 200 };
        cloudfs_wait(&shared->commits_done, done, LOOK_MS);
    }
}

static int guard_sync(void *context, int fd) {
    (void)fd; // a version is of all the files: the ones that go with this one are whole beside it
    return commit_now(context);
}

uint64_t cloudfs_number(const LinuxCloudfs *volume, uint64_t inode) {
    size_t low = 0, high = volume->number_count;
    while (low < high) {
        size_t middle = low + (high - low) / 2;
        if (volume->numbers[middle].inode < inode) low = middle + 1;
        else high = middle;
    }
    return low < volume->number_count && volume->numbers[low].inode == inode ? volume->numbers[low].number : volume->number_base + inode;
}

static uint64_t guard_number(void *context, uint64_t inode) { return cloudfs_number(context, inode); }

// What the host said of a file, as the guest is told it. Everything here and in dir_fs.c goes by the host's own numbers.
static void show(const LinuxCloudfs *volume, KernelStat *status) {
    status->ino = cloudfs_number(volume, status->ino);
    status->dev = volume->device;
    status->dev_major = major(volume->device);
    status->dev_minor = minor(volume->device);
}

static void correct_links(const CloudfsShared *shared, KernelStat *status) {
    if (!atomic_load_explicit(&shared->removed_count, memory_order_acquire) || !status->nlink) return;
    for (size_t i = 0; i < CLOUDFS_REMOVED_MOST; ++i)
        if (shared->removed[i] == status->ino) {
            --status->nlink; // the name in the other directory (keep_removed)
            return;
        }
}

static void guard_stat(void *context, KernelStat *status) {
    const CloudfsShared *shared = ((LinuxCloudfs *)context)->shared;
    CloudfsAbsent *absent = ((LinuxCloudfs *)context)->absent;
    if ((status->mode & KERNEL_S_IFMT) == KERNEL_S_IFREG)
        status->blocks += cloudfs_absent_bytes(absent, status->ino, (uint64_t)status->size) / 512;
    correct_links(shared, status);
    show(context, status);
}

static void guard_statfs(void *context, KernelStatfs *out) {
    LinuxCloudfs *volume = context;
    const CloudfsShared *shared = volume->shared;
    if (atomic_load(&shared->changed)) count_again(volume, &volume->shared->room, 0);
    uint64_t used = atomic_load(&shared->used);
    out->f_bsize = out->f_frsize = CLOUDFS_BLOCK;
    const uint64_t limit = atomic_load(&shared->limit);
    out->f_blocks = limit / CLOUDFS_BLOCK;
    out->f_bfree = out->f_bavail = used < limit ? (limit - used) / CLOUDFS_BLOCK : 0;
}

// ---- Changes by path -------------------------------------------------------------------------------

// A file that loses its last name takes its space until nobody has it open, which no process here
// can tell. So it gets a name in a directory of its own first, and the broker's process, which counts
// the files, removes it once it can have the file to itself (cloudfs_commit.c). Its inode number is
// not another file's until then. With the lock held, before the change of the names; when that then
// fails, the file has both names and the count drops this one.
// One with absent pieces is only removed so: whoever has it open may still read them. 0, or -LINUX_EBUSY when there is
// no room to.
static int keep_removed(LinuxCloudfs *volume, KernelFsNode dir, const char *path) {
    KernelStat status;
    if (dir_fs_ops.stat(&volume->directory, dir, path, 1, &status) || (status.mode & KERNEL_S_IFMT) == KERNEL_S_IFDIR ||
        status.nlink != 1)
        return 0;
    // The number may be another file's soon, also when there is no room to keep this one.
    note(volume, CLOUDFS_CHANGE_GONE, status.ino, 0, 0, NULL);
    CloudfsShared *shared = volume->shared;
    if ((status.mode & KERNEL_S_IFMT) != KERNEL_S_IFREG || !status.size) return 0;
    for (size_t i = 0; i < CLOUDFS_REMOVED_MOST; ++i) {
        if (shared->removed[i]) continue;
        char name[32];
        snprintf(name, sizeof(name), "%llu", (unsigned long long)status.ino);
        shared->removed[i] = status.ino;
        atomic_fetch_add_explicit(&shared->removed_count, 1, memory_order_release);
        if (dir_fs_ops.link(&volume->directory, dir, path, (KernelFsNode){.handle = (uintptr_t)volume->removed_fd}, name, 0)) {
            shared->removed[i] = 0;
            atomic_fetch_sub_explicit(&shared->removed_count, 1, memory_order_release);
            break;
        }
        return 0;
    }
    return cloudfs_absent_bytes(volume->absent, status.ino, (uint64_t)status.size) ? -LINUX_EBUSY : 0;
}

// Before a change that makes a name: 0 with the lock held, and the file it may make counted.
static int enter_making(LinuxCloudfs *volume) {
    int error = enter(volume), counted = 0;
    if (error) return error;
    uint64_t taken;
    while ((taken = take_space(volume, CLOUDFS_BLOCK, 0, &counted)) == UINT64_MAX) {}
    if (!taken) {
        cloudfs_unlock(volume);
        return -LINUX_ENOSPC;
    }
    note(volume, CLOUDFS_CHANGE_NAMES, 0, 0, 0, NULL);
    return 0;
}

static int leave_making(LinuxCloudfs *volume, int error) {
    if (error) give_space(volume, CLOUDFS_BLOCK);
    cloudfs_unlock(volume);
    return error;
}

// The result of `make`, a call that makes a name, counted; once more when the host's disk was full.
#define MAKING(volume, make)                                                                                             \
    do {                                                                                                                 \
        int again = 0, error;                                                                                            \
        do {                                                                                                             \
            if (!(error = enter_making(volume))) error = leave_making(volume, make);                                     \
        } while (host_was_full(volume, error, CLOUDFS_BLOCK, &again));                                                   \
        return error;                                                                                                    \
    } while (0)

static int enter_names(LinuxCloudfs *volume) {
    int error = enter(volume);
    if (!error) note(volume, CLOUDFS_CHANGE_NAMES, 0, 0, 0, NULL);
    return error;
}

static int leave(LinuxCloudfs *volume, int error) {
    cloudfs_unlock(volume);
    return error;
}

static int make_file(LinuxCloudfs *volume, KernelFsNode dir, const char *path, uint64_t flags, uint32_t mode,
                     const KernelNewOwner *owner, KernelOpened *out) {
    MAKING(volume, dir_fs_ops.open(&volume->directory, dir, path, flags | KOPEN_EXCL, mode, owner, out));
}

// One try of an open that may make or cut the file, by what is there: 1 when another process changed that
// meanwhile, and it is to be tried again.
static int try_open(LinuxCloudfs *volume, KernelFsNode dir, const char *path, uint64_t flags, uint32_t mode,
                    const KernelNewOwner *owner, KernelOpened *out) {
    void *fs = &volume->directory;
    int nofollow = (flags & KOPEN_NOFOLLOW) != 0;
    KernelStat status = {0}, again;
    uint64_t asked = flags;
    int error = dir_fs_ops.stat(fs, dir, path, nofollow, &status);
    if (error == -LINUX_ENOENT && (flags & KOPEN_CREAT)) {
        error = make_file(volume, dir, path, flags, mode, owner, out);
        return error == -LINUX_EEXIST && !(flags & KOPEN_EXCL) ? 1 : error;
    }
    if (!(flags & KOPEN_EXCL)) flags &= ~(uint64_t)KOPEN_CREAT; // it is there, and counted
    if (!error && (flags & KOPEN_TRUNC) && (status.mode & KERNEL_S_IFMT) == KERNEL_S_IFREG) {
        if ((error = enter(volume))) return error;
        if (dir_fs_ops.stat(fs, dir, path, nofollow, &again) || again.ino != status.ino) return leave(volume, 1);
        if (again.size) note(volume, CLOUDFS_CHANGE_SIZE, again.ino, 0, 0, NULL);
        error = dir_fs_ops.open(fs, dir, path, flags, mode, owner, out);
        if (!error) give_space(volume, cut_shorter(volume, again.ino, (uint64_t)again.size, 0));
        return leave(volume, error);
    }
    error = dir_fs_ops.open(fs, dir, path, flags, mode, owner, out); // which may wait: a FIFO's
    return error == -LINUX_ENOENT && status.ino && (asked & KOPEN_CREAT) ? 1 : error;
}

static int fs_open(void *fs, KernelFsNode dir, const char *path, uint64_t flags, uint32_t mode,
                   const KernelNewOwner *owner, KernelOpened *out) {
    if (!(flags & (KOPEN_CREAT | KOPEN_TRUNC)) || (flags & KOPEN_PATH))
        return dir_fs_ops.open(fs, dir, path, flags, mode, owner, out);
    enum { TRIES = 16 };
    int result = 1;
    for (int i = 0; result == 1 && i < TRIES; ++i) result = try_open(fs, dir, path, flags, mode, owner, out);
    return result == 1 ? -LINUX_ENOENT : result;
}

static int fs_open_whole(void *fs, KernelFsNode dir, const char *path, uint64_t flags, KernelOpened *out,
                         KernelFsLink *link) {
    if (flags & KOPEN_TRUNC) return KERNEL_FS_WALK;
    return dir_fs_ops.open_whole(fs, dir, path, flags, out, link);
}

static int fs_mkdir(void *fs, KernelFsNode dir, const char *path, uint32_t mode, const KernelNewOwner *owner) {
    MAKING(fs, dir_fs_ops.mkdir(fs, dir, path, mode, owner));
}

static int fs_mknod(void *fs, KernelFsNode dir, const char *path, uint32_t mode, uint64_t device,
                    const KernelNewOwner *owner) {
    MAKING(fs, dir_fs_ops.mknod(fs, dir, path, mode, device, owner));
}

static int fs_symlink(void *fs, const char *target, KernelFsNode dir, const char *path, const KernelNewOwner *owner) {
    MAKING(fs, dir_fs_ops.symlink(fs, target, dir, path, owner));
}

static int fs_unlink(void *fs, KernelFsNode dir, const char *path, int remove_directory) {
    int error = enter_names(fs);
    if (error) return error;
    if (!remove_directory) error = keep_removed(fs, dir, path);
    return leave(fs, error ? error : dir_fs_ops.unlink(fs, dir, path, remove_directory));
}

static int fs_rename(void *fs, KernelFsNode from, const char *from_path, KernelFsNode to, const char *to_path,
                     unsigned flags) {
    int error = enter_names(fs);
    if (error) return error;
    if (!(flags & (KERNEL_RENAME_NOREPLACE | KERNEL_RENAME_EXCHANGE))) error = keep_removed(fs, to, to_path);
    return leave(fs, error ? error : dir_fs_ops.rename(fs, from, from_path, to, to_path, flags));
}

static int fs_link(void *fs, KernelFsNode from, const char *from_path, KernelFsNode to, const char *to_path, int follow) {
    int error = enter_names(fs);
    return error ? error : leave(fs, dir_fs_ops.link(fs, from, from_path, to, to_path, follow));
}

static int fs_chmod(void *fs, KernelFsNode dir, const char *path, uint32_t mode, int nofollow) {
    int error = enter_names(fs);
    return error ? error : leave(fs, dir_fs_ops.chmod(fs, dir, path, mode, nofollow));
}

static int fs_chown(void *fs, KernelFsNode dir, const char *path, uint32_t uid, uint32_t gid, uint32_t mode, int nofollow) {
    int error = enter_names(fs);
    return error ? error : leave(fs, dir_fs_ops.chown(fs, dir, path, uid, gid, mode, nofollow));
}

static int fs_utimens(void *fs, KernelFsNode dir, const char *path, const KernelTimespec times[2], int nofollow) {
    int error = enter_names(fs);
    return error ? error : leave(fs, dir_fs_ops.utimens(fs, dir, path, times, nofollow));
}

static int fs_setxattr(void *fs, KernelFsNode dir, const char *path, int nofollow, const char *name, const void *value,
                       size_t size, int flags) {
    int error = enter_names(fs);
    return error ? error : leave(fs, dir_fs_ops.setxattr(fs, dir, path, nofollow, name, value, size, flags));
}

static int fs_removexattr(void *fs, KernelFsNode dir, const char *path, int nofollow, const char *name) {
    int error = enter_names(fs);
    return error ? error : leave(fs, dir_fs_ops.removexattr(fs, dir, path, nofollow, name));
}

static int fs_set_dir_attribute(void *fs, KernelFsNode dir, unsigned attribute, uint32_t value, const char *label) {
    int error = enter_names(fs);
    return error ? error : leave(fs, dir_fs_ops.set_dir_attribute(fs, dir, attribute, value, label));
}

static int fs_set_file_flags(void *fs, KernelFsNode dir, const char *path, uint32_t value, int nofollow) {
    int error = enter_names(fs);
    return error ? error : leave(fs, dir_fs_ops.set_file_flags(fs, dir, path, value, nofollow));
}

static int fs_statfs(void *fs, KernelFsNode dir, const char *path, KernelStatfs *out) {
    int error = dir_fs_ops.statfs(fs, dir, path, out);
    if (!error) guard_statfs(fs, out);
    return error;
}

static int fs_stat(void *fs, KernelFsNode dir, const char *path, int nofollow, KernelStat *out) {
    int error = dir_fs_ops.stat(fs, dir, path, nofollow, out);
    if (!error) show(fs, out);
    return error;
}

static int fs_stat_whole(void *fs, KernelFsNode dir, const char *path, int nofollow, KernelStat *out, KernelFsLink *link) {
    int result = dir_fs_ops.stat_whole(fs, dir, path, nofollow, out, link);
    if (!result) show(fs, out);
    return result;
}

static int fs_lookup(void *fs, KernelFsNode dir, const char *name, KernelStat *out, KernelFsNode *child) {
    int error = dir_fs_ops.lookup(fs, dir, name, out, child);
    if (!error) show(fs, out);
    return error;
}

static int fs_lookup_identity(void *fs, KernelFsNode dir, const char *name, KernelStat *out, KernelFsNode *child) {
    int error = dir_fs_ops.lookup_identity(fs, dir, name, out, child);
    if (!error) show(fs, out);
    return error;
}

static int fs_revalidate(void *fs, KernelFsNode dir, const char *name, const KernelStat *cached) {
    KernelStat now;
    return !fs_lookup_identity(fs, dir, name, &now, NULL) && now.ino == cached->ino && now.ctime.sec == cached->ctime.sec &&
           now.ctime.nsec == cached->ctime.nsec && (now.mode & KERNEL_S_IFMT) == (cached->mode & KERNEL_S_IFMT);
}

// Which template the volume is as (linux_cloudfs_template).
static int fs_snapshot(void *fs, KernelFsSnapshot *out) {
    LinuxCloudfs *volume = fs;
    snprintf(out->kind, sizeof(out->kind), "cloudfs");
    cloudfs_lock(volume);
    snprintf(out->identity, sizeof(out->identity), "%s", volume->shared->template);
    cloudfs_unlock(volume);
    if (*out->identity) return 0;
    snprintf(out->identity, sizeof(out->identity), "a cloudfs volume of which there is no template");
    return -LINUX_ENOTSUP;
}

int linux_cloudfs_template(LinuxCloudfs *volume, char *message, size_t capacity) {
    CloudfsShared *shared = volume->shared;
    const uint32_t mine = atomic_fetch_add(&shared->templates_wanted, 1) + 1;
    cloudfs_ring(&shared->bell);
    int error = 0;
    for (;;) {
        const uint32_t done = atomic_load(&shared->templates_done);
        if ((int32_t)(done - mine) >= 0) break;
        if (atomic_load(&shared->stopped)) error = -LINUX_EIO;
        else if (kernel_current && kernel_signal_fatal_pending(kernel_current)) error = -LINUX_EINTR;
        if (error) break;
        enum { LOOK_MS = 200 };
        cloudfs_wait(&shared->templates_done, done, LOOK_MS);
    }
    if (!error) {
        cloudfs_lock(volume);
        error = shared->template_error;
        cloudfs_unlock(volume);
    }
    if (error)
        snprintf(message, capacity, "%s: %s", volume->guest,
                 error == -LINUX_ENOTSUP ? "a cloudfs volume without STORE/remote, whose files no other can begin with"
                 : error == -LINUX_EIO   ? "another instance has opened the session"
                 : error == -LINUX_EINTR ? "ended before the volume's template was made"
                                         : "the volume's template could not be made");
    return error;
}

// What hostfs asks of the files' records (KernelHostfsLower).
static int write_record(void *fs, KernelFsNode dir, const char *path, const KernelOwner *record) {
    int error = enter_names(fs);
    return error ? error : leave(fs, dir_fs_hostfs.write_record(fs, dir, path, record));
}

static uint32_t marker(void *fs, const GuestFdResource *file, KernelStat *status) {
    const uint32_t type = dir_fs_hostfs.marker(fs, file, status);
    if (type) show(fs, status);
    return type;
}

static int create(void *fs, KernelFsNode dir, const char *path, uint32_t mode, uint64_t flags, const KernelOwner *record,
                  KernelOpened *out, int stage) {
    MAKING(fs, dir_fs_hostfs.create(fs, dir, path, mode, flags, record, out, stage));
}

// The tables are dir_fs.h's with these in place, filled in before any thread uses them.
static KernelFsOps operations;
static KernelHostfsLower lower;

static void fill_tables(void) {
    operations = dir_fs_ops;
    operations.open = operations.open_exclusive = fs_open;
    if (operations.open_whole) operations.open_whole = fs_open_whole;
    operations.mkdir = fs_mkdir;
    operations.mknod = fs_mknod;
    operations.symlink = fs_symlink;
    operations.unlink = fs_unlink;
    operations.rename = fs_rename;
    operations.link = fs_link;
    // A file that never had a name is in no version until it is linked, and nothing would count it.
    operations.tmpfile = NULL;
    operations.link_file = NULL;
    operations.chmod = fs_chmod;
    operations.chown = fs_chown;
    operations.utimens = fs_utimens;
    operations.setxattr = fs_setxattr;
    operations.removexattr = fs_removexattr;
    operations.set_dir_attribute = fs_set_dir_attribute;
    operations.set_file_flags = fs_set_file_flags;
    operations.statfs = fs_statfs;
    operations.stat = fs_stat;
    if (operations.stat_whole) operations.stat_whole = fs_stat_whole;
    operations.lookup = fs_lookup;
    operations.lookup_identity = fs_lookup_identity;
    operations.revalidate = fs_revalidate;
    operations.snapshot = fs_snapshot;
    lower = dir_fs_hostfs;
    lower.ops = &operations;
    lower.write_record = write_record;
    lower.marker = marker;
    lower.create = create;
}

// ---- The mount ---------------------------------------------------------------------------------------

const KernelHostfsLower *linux_cloudfs_lower(void) { return &lower; }
const char *linux_cloudfs_directory(const LinuxCloudfs *volume) { return volume->files; }
void *linux_cloudfs_fs(LinuxCloudfs *volume) { return &volume->directory; }

int linux_cloudfs_mount(LinuxCloudfs *volume, KernelProcessTable *processes, const KernelBlockHooks *block) {
    fill_tables();
    volume->processes = processes;
    volume->process_locks = block;
    volume->block = (KernelBlockHooks){unlock_before_sleep, lock_after_sleep, volume};
    int error = dir_fs_init(&volume->directory, volume->live, &volume->block);
    if (error) return error;
    volume->directory.cache = KERNEL_FS_CACHE_TRUST; // the committer changes no name
    volume->guard = (HostFileGuard){.context = volume, .begin = guard_begin, .end = guard_end, .begin_read = guard_begin_read,
                                    .end_read = guard_end_read, .map = guard_map, .sync = guard_sync, .stat = guard_stat, .number = guard_number,
                                    .statfs = guard_statfs};
    host_file_set_guard(&volume->directory, &volume->guard);
    return 0;
}

static int workspace_status(void *context, char *out, size_t capacity) {
    LinuxCloudfs *volume = context;
    const CloudfsShared *shared = volume->shared;
    char template[CLOUDFS_TEMPLATE_TEXT];
    cloudfs_lock(volume);
    memcpy(template, shared->template, sizeof(template));
    cloudfs_unlock(volume);
    return snprintf(out, capacity, "ws=cloudfs rev=%llu term=%llu used=%llu limit=%llu absent=%llu dirty=%d state=%s%s%s",
                    (unsigned long long)atomic_load(&shared->version), (unsigned long long)atomic_load(&shared->term),
                    (unsigned long long)atomic_load(&shared->used), (unsigned long long)atomic_load(&shared->limit),
                    (unsigned long long)atomic_load(&((LinuxCloudfs *)context)->absent->count) * CLOUDFS_PIECE,
                    atomic_load(&shared->changed) != 0,
                    atomic_load(&shared->stopped) ? "lost" : atomic_load(&shared->failing) || atomic_load(&shared->fetch_failing) ? "retrying" : "ok",
                    *template ? " " : "", template);
}

static int workspace_commit(void *context) {
    if (!debug_option("cloudfs-template")) return commit_now(context);
    char message[PATH_MAX + 128];
    int error = linux_cloudfs_template(context, message, sizeof(message));
    if (error) fprintf(stderr, "vmia: %s\n", message);
    return error;
}

InstanceWorkspace linux_cloudfs_workspace(LinuxCloudfs *volume) {
    return (InstanceWorkspace){volume, workspace_status, workspace_commit};
}
