// The broker's side of a cloudfs volume (cloudfs.h): opens a session and its working files, and commits
// what the members change.
//
// STORE/work/TERM is what this machine has of a session opened with that term:
//   files/live     the guest's files
//   files/removed  files whose last name went while they may be open (cloudfs_mount.c)
//   log            the write log (core/fs/cloudfs/local_log.h)
//   state          which file of the version each working file is, for the version it was written for;
//                  state.new for one that may or may not have been made
//   absent         which pieces of the files are not here, but only in the version (cloudfs_absent.h)
//   lock           held by every process of the instance
//   pack           the blocks of the commit under way
// The version is kept by the servers that STORE/remote names, or, without one, in STORE itself. What is in
// STORE/work is no more than a copy: an opening takes the last one over when it can tell that it goes on from the
// session's version, and else makes the files anew from the store.

#include "core/fs/cloudfs/local_log.h"
#include "core/linux_errno.h"
#include "host/linux/cloudfs_committer.h"
#include "host/posix/errno_map.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <time.h>
#include <unistd.h>

enum {
    VOLUMES = 64,
    INTERVAL_MS = 30000,   // between the first change after a commit and the next commit
    RETRY_FIRST_MS = 100,  // between attempts at a store that fails, doubled up to the next
    RETRY_LAST_MS = 10000,
    FIRST_BYTES = 16 << 20, // of the version are brought before the instance starts, the rest when it is wanted
    FINISH_MS = 30000,     // how long the end of the instance waits for a store that fails
};

const DebugOptionInfo linux_cloudfs_debug_options[] = {
    {"cloudfs-interval", "MS", "commit a cloudfs volume this long after a change, instead of 30000"},
    {"cloudfs-template", NULL, "for tests: \"commit\" to /dev/vmia makes a template of the first cloudfs volume"},
    {"cloudfs-base", "PATH", "for tests: a cloudfs volume's new session begins as this template"},
    {NULL, NULL, NULL},
};

static int failure(void) { return -(int)linux_errno_from_posix(errno); }

static int64_t now_ms(void) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (int64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000;
}

// ---- What the committer knows ----------------------------------------------------------------------

static LinuxCloudfs *volumes[VOLUMES];
static size_t volume_count;
static LinuxCloudfs *being_opened; // the next of them, or NULL
static pthread_mutex_t volumes_lock = PTHREAD_MUTEX_INITIALIZER; // what may change as a command is answered: the three above
static void (*end_the_instance)(void);

KnownFile *cloudfs_known_file(const struct CloudfsCommitter *own, uint64_t inode) {
    size_t low = 0, high = own->known_count;
    while (low < high) {
        size_t middle = low + (high - low) / 2;
        if (own->known[middle].inode < inode) low = middle + 1;
        else high = middle;
    }
    return low < own->known_count && own->known[low].inode == inode ? &own->known[low] : NULL;
}

static int by_inode(const void *a, const void *b) {
    uint64_t left = ((const KnownFile *)a)->inode, right = ((const KnownFile *)b)->inode;
    return left < right ? -1 : left > right;
}

// ---- The state file ----------------------------------------------------------------------------------

typedef struct {
    uint64_t magic;
    uint64_t pack; // the last of the version this goes with; 0: a session without one
    uint64_t log_position;
    uint64_t count;
    unsigned char session[CLOUDFS_DIGEST_BYTES];
    char boot[40]; // the page cache holds what was not written to the disk, until the machine starts again
} StateHeader;

#define STATE_MAGIC UINT64_C(0x3254415453434d56) // "VMCSTAT2"

static void boot_id(char out[40]) {
    memset(out, 0, 40);
    int fd = open("/proc/sys/kernel/random/boot_id", O_RDONLY | O_CLOEXEC);
    ssize_t size = fd < 0 ? 0 : read(fd, out, 36);
    if (size < 0) memset(out, 0, 40);
    if (fd >= 0) close(fd);
}

static int save_state(const struct CloudfsCommitter *own, const char *name, uint64_t pack, uint64_t log_position) {
    char path[WORK_PATH + 48];
    snprintf(path, sizeof(path), "%s/%s", own->work, name);
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0) return failure();
    StateHeader header = {.magic = STATE_MAGIC, .pack = pack, .log_position = log_position, .count = own->known_count};
    boot_id(header.boot);
    memcpy(header.session, own->identity, sizeof(header.session));
    size_t size = own->known_count * sizeof(*own->known);
    int error = write(fd, &header, sizeof(header)) != sizeof(header) ||
                        (size && write(fd, own->known, size) != (ssize_t)size)
                    ? -LINUX_ENOSPC
                    : 0;
    close(fd);
    return error;
}

// The state in `name`, when it goes with a version whose last pack is `pack`: 1 with it in `own`.
static int load_state(struct CloudfsCommitter *own, const char *name, uint64_t pack, uint64_t *log_position) {
    char path[WORK_PATH + 48], boot[40];
    snprintf(path, sizeof(path), "%s/%s", own->work, name);
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 0;
    StateHeader header;
    struct stat status;
    boot_id(boot);
    int good = read(fd, &header, sizeof(header)) == sizeof(header) && header.magic == STATE_MAGIC &&
               header.pack == pack && !memcmp(header.session, own->identity, sizeof(header.session)) &&
               !memcmp(header.boot, boot, sizeof(boot)) && !fstat(fd, &status) &&
               (uint64_t)status.st_size == sizeof(header) + header.count * sizeof(KnownFile);
    size_t size = good ? (size_t)header.count * sizeof(KnownFile) : 0;
    KnownFile *known = good ? malloc(size + 1) : NULL;
    good = known && read(fd, known, size) == (ssize_t)size;
    close(fd);
    if (!good) {
        free(known);
        return 0;
    }
    free(own->known);
    own->known = known;
    own->known_count = (size_t)header.count;
    *log_position = header.log_position;
    return 1;
}

static void keep_state(const struct CloudfsCommitter *own) {
    char from[WORK_PATH + 48], to[WORK_PATH + 48];
    snprintf(from, sizeof(from), "%s/state.new", own->work);
    snprintf(to, sizeof(to), "%s/state", own->work);
    if (rename(from, to)) return; // state.new says it as well (adopt)
}

// ---- What changed ------------------------------------------------------------------------------------

void cloudfs_dirty_free(Dirty *dirty) {
    for (size_t i = 0; i < dirty->count; ++i) free(dirty->files[i].blocks);
    free(dirty->files);
    *dirty = (Dirty){0};
}

DirtyFile *cloudfs_dirty_file(const Dirty *dirty, uint64_t inode) {
    for (size_t i = dirty->count; i-- > 0;)
        if (dirty->files[i].inode == inode) return &dirty->files[i];
    return NULL;
}

int cloudfs_block_dirty(const DirtyFile *file, uint64_t block) {
    return block < file->block_count && (file->blocks[block / 8] >> (block % 8) & 1);
}

typedef struct {
    struct CloudfsCommitter *own;
    Dirty *dirty;
} Replay;

static int replay_one(void *argument, const CloudfsChange *change) {
    const Replay *replay = argument;
    Dirty *dirty = replay->dirty;
    if (change->kind == CLOUDFS_CHANGE_NAMES) dirty->names = 1;
    if (change->kind == CLOUDFS_CHANGE_ANY) dirty->any = dirty->names = 1;
    if (change->kind == CLOUDFS_CHANGE_NAMES || change->kind == CLOUDFS_CHANGE_ANY) return 0;
    DirtyFile *file = cloudfs_dirty_file(dirty, change->file);
    if (change->kind == CLOUDFS_CHANGE_GONE) {
        // What has the number from now on is a file the version does not have.
        KnownFile *known = cloudfs_known_file(replay->own, change->file);
        if (known) known->id = known->mapped = 0;
        if (file) {
            free(file->blocks);
            *file = dirty->files[--dirty->count];
        }
        return 0;
    }
    if (!file) {
        if (dirty->count == dirty->capacity) {
            size_t capacity = dirty->capacity ? dirty->capacity * 2 : 16;
            DirtyFile *files = realloc(dirty->files, capacity * sizeof(*files));
            if (!files) return -LINUX_ENOMEM;
            dirty->files = files;
            dirty->capacity = capacity;
        }
        file = &dirty->files[dirty->count++];
        *file = (DirtyFile){.inode = change->file, .cut_to = UINT64_MAX};
    }
    if (change->kind == CLOUDFS_CHANGE_MAPPED) file->mapped = 1;
    if (change->kind == CLOUDFS_CHANGE_SIZE && change->offset < file->cut_to) file->cut_to = change->offset;
    if (change->kind != CLOUDFS_CHANGE_DATA || !change->length) return 0;
    uint64_t first = change->offset / CLOUDFS_BLOCK, last = (change->offset + change->length - 1) / CLOUDFS_BLOCK;
    if (last >= file->block_count) {
        uint64_t count = (last / 512 + 1) * 512;
        unsigned char *blocks = realloc(file->blocks, (size_t)(count / 8));
        if (!blocks) return -LINUX_ENOMEM;
        memset(blocks + file->block_count / 8, 0, (size_t)((count - file->block_count) / 8));
        file->blocks = blocks;
        file->block_count = count;
    }
    for (uint64_t block = first; block <= last; ++block) file->blocks[block / 8] |= (unsigned char)(1u << (block % 8));
    return 0;
}

int cloudfs_dirty_read(struct CloudfsCommitter *own, Dirty *dirty) {
    CloudfsLog *log = &own->volume->log;
    return log->replay(log->context, own->remote.opening.log_position, replay_one, &(Replay){own, dirty});
}

// ---- Files without a name, and the count ----------------------------------------------------------------

// Whether no process has the file open: a write lease is given for no other. It is let go of at once.
int cloudfs_unused(int directory, const char *name) {
    int fd = openat(directory, name, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
        if (errno != EACCES || fchmodat(directory, name, 0600, 0)) return 1;
        fd = openat(directory, name, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0) return 1;
    }
    // Who opens it meanwhile, through a descriptor's name, has the host tell this process: by a signal that
    // does nothing.
    (void)fcntl(fd, F_SETSIG, SIGURG);
    int held = fcntl(fd, F_SETLEASE, F_WRLCK);
    // Where the host has no leases, a file counts no longer than its name is there.
    int free_now = !held || (errno != EAGAIN && errno != EBUSY);
    if (!held) (void)fcntl(fd, F_SETLEASE, F_UNLCK);
    close(fd);
    return free_now;
}

// With the lock held: removes the files nobody has open, and says what the others count for.
static uint64_t count_removed(LinuxCloudfs *volume) {
    CloudfsShared *shared = volume->shared;
    uint64_t sum = 0;
    if (!atomic_load(&shared->removed_count)) return 0;
    for (size_t i = 0; i < CLOUDFS_REMOVED_MOST; ++i) {
        if (!shared->removed[i]) continue;
        char name[32];
        struct stat status;
        snprintf(name, sizeof(name), "%" PRIu64, shared->removed[i]);
        int there = !fstatat(volume->removed_fd, name, &status, AT_SYMLINK_NOFOLLOW);
        // Two links: the change that would have taken its last name failed.
        if (there && status.st_nlink == 1 && !cloudfs_unused(volume->removed_fd, name)) {
            sum += cloudfs_charge(status.st_mode, (uint64_t)status.st_size) -
                   cloudfs_absent_bytes(volume->absent, status.st_ino, (uint64_t)status.st_size);
            continue;
        }
        if (there && status.st_nlink == 1) cloudfs_absent_forget(volume->absent, status.st_ino, 0);
        if (there && unlinkat(volume->removed_fd, name, 0)) continue;
        shared->removed[i] = 0;
        atomic_fetch_sub(&shared->removed_count, 1);
    }
    return sum;
}

static int count_files(LinuxCloudfs *volume) {
    CloudfsTree tree;
    int error = cloudfs_tree_scan(&tree, volume->live_fd);
    if (error) return error;
    atomic_store(&volume->shared->used, cloudfs_tree_charge(&tree, volume->absent) + count_removed(volume));
    cloudfs_tree_free(&tree);
    return 0;
}

static void *count_thread(void *argument) {
    LinuxCloudfs *volume = argument;
    CloudfsShared *shared = volume->shared;
    struct CloudfsCommitter *own = volume->committer;
    while (!atomic_load(&own->ending)) {
        uint32_t seen = atomic_load(&shared->count_bell);
        if (seen == atomic_load(&shared->counts_done)) {
            // Files that are done with go on their own, a while after.
            enum { LOOK_MS = 5000 };
            cloudfs_wait(&shared->count_bell, seen, atomic_load(&shared->removed_count) ? LOOK_MS : -1);
            if (seen == atomic_load(&shared->count_bell) && !atomic_load(&shared->removed_count)) continue;
        }
        seen = atomic_load(&shared->count_bell);
        cloudfs_lock(volume);
        (void)count_files(volume); // what was counted before stands
        cloudfs_unlock(volume);
        const uint64_t room = atomic_exchange(&shared->room, 0);
        const uint64_t host_room = atomic_exchange(&shared->host_room, 0);
        const int asked = room || host_room;
        for (int step = 0; step < 2; ++step) {
            if (step == asked) { // who asked for room waits for it, and others for the count alone
                atomic_store(&shared->counts_done, seen - 1);
                cloudfs_ring(&shared->counts_done);
                continue;
            }
            // Without `room` too: the limit may be lower now.
            (void)cloudfs_make_room(own, room);
            if (host_room) (void)cloudfs_make_host_room(own, host_room, 1);
        }
    }
    return NULL;
}

// ---- A cut ---------------------------------------------------------------------------------------------

typedef struct {
    CloudfsIndex index;
    CloudfsWriter blocks; // in own->spool
    uint64_t position;    // of the log
    uint64_t next_file;
    int has_changes;
} Cut;

static int same_bytes(const void *a, const void *b, size_t size) { return !size || !memcmp(a, b, size); }

static int same_file(const CloudfsFile *a, const CloudfsFile *b) {
    return a->number == b->number && a->mode == b->mode && a->size == b->size && a->modified == b->modified && a->modified_ns == b->modified_ns &&
           a->attribute_bytes == b->attribute_bytes && same_bytes(a->attributes, b->attributes, a->attribute_bytes) &&
           !strcmp(a->target ? a->target : "", b->target ? b->target : "");
}

typedef struct {
    int fd;
    uint64_t first, count; // of the blocks in `bytes`
    unsigned char bytes[64 * CLOUDFS_BLOCK];
} BlockReader;

// Block `block` of the file, zeros past its end.
static const unsigned char *read_block(BlockReader *in, uint64_t block, int *error) {
    if (block < in->first || block >= in->first + in->count) {
        size_t done = 0;
        while (done < sizeof(in->bytes)) {
            ssize_t size = pread(in->fd, in->bytes + done, sizeof(in->bytes) - done, (off_t)(block * CLOUDFS_BLOCK + done));
            if (size < 0 && errno == EINTR) continue;
            if (size < 0) *error = failure();
            if (size <= 0) break;
            done += (size_t)size;
        }
        memset(in->bytes + done, 0, sizeof(in->bytes) - done);
        in->first = block;
        in->count = sizeof(in->bytes) / CLOUDFS_BLOCK;
    }
    return in->bytes + (block - in->first) * CLOUDFS_BLOCK;
}

// Puts into the cut what the version lacks of `entry`'s file.
static int cut_file(struct CloudfsCommitter *own, Cut *cut, const CloudfsEntry *entry, KnownFile *known,
                    const DirtyFile *dirty, int any, BlockReader *reader) {
    // Its removal may have been logged, and then not done.
    if (!known->id) known->id = cloudfs_absent_id(own->volume->absent, entry->inode, entry->file.size);
    const CloudfsFile *old = known->id ? cloudfs_image_file(&own->remote.image, known->id) : NULL;
    if (!old) known->id = cut->next_file++;
    CloudfsFile file = entry->file;
    file.id = known->id;
    file.number = cloudfs_number(own->volume, entry->inode);
    uint64_t blocks = S_ISREG(file.mode) ? file.size / CLOUDFS_BLOCK + (file.size % CLOUDFS_BLOCK != 0) : 0;
    // The version's blocks from `keep` on are looked at whatever the log says of them.
    uint64_t keep = !old || any || known->mapped ? 0 : dirty && dirty->cut_to < UINT64_MAX ? dirty->cut_to / CLOUDFS_BLOCK : UINT64_MAX;
    if (keep > blocks) keep = blocks;
    int error = 0, began = !old || !same_file(old, &file);
    if (began) cloudfs_index_file(&cut->index, &file);
    reader->fd = -1;
    reader->count = 0;
    uint64_t end = keep < blocks ? blocks : !dirty ? 0 : dirty->block_count < blocks ? dirty->block_count : blocks;
    for (uint64_t block = 0; !error && block < end; ++block) {
        if (block < keep && !(dirty && cloudfs_block_dirty(dirty, block))) continue;
        // What is absent is as the version has it.
        if (cloudfs_absent_next(own->volume->absent, entry->inode, cloudfs_piece(block * CLOUDFS_BLOCK), cloudfs_piece(block * CLOUDFS_BLOCK), NULL) !=
            CLOUDFS_NO_PIECE)
            continue;
        if (reader->fd < 0) {
            reader->fd = cloudfs_tree_open(own->volume->live_fd, entry->path, O_RDONLY);
            if (reader->fd < 0) return reader->fd;
        }
        const unsigned char *bytes = read_block(reader, block, &error);
        if (error) break;
        CloudfsPlace place = {0};
        const CloudfsPlace *was = old && block < old->block_count ? &old->places[block] : &place;
        if (!cloudfs_block_empty(bytes)) {
            uint64_t checksum = cloudfs_checksum(bytes, CLOUDFS_BLOCK);
            if (was->pack && was->checksum == checksum) continue;
            if ((error = cloudfs_writer_add(&cut->blocks, bytes, checksum, &place))) break;
        } else if (!was->pack) {
            continue;
        }
        if (!began) cloudfs_index_file(&cut->index, &file);
        began = 1;
        cloudfs_index_block(&cut->index, block, &place);
    }
    if (reader->fd >= 0) close(reader->fd);
    if (began) cut->has_changes = 1;
    return error;
}

static int same_names(const CloudfsImage *image, const CloudfsName *names, size_t count) {
    if (image->name_count != count) return 0;
    for (size_t i = 0; i < count; ++i)
        if (names[i].file != image->names[i].file || strcmp(names[i].path, image->names[i].path)) return 0;
    return 1;
}

// The known files as the tree has them now: what is gone is forgotten, what is new has no id yet.
static int renew_known(struct CloudfsCommitter *own) {
    KnownFile *known = malloc((own->tree.count + 1) * sizeof(*known));
    if (!known) return -LINUX_ENOMEM;
    size_t count = 0;
    for (size_t i = 0; i < own->tree.count; ++i) {
        const KnownFile *had = cloudfs_known_file(own, own->tree.entries[i].inode);
        known[count++] = had ? *had : (KnownFile){.inode = own->tree.entries[i].inode};
    }
    qsort(known, count, sizeof(*known), by_inode);
    size_t kept = 0;
    for (size_t i = 0; i < count; ++i)
        if (!i || known[i].inode != known[kept - 1].inode) known[kept++] = known[i];
    free(own->known);
    own->known = known;
    own->known_count = kept;
    return 0;
}

// With the lock held: what the files are now, as a pack that takes the version there. 0, and
// cut->has_changes says whether there is any difference.
static int make_cut(struct CloudfsCommitter *own, Cut *cut, Dirty *dirty) {
    LinuxCloudfs *volume = own->volume;
    CloudfsShared *shared = volume->shared;
    *cut = (Cut){.next_file = own->remote.image.next_file};
    cloudfs_writer_begin(&cut->blocks, &own->spool, cloudfs_remote_next_pack(&own->remote));
    int error = volume->log.cut(volume->log.context, &cut->position);
    if (!error) error = cloudfs_dirty_read(own, dirty);
    if (error) return error;
    int names = dirty->names || own->scan_names || !own->tree.count;
    if (names) {
        cloudfs_tree_free(&own->tree);
        if ((error = cloudfs_tree_scan(&own->tree, volume->live_fd)) || (error = renew_known(own))) return error;
        atomic_store(&shared->used, cloudfs_tree_charge(&own->tree, volume->absent) + count_removed(volume));
    }
    BlockReader *reader = malloc(sizeof(*reader));
    CloudfsName *now = calloc(own->tree.count + 1, sizeof(*now));
    unsigned char *done = calloc(own->known_count + 1, 1); // a file of several names once
    if (!reader || !now || !done) error = -LINUX_ENOMEM;
    cloudfs_index_begin(&cut->index, cloudfs_remote_next_pack(&own->remote), 0, 0, cloudfs_image_template(&own->remote.image));
    // What says that the session began as a template is its first version.
    if (!own->remote.version && cloudfs_image_template(&own->remote.image)) cut->has_changes = 1;
    for (size_t i = 0; !error && i < own->tree.count; ++i) {
        CloudfsEntry *entry = &own->tree.entries[i];
        KnownFile *known = cloudfs_known_file(own, entry->inode);
        const DirtyFile *changed = cloudfs_dirty_file(dirty, entry->inode);
        if (!known) {
            error = -LINUX_EIO; // the tree and what is known are of one scan
            break;
        }
        // Among what the log did not keep may be that a file was mapped.
        if (dirty->any || (changed && changed->mapped)) known->mapped = S_ISREG(entry->file.mode);
        if (!done[known - own->known] && (names || changed || known->mapped)) {
            done[known - own->known] = 1;
            if (!names) error = cloudfs_tree_refresh(volume->live_fd, entry);
            if (!error) error = cut_file(own, cut, entry, known, changed, dirty->any, reader);
        }
        now[i] = (CloudfsName){entry->path, known->id};
    }
    if (!error && names && !same_names(&own->remote.image, now, own->tree.count)) {
        cloudfs_index_names(&cut->index, now, own->tree.count);
        cut->has_changes = 1;
    }
    cloudfs_index_set_next_file(&cut->index, cut->next_file);
    if (!error) error = cloudfs_writer_end(&cut->blocks);
    if (!error) error = cloudfs_index_end(&cut->index, cut->blocks.frames, cut->blocks.frame_count);
    free(done);
    free(now);
    free(reader);
    if (!error) {
        atomic_fetch_add(&shared->leaving, atomic_exchange(&shared->dirty, 0));
        atomic_store(&shared->changed, 0);
        own->scan_names = 0;
    }
    return error;
}

static void cut_free(Cut *cut) {
    cloudfs_index_free(&cut->index);
    cloudfs_writer_free(&cut->blocks);
}

static int spool_write(void *context, uint64_t offset, const void *data, size_t size) {
    const struct CloudfsCommitter *own = context;
    for (size_t done = 0; done < size;) {
        ssize_t count = pwrite(own->pack, (const char *)data + done, size - done, (off_t)(offset + done));
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) return count ? failure() : -LINUX_ENOSPC;
        done += (size_t)count;
    }
    return 0;
}

static int spool_read(void *context, uint64_t offset, void *buffer, size_t size) {
    const struct CloudfsCommitter *own = context;
    for (size_t done = 0; done < size;) {
        ssize_t count = pread(own->pack, (char *)buffer + done, size - done, (off_t)(offset + done));
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) return count ? failure() : -LINUX_EIO;
        done += (size_t)count;
    }
    return 0;
}

// ---- Commits --------------------------------------------------------------------------------------------

void cloudfs_say(const LinuxCloudfs *volume, const char *what, int error) {
    const struct CloudfsCommitter *own = volume->committer;
    const char *why = error && own->servers ? cloudfs_servers_why(own->servers) : "";
    fprintf(stderr, "vmia: cloudfs %s: %s%s%s\n", own->directory, what, error ? ": " : "",
            *why ? why : error ? strerror(-error) : "");
}

// The session is another's, for good. Writes fail from here on, and the instance ends: what runs in it might
// go on without them, beside the one that has the session now.
static void lose(LinuxCloudfs *volume) {
    cloudfs_lock(volume);
    atomic_store(&volume->shared->stopped, 1);
    cloudfs_unlock(volume);
    cloudfs_ring(&volume->shared->commits_done);
    cloudfs_ring(&volume->shared->fetched);
    cloudfs_say(volume, "another instance has opened the session; this one ends", 0);
    if (!atomic_load(&volume->committer->ending)) end_the_instance();
}

// Calls `attempt` until it is done, the session is another's (-LINUX_ESTALE), or the instance ends and the
// store has failed for long enough (the error).
static int insist(struct CloudfsCommitter *own, int (*attempt)(struct CloudfsCommitter *, void *), void *argument) {
    LinuxCloudfs *volume = own->volume;
    int64_t ending_since = 0;
    for (int pause = RETRY_FIRST_MS;; pause = pause * 2 < RETRY_LAST_MS ? pause * 2 : RETRY_LAST_MS) {
        int error = attempt(own, argument);
        // The host's disk is full, and this may need little of it.
        if ((error == -LINUX_ENOSPC || error == -LINUX_EDQUOT) && cloudfs_make_host_room(own, CLOUDFS_DIRTY_MOST, 0)) {
            pause = RETRY_FIRST_MS / 2;
            continue;
        }
        if (atomic_exchange(&volume->shared->failing, error && error != -LINUX_ESTALE ? -error : 0) == 0 && error &&
            error != -LINUX_ESTALE)
            cloudfs_say(volume, "cannot commit, and tries again", error);
        if (!error || error == -LINUX_ESTALE) return error;
        if (atomic_load(&own->ending)) {
            if (!ending_since) ending_since = now_ms();
            if (now_ms() - ending_since > FINISH_MS) return error;
            if (pause > 1000) pause = 1000;
        }
        // Not all of an outage's instances at once when it ends.
        cloudfs_wait(&volume->shared->bell, atomic_load(&volume->shared->bell), pause / 2 + rand() % pause);
    }
}

static int try_cut(struct CloudfsCommitter *own, void *argument) {
    Cut *cut = argument;
    Dirty dirty = {0};
    cloudfs_lock(own->volume);
    int error = make_cut(own, cut, &dirty);
    cloudfs_unlock(own->volume);
    cloudfs_dirty_free(&dirty);
    if (error) {
        cut_free(cut);
        own->scan_names = 1; // what it knew of the files may be half changed
    }
    return error;
}

// The next version does not have the files that were removed: what is absent of those still open is brought before.
static int try_keep_removed(struct CloudfsCommitter *own, void *argument) {
    (void)argument;
    return cloudfs_bring_removed(own);
}

static int try_commit(struct CloudfsCommitter *own, void *argument) {
    const Cut *cut = argument;
    int error = save_state(own, "state.new", cloudfs_remote_next_pack(&own->remote), cut->position);
    return error ? error : cloudfs_remote_commit(&own->remote, &cut->blocks, &cut->index, cut->position);
}

static int try_merge(struct CloudfsCommitter *own, void *argument) {
    (void)argument;
    int error = save_state(own, "state.new", cloudfs_remote_next_pack(&own->remote), own->remote.opening.log_position);
    return error ? error : cloudfs_remote_merge(&own->remote, &own->spool);
}

// Takes the version to what the files are now. 0 when it is there.
static int commit_files(struct CloudfsCommitter *own) {
    LinuxCloudfs *volume = own->volume;
    Cut cut;
    int error = insist(own, try_cut, &cut);
    if (error) return error;
    if (cut.has_changes) {
        error = insist(own, try_keep_removed, NULL);
        if (!error) error = insist(own, try_commit, &cut);
        if (!error) {
            keep_state(own);
            atomic_store(&volume->shared->version, own->remote.version);
        }
    }
    cut_free(&cut);
    if (ftruncate(own->pack, 0)) {} // its space, until the next
    if (error) return error;
    // Without a difference no version says how far it holds the log; it is as far all the same.
    // Under the lock, for who reads the log to tell what may go (cloudfs_pieces.c).
    cloudfs_lock(volume);
    own->remote.opening.log_position = cut.position;
    volume->log.truncate(volume->log.context, cut.position);
    atomic_store(&volume->shared->leaving, 0);
    cloudfs_unlock(volume);
    if (cloudfs_remote_should_merge(&own->remote) && !atomic_load(&own->ending)) {
        error = insist(own, try_merge, NULL);
        if (!error) keep_state(own);
        if (ftruncate(own->pack, 0)) {}
        atomic_store(&volume->shared->version, own->remote.version);
    }
    if (!error) cloudfs_relieve(own);
    return error;
}

static int try_template(struct CloudfsCommitter *own, void *argument) {
    int error = cloudfs_remote_make_template(&own->remote, &own->spool, argument);
    if (ftruncate(own->pack, 0)) {}
    return error;
}

// Keeps the version, which is what the files were when the last commit began, as a template.
static int make_template(struct CloudfsCommitter *own) {
    CloudfsShared *shared = own->volume->shared;
    CloudfsPackRef template;
    int error = !own->servers ? -LINUX_ENOTSUP : own->template_version == own->remote.version ? 0 : insist(own, try_template, &template);
    cloudfs_lock(own->volume);
    if (!error && own->template_version != own->remote.version) {
        cloudfs_template_text(&template, shared->template);
        own->template_version = own->remote.version;
    }
    shared->template_error = error;
    cloudfs_unlock(own->volume);
    return error;
}

static void *commit_thread(void *argument) {
    LinuxCloudfs *volume = argument;
    struct CloudfsCommitter *own = volume->committer;
    CloudfsShared *shared = volume->shared;
    // 0: nothing has changed.
    int64_t due = !own->remote.version && cloudfs_image_template(&own->remote.image) ? now_ms() : 0;
    cloudfs_remote_sweep(&own->remote);
    for (;;) {
        uint32_t bell = atomic_load(&shared->bell);
        int ending = atomic_load(&own->ending);
        uint32_t wanted = atomic_load(&shared->commits_wanted), templates = atomic_load(&shared->templates_wanted);
        int mapped = 0;
        for (size_t i = 0; !mapped && i < own->known_count; ++i) mapped = own->known[i].mapped != 0;
        if (!due && (mapped || atomic_load(&shared->changed))) due = now_ms() + own->interval;
        int64_t left = due ? due - now_ms() : -1;
        if (!ending && wanted == atomic_load(&shared->commits_done) && templates == atomic_load(&shared->templates_done) && atomic_load(&shared->dirty) < CLOUDFS_DIRTY_MOST &&
            (!due || left > 0)) {
            cloudfs_wait(&shared->bell, bell, (int)left);
            continue;
        }
        due = 0;
        int error = commit_files(own);
        if (error == -LINUX_ESTALE) lose(volume);
        if (error) return (void *)(intptr_t)error;
        atomic_store(&shared->commits_done, wanted - 1);
        cloudfs_ring(&shared->commits_done);
        if (templates != atomic_load(&shared->templates_done)) {
            (void)make_template(own);
            atomic_store(&shared->templates_done, templates - 1);
            cloudfs_ring(&shared->templates_done);
        }
        if (ending) return NULL;
    }
}

void linux_cloudfs_start(KernelProcessTable *processes, void (*end)(void)) {
    end_the_instance = end;
    sigset_t all, previous;
    sigfillset(&all);
    pthread_sigmask(SIG_SETMASK, &all, &previous);
    // What a C library gives a thread may be too little for a TLS handshake.
    enum { STACK_BYTES = 1 << 20 };
    pthread_attr_t attributes;
    pthread_attr_init(&attributes);
    pthread_attr_setstacksize(&attributes, STACK_BYTES);
    for (size_t i = 0; i < volume_count; ++i) {
        LinuxCloudfs *volume = volumes[i];
        struct CloudfsCommitter *own = volume->committer;
        volume->processes = processes;
        srand((unsigned)getpid());
        own->started = !pthread_create(&own->counts, &attributes, count_thread, volume) &&
                       !pthread_create(&own->fetches, &attributes, cloudfs_fetch_thread, own);
        if (own->started && pthread_create(&own->commits, &attributes, commit_thread, volume)) own->started = 0;
        if (!own->started) {
            cloudfs_say(volume, "cannot start its threads", -LINUX_EAGAIN);
            _exit(125);
        }
    }
    pthread_attr_destroy(&attributes);
    pthread_sigmask(SIG_SETMASK, &previous, NULL);
}

CloudfsEnd linux_cloudfs_finish(char *message, size_t capacity) {
    if (capacity) *message = 0;
    CloudfsEnd result = CLOUDFS_KEPT;
    for (size_t i = 0; i < volume_count; ++i) {
        atomic_store(&volumes[i]->committer->ending, 1);
        cloudfs_ring(&volumes[i]->shared->bell);
        cloudfs_ring(&volumes[i]->shared->count_bell);
        cloudfs_ring(&volumes[i]->shared->fetch_bell);
    }
    for (size_t i = 0; i < volume_count; ++i) {
        void *ended = NULL;
        pthread_join(volumes[i]->committer->commits, &ended);
        int error = (int)(intptr_t)ended;
        if (error && error != -LINUX_ESTALE) cloudfs_say(volumes[i], "the last changes are on this machine alone", error);
        const CloudfsEnd end = error == -LINUX_ESTALE ? CLOUDFS_TAKEN_OVER : error ? CLOUDFS_LEFT_HERE : CLOUDFS_KEPT;
        if (end > result) {
            result = end;
            snprintf(message, capacity, end == CLOUDFS_TAKEN_OVER ? "another instance has opened the session of %s"
                                                                  : "the last changes of %s are on this machine alone",
                     volumes[i]->guest);
        }
        close(volumes[i]->committer->lock);
    }
    return result;
}

// ---- The control channel (core/instance/control.h) --------------------------------------------------------

static const char *state_of(const CloudfsShared *shared, int opening) {
    if (atomic_load(&shared->stopped)) return "lost";
    if (opening) return atomic_load(&shared->failing) ? "waiting" : "opening";
    if (atomic_load(&shared->failing) || atomic_load(&shared->fetch_failing)) return "failing";
    return atomic_load(&shared->used) > atomic_load(&shared->limit) ? "over" : "ok";
}

// Volume `at` of those there are, the one that is being opened the last. Under volumes_lock. NULL after them.
static const LinuxCloudfs *listed(size_t at) {
    return at < volume_count ? volumes[at] : at == volume_count ? being_opened : NULL;
}

// Whether `line` was a command of volumes'. Under volumes_lock.
static int answer(const ControlStream *stream, const char *line) {
    static const char set[] = "volume-limit ";
    if (!strncmp(line, set, sizeof(set) - 1)) {
        char *guest;
        const uint64_t limit = strtoull(line + sizeof(set) - 1, &guest, 10);
        const LinuxCloudfs *volume;
        for (size_t at = 0; (volume = listed(at)) && (*guest != ' ' || strcmp(volume->guest, guest + 1)); ++at) {}
        if (!limit || !volume) {
            char message[CONTROL_MESSAGE_BYTES];
            snprintf(message, sizeof(message), "no cloudfs volume is at %.400s", *guest ? guest + 1 : "");
            kernel_control_answer(stream, -LINUX_EINVAL, message);
            return 1;
        }
        atomic_store(&volume->shared->limit, limit);
        cloudfs_ring(&volume->shared->count_bell); // whose thread sees to it
    } else if (strcmp(line, "volumes")) {
        return 0;
    }
    static const char head[] = "LIMIT USED PENDING STATE GUEST\n";
    int error = kernel_control_send_data(stream, head, sizeof(head) - 1);
    const LinuxCloudfs *volume;
    for (size_t i = 0; !error && (volume = listed(i)); ++i) {
        const CloudfsShared *shared = volume->shared;
        char text[PATH_MAX + 128];
        int size = snprintf(text, sizeof(text), "%" PRIu64 " %" PRIu64 " %" PRIu64 " %s %s\n", atomic_load(&shared->limit),
                            atomic_load(&shared->used), atomic_load(&shared->dirty) + atomic_load(&shared->leaving),
                            state_of(shared, volume == being_opened), volume->guest);
        if (size > 0) error = kernel_control_send_data(stream, text, (size_t)size < sizeof(text) ? (size_t)size : sizeof(text) - 1);
    }
    kernel_control_answer(stream, 0, "");
    return 1;
}

int linux_cloudfs_control(const ControlStream *stream, const char *line) {
    pthread_mutex_lock(&volumes_lock);
    const int was_one = answer(stream, line);
    pthread_mutex_unlock(&volumes_lock);
    return was_one;
}

// ---- Opening ----------------------------------------------------------------------------------------------

static int remove_tree(int parent, const char *name) {
    if (!unlinkat(parent, name, 0) || errno == ENOENT) return 0;
    if (errno != EISDIR || fchmodat(parent, name, 0700, 0)) return failure();
    int fd = openat(parent, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    DIR *directory = fd < 0 ? NULL : fdopendir(fd);
    if (!directory) {
        int error = failure();
        if (fd >= 0) close(fd);
        return error;
    }
    int error = 0;
    for (struct dirent *entry; (entry = readdir(directory));)
        if (strcmp(entry->d_name, ".") && strcmp(entry->d_name, "..")) error = remove_tree(fd, entry->d_name);
    closedir(directory);
    return unlinkat(parent, name, AT_REMOVEDIR) ? failure() : error;
}

// Takes the lock of working directory `path`, waiting `ms` for processes that are ending. Its descriptor,
// or -1.
static int lock_work(const char *path, int ms) {
    char name[WORK_PATH + 48];
    snprintf(name, sizeof(name), "%s/lock", path);
    int fd = open(name, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    for (int64_t until = now_ms() + ms; fd >= 0 && flock(fd, LOCK_EX | LOCK_NB);) {
        if (now_ms() >= until) {
            close(fd);
            return -1;
        }
        usleep(20000);
    }
    return fd;
}

// The term of the last working directory, 0 for none.
static uint64_t last_work(const char *parent) {
    uint64_t last = 0;
    DIR *directory = opendir(parent);
    for (struct dirent *entry; directory && (entry = readdir(directory));) {
        char *end;
        uint64_t term = strtoull(entry->d_name, &end, 10);
        if (!*end && term > last) last = term;
    }
    if (directory) closedir(directory);
    return last;
}

// The other working directories, but those an instance still uses.
static void remove_others(const char *parent, uint64_t term) {
    int fd = open(parent, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    DIR *directory = opendir(parent);
    for (struct dirent *entry; fd >= 0 && directory && (entry = readdir(directory));) {
        char *end, path[WORK_PATH + 300];
        if (entry->d_name[0] == '.' || (strtoull(entry->d_name, &end, 10) == term && !*end)) continue;
        snprintf(path, sizeof(path), "%s/%s", parent, entry->d_name);
        int lock = lock_work(path, 0);
        if (lock < 0) continue;
        (void)remove_tree(fd, entry->d_name);
        close(lock);
    }
    if (directory) closedir(directory);
    if (fd >= 0) close(fd);
}

static int make_directory(const char *path) { return mkdir(path, 0700) && errno != EEXIST ? failure() : 0; }

static int make_work(const char *work) {
    static const char *const parts[] = {"", "/files", "/files/live", "/files/removed"};
    int error = 0;
    for (size_t i = 0; !error && i < sizeof(parts) / sizeof(parts[0]); ++i) {
        char path[WORK_PATH + 48];
        snprintf(path, sizeof(path), "%s%s", work, parts[i]);
        error = make_directory(path);
    }
    return error;
}

static int open_directory(const char *path) {
    int fd = open(path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    return fd < 0 ? failure() : fd;
}

// Makes file `fd`, which is to be mapped, `size` bytes long with all of its space taken: a page that the disk has no
// room for would end the process that touches it.
static int make_whole(int fd, size_t size) {
    int error = ftruncate(fd, (off_t)size) ? errno : posix_fallocate(fd, 0, (off_t)size);
    return error ? -(int)linux_errno_from_posix(error) : 0;
}

// The map of absent pieces in own->work: a new one says that everything is there.
static int open_absent(LinuxCloudfs *volume) {
    char path[WORK_PATH + 48];
    snprintf(path, sizeof(path), "%s/absent", volume->committer->work);
    int fd = open(path, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    if (fd < 0) return failure();
    int error = make_whole(fd, sizeof(CloudfsAbsent));
    if (error) {
        close(fd);
        return error;
    }
    void *memory = mmap(NULL, sizeof(CloudfsAbsent), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (memory == MAP_FAILED) return failure();
    volume->absent = memory;
    return 0;
}

// What the last instance's map says of files that are gone, or shorter now, when it ended between a change and its
// record there.
static int adopt_absent(LinuxCloudfs *volume) {
    CloudfsAbsent *map = volume->absent;
    cloudfs_absent_adopt(map);
    if (!atomic_load(&map->count)) return 0;
    CloudfsTree tree;
    int error = cloudfs_tree_scan(&tree, volume->live_fd);
    if (error) return error;
    for (size_t i = 0; i < CLOUDFS_SPANS; ++i) {
        const uint64_t inode = atomic_load_explicit(&map->spans[i].inode, memory_order_relaxed);
        size_t at = 0;
        while (inode && at < tree.count && tree.entries[at].inode != inode) ++at;
        const uint64_t size = inode && at < tree.count ? tree.entries[at].file.size : 0;
        if (inode) cloudfs_absent_forget(map, inode, size ? cloudfs_piece(size - 1) + 1 : 0);
    }
    cloudfs_tree_free(&tree);
    return 0;
}

// The working directory's log and directories, in every process from here on.
static int open_work(LinuxCloudfs *volume) {
    struct CloudfsCommitter *own = volume->committer;
    char path[WORK_PATH + 48];
    if (snprintf(volume->files, sizeof(volume->files), "%s/files", own->work) >= (int)sizeof(volume->files) ||
        snprintf(volume->live, sizeof(volume->live), "%s/live", volume->files) >= (int)sizeof(volume->live))
        return -LINUX_ENAMETOOLONG;
    snprintf(path, sizeof(path), "%s/removed", volume->files);
    if ((volume->live_fd = open_directory(volume->live)) < 0) return volume->live_fd;
    if ((volume->removed_fd = open_directory(path)) < 0) return volume->removed_fd;
    snprintf(path, sizeof(path), "%s/pack", own->work);
    own->pack = open(path, O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    snprintf(path, sizeof(path), "%s/log", own->work);
    int log = open(path, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    if (own->pack < 0 || log < 0) return failure();
    int error = make_whole(log, CLOUDFS_LOG_BYTES);
    if (error) {
        close(log);
        return error;
    }
    void *memory = mmap(NULL, CLOUDFS_LOG_BYTES, PROT_READ | PROT_WRITE, MAP_SHARED, log, 0);
    close(log);
    if (memory == MAP_FAILED) return failure();
    if (!volume->absent) error = open_absent(volume);
    if (!error) error = adopt_absent(volume);
    return error ? error : cloudfs_local_log_init(&volume->log, memory);
}

// Whether the working directory in own->work, of term `term`, goes on from the version: then own->known and
// the log's position are its.
static int goes_on(struct CloudfsCommitter *own, uint64_t term, uint64_t *position) {
    const CloudfsRemote *remote = &own->remote;
    if (remote->opening.committed_term > term) return 0;
    uint64_t pack = remote->image.pack_count ? remote->image.packs[remote->image.pack_count - 1].ref.id : 0;
    return load_state(own, "state.new", pack, position) || load_state(own, "state", pack, position);
}

// Makes the files of the version in a new working directory at `work`.
static int restore_work(LinuxCloudfs *volume, const char *work) {
    struct CloudfsCommitter *own = volume->committer;
    snprintf(own->work, sizeof(own->work), "%s.new", work);
    (void)remove_tree(AT_FDCWD, own->work);
    int error = make_work(own->work);
    if (!error && (own->lock = lock_work(own->work, 0)) < 0) error = -LINUX_EBUSY;
    if (!error) error = open_absent(volume);
    char path[WORK_PATH + 48];
    snprintf(path, sizeof(path), "%s/files/live", own->work);
    int live = error ? error : open_directory(path);
    if (live < 0) return live;
    const uint64_t half = volume->shared->limit / 2;
    error = cloudfs_tree_restore(&own->remote, live, volume->absent, half < FIRST_BYTES ? half : FIRST_BYTES);
    CloudfsTree tree = {0};
    if (!error) error = cloudfs_tree_scan(&tree, live);
    close(live);
    // Which file each is, by its name.
    const CloudfsImage *image = &own->remote.image;
    free(own->known);
    own->known_count = 0;
    own->known = error ? NULL : malloc((tree.count + 1) * sizeof(*own->known));
    if (!error && !own->known) error = -LINUX_ENOMEM;
    for (size_t i = 0; !error && image->name_count && i < tree.count; ++i) {
        if (i >= image->name_count || strcmp(tree.entries[i].path, image->names[i].path)) error = -LINUX_EIO;
        else own->known[own->known_count++] = (KnownFile){.inode = tree.entries[i].inode, .id = image->names[i].file};
    }
    if (own->known_count) qsort(own->known, own->known_count, sizeof(*own->known), by_inode);
    cloudfs_tree_free(&tree);
    uint64_t pack = image->pack_count ? image->packs[image->pack_count - 1].ref.id : 0;
    if (!error) error = save_state(own, "state", pack, 0);
    if (!error && rename(own->work, work)) error = failure();
    snprintf(own->work, sizeof(own->work), "%s", work);
    return error;
}

static int by_file(const void *a, const void *b) {
    uint64_t left = ((const CloudfsNumber *)a)->inode, right = ((const CloudfsNumber *)b)->inode;
    return left < right ? -1 : left > right;
}

// The version's files, which own->known tells the working files of, keep the numbers they have in it.
static int read_numbers(LinuxCloudfs *volume) {
    const struct CloudfsCommitter *own = volume->committer;
    const CloudfsImage *image = &own->remote.image;
    for (size_t i = 0; i < image->file_count; ++i)
        if (image->files[i].number >= volume->number_base) volume->number_base = image->files[i].number + 1;
    volume->numbers = malloc((own->known_count + 1) * sizeof(*volume->numbers));
    if (!volume->numbers) return -LINUX_ENOMEM;
    for (size_t i = 0; i < own->known_count; ++i) {
        const CloudfsFile *file = cloudfs_image_file(image, own->known[i].id);
        if (file) volume->numbers[volume->number_count++] = (CloudfsNumber){own->known[i].inode, file->number};
    }
    qsort(volume->numbers, volume->number_count, sizeof(*volume->numbers), by_file);
    // The device follows from where the guest sees the volume, which is what stays the same; no other volume has it, and
    // none of the host's nameless devices, whose minor numbers are small.
    uint32_t hash = 2166136261u;
    for (const char *at = volume->guest; *at; ++at) hash = (hash ^ (unsigned char)*at) * 16777619u;
    for (size_t i = 0; i <= volume_count; ++i) {
        volume->device = makedev(0, 0x80000 | (hash & 0x7ffff));
        size_t other = 0;
        while (other < volume_count && volumes[other]->device != volume->device) ++other;
        if (other == volume_count) break;
        ++hash;
    }
    return 0;
}

// cloudfs_servers_persist's, as the volume is opened.
static void servers_away(void *context, int error) {
    LinuxCloudfs *volume = context;
    if (!atomic_exchange(&volume->shared->failing, -error) && error) cloudfs_say(volume, "cannot open the session, and tries again", error);
}

// `why`: more than the error says, or "".
static int open_session(LinuxCloudfs *volume, const char *store, const char *base, const char **what, char *why, size_t capacity) {
    struct CloudfsCommitter *own = volume->committer;
    char parent[PATH_MAX + 8], work[WORK_PATH];
    *what = "cannot open the store";
    int error = make_directory(store);
    if (!error && !realpath(store, own->directory)) error = failure();
    if (!error) error = cloudfs_servers_open(&own->servers, own->directory, why, capacity);
    if (!error && own->servers) {
        own->metadata = cloudfs_servers_metadata(own->servers);
        own->objects = cloudfs_servers_objects(own->servers);
        cloudfs_servers_identity(own->servers, own->identity);
        // A request is what is made again, never the opening: that would take the session back from who has it since.
        cloudfs_servers_persist(own->servers, servers_away, volume);
    } else if (!error) {
        error = cloudfs_directory_store_open(&own->store, own->directory, &own->metadata, &own->objects);
    }
    if (error) return error;
    CloudfsPackRef template;
    if (base) {
        *what = "cannot begin as a template";
        if (!own->servers) return snprintf(why, capacity, "a session has to be at servers for that (STORE/remote)"), -LINUX_ENOTSUP;
        if ((error = cloudfs_template_parse(base, &template))) return snprintf(why, capacity, "\"%s\" is none", base), error;
        snprintf(volume->shared->template, sizeof(volume->shared->template), "%s", base);
    }
    snprintf(parent, sizeof(parent), "%s/work", own->directory);
    if ((error = make_directory(parent))) return error;
    // The last instance's processes may be ending still: what they hold is newer than the store.
    enum { ENDING_MS = 1000 };
    uint64_t last = last_work(parent);
    snprintf(own->work, sizeof(own->work), "%s/%" PRIu64, parent, last);
    int lock = last ? lock_work(own->work, ENDING_MS) : -1;
    *what = "cannot open the session";
    error = cloudfs_remote_open(&own->remote, &own->metadata, &own->objects,
                                own->servers ? cloudfs_servers_session(own->servers) : "session", base ? &template : NULL);
    if (error == -LINUX_EEXIST) snprintf(why, capacity, "it has files of its own already, which do not go with a snapshot");
    if (error) return error;
    const uint64_t term = own->remote.opening.term;
    uint64_t position = 0;
    snprintf(work, sizeof(work), "%s/%" PRIu64, parent, term);
    *what = "cannot make the working files";
    if (lock >= 0 && !base && goes_on(own, last, &position)) {
        own->lock = lock;
        if (rename(own->work, work)) return failure();
        snprintf(own->work, sizeof(own->work), "%s", work);
    } else {
        if (lock >= 0) close(lock);
        if ((error = restore_work(volume, work))) return error;
    }
    if ((error = open_work(volume))) return error;
    if ((error = read_numbers(volume))) return error;
    // The position is of this directory's log: another's says nothing of it.
    volume->log.truncate(volume->log.context, position);
    own->remote.opening.log_position = position;
    own->scan_names = 1;
    atomic_store(&volume->shared->version, own->remote.version);
    atomic_store(&volume->shared->term, term);
    atomic_store(&volume->shared->changed, 1); // what the last instance left, if anything
    // Files that were removed while open are open no more.
    int files = open_directory(volume->files);
    if (files >= 0) {
        close(volume->removed_fd);
        (void)remove_tree(files, "removed");
        if (mkdirat(files, "removed", 0700)) error = failure();
        volume->removed_fd = openat(files, "removed", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (volume->removed_fd < 0) error = failure();
        close(files);
    }
    if (!error) error = count_files(volume);
    if (error) return error;
    remove_others(parent, term);
    return 0;
}

// One that was not opened: the process ends for it, and closes what it had open.
static LinuxCloudfs *discard(LinuxCloudfs *volume, struct CloudfsCommitter *own, void *shared) {
    if (shared != MAP_FAILED) munmap(shared, sizeof(CloudfsShared));
    if (own) cloudfs_servers_close(own->servers);
    free(own);
    if (volume) free(volume->numbers);
    free(volume);
    return NULL;
}

LinuxCloudfs *linux_cloudfs_open(const char *store, const char *guest, uint64_t limit, const char *base, int *taken_over,
                                 char *message, size_t capacity) {
    *taken_over = 0;
    LinuxCloudfs *volume = volume_count < VOLUMES ? calloc(1, sizeof(*volume)) : NULL;
    struct CloudfsCommitter *own = calloc(1, sizeof(*own));
    void *shared = mmap(NULL, sizeof(CloudfsShared), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (!volume || !own || shared == MAP_FAILED) {
        snprintf(message, capacity, "too many cloudfs volumes, or no memory for one");
        return discard(volume, own, shared);
    }
    volume->shared = shared;
    volume->shared->limit = limit;
    volume->guest = guest;
    volume->committer = own;
    own->volume = volume;
    own->spool = (CloudfsSpool){own, spool_write, spool_read};
    const char *interval = debug_option("cloudfs-interval"), *what;
    own->interval = interval ? strtol(interval, NULL, 10) : INTERVAL_MS;
    if (own->interval < 1) own->interval = 1;
    char why[PATH_MAX + 128] = "";
    pthread_mutex_lock(&volumes_lock);
    being_opened = volume;
    pthread_mutex_unlock(&volumes_lock);
    int error = open_session(volume, store, base ? base : debug_option("cloudfs-base"), &what, why, sizeof(why));
    pthread_mutex_lock(&volumes_lock);
    being_opened = NULL;
    if (!error) volumes[volume_count++] = volume;
    pthread_mutex_unlock(&volumes_lock);
    if (error) {
        *taken_over = error == -LINUX_ESTALE;
        const char *said = *why ? why : own->servers ? cloudfs_servers_why(own->servers) : "";
        snprintf(message, capacity, "%s in %s: %s", what, store,
                 error == -LINUX_EPROTONOSUPPORT ? "a vmia of another version wrote it"
                 : *taken_over                    ? "another instance has opened it meanwhile"
                 : *said                          ? said : strerror(-error));
        return discard(volume, own, shared);
    }
    // The broker and the first process part soon.
    if (own->servers) {
        cloudfs_servers_persist(own->servers, NULL, NULL);
        cloudfs_servers_rest(own->servers);
    }
    return volume;
}
