// madvise(2) on guest memory core/mm keeps on a macOS host (guest_advice.h).

#include "guest_advice.h"
#include "process.h"
#include "host/posix/errno_map.h"
#include "core/mm/guest_window.h"

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

// ---- The host files behind private file mappings -----------------------------------------------

// A host file kept open for the mappings of it: one descriptor for every mapping of one regular
// file (by device and inode), one each for anything else (a memory object has no inode to tell
// it by), so that a guest with many libraries does not use a descriptor per mapping.
typedef struct {
    dev_t dev;
    ino_t ino; // 0: not shared with another mapping
    int fd;
    unsigned refs;
} KeptFile;

// [start, end) at guest addresses maps files[file] from `offset` on.
typedef struct DarwinAdviceKept {
    uint64_t start, end, offset;
    size_t file;
} Kept;

// The host process's, for the address spaces of all of its guest processes (under its lock).
static KeptFile *files;
static size_t file_count;

static void release_file(size_t index) {
    if (--files[index].refs) return;
    close(files[index].fd);
    files[index] = (KeptFile){0}; // free for the next file
}

static int reserve_kept(DarwinAdvice *advice, size_t more) {
    if (advice->count + more <= advice->capacity) return 0;
    size_t capacity = advice->capacity ? advice->capacity * 2 : 16;
    while (capacity < advice->count + more) capacity *= 2;
    Kept *grown = realloc(advice->kept, capacity * sizeof(*grown));
    if (!grown) return -LINUX_ENOMEM;
    advice->kept = grown;
    advice->capacity = capacity;
    return 0;
}

void darwin_advice_unmapped(DarwinAdvice *advice, uint64_t start, uint64_t size) {
    uint64_t end = start + size;
    for (size_t i = 0; i < advice->count;) {
        Kept *entry = &advice->kept[i];
        if (entry->end <= start || entry->start >= end) { ++i; continue; }
        if (entry->start < start && entry->end > end) { // the range is in its middle: two parts
            if (!reserve_kept(advice, 1)) {
                entry = &advice->kept[i];
                advice->kept[advice->count++] =
                    (Kept){end, entry->end, entry->offset + (end - entry->start), entry->file};
                ++files[entry->file].refs;
            } // else the tail is forgotten: its pages keep what they hold when discarded
            entry->end = start;
            ++i;
        } else if (entry->start < start) {
            entry->end = start;
            ++i;
        } else if (entry->end > end) {
            entry->offset += end - entry->start;
            entry->start = end;
            ++i;
        } else {
            release_file(entry->file);
            advice->kept[i] = advice->kept[--advice->count];
        }
    }
}

int darwin_advice_forked(DarwinAdvice *child, const DarwinAdvice *parent) {
    if (reserve_kept(child, parent->count)) return -LINUX_ENOMEM;
    for (size_t i = 0; i < parent->count; ++i) {
        child->kept[child->count++] = parent->kept[i];
        ++files[parent->kept[i].file].refs;
    }
    return 0;
}

void darwin_advice_release(DarwinAdvice *advice) {
    for (size_t i = 0; i < advice->count; ++i) release_file(advice->kept[i].file);
    free(advice->kept);
    *advice = (DarwinAdvice){0};
}

// The file of `fd`, kept: an index in `files`, or a negative Linux errno.
static int64_t keep_file(int fd) {
    struct stat status;
    if (fstat(fd, &status)) return -linux_errno_from_posix(errno);
    int regular = S_ISREG(status.st_mode) && status.st_ino;
    size_t free_slot = file_count;
    for (size_t i = 0; i < file_count; ++i) {
        if (!files[i].refs) {
            if (free_slot == file_count) free_slot = i;
        } else if (regular && files[i].ino == status.st_ino && files[i].dev == status.st_dev) {
            ++files[i].refs;
            return (int64_t)i;
        }
    }
    if (free_slot == file_count) {
        KeptFile *grown = realloc(files, (file_count + 1) * sizeof(*grown));
        if (!grown) return -LINUX_ENOMEM;
        files = grown;
        files[file_count++] = (KeptFile){0};
    }
    int copy = fcntl(fd, F_DUPFD_CLOEXEC, WORKER_FIRST_FREE_FD);
    if (copy < 0) return -linux_errno_from_posix(errno);
    files[free_slot] = (KeptFile){.dev = status.st_dev, .ino = regular ? status.st_ino : 0, .fd = copy, .refs = 1};
    return (int64_t)free_slot;
}

int darwin_advice_mapped(DarwinAdvice *advice, uint64_t start, uint64_t size, int fd, int private_file,
                         uint64_t offset) {
    darwin_advice_unmapped(advice, start, size);
    if (!private_file || fd < 0) return 0;
    int error = reserve_kept(advice, 1);
    if (error) return error;
    int64_t file = keep_file(fd);
    if (file < 0) return (int)file;
    advice->kept[advice->count++] = (Kept){start, start + size, offset, (size_t)file};
    return 0;
}

// ---- Discarding ----------------------------------------------------------------------------------

static int host_protection(unsigned access) {
    return (access & (GUEST_READ | GUEST_EXEC) ? PROT_READ : 0) | (access & GUEST_WRITE ? PROT_WRITE : 0);
}

// New pages for a piece: zero (fd -1), or what the file holds at `offset` for guest address `start`.
typedef struct {
    int protection, fd;
    uint64_t start, offset;
} Fresh;

static int fresh_piece(void *host, uint64_t guest, uint64_t size, void *context) {
    const Fresh *fresh = context;
    int flags = MAP_PRIVATE | MAP_FIXED | (fresh->fd < 0 ? MAP_ANON : 0);
    off_t offset = fresh->fd < 0 ? 0 : (off_t)(fresh->offset + (guest - fresh->start));
    return mmap(host, (size_t)size, fresh->protection, flags, fresh->fd, offset) == MAP_FAILED
               ? -linux_errno_from_posix(errno) : 0;
}

typedef struct {
    const DarwinAdvice *files;
    const GuestWindow *view;
} Discarding;

static int discard(const MmSpace *space, uint64_t start, uint64_t size, unsigned kind, unsigned access,
                   void *context) {
    (void)space;
    const Discarding *discarding = context;
    const GuestWindow *view = discarding->view;
    Fresh fresh = {.protection = host_protection(access), .fd = -1};
    if (kind == MM_DISCARD_ANONYMOUS) return guest_window_each_piece(view, start, size, fresh_piece, &fresh);
    // A private file mapping: each part the host mapped from a file it keeps, from that file again.
    // (A part it keeps no file for, one a snapshot restored or core's mremap copied, keeps its
    // pages.)
    uint64_t end = start + size;
    for (size_t i = 0; i < discarding->files->count; ++i) {
        const Kept *entry = &discarding->files->kept[i];
        uint64_t from = entry->start > start ? entry->start : start, to = entry->end < end ? entry->end : end;
        if (from >= to) continue;
        fresh.fd = files[entry->file].fd;
        fresh.start = entry->start;
        fresh.offset = entry->offset;
        int error = guest_window_each_piece(view, from, to - from, fresh_piece, &fresh);
        if (error) return error;
    }
    return 0;
}

int darwin_advice_advise(DarwinAdvice *files, const GuestWindow *view, const MmSpace *space, uint64_t start,
                         uint64_t size, uint64_t advice) {
    Discarding discarding = {files, view};
    return mm_advise_discarding(space, start, size, advice, discard, &discarding);
}
