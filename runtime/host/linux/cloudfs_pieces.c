// Bringing pieces of the version to the working files, and taking them away again (cloudfs_absent.h).
//
// A piece goes when all of it is in the version, and nothing has touched it for the longest: the local disk is a
// cache of what is uploaded, and holds alone only what is not. It comes when a member asks.

#include "core/linux_errno.h"
#include "host/linux/cloudfs_committer.h"
#include "host/posix/errno_map.h"

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

enum {
    PIECE_BLOCKS = CLOUDFS_PIECE / CLOUDFS_BLOCK,
    RUN_MOST = 8, // pieces brought at a time
};

static int failure(void) { return -(int)linux_errno_from_posix(errno); }
static int is_full(int error) { return error == -LINUX_ENOSPC || error == -LINUX_EDQUOT; }

// ---- The working files ---------------------------------------------------------------------------------

static int find_open(const CloudfsTree *tree, int root, uint64_t inode) {
    for (size_t i = 0; i < tree->count; ++i) {
        if (tree->entries[i].inode != inode || !S_ISREG(tree->entries[i].file.mode)) continue;
        struct stat status;
        int fd = cloudfs_tree_open(root, tree->entries[i].path, O_RDWR);
        if (fd >= 0 && !fstat(fd, &status) && status.st_ino == inode) return fd;
        if (fd >= 0) close(fd); // it has another name since the scan
    }
    return -LINUX_ENOENT;
}

// With the lock held: opens the working file `inode`, wherever it is.
static int open_file(struct CloudfsCommitter *own, uint64_t inode) {
    LinuxCloudfs *volume = own->volume;
    if (atomic_load(&volume->shared->removed_count))
        for (size_t i = 0; i < CLOUDFS_REMOVED_MOST; ++i)
            if (volume->shared->removed[i] == inode) {
                char name[32];
                snprintf(name, sizeof(name), "%" PRIu64, inode);
                int fd = cloudfs_tree_open(volume->removed_fd, name, O_RDWR);
                if (fd >= 0) return fd;
            }
    int fd = find_open(&own->tree, volume->live_fd, inode);
    if (fd >= 0) return fd;
    CloudfsTree tree;
    int error = cloudfs_tree_scan(&tree, volume->live_fd);
    if (error) return error;
    fd = find_open(&tree, volume->live_fd, inode);
    cloudfs_tree_free(&tree);
    return fd;
}

// The file's bytes went or came, which the guest is not to see.
static void keep_time(int fd, const struct stat *before) {
    const struct timespec times[2] = {{.tv_nsec = UTIME_OMIT}, before->st_mtim};
    if (futimens(fd, times)) return; // it is this user's own file
}

static uint64_t whole_blocks(uint64_t bytes) { return (bytes + CLOUDFS_BLOCK - 1) / CLOUDFS_BLOCK * CLOUDFS_BLOCK; }

// What piece `piece` of a file of `size` bytes counts for.
static uint64_t piece_charge(uint64_t size, uint64_t piece) {
    const uint64_t at = piece * CLOUDFS_PIECE;
    return size <= at ? 0 : size - at < CLOUDFS_PIECE ? whole_blocks(size - at) : CLOUDFS_PIECE;
}

// ---- Taking away -----------------------------------------------------------------------------------------

typedef struct {
    struct CloudfsCommitter *own;
    const Dirty *dirty;
    uint64_t goal; // the volume may use so much
    int recent;    // also what was used since the last look
} Taking;

static int is_pinned(const CloudfsShared *shared, uint64_t inode) {
    const uint32_t count = atomic_load(&shared->pinned_count);
    if (count > CLOUDFS_PINNED_MOST) return 1;
    for (uint32_t i = 0; i < count; ++i)
        if (shared->pinned[i] == inode) return 1;
    return 0;
}

static int piece_dirty(const DirtyFile *dirty, uint64_t piece) {
    if (!dirty) return 0;
    if (dirty->mapped || dirty->cut_to < (piece + 1) * CLOUDFS_PIECE) return 1;
    for (uint64_t block = piece * PIECE_BLOCKS; block < (piece + 1) * PIECE_BLOCKS; ++block)
        if (cloudfs_block_dirty(dirty, block)) return 1;
    return 0;
}

// Takes pieces of one file away. An error is one that every other file would have, too.
static int take_from(const Taking *taking, const CloudfsEntry *entry) {
    struct CloudfsCommitter *own = taking->own;
    LinuxCloudfs *volume = own->volume;
    CloudfsShared *shared = volume->shared;
    const KnownFile *known = cloudfs_known_file(own, entry->inode);
    if (!known || !known->id || known->mapped || is_pinned(shared, entry->inode)) return 0;
    const CloudfsFile *file = cloudfs_image_file(&own->remote.image, known->id);
    const DirtyFile *dirty = cloudfs_dirty_file(taking->dirty, entry->inode);
    struct stat status = {0};
    int fd = -1, error = 0;
    // By its size: the version has no blocks for the zeros at its end, which take space here all the same.
    const uint64_t pieces = file && file->size ? cloudfs_piece(file->size - 1) + 1 : 0;
    for (uint64_t piece = 0; !error && piece < pieces && atomic_load(&shared->used) > taking->goal; ++piece) {
        if (cloudfs_absent_next(volume->absent, entry->inode, piece, piece, NULL) != CLOUDFS_NO_PIECE) continue;
        if (atomic_exchange(cloudfs_recent(shared, entry->inode, piece), 0) && !taking->recent) continue;
        if (piece_dirty(dirty, piece)) continue;
        if (fd < 0) {
            fd = cloudfs_tree_open(volume->live_fd, entry->path, O_RDWR);
            // Another file may have the name now; this one is found by the next scan.
            if (fd < 0 || fstat(fd, &status) || status.st_ino != entry->inode) break;
        }
        const uint64_t charge = piece_charge((uint64_t)status.st_size, piece);
        if (!charge) break;
        if (cloudfs_absent_mark(volume->absent, entry->inode, known->id, piece)) break;
        // Who read before this and looks after it reads again.
        atomic_fetch_add(&volume->absent->moves, 1);
        if (fallocate(fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, (off_t)(piece * CLOUDFS_PIECE), CLOUDFS_PIECE)) {
            error = failure();
            cloudfs_absent_clear(volume->absent, entry->inode, piece);
        } else {
            const uint64_t used = atomic_load(&shared->used);
            atomic_store(&shared->used, used > charge ? used - charge : 0);
        }
    }
    if (fd >= 0) {
        if (status.st_ino == entry->inode) keep_time(fd, &status);
        close(fd);
    }
    return error;
}

static int by_age(const void *a, const void *b) {
    const CloudfsFile *left = &(*(CloudfsEntry *const *)a)->file, *right = &(*(CloudfsEntry *const *)b)->file;
    return left->modified < right->modified ? -1 : left->modified > right->modified;
}

// Takes pieces away until the volume uses no more than `goal`, from the file that changed longest ago on: first those
// that nobody used since the last look, and then, with `recent`, the others. The bytes that went.
static uint64_t take_away(struct CloudfsCommitter *own, uint64_t goal, int recent) {
    LinuxCloudfs *volume = own->volume;
    Dirty dirty = {0};
    size_t count = 0;
    cloudfs_lock(volume);
    const uint64_t before = atomic_load(&volume->shared->used);
    CloudfsEntry **files = malloc((own->tree.count + 1) * sizeof(*files));
    if (files && before > goal && !cloudfs_dirty_read(own, &dirty) && !dirty.any) {
        for (size_t i = 0; i < own->tree.count; ++i)
            if (S_ISREG(own->tree.entries[i].file.mode)) files[count++] = &own->tree.entries[i];
        if (count) qsort(files, count, sizeof(*files), by_age);
        cloudfs_remote_hold(&own->remote);
        int error = 0;
        for (int pass = 0; !error && pass <= recent; ++pass)
            for (size_t i = 0; !error && i < count; ++i) error = take_from(&(Taking){own, &dirty, goal, pass}, files[i]);
        cloudfs_remote_let_go(&own->remote);
    }
    const uint64_t went = before - atomic_load(&volume->shared->used);
    cloudfs_unlock(volume);
    free(files);
    cloudfs_dirty_free(&dirty);
    return went;
}

// Waits until what has changed so far is uploaded, or it is known that it will not be soon.
static void wait_commit(struct CloudfsCommitter *own) {
    CloudfsShared *shared = own->volume->shared;
    const uint32_t mine = atomic_fetch_add(&shared->commits_wanted, 1) + 1;
    cloudfs_ring(&shared->bell);
    enum { LOOK_MS = 50 };
    for (int waited = 0; waited < CLOUDFS_ROOM_MS; waited += LOOK_MS) {
        const uint32_t done = atomic_load(&shared->commits_done);
        if ((int32_t)(done - mine) >= 0 || atomic_load(&shared->failing) || atomic_load(&shared->stopped) || atomic_load(&own->ending))
            break;
        cloudfs_wait(&shared->commits_done, done, LOOK_MS);
    }
}

// Takes pieces away down to `goal`, and when that does not come to `enough`, what a commit makes free too. The bytes
// that went.
static uint64_t let_go(struct CloudfsCommitter *own, uint64_t goal, uint64_t enough) {
    const uint64_t went = take_away(own, goal, 1);
    if (atomic_load(&own->volume->shared->used) <= enough) return went;
    wait_commit(own);
    return went + take_away(own, goal, 1);
}

static int fits(const LinuxCloudfs *volume, uint64_t bytes) {
    return atomic_load(&volume->shared->used) + bytes <= atomic_load(&volume->shared->limit);
}

static uint64_t less(uint64_t from, uint64_t bytes) { return from > bytes ? from - bytes : 0; }

int cloudfs_make_room(struct CloudfsCommitter *own, uint64_t bytes) {
    LinuxCloudfs *volume = own->volume;
    const uint64_t limit = atomic_load(&volume->shared->limit);
    if (fits(volume, bytes)) return 0;
    if (bytes > limit) return -LINUX_ENOSPC;
    // Some more than asked for, so that the next write does not ask again. While the store is away, there is no room
    // but what is uploaded.
    (void)let_go(own, less(limit, bytes + limit / 16), limit - bytes);
    return fits(volume, bytes) ? 0 : -LINUX_ENOSPC;
}

uint64_t cloudfs_make_host_room(struct CloudfsCommitter *own, uint64_t bytes, int commit) {
    // Room for the next commit's pack too: without one nothing more can go.
    const uint64_t used = atomic_load(&own->volume->shared->used), goal = less(used, bytes + CLOUDFS_DIRTY_MOST);
    return commit ? let_go(own, goal, less(used, bytes)) : take_away(own, goal, 1);
}

void cloudfs_relieve(struct CloudfsCommitter *own) {
    const uint64_t limit = atomic_load(&own->volume->shared->limit);
    if (atomic_load(&own->volume->shared->used) > limit - limit / 8) (void)take_away(own, limit - limit / 4, 1);
}

// ---- Bringing ----------------------------------------------------------------------------------------------

// Pieces [first, first + count) of a file, with room for their blocks.
typedef struct {
    uint64_t inode, id, first, count;
    unsigned char *bytes;
    unsigned char *there; // for each block, whether the version has it: others are zeros
    uint64_t asked;       // the piece that is waited for
} Run;

typedef enum {
    MAKE_ROOM,   // others go for it, and what is uploaded first if need be
    SPARE_ROOM,  // only what the limit leaves
    BEYOND_LIMIT // the volume's limit notwithstanding
} RoomFor;

static int keep_block(void *context, uint64_t tag, const unsigned char *block) {
    const Run *run = context;
    memcpy(run->bytes + tag * CLOUDFS_BLOCK, block, CLOUDFS_BLOCK);
    run->there[tag] = 1;
    return 0;
}

// Reads the run's blocks as the version has them now.
static int read_run(struct CloudfsCommitter *own, Run *run) {
    const uint64_t blocks = run->count * PIECE_BLOCKS, first = run->first * PIECE_BLOCKS;
    CloudfsWanted *wanted = malloc(blocks * sizeof(*wanted));
    if (!wanted) return -LINUX_ENOMEM;
    size_t count = 0;
    cloudfs_remote_hold(&own->remote);
    const CloudfsFile *file = cloudfs_image_file(&own->remote.image, run->id);
    for (uint64_t i = 0; file && i < blocks && first + i < file->block_count; ++i)
        if (file->places[first + i].pack) wanted[count++] = (CloudfsWanted){file->places[first + i], i};
    cloudfs_remote_let_go(&own->remote);
    int error = file ? cloudfs_remote_read(&own->remote, wanted, count, keep_block, run) : -LINUX_EIO;
    free(wanted);
    return error;
}

// With the lock held: puts piece `piece` of the run into the file.
static int put_piece(const Run *run, uint64_t piece, int fd, uint64_t size) {
    const uint64_t start = (piece - run->first) * PIECE_BLOCKS, at = piece * CLOUDFS_PIECE;
    for (uint64_t block = 0; block < PIECE_BLOCKS && at + block * CLOUDFS_BLOCK < size;) {
        uint64_t end = block;
        while (end < PIECE_BLOCKS && run->there[start + end]) ++end;
        if (end == block) {
            ++block;
            continue;
        }
        const uint64_t from = at + block * CLOUDFS_BLOCK, left = size - from, bytes = (end - block) * CLOUDFS_BLOCK;
        const size_t length = (size_t)(left < bytes ? left : bytes);
        errno = ENOSPC;
        if (pwrite(fd, run->bytes + (start + block) * CLOUDFS_BLOCK, length, (off_t)from) != (ssize_t)length) return failure();
        block = end;
    }
    return 0;
}

// Brings what is absent of the run.
static int bring_run(struct CloudfsCommitter *own, Run *run, RoomFor room) {
    LinuxCloudfs *volume = own->volume;
    int error = room != MAKE_ROOM ? 0 : cloudfs_make_room(own, run->count * CLOUDFS_PIECE);
    // Less may do: the last piece of a file is a part of one.
    if (error == -LINUX_ENOSPC) error = 0;
    run->bytes = malloc(run->count * CLOUDFS_PIECE);
    run->there = calloc(run->count, PIECE_BLOCKS);
    if (!run->bytes || !run->there) error = -LINUX_ENOMEM;
    if (!error) error = read_run(own, run);
    if (!error) {
        cloudfs_lock(volume);
        struct stat status;
        int fd = open_file(own, run->inode);
        if (fd < 0) error = fd;
        else if (fstat(fd, &status)) error = failure();
        for (uint64_t piece = run->first; !error && piece < run->first + run->count; ++piece) {
            CloudfsSpan *span;
            // It may have been cut off, brought, or be another file's meanwhile.
            if (cloudfs_absent_next(volume->absent, run->inode, piece, piece, &span) == CLOUDFS_NO_PIECE || atomic_load(&span->id) != run->id)
                continue;
            const uint64_t charge = piece_charge((uint64_t)status.st_size, piece);
            if (room != BEYOND_LIMIT && !fits(volume, charge)) error = -LINUX_ENOSPC;
            if (!error && (error = put_piece(run, piece, fd, (uint64_t)status.st_size)))
                // The part that is there would take space that nobody counts.
                (void)fallocate(fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, (off_t)(piece * CLOUDFS_PIECE), CLOUDFS_PIECE);
            if (error) break;
            cloudfs_absent_clear(volume->absent, run->inode, piece);
            atomic_store(cloudfs_recent(volume->shared, run->inode, piece), 1);
            atomic_fetch_add(&volume->shared->used, charge);
        }
        if (fd >= 0) {
            keep_time(fd, &status);
            close(fd);
        }
        cloudfs_unlock(volume);
    }
    free(run->bytes);
    free(run->there);
    return error;
}

// Whether to try again does not help: the version's own bytes are not to be had. A pack that was merged away as it was
// read is one such failure, and the next attempt finds the block elsewhere: `tries` of them count.
static int is_lost(int error, unsigned *tries) {
    enum { TRIES = 3 };
    return (error == -LINUX_ENOENT || error == -LINUX_EIO) && ++*tries >= TRIES;
}

int cloudfs_bring_removed(struct CloudfsCommitter *own) {
    LinuxCloudfs *volume = own->volume;
    CloudfsShared *shared = volume->shared;
    if (!atomic_load(&shared->removed_count) || !atomic_load(&volume->absent->count)) return 0;
    for (size_t i = 0; i < CLOUDFS_REMOVED_MOST; ++i) {
        unsigned tries = 0;
        for (;;) {
            cloudfs_lock(volume);
            const uint64_t inode = shared->removed[i];
            char name[32];
            struct stat status;
            CloudfsSpan *span = NULL;
            snprintf(name, sizeof(name), "%" PRIu64, inode);
            uint64_t piece = CLOUDFS_NO_PIECE;
            Run run = {.inode = inode};
            if (inode && !fstatat(volume->removed_fd, name, &status, AT_SYMLINK_NOFOLLOW) && status.st_size) {
                const uint64_t last = cloudfs_piece((uint64_t)status.st_size - 1);
                // Two links: its removal failed, or has not come to an end.
                if (status.st_nlink == 1 && cloudfs_unused(volume->removed_fd, name)) cloudfs_absent_forget(volume->absent, inode, 0);
                piece = cloudfs_absent_next(volume->absent, inode, 0, last, &span);
                if (piece != CLOUDFS_NO_PIECE) {
                    run.id = atomic_load(&span->id);
                    run.first = piece;
                    while (run.count < RUN_MOST && piece + run.count <= last &&
                           cloudfs_absent_next(volume->absent, inode, piece + run.count, piece + run.count, NULL) != CLOUDFS_NO_PIECE)
                        ++run.count;
                }
            }
            cloudfs_unlock(volume);
            if (piece == CLOUDFS_NO_PIECE) break;
            int error = bring_run(own, &run, BEYOND_LIMIT);
            if (is_lost(error, &tries)) break; // who reads it is told so (fetch thread)
            if (error && error != -LINUX_ENOENT && error != -LINUX_EIO) return error;
        }
    }
    return 0;
}

// ---- Who reads a file from one piece to the next --------------------------------------------------------

// A file of which pieces were brought lately, the last of them [first, last]. Codex reads what is newest first, and
// so either way counts.
typedef struct {
    uint64_t inode, id, first, last;
    int way;        // 1: to the end of the file; -1: to its start; 0: not known
    uint64_t ahead; // how many pieces are brought at a time
    uint64_t used;  // the higher, the later
} Stream;

// What the fetch thread goes by.
typedef struct {
    size_t span; // it looked at last
    uint64_t uses;
    Stream streams[CLOUDFS_STREAMS]; // of each, shared->marks has where more is brought
} Reader;

static int is_absent(LinuxCloudfs *volume, uint64_t inode, uint64_t piece) {
    return cloudfs_absent_next(volume->absent, inode, piece, piece, NULL) != CLOUDFS_NO_PIECE;
}

// The first absent piece after `from` in direction `way`, `far` pieces away at most. Or CLOUDFS_NO_PIECE.
static uint64_t next_absent(LinuxCloudfs *volume, uint64_t inode, uint64_t from, int way, int far) {
    for (int i = 1; i <= far && (way > 0 || from >= (uint64_t)i); ++i) {
        const uint64_t piece = way > 0 ? from + (uint64_t)i : from - (uint64_t)i;
        if (is_absent(volume, inode, piece)) return piece;
    }
    return CLOUDFS_NO_PIECE;
}

// Adds the absent pieces that follow the run in direction `way`, until it has `count`.
static void extend(LinuxCloudfs *volume, Run *run, int way, uint64_t count) {
    while (run->count < count && (way > 0 || run->first) && is_absent(volume, run->inode, way > 0 ? run->first + run->count : run->first - 1)) {
        if (way < 0) --run->first;
        ++run->count;
    }
}

// Whether so many pieces fit with an eighth of the limit to spare: what is only read ahead takes nothing's place.
static int has_spare(const LinuxCloudfs *volume, uint64_t pieces) {
    return fits(volume, atomic_load(&volume->shared->limit) / 8 + pieces * CLOUDFS_PIECE);
}

// The stream that the run, which is waited for, goes on with, or one that starts there. How much is brought for it
// doubles each time.
static Stream *follow(LinuxCloudfs *volume, Reader *reader, const Run *run) {
    Stream *stream = NULL;
    for (Stream *each = reader->streams; each < reader->streams + CLOUDFS_STREAMS; ++each) {
        if (each->inode == run->inode) {
            stream = each;
            break;
        }
        if (!stream || each->used < stream->used) stream = each;
    }
    atomic_store(&volume->shared->marks[stream - reader->streams].inode, 0);
    int way = 0;
    if (stream->inode == run->inode && stream->id == run->id) {
        // What is there already does not interrupt who reads one way, but says nothing of who does not yet.
        const int up = stream->way > 0 ? RUN_MOST : 1, down = stream->way < 0 ? RUN_MOST : 1;
        if (next_absent(volume, run->inode, stream->last, 1, up) == run->first) way = 1;
        else if (next_absent(volume, run->inode, stream->first, -1, down) == run->first + run->count - 1) way = -1;
    }
    const uint64_t ahead = !way ? 1 : way != stream->way ? 2 : stream->ahead * 2;
    *stream = (Stream){.inode = run->inode, .id = run->id, .way = way, .ahead = ahead < RUN_MOST ? ahead : RUN_MOST, .used = ++reader->uses};
    return stream;
}

// The run was brought for the stream: once it is read, more is. Not yet for one that went on once, which pieces that are
// read here and there do by chance.
static void set_mark(LinuxCloudfs *volume, Reader *reader, Stream *stream, const Run *run) {
    stream->first = run->first;
    stream->last = run->first + run->count - 1;
    if (stream->ahead <= 2) return;
    CloudfsMark *mark = &volume->shared->marks[stream - reader->streams];
    atomic_store(&mark->reached, 0);
    atomic_store(&mark->first, stream->first);
    atomic_store(&mark->last, stream->last);
    atomic_store(&mark->inode, stream->inode);
}

// The next pieces that a member waits for, and more of a file that is read from one piece to the next.
static Stream *next_run(LinuxCloudfs *volume, Reader *reader, Run *run) {
    CloudfsAbsent *map = volume->absent;
    for (size_t i = 1; i <= CLOUDFS_SPANS; ++i) {
        CloudfsSpan *span = &map->spans[(reader->span + i) % CLOUDFS_SPANS];
        for (uint64_t piece = 0; piece < CLOUDFS_SPAN_PIECES; ++piece) {
            if (piece % 64 == 0 && !(atomic_load_explicit(&span->wanted[piece / 64], memory_order_relaxed) & atomic_load(&span->absent[piece / 64]))) {
                piece += 63;
                continue;
            }
            if (!cloudfs_piece_get(span->wanted, piece) || !cloudfs_piece_get(span->absent, piece)) continue;
            const uint64_t start = atomic_load(&span->index) * CLOUDFS_SPAN_PIECES;
            *run = (Run){.inode = atomic_load(&span->inode), .id = atomic_load(&span->id), .first = start + piece, .count = 1};
            while (run->count < RUN_MOST && piece + run->count < CLOUDFS_SPAN_PIECES &&
                   cloudfs_piece_get(span->absent, piece + run->count) && cloudfs_piece_get(span->wanted, piece + run->count))
                ++run->count;
            reader->span = (reader->span + i) % CLOUDFS_SPANS;
            Stream *stream = follow(volume, reader, run);
            run->asked = run->first;
            if (stream->way && has_spare(volume, stream->ahead)) extend(volume, run, stream->way, stream->ahead);
            return stream;
        }
    }
    return NULL;
}

// Brings what follows a mark that was reached, if there is room to spare. Nobody waits for it: when it fails, who comes
// to read it asks. Whether there was one.
static int read_ahead(struct CloudfsCommitter *own, Reader *reader) {
    LinuxCloudfs *volume = own->volume;
    for (Stream *stream = reader->streams; stream < reader->streams + CLOUDFS_STREAMS; ++stream) {
        if (!atomic_exchange(&volume->shared->marks[stream - reader->streams].reached, 0) || !stream->way) continue;
        const uint64_t next = next_absent(volume, stream->inode, stream->way > 0 ? stream->last : stream->first, stream->way, RUN_MOST);
        stream->ahead = stream->ahead * 2 < RUN_MOST ? stream->ahead * 2 : RUN_MOST;
        if (next == CLOUDFS_NO_PIECE || !has_spare(volume, stream->ahead)) return 1;
        Run run = {.inode = stream->inode, .id = stream->id, .first = next, .count = 1};
        extend(volume, &run, stream->way, stream->ahead);
        if (!bring_run(own, &run, SPARE_ROOM)) {
            set_mark(volume, reader, stream, &run);
            cloudfs_ring(&volume->shared->fetched);
        }
        return 1;
    }
    return 0;
}

// Tells who waits for the run's pieces that they do not come.
static void refuse(LinuxCloudfs *volume, const Run *run, int error) {
    cloudfs_lock(volume);
    atomic_store(&volume->shared->fetch_error, -error);
    for (uint64_t piece = run->first; piece < run->first + run->count; ++piece) {
        CloudfsSpan *span;
        if (cloudfs_absent_next(volume->absent, run->inode, piece, piece, &span) == CLOUDFS_NO_PIECE) continue;
        if (cloudfs_piece_get(span->wanted, piece)) cloudfs_piece_set(span->failed, piece, 1);
        cloudfs_piece_set(span->wanted, piece, 0);
    }
    cloudfs_unlock(volume);
}

// Brings the run, or less of it when there is no room for all.
// *starved: it failed since there is room only after a commit, and none came to an end. What is read is in the version,
// so that who reads it waits for the store, as when the piece itself does not come.
static int bring_with_room(struct CloudfsCommitter *own, Run *run, int *starved) {
    enum { TRIES = 3 }; // others may take what this volume lets go of, on the host's disk and within the limit
    LinuxCloudfs *volume = own->volume;
    for (int host_tries = 0, tries = 0;;) {
        const uint32_t done = atomic_load(&volume->shared->commits_done);
        int error = bring_run(own, run, MAKE_ROOM);
        if (!is_full(error)) return error;
        const uint64_t bytes = run->count * CLOUDFS_PIECE;
        const int host_full = fits(volume, bytes);
        if (host_full && host_tries < TRIES && cloudfs_make_host_room(own, bytes, 1)) ++host_tries;
        else if (run->count > 1) run->first = run->asked, run->count = 1;
        else if (host_full || bytes > atomic_load(&volume->shared->limit)) return -LINUX_ENOSPC;
        else if ((*starved = atomic_load(&volume->shared->commits_done) == done)) return -LINUX_ENOSPC;
        else if (++tries >= TRIES) return -LINUX_ENOSPC; // all is uploaded, and what is here cannot go
    }
}

void *cloudfs_fetch_thread(void *argument) {
    struct CloudfsCommitter *own = argument;
    LinuxCloudfs *volume = own->volume;
    CloudfsShared *shared = volume->shared;
    enum { RETRY_FIRST_MS = 100, RETRY_LAST_MS = 10000, ROOM_LOOK_MS = 500 };
    Reader reader = {0};
    unsigned tries = 0;
    int pause = RETRY_FIRST_MS;
    while (!atomic_load(&own->ending)) {
        const uint32_t bell = atomic_load(&shared->fetch_bell), done = atomic_load(&shared->commits_done);
        Run run;
        Stream *stream = next_run(volume, &reader, &run);
        if (!stream) {
            if (!read_ahead(own, &reader)) cloudfs_wait(&shared->fetch_bell, bell, -1);
            continue;
        }
        int starved = 0;
        int error = bring_with_room(own, &run, &starved);
        if (starved) { // the commit thread says why nothing is uploaded
            cloudfs_wait(&shared->commits_done, done, ROOM_LOOK_MS);
            continue;
        }
        const int lost = is_lost(error, &tries);
        if (error && !lost && error != -LINUX_ENOSPC) {
            if (error == -LINUX_ENOENT || error == -LINUX_EIO) continue;
            if (!atomic_exchange(&shared->fetch_failing, -error)) cloudfs_say(volume, "cannot bring what is read, and tries again", error);
            cloudfs_wait(&shared->fetch_bell, bell, pause / 2 + rand() % pause);
            pause = pause * 2 < RETRY_LAST_MS ? pause * 2 : RETRY_LAST_MS;
            continue;
        }
        if (error) {
            if (lost) cloudfs_say(volume, "a part of a file cannot be brought, and reading it fails", error);
            refuse(volume, &run, error);
        } else {
            set_mark(volume, &reader, stream, &run);
        }
        atomic_store(&shared->fetch_failing, 0);
        tries = 0;
        pause = RETRY_FIRST_MS;
        cloudfs_ring(&shared->fetched);
    }
    return NULL;
}
