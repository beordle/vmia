#include "core/fd/fd_table.h"
#include "core/linux_errno.h"
#include "core/fd/file_lock.h"
#include "core/event/kernel_lock.h"
#include "core/host_sync.h"
#include "core/instance/lease.h"
#include "core/instance/object.h"
#include "core/task/task.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct GuestFileDescription {
    GuestFdResource resource;
    void (*on_destroy)(const GuestFileDescription *file);
    unsigned references; // atomic
    KernelMutex position; // guest_file_position_lock
    GuestFileAsync async;
    uint32_t drained[2]; // guest_file_note_drained, for reading and for writing
    // guest_file_atomic_position: 0 not asked yet, else POSITION_KNOWN and the file's answer. Every
    // thread that asks computes the same, so a race only asks twice.
    uint8_t atomic_position; // atomic
    // guest_file_access: 0 not asked yet, else ACCESS_KNOWN and its KOPEN_ACCMODE and KOPEN_PATH,
    // which an open file description never changes (Linux's f_mode), alike asked once.
    uint8_t access; // atomic
    // A guarded open cannot be duplicated. Keep its immutable guard with that file description.
    uint8_t guard_flags;
    uint8_t nosigpipe; // atomic: Darwin SO_NOSIGPIPE / F_SETNOSIGPIPE
    uint8_t observer_flags; // atomic: GUEST_FILE_OBSERVER_*
    uint8_t privileges_removed; // atomic: guest_file_privileges_removed
    uint64_t guard;
    const struct KernelProcess *lease_holder; // atomic; guest_file_lease_holder
};

enum { POSITION_KNOWN = 0x80, ACCESS_KNOWN = 0x80, ACCESS_PATH = 0x40 };
_Static_assert(!(KOPEN_ACCMODE & (ACCESS_KNOWN | ACCESS_PATH)), "the access byte holds KOPEN_ACCMODE beside them");

static inline int in_range(int fd) {
    return fd >= 0 && fd < GUEST_FD_LIMIT;
}

// Chunk `c` of the table, NULL while none of its descriptors was used (fd_table.h, "Locking").
static inline GuestFdChunk *chunk_at(const GuestFdTable *table, unsigned c) {
    assert(table); // chunk 0 is the table's own: never NULL
    return c ? __atomic_load_n(&table->more[c], __ATOMIC_ACQUIRE) : (GuestFdChunk *)&table->first;
}

static inline GuestFdChunk *chunk_of(const GuestFdTable *table, int fd) {
    return chunk_at(table, (unsigned)fd >> GUEST_FD_CHUNK_SHIFT);
}

// The entry of `fd`, whose chunk exists.
static inline GuestFdEntry *entry_of(const GuestFdTable *table, int fd) {
    return &chunk_of(table, fd)->entries[(unsigned)fd & (GUEST_FD_CHUNK - 1u)];
}

// What `fd` names, NULL where its chunk was never made.
static inline GuestFileDescription *file_at(const GuestFdTable *table, int fd) {
    GuestFdChunk *chunk = chunk_of(table, fd);
    return chunk ? chunk->entries[(unsigned)fd & (GUEST_FD_CHUNK - 1u)].file : NULL;
}

static inline unsigned chunks_end(const GuestFdTable *table) {
    unsigned end = __atomic_load_n(&table->chunks_end, __ATOMIC_ACQUIRE);
    return end ? end : 1;
}

// Under `lock`; readers load the words without it.
static inline void bitmap_set(GuestFdTable *table, int fd) {
    uint64_t *word = &chunk_of(table, fd)->used[((unsigned)fd & (GUEST_FD_CHUNK - 1u)) >> 6];
    __atomic_fetch_or(word, UINT64_C(1) << ((unsigned)fd & 63u), __ATOMIC_RELAXED);
}

static inline void bitmap_clear(GuestFdTable *table, int fd) {
    uint64_t *word = &chunk_of(table, fd)->used[((unsigned)fd & (GUEST_FD_CHUNK - 1u)) >> 6];
    __atomic_fetch_and(word, ~(UINT64_C(1) << ((unsigned)fd & 63u)), __ATOMIC_RELAXED);
}

static inline uint64_t chunk_word(const GuestFdChunk *chunk, unsigned word) {
    return __atomic_load_n(&chunk->used[word], __ATOMIC_RELAXED);
}

// The table's lock among the calls that hold KernelLocks.files for reading (fd_table.h, "Locking"):
// held for a few loads and stores, never across a call out.
static void table_lock(GuestFdTable *table) {
    while (__atomic_exchange_n(&table->lock, 1, __ATOMIC_ACQUIRE)) {
        while (__atomic_load_n(&table->lock, __ATOMIC_RELAXED)) {
#if defined(__x86_64__) || defined(__i386__)
            __asm__ volatile("pause");
#elif defined(__aarch64__)
            __asm__ volatile("yield");
#endif
        }
    }
}

static void table_unlock(GuestFdTable *table) { __atomic_store_n(&table->lock, 0, __ATOMIC_RELEASE); }

// The soft limit is stored by whichever thread of the process sets it (setrlimit, or the first to
// call after another process's prlimit: kernel_observe_refresh) while the others allocate, as
// Linux's rlimit(): a word, read without a lock. 0 is a limit like any other, under which no
// descriptor is given (Linux's alloc_fd); guest_fd_set_limit keeps it within [0, GUEST_FD_LIMIT].
static inline int effective_limit(const GuestFdTable *table) {
    return __atomic_load_n(&table->soft_limit, __ATOMIC_RELAXED);
}

// Under `lock`: publishes a new chunk `c`.
static void chunk_publish(GuestFdTable *table, unsigned c, GuestFdChunk *chunk) {
    __atomic_store_n(&table->more[c], chunk, __ATOMIC_RELEASE);
    if (c + 1 > chunks_end(table)) __atomic_store_n(&table->chunks_end, c + 1, __ATOMIC_RELEASE);
}

// Makes the chunk of `fd` unless it is there: outside `lock`, since it allocates. 0 or -ENOMEM.
static int chunk_ensure(GuestFdTable *table, int fd) {
    unsigned c = (unsigned)fd >> GUEST_FD_CHUNK_SHIFT;
    if (chunk_at(table, c)) return 0;
    GuestFdChunk *chunk = calloc(1, sizeof(*chunk));
    if (!chunk) return -LINUX_ENOMEM;
    table_lock(table);
    int made = !table->more[c];
    if (made) chunk_publish(table, c, chunk);
    table_unlock(table);
    if (!made) free(chunk);
    return 0;
}

// The lowest free descriptor that is `first` or above and below RLIMIT_NOFILE, under `lock`; its
// chunk may not be made yet. A chunk that is not there is free throughout.
static int find_free(const GuestFdTable *table, int first) {
    int limit = effective_limit(table);
    if (first < 0) first = 0;
    for (int at = first; at < limit;) {
        unsigned c = (unsigned)at >> GUEST_FD_CHUNK_SHIFT;
        const GuestFdChunk *chunk = chunk_at(table, c);
        if (!chunk) return at;
        unsigned slot = (unsigned)at & (GUEST_FD_CHUNK - 1u);
        for (unsigned word = slot >> 6; word < GUEST_FD_CHUNK_WORDS; ++word) {
            uint64_t avail = ~chunk_word(chunk, word);
            if (word == slot >> 6) avail &= ~UINT64_C(0) << (slot & 63u);
            if (avail) {
                int fd = (int)((c << GUEST_FD_CHUNK_SHIFT) + word * 64u + (unsigned)__builtin_ctzll(avail));
                return fd < limit ? fd : -LINUX_EMFILE;
            }
        }
        at = (int)((c + 1) << GUEST_FD_CHUNK_SHIFT);
    }
    return -LINUX_EMFILE;
}

void guest_fd_table_init(GuestFdTable *table) {
    memset(table, 0, sizeof(*table));
    table->chunks_end = 1;
    table->soft_limit = GUEST_FD_DEFAULT_SOFT;
}

int guest_fd_soft_limit(const GuestFdTable *table) { return effective_limit(table); }

int guest_fd_table_end(const GuestFdTable *table) {
    return (int)(chunks_end(table) << GUEST_FD_CHUNK_SHIFT);
}

void guest_fd_table_after_fork(GuestFdTable *table) {
    __atomic_store_n(&table->lock, 0, __ATOMIC_RELAXED);
    table->posix_lock_pid = 0;
    table->shared_owner_pid = 0;
}

void guest_fd_set_limit(GuestFdTable *table, int limit) {
    if (limit < 0) limit = 0;
    if (limit > GUEST_FD_LIMIT) limit = GUEST_FD_LIMIT;
    __atomic_store_n(&table->soft_limit, limit, __ATOMIC_RELAXED);
}

GuestFileDescription *guest_fd_file(const GuestFdTable *table, int fd) {
    if (!in_range(fd)) return NULL;
    GuestFdChunk *chunk = chunk_of(table, fd);
    return chunk ? __atomic_load_n(&chunk->entries[(unsigned)fd & (GUEST_FD_CHUNK - 1u)].file, __ATOMIC_ACQUIRE)
                 : NULL;
}

void guest_file_position_lock(GuestFileDescription *file) {
    if (kernel_mutex_trylock(&file->position)) return;
    kernel_block_begin_current();
    kernel_mutex_lock(&file->position);
    kernel_block_end_current();
}

void guest_file_position_unlock(GuestFileDescription *file) { kernel_mutex_unlock(&file->position); }

void guest_file_mark_observer(GuestFileDescription *file, unsigned bits) {
    if (file && bits)
        __atomic_fetch_or(&file->observer_flags, (uint8_t)(bits & 3u), __ATOMIC_RELEASE);
}

unsigned guest_file_observer_flags(const GuestFileDescription *file) {
    return file ? (unsigned)(__atomic_load_n(&file->observer_flags, __ATOMIC_ACQUIRE) & 3u) : 0u;
}

unsigned guest_file_atomic_position(GuestFileDescription *file) {
    unsigned known = __atomic_load_n(&file->atomic_position, __ATOMIC_RELAXED);
    if (known) return known & ~(unsigned)POSITION_KNOWN;
    const KernelFileOps *ops = file->resource.ops;
    unsigned rules = ops && ops->atomic_position ? ops->atomic_position(file->resource.metadata) : 0;
    __atomic_store_n(&file->atomic_position, (uint8_t)(rules | POSITION_KNOWN), __ATOMIC_RELAXED);
    return rules;
}

int guest_file_access(GuestFileDescription *file) {
    unsigned known = __atomic_load_n(&file->access, __ATOMIC_RELAXED);
    if (!known) {
        int flags = guest_resource_open_flags(&file->resource);
        if (flags < 0) return flags; // asked again next time
        known = ACCESS_KNOWN | ((unsigned)flags & KOPEN_ACCMODE) | (flags & KOPEN_PATH ? ACCESS_PATH : 0);
        __atomic_store_n(&file->access, (uint8_t)known, __ATOMIC_RELAXED);
    }
    return (int)(known & KOPEN_ACCMODE) | (known & ACCESS_PATH ? KOPEN_PATH : 0);
}

const GuestFdResource *guest_file_resource(const GuestFileDescription *file) {
    return file ? &file->resource : NULL;
}

uint64_t guest_file_end(const GuestFileDescription *file) {
    KernelStat status;
    const GuestFdResource *resource = guest_file_resource(file);
    if (resource && resource->ops && resource->ops->size) {
        int64_t size = resource->ops->size(resource->metadata);
        if (size >= 0) return (uint64_t)size;
    }
    if (!resource || !resource->ops || !resource->ops->stat || resource->ops->stat(resource->metadata, &status) ||
        status.size < 0)
        return UINT64_MAX;
    return (uint64_t)status.size;
}

unsigned guest_file_guard_flags(const GuestFileDescription *file) { return file ? file->guard_flags : 0; }
uint64_t guest_file_guard(const GuestFileDescription *file) { return file ? file->guard : 0; }
void guest_file_set_guard(GuestFileDescription *file, uint64_t guard, unsigned flags) {
    if (!file) return;
    file->guard = guard;
    file->guard_flags = flags;
}
int guest_file_nosigpipe(const GuestFileDescription *file) {
    return file ? __atomic_load_n(&file->nosigpipe, __ATOMIC_RELAXED) != 0 : 0;
}
void guest_file_set_nosigpipe(GuestFileDescription *file, int enabled) {
    if (file) __atomic_store_n(&file->nosigpipe, enabled ? 1u : 0u, __ATOMIC_RELAXED);
}

GuestFileAsync *guest_file_async(GuestFileDescription *file) { return &file->async; }

int guest_file_privileges_removed(GuestFileDescription *file) {
    return __atomic_exchange_n(&file->privileges_removed, 1, __ATOMIC_RELAXED);
}

const struct KernelProcess *guest_file_lease_holder(const GuestFileDescription *file) {
    return __atomic_load_n(&file->lease_holder, __ATOMIC_ACQUIRE);
}

void guest_file_set_lease_holder(GuestFileDescription *file, const struct KernelProcess *process) {
    __atomic_store_n(&file->lease_holder, process, __ATOMIC_RELEASE);
}

void guest_file_note_drained(GuestFileDescription *file, int writing) {
    __atomic_fetch_add(&file->drained[writing != 0], 1, __ATOMIC_RELEASE);
}

uint32_t guest_file_drained(const GuestFileDescription *file, int writing) {
    return __atomic_load_n(&file->drained[writing != 0], __ATOMIC_ACQUIRE);
}

const GuestFdResource *guest_fd_get(const GuestFdTable *table, int fd) {
    return guest_file_resource(guest_fd_file(table, fd));
}

GuestFileDescription *guest_fd_acquire(const GuestFdTable *table, int fd) {
    if (!in_range(fd)) return NULL;
    // Under the lock, so that a close beside it (see "Locking") cannot let the file go first.
    GuestFdTable *locked = (GuestFdTable *)table;
    table_lock(locked);
    GuestFileDescription *file = file_at(table, fd);
    if (file) __atomic_fetch_add(&file->references, 1, __ATOMIC_RELAXED);
    table_unlock(locked);
    return file;
}

int guest_fd_use(const GuestFdTable *table, int fd, GuestFileDescription **out) {
    GuestFileDescription *file = guest_fd_acquire(table, fd);
    if (!file) return -LINUX_EBADF;
    const KernelFileOps *ops = file->resource.ops;
    if (kernel_lock_files_shared(kernel_current) && !(ops && ops->concurrent)) {
        guest_file_release(file);
        return KERNEL_RESTART_EXCLUSIVE;
    }
    *out = file;
    return 0;
}

GuestFileDescription *guest_file_create(GuestFdTable *table, GuestFdResource resource) {
    GuestFileDescription *file = malloc(sizeof(*file));
    if (!file) {
        guest_resource_close(resource);
        return NULL;
    }
    *file = (GuestFileDescription){.resource = resource, .on_destroy = table->on_file_destroy, .references = 1};
    kernel_mutex_init(&file->position);
    if (resource.ops && resource.ops->description_created) resource.ops->description_created(resource.metadata, file);
    return file;
}

GuestFileDescription *guest_file_retain(GuestFileDescription *file) {
    __atomic_fetch_add(&file->references, 1, __ATOMIC_RELAXED);
    return file;
}

GuestFileDescription *guest_file_try_retain(GuestFileDescription *file) {
    unsigned count = __atomic_load_n(&file->references, __ATOMIC_RELAXED);
    while (count)
        if (__atomic_compare_exchange_n(&file->references, &count, count + 1, 1, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED))
            return file;
    return NULL;
}

// ---- A process's wrappers of the instance's open file descriptions ---------------------------------

static void spin_lock(uint32_t *word) {
    while (__atomic_exchange_n(word, 1, __ATOMIC_ACQUIRE)) {
        while (__atomic_load_n(word, __ATOMIC_RELAXED)) {
#if defined(__x86_64__) || defined(__i386__)
            __asm__ volatile("pause");
#elif defined(__aarch64__)
            __asm__ volatile("yield");
#endif
        }
    }
}

static void spin_unlock(uint32_t *word) { __atomic_store_n(word, 0, __ATOMIC_RELEASE); }

void guest_description_files_init(GuestDescriptionFiles *files, GuestFileDescription **entries, uint32_t capacity) {
    *files = (GuestDescriptionFiles){.entries = entries, .capacity = capacity};
    kernel_mutex_init(&files->adopting);
}

void guest_description_files_forked(GuestDescriptionFiles *files) {
    files->lock = 0;
    kernel_mutex_init(&files->adopting);
}

void guest_description_files_destroy(GuestDescriptionFiles *files) { kernel_mutex_destroy(&files->adopting); }

void guest_description_publish(GuestDescriptionFiles *files, uint32_t index, GuestFileDescription *wrapper) {
    if (index >= files->capacity) return;
    spin_lock(&files->lock);
    files->entries[index] = wrapper;
    spin_unlock(&files->lock);
}

void guest_description_forget(GuestDescriptionFiles *files, uint32_t index, const GuestFileDescription *wrapper) {
    if (index >= files->capacity) return;
    spin_lock(&files->lock);
    if (files->entries[index] == wrapper) files->entries[index] = NULL;
    spin_unlock(&files->lock);
}

// The entry goes (forget) before its wrapper is freed (release_file), and both under `lock` here:
// a wrapper found under it is still memory, if perhaps one whose count reached zero.
GuestFileDescription *guest_description_find(GuestDescriptionFiles *files, uint32_t index) {
    if (index >= files->capacity) return NULL;
    spin_lock(&files->lock);
    GuestFileDescription *wrapper = files->entries[index];
    if (wrapper) wrapper = guest_file_try_retain(wrapper);
    spin_unlock(&files->lock);
    return wrapper;
}

GuestFileDescription *guest_description_peek(const GuestDescriptionFiles *files, uint32_t index) {
    return index < files->capacity ? __atomic_load_n(&files->entries[index], __ATOMIC_RELAXED) : NULL;
}

// The table whose `adopting` this thread holds: a wrapper it makes may go again in the same step
// (a descriptor that did not fit), and guest_description_put must not wait for itself then.
static _Thread_local GuestDescriptionFiles *adopting_held;

void guest_description_adopt_lock(GuestDescriptionFiles *files) {
    // This mutex is inside the FD and Binder locks. Dropping the syscall
    // locks here would admit a second ioctl that waits for Binder while
    // the receiver still holding Binder tries to regain the file table.
    kernel_mutex_lock(&files->adopting);
    adopting_held = files;
}

void guest_description_adopt_unlock(GuestDescriptionFiles *files) {
    adopting_held = NULL;
    kernel_mutex_unlock(&files->adopting);
}

int guest_description_put(GuestDescriptionFiles *files, KernelObjects *objects, KernelObjectId id,
                          const GuestFileDescription *wrapper) {
    if (!objects || !kernel_object_valid(id)) return 0;
    if (!files) {
        kernel_object_put(objects, id);
        return 1;
    }
    int nested = adopting_held == files;
    if (!nested) guest_description_adopt_lock(files);
    guest_description_forget(files, id.index, wrapper);
    int alone = !guest_description_peek(files, id.index);
    if (alone) kernel_object_put(objects, id);
    if (!nested) guest_description_adopt_unlock(files);
    return alone;
}

static int written(int length, size_t cap) {
    return length < 0 || (size_t)length >= cap ? -LINUX_ENAMETOOLONG : 0;
}

int kernel_file_inode_name(int (*stat)(void *obj, KernelStat *out), void *obj, char *out, size_t cap) {
    KernelStat status;
    int error = stat(obj, &status);
    if (error) return error;
    const char *kind;
    switch (status.mode & 0170000u) {
    case 0010000u: kind = "pipe"; break;
    case 0140000u: kind = "socket"; break;
    default: return -LINUX_ENOENT;
    }
    return written(snprintf(out, cap, "%s:[%llu]", kind, (unsigned long long)status.ino), cap);
}

int kernel_file_anon_name(const char *name, char *out, size_t cap) {
    return written(snprintf(out, cap, "anon_inode:[%s]", name), cap);
}

void guest_resource_close(GuestFdResource resource) {
    if (resource.close) resource.close(resource);
    else if (resource.ops && resource.ops->close) resource.ops->close(resource.metadata);
}

const GuestFdResource *guest_resource_host_file(const GuestFdResource *resource) {
    const KernelFileOps *ops = resource->ops;
    const GuestFdResource *host = ops && ops->host_file ? ops->host_file(resource->metadata) : NULL;
    return host ? host : resource;
}

int guest_resource_open_flags(const GuestFdResource *resource) {
    const KernelFileOps *ops = resource->ops;
    return ops && ops->get_flags ? ops->get_flags(resource->metadata) : KOPEN_RDWR;
}

// `final_close`, when given, closes the resource in place of its own close (guest_fd_close_with).
static void release_file(GuestFileDescription *file, void (*final_close)(GuestFdResource)) {
    if (__atomic_sub_fetch(&file->references, 1, __ATOMIC_ACQ_REL)) return;
    kernel_file_locks_release(file);
    kernel_lease_release(file);
    if (file->on_destroy) file->on_destroy(file);
    if (final_close) final_close(file->resource);
    else guest_resource_close(file->resource);
    kernel_mutex_destroy(&file->position);
    free(file);
}

void guest_file_release(GuestFileDescription *file) { release_file(file, NULL); }

// A descriptor of `resource` is closed (or replaced), whatever others still name it: the process's
// record locks on its file go (Linux's locks_remove_posix), and the file hears of it (its flush).
static void descriptor_closed(GuestFdTable *table, const GuestFdResource *resource) {
    if (table->posix_lock_pid) kernel_file_locks_close_fd(table, resource);
    if (resource->kind == GUEST_FILE_KERNEL && resource->ops && resource->ops->flush) resource->ops->flush(resource->metadata);
}

static int close_where(GuestFdTable *table, int fd, int concurrent_only, void (*final_close)(GuestFdResource),
                       int user, const uint64_t *guard) {
    if (!in_range(fd)) return -LINUX_EBADF;
    table_lock(table);
    GuestFileDescription *file = file_at(table, fd);
    if (file && user) {
        int denied = guard ? (!file->guard_flags ? -LINUX_EINVAL : *guard != file->guard ? -LINUX_EPERM : 0)
                           : (file->guard_flags & GUEST_FD_GUARD_CLOSE) ? -LINUX_EPERM : 0;
        if (denied) {
            table_unlock(table);
            return denied;
        }
    }
    if (file && concurrent_only && !(file->resource.ops && file->resource.ops->concurrent)) {
        table_unlock(table);
        return 1;
    }
    if (file) {
        GuestFdEntry *entry = entry_of(table, fd);
        __atomic_store_n(&entry->file, NULL, __ATOMIC_RELAXED);
        entry->flags = 0;
        bitmap_clear(table, fd);
    }
    table_unlock(table);
    if (!file) return -LINUX_EBADF;
    descriptor_closed(table, &file->resource);
    release_file(file, final_close);
    return 0;
}

int guest_fd_close(GuestFdTable *table, int fd) { return close_where(table, fd, 0, NULL, 0, NULL); }

int guest_fd_close_user(GuestFdTable *table, int fd, const uint64_t *guard) {
    return close_where(table, fd, 0, NULL, 1, guard);
}

int guest_fd_close_with(GuestFdTable *table, int fd, void (*final_close)(GuestFdResource)) {
    return close_where(table, fd, 0, final_close, 0, NULL);
}

int guest_fd_close_concurrent(GuestFdTable *table, int fd) { return close_where(table, fd, 1, NULL, 1, NULL); }

// Under `lock`, with the chunk of `fd` made: descriptor `fd` names `file` from now on; what it
// named before, for the caller to let go of.
static GuestFileDescription *publish(GuestFdTable *table, int fd, GuestFileDescription *file, unsigned flags) {
    GuestFdEntry *entry = entry_of(table, fd);
    GuestFileDescription *before = entry->file;
    entry->flags = flags & GUEST_FD_CLOEXEC;
    __atomic_store_n(&entry->file, file, __ATOMIC_RELEASE);
    bitmap_set(table, fd);
    return before;
}

static int install(GuestFdTable *table, int fd, GuestFileDescription *file, unsigned flags) {
    if (chunk_ensure(table, fd)) {
        guest_file_release(file);
        return -LINUX_ENOMEM;
    }
    table_lock(table);
    if (guest_file_guard_flags(file_at(table, fd)) & GUEST_FD_GUARD_CLOSE) {
        table_unlock(table);
        guest_file_release(file);
        return -LINUX_EPERM;
    }
    GuestFileDescription *before = publish(table, fd, file, flags);
    table_unlock(table);
    if (before) {
        descriptor_closed(table, &before->resource);
        guest_file_release(before);
    }
    return fd;
}

// `file` at the lowest free descriptor that is `first` or above, found and taken as one step; the
// caller's reference goes on failure.
static int install_free(GuestFdTable *table, int first, GuestFileDescription *file, unsigned flags) {
    for (;;) {
        table_lock(table);
        int fd = find_free(table, first);
        if (fd >= 0 && !chunk_of(table, fd)) {
            // Its chunk first, outside the lock; then the search again, as another thread may
            // have taken the descriptor meanwhile.
            table_unlock(table);
            if (chunk_ensure(table, fd)) {
                guest_file_release(file);
                return -LINUX_ENOMEM;
            }
            continue;
        }
        if (fd >= 0) publish(table, fd, file, flags);
        table_unlock(table);
        if (fd < 0) guest_file_release(file);
        return fd;
    }
}

int guest_fd_install(GuestFdTable *table, int fd, GuestFdResource resource, unsigned flags) {
    if (!in_range(fd)) {
        guest_resource_close(resource);
        return -LINUX_EBADF;
    }
    GuestFileDescription *file = guest_file_create(table, resource);
    return file ? install(table, fd, file, flags) : -LINUX_ENOMEM;
}

int guest_fd_can_add(GuestFdTable *table) {
    table_lock(table);
    int fd = find_free(table, 0);
    table_unlock(table);
    return fd < 0 ? fd : 0;
}

int guest_fd_add(GuestFdTable *table, GuestFdResource resource, unsigned flags) {
    GuestFileDescription *file = guest_file_create(table, resource);
    return file ? install_free(table, 0, file, flags) : -LINUX_ENOMEM;
}

int guest_fd_add_guarded(GuestFdTable *table, GuestFdResource resource, uint64_t guard, unsigned guard_flags) {
    GuestFileDescription *file = guest_file_create(table, resource);
    if (!file) return -LINUX_ENOMEM;
    file->guard = guard;
    file->guard_flags = guard_flags;
    return install_free(table, 0, file, GUEST_FD_CLOEXEC);
}

int guest_fd_replace(GuestFdTable *table, int fd, GuestFdResource resource) {
    if (!table || !in_range(fd)) {
        guest_resource_close(resource);
        return -LINUX_EBADF;
    }
    GuestFileDescription *file = guest_file_create(table, resource);
    if (!file) return -LINUX_ENOMEM;
    table_lock(table);
    GuestFileDescription *before = file_at(table, fd);
    if (!before) {
        table_unlock(table);
        guest_file_release(file);
        return -LINUX_EBADF;
    }
    file->guard = before->guard;
    file->guard_flags = before->guard_flags;
    file->nosigpipe = before->nosigpipe;
    __atomic_store_n(&entry_of(table, fd)->file, file, __ATOMIC_RELEASE);
    table_unlock(table);
    guest_file_release(before);
    return 0;
}

int guest_fd_add_file(GuestFdTable *table, GuestFileDescription *file, unsigned flags) {
    if (file->guard_flags) {
        guest_file_release(file);
        return -LINUX_EPERM;
    }
    return install_free(table, 0, file, flags);
}

int guest_fd_install_file(GuestFdTable *table, int fd, GuestFileDescription *file, unsigned flags) {
    if (!in_range(fd)) {
        guest_file_release(file);
        return -LINUX_EBADF;
    }
    return install(table, fd, file, flags);
}

int guest_fd_next(const GuestFdTable *table, int fd) {
    if (fd < 0) fd = 0;
    unsigned end = chunks_end(table);
    for (unsigned c = (unsigned)fd >> GUEST_FD_CHUNK_SHIFT; c < end; ++c) {
        const GuestFdChunk *chunk = chunk_at(table, c);
        if (!chunk) continue;
        unsigned slot = c == (unsigned)fd >> GUEST_FD_CHUNK_SHIFT ? (unsigned)fd & (GUEST_FD_CHUNK - 1u) : 0;
        for (unsigned word = slot >> 6; word < GUEST_FD_CHUNK_WORDS; ++word) {
            uint64_t bits = chunk_word(chunk, word);
            if (word == slot >> 6) bits &= ~UINT64_C(0) << (slot & 63u);
            if (bits) return (int)((c << GUEST_FD_CHUNK_SHIFT) + word * 64u + (unsigned)__builtin_ctzll(bits));
        }
    }
    return -1;
}

// These touch the entries in use only, through the bitmaps: a process uses the first few slots of
// its first chunk, and a vfork parent's table is written while the pages of the process that the
// host just forked from it are shared and each write copies one (core/task/vfork.h).

// Frees the chunks the table made and forgets them: its descriptors are gone, or moved elsewhere.
static void chunks_free(GuestFdTable *table) {
    unsigned end = chunks_end(table);
    for (unsigned c = 1; c < end; ++c) {
        free(table->more[c]);
        table->more[c] = NULL;
    }
    table->chunks_end = 1;
}

int guest_fd_table_copy(const GuestFdTable *table, GuestFdTable *copy) {
    copy->soft_limit = table->soft_limit;
    guest_fd_table_after_fork(copy);
    copy->epolls = table->epolls;
    copy->on_file_destroy = table->on_file_destroy;
    copy->chunks_end = 1;
    unsigned end = chunks_end(table);
    for (unsigned c = 0; c < end; ++c) {
        const GuestFdChunk *chunk = chunk_at(table, c);
        if (!chunk) continue;
        int used = 0;
        for (unsigned word = 0; word < GUEST_FD_CHUNK_WORDS && !used; ++word) used = chunk_word(chunk, word) != 0;
        if (!used) continue;
        GuestFdChunk *into = c ? calloc(1, sizeof(*into)) : &copy->first;
        if (!into) {
            guest_fd_table_close_all(copy);
            return -LINUX_ENOMEM;
        }
        memcpy(into->used, chunk->used, sizeof(into->used));
        for (unsigned word = 0; word < GUEST_FD_CHUNK_WORDS; ++word) {
            for (uint64_t bits = into->used[word]; bits; bits &= bits - 1) {
                unsigned slot = word * 64u + (unsigned)__builtin_ctzll(bits);
                into->entries[slot] = chunk->entries[slot];
                guest_file_retain(into->entries[slot].file);
            }
        }
        if (c) chunk_publish(copy, c, into);
    }
    return 0;
}

void guest_fd_table_forked(GuestFdTable *table) {
    __atomic_store_n(&table->lock, 0, __ATOMIC_RELAXED);
    for (int fd = guest_fd_next(table, 0); fd >= 0; fd = guest_fd_next(table, fd + 1))
        kernel_mutex_init(&entry_of(table, fd)->file->position);
}

void guest_fd_table_close_all(GuestFdTable *table) {
    for (int fd = guest_fd_next(table, 0); fd >= 0; fd = guest_fd_next(table, fd + 1)) guest_fd_close(table, fd);
    chunks_free(table);
}

void guest_fd_table_commit_copy(GuestFdTable *table, GuestFdTable *copy, const uint64_t *replaced) {
    for (int fd = guest_fd_next(table, 0); fd >= 0; fd = guest_fd_next(table, fd + 1))
        if (!guest_fd_file(copy, fd) || (replaced[fd / 64] & (UINT64_C(1) << (fd % 64))))
            guest_fd_close(table, fd);
    for (int fd = guest_fd_next(copy, 0); fd >= 0; fd = guest_fd_next(copy, fd + 1)) {
        GuestFdEntry *entry = entry_of(copy, fd);
        GuestFdEntry next = *entry;
        *entry = (GuestFdEntry){0};
        bitmap_clear(copy, fd);
        if (chunk_ensure(table, fd)) { // the descriptor is lost, as a failed dup2's would be
            guest_file_release(next.file);
            continue;
        }
        table_lock(table);
        GuestFileDescription *before = publish(table, fd, next.file, next.flags);
        table_unlock(table);
        if (before) {
            if (before != next.file) descriptor_closed(table, &before->resource);
            guest_file_release(before);
        }
    }
    memset(copy->first.used, 0, sizeof(copy->first.used));
    chunks_free(copy);
}

void guest_fd_table_restore(GuestFdTable *table, GuestFdTable *saved) {
    guest_fd_table_close_all(table);
    for (unsigned word = 0; word < GUEST_FD_CHUNK_WORDS; ++word) {
        for (uint64_t bits = saved->first.used[word]; bits; bits &= bits - 1) {
            unsigned slot = word * 64u + (unsigned)__builtin_ctzll(bits);
            table->first.entries[slot] = saved->first.entries[slot];
            saved->first.entries[slot] = (GuestFdEntry){0};
        }
    }
    memcpy(table->first.used, saved->first.used, sizeof(table->first.used));
    memset(saved->first.used, 0, sizeof(saved->first.used));
    // The other chunks move whole.
    unsigned end = chunks_end(saved);
    for (unsigned c = 1; c < end; ++c) {
        table->more[c] = saved->more[c];
        saved->more[c] = NULL;
    }
    table->chunks_end = end;
    saved->chunks_end = 1;
    table->soft_limit = saved->soft_limit;
    table->posix_lock_pid = saved->posix_lock_pid;
    table->shared_owner_pid = saved->shared_owner_pid;
    table->epolls = saved->epolls;
    table->on_file_destroy = saved->on_file_destroy;
}

void guest_fd_close_on_exec(GuestFdTable *table) {
    for (int fd = guest_fd_next(table, 0); fd >= 0; fd = guest_fd_next(table, fd + 1))
        if (entry_of(table, fd)->flags & GUEST_FD_CLOEXEC) guest_fd_close(table, fd);
}

void guest_fd_close_on_fork(GuestFdTable *table) {
    for (int fd = guest_fd_next(table, 0); fd >= 0; fd = guest_fd_next(table, fd + 1))
        if (guest_file_guard_flags(guest_fd_file(table, fd))) guest_fd_close(table, fd);
}

int guest_fd_get_flags(const GuestFdTable *table, int fd) {
    if (!in_range(fd)) return -LINUX_EBADF;
    GuestFdTable *locked = (GuestFdTable *)table;
    table_lock(locked);
    int flags = file_at(table, fd) ? (int)entry_of(table, fd)->flags : -LINUX_EBADF;
    table_unlock(locked);
    return flags;
}

int guest_fd_set_flags(GuestFdTable *table, int fd, unsigned flags) {
    if (!in_range(fd)) return -LINUX_EBADF;
    table_lock(table);
    GuestFileDescription *file = file_at(table, fd);
    int error = !file ? -LINUX_EBADF : file->guard_flags && !(flags & GUEST_FD_CLOEXEC) ? -LINUX_EPERM : 0;
    if (!error) entry_of(table, fd)->flags = flags & GUEST_FD_CLOEXEC;
    table_unlock(table);
    return error;
}

int guest_fd_change_guard(GuestFdTable *table, int fd,
                          int has_old, uint64_t old_guard, unsigned old_flags,
                          int has_new, uint64_t new_guard, unsigned new_flags,
                          int has_fdflags, int *fdflags) {
    if (!table || !in_range(fd)) return -LINUX_EBADF;
    if ((has_old && (!old_guard || !old_flags || (old_flags & ~GUEST_FD_GUARD_ALL))) ||
        (!has_old && old_flags) ||
        (has_new && (!new_guard || !new_flags || (new_flags & ~GUEST_FD_GUARD_ALL))) ||
        (!has_new && new_flags))
        return -LINUX_EINVAL;
    table_lock(table);
    GuestFileDescription *file = file_at(table, fd);
    int error = 0;
    if (!file) {
        error = -LINUX_EBADF;
    } else if (!file->guard_flags) {
        if (has_old || !has_new) error = -LINUX_EINVAL;
    } else {
        if (!has_old || file->guard != old_guard || file->guard_flags != old_flags)
            error = -LINUX_EPERM;
    }
    if (!error) {
        if (has_new) {
            file->guard = new_guard;
            file->guard_flags = new_flags;
            entry_of(table, fd)->flags |= GUEST_FD_CLOEXEC;
        } else {
            file->guard = 0;
            file->guard_flags = 0;
        }
        if (has_fdflags && fdflags) {
            if (!has_new) {
                if (*fdflags & 1) entry_of(table, fd)->flags |= GUEST_FD_CLOEXEC;
                else entry_of(table, fd)->flags &= ~GUEST_FD_CLOEXEC;
            }
            *fdflags = (entry_of(table, fd)->flags & GUEST_FD_CLOEXEC) ? 1 : 0;
        }
    }
    table_unlock(table);
    return error;
}

int guest_fd_dup(GuestFdTable *table, int fd, int first, unsigned flags) {
    if (!guest_fd_file(table, fd)) return -LINUX_EBADF;
    if (first < 0) return -LINUX_EINVAL;
    GuestFileDescription *file = guest_fd_acquire(table, fd);
    if (guest_file_guard_flags(file) & GUEST_FD_GUARD_DUP) {
        guest_file_release(file);
        return -LINUX_EPERM;
    }
    return file ? install_free(table, first, file, flags) : -LINUX_EBADF; // closed meanwhile
}

int guest_fd_dup_exact(GuestFdTable *table, int fd, int target, unsigned flags) {
    if (!guest_fd_file(table, fd) || target < 0 || target >= effective_limit(table)) return -LINUX_EBADF;
    if (fd == target || (flags & ~GUEST_FD_CLOEXEC)) return -LINUX_EINVAL;
    GuestFileDescription *file = guest_fd_acquire(table, fd);
    if (guest_file_guard_flags(file) & GUEST_FD_GUARD_DUP) {
        guest_file_release(file);
        return -LINUX_EPERM;
    }
    return file ? install(table, target, file, flags) : -LINUX_EBADF; // closed meanwhile
}

int64_t kernel_seek_data_hole(int64_t size, int64_t offset, int whence) {
    if (whence != KERNEL_SEEK_DATA && whence != KERNEL_SEEK_HOLE) return -LINUX_EINVAL;
    if (offset < 0) return -LINUX_EINVAL;
    if (offset >= size) return -LINUX_ENXIO;
    return whence == KERNEL_SEEK_DATA ? offset : size;
}
