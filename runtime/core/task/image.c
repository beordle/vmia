#include "core/task/image.h"
#include "core/linux_errno.h"
#include "core/fd/sys_file.h"
#include "core/fs/imagefs.h"
#include "core/host_memory.h"
#include "core/instance/instance.h"
#include "core/instance/object.h"
#include "core/mm/mm.h"
#include "core/task/vdso.h"

#include <string.h>

int kernel_image_span(const ElfImage *plan, uint64_t page_size, uint64_t *low, uint64_t *high) {
    uint64_t mask = page_size - 1;
    if (!plan->region_count) return -LINUX_ENOEXEC;
    *low = *high = plan->regions[0].start.value & ~mask;
    for (size_t i = 0; i < plan->region_count; ++i) {
        uint64_t start = plan->regions[i].start.value & ~mask;
        uint64_t end = plan->regions[i].start.value + plan->regions[i].size;
        if (start < *high || end < start || end > UINT64_MAX - mask) return -LINUX_ENOEXEC;
        *high = (end + mask) & ~mask;
    }
    return 0;
}

// Where copy_segments puts each segment's bytes: `at` bytes from the image's first page.
typedef struct {
    void (*put)(void *sink, uint64_t at, const void *bytes, size_t size);
    void *sink;
} ImageSink;

// The segments of `plan` laid out from `to`, which is the image's first page (`low`) and zeroed: as
// Linux maps them, each from the start of the file page its first byte is on, so that the bytes
// before it on that page are the file's too (the ELF header and program headers, before the first).

static void copy_segments(ImageSink to, const KernelImageFile *file, const ElfImage *plan, uint64_t low,
                          uint64_t page_size) {
    uint64_t mask = page_size - 1;
    for (size_t i = 0; i < plan->region_count; ++i) {
        uint64_t address = plan->regions[i].start.value, offset = plan->file_segments[i].offset;
        uint64_t size = plan->file_segments[i].size, lead = address & mask;
        if (size && (offset & mask) == lead) {
            address -= lead;
            offset -= lead;
            size += lead;
        }
        to.put(to.sink, address - low, file->bytes->data + offset, (size_t)size);
    }
}

static void put_host(void *sink, uint64_t at, const void *bytes, size_t size) {
    memcpy((unsigned char *)sink + at, bytes, size);
}

typedef struct {
    const GuestMemory *memory;
    uint64_t base;
} GuestSink;

static void put_guest(void *sink, uint64_t at, const void *bytes, size_t size) {
    const GuestSink *guest = sink;
    guest_memory_write(guest->memory, guest->base + at, bytes, size);
}

// ---- The instance's table ------------------------------------------------------------------------

static int same_file(const KernelStat *a, const KernelStat *b) {
    return a->dev == b->dev && a->ino == b->ino && a->size == b->size && a->mtime.sec == b->mtime.sec &&
           a->mtime.nsec == b->mtime.nsec && a->ctime.sec == b->ctime.sec && a->ctime.nsec == b->ctime.nsec;
}

static KernelImageKey key_of(const KernelStat *status, uint64_t page_size, uint64_t span) {
    return (KernelImageKey){.dev = status->dev, .ino = status->ino, .size = (uint64_t)status->size,
                            .mtime_sec = status->mtime.sec, .mtime_nsec = status->mtime.nsec,
                            .ctime_sec = status->ctime.sec, .ctime_nsec = status->ctime.nsec,
                            .page_size = page_size, .span = span};
}

static int same_key(const KernelImageKey *a, const KernelImageKey *b) {
    return a->dev == b->dev && a->ino == b->ino && a->size == b->size && a->mtime_sec == b->mtime_sec &&
           a->mtime_nsec == b->mtime_nsec && a->ctime_sec == b->ctime_sec && a->ctime_nsec == b->ctime_nsec &&
           a->page_size == b->page_size && a->span == b->span;
}

int kernel_image_key_equal(const KernelImageKey *a, const KernelImageKey *b) { return same_key(a, b); }

static int64_t nanoseconds(KernelTimespec time) { return time.sec * 1000000000 + time.nsec; }

// How coarse `file`'s change times are (KernelFileOps.time_granularity), in nanoseconds; negative
// where the file system does not say.
static int64_t granularity(const GuestFileDescription *file) {
    const GuestFdResource *resource = guest_file_resource(file);
    return resource && resource->ops && resource->ops->time_granularity
               ? resource->ops->time_granularity(resource->metadata) : -1;
}

// Every change to the file was more than one tick of its clock (`tick`) before `read` (when its
// bytes began to be read, on the host's wall clock, which file times are of): a write at or after
// `read` then has a later ctime, however its clock rounds, so the identity tells this version from
// every other. A file that never changes (tick 0) is settled.
int kernel_file_settled(const KernelStat *status, int64_t read, int64_t tick) {
    if (tick < 0) tick = KERNEL_IMAGE_UNKNOWN_GRANULARITY_NS;
    if (!tick) return 1;
    if (status->ctime.sec > INT64_MAX / 1000000000 - 1 || status->mtime.sec > INT64_MAX / 1000000000 - 1)
        return 0;
    int64_t limit = read - tick;
    return nanoseconds(status->ctime) < limit && nanoseconds(status->mtime) < limit;
}

int kernel_image_file_key(const GuestFileDescription *file, const KernelFileBytes *bytes,
                          uint64_t page_size, uint64_t span, KernelImageKey *out) {
    if (!file || !bytes || !out) return 0;
    KernelStat status;
    if (kernel_file_stat(file, &status) || !same_file(&status, &bytes->status) ||
        !kernel_file_settled(&status, bytes->read_ns, granularity(file)))
        return 0;
    *out = key_of(&status, page_size, span);
    return 1;
}

static KernelObjectKey object_key(const KernelImageTable *table, const KernelImageSlot *slot) {
    return (KernelObjectKey){.kind = KERNEL_OBJECT_IMAGE,
                             .key = {(uint64_t)(slot - table->slots), slot->generation}};
}

static void lock(Instance *instance) { kernel_ptable_lock_word(instance->processes, &instance->images->lock); }
static void unlock(Instance *instance) { kernel_ptable_unlock_word(&instance->images->lock); }

void kernel_image_table_lock(Instance *instance) { lock(instance); }
void kernel_image_table_unlock(Instance *instance) { unlock(instance); }

static KernelImageSlot *find(KernelImageTable *table, const KernelImageKey *key) {
    for (size_t i = 0; i < KERNEL_IMAGES; ++i)
        if (table->slots[i].used && same_key(&table->slots[i].key, key)) return &table->slots[i];
    return NULL;
}

// Whether no process maps the image in `slot`. Under the lock, which every new hold of an image
// is taken under (but a fork's, of an image its parent holds): an idle image stays idle.
static int idle(Instance *instance, const KernelImageSlot *slot) {
    KernelObjectKey key = object_key(instance->images, slot);
    return !kernel_object_valid(kernel_object_lookup(instance->objects, &key));
}

// The idle slot mapped longest ago, or NULL.
static KernelImageSlot *oldest_idle(Instance *instance, uint64_t *idle_bytes) {
    KernelImageTable *table = instance->images;
    KernelImageSlot *oldest = NULL;
    *idle_bytes = 0;
    for (size_t i = 0; i < KERNEL_IMAGES; ++i) {
        KernelImageSlot *slot = &table->slots[i];
        if (!slot->used || !idle(instance, slot)) continue;
        if (!slot->direct) *idle_bytes += slot->key.span;
        if (!oldest || slot->last_use < oldest->last_use) oldest = slot;
    }
    return oldest;
}

// Frees `slot`, whose broker hold goes into `released` (the caller gives it back once unlocked).
static void evict(KernelImageSlot *slot, int64_t *released, size_t *count) {
    if (!slot->direct) released[(*count)++] = slot->handle;
    slot->used = 0;
    slot->handle = 0;
}

// The image of `key`, with a hold of its object (*object) and its broker hold (*hold). 0, or
// -LINUX_ENOENT when the table has none.
static int lookup(Instance *instance, const KernelImageKey *key, KernelObjectId *object, int64_t *hold) {
    KernelImageTable *table = instance->images;
    lock(instance);
    KernelImageSlot *slot = find(table, key);
    int error = slot && !slot->direct ? 0 : -LINUX_ENOENT; // a direct one holds no bytes to map
    if (!error) {
        KernelObjectKey object_name = object_key(table, slot);
        error = kernel_object_get(instance->objects, &object_name, object);
        if (!error) {
            slot->last_use = ++table->clock;
            *hold = slot->handle;
        }
    }
    unlock(instance);
    return error;
}

// Puts the image the broker holds as `hold` in the table under `key`, with a hold of its object
// (*object; none when the object table is full: the image is published all the same). Images no
// process maps make room. 0, or -LINUX_EEXIST when another process published it first, or
// -LINUX_ENOSPC when every slot's image is mapped.
static int publish(Instance *instance, const KernelImageKey *key, int persistent, int direct, int64_t hold,
                   KernelObjectId *object) {
    KernelImageTable *table = instance->images;
    int64_t released[KERNEL_IMAGES];
    size_t released_count = 0;
    int error = 0;
    lock(instance);
    KernelImageSlot *slot = NULL;
    if (find(table, key)) error = -LINUX_EEXIST;
    for (size_t i = 0; !error && !slot && i < KERNEL_IMAGES; ++i)
        if (!table->slots[i].used) slot = &table->slots[i];
    // The images no process maps stay for later processes, up to KERNEL_IMAGE_IDLE_BYTES.
    for (;;) {
        uint64_t idle_bytes;
        KernelImageSlot *oldest = error ? NULL : oldest_idle(instance, &idle_bytes);
        if (!oldest || (slot && idle_bytes <= KERNEL_IMAGE_IDLE_BYTES)) break;
        evict(oldest, released, &released_count);
        if (!slot) slot = oldest;
    }
    if (!error && !slot) error = -LINUX_ENOSPC;
    if (!error) {
        *slot = (KernelImageSlot){.used = 1, .generation = slot->generation + 1, .handle = hold,
                                  .last_use = ++table->clock, .persistent = (uint32_t)persistent,
                                  .direct = (uint32_t)direct, .key = *key};
        KernelObjectKey object_name = object_key(table, slot);
        if (kernel_object_get(instance->objects, &object_name, object)) *object = (KernelObjectId){0};
    }
    unlock(instance);
    for (size_t i = 0; i < released_count; ++i) instance->release_handle(instance, released[i]);
    return error;
}

// A new host memory object holding `plan`'s image (*handle). 0 or a negative Linux errno.
static int build(const KernelImageFile *file, const ElfImage *plan, uint64_t low, uint64_t span, uint64_t page_size,
                 int64_t *handle) {
    int error = host_memory_create(span, handle);
    if (error) return error;
    unsigned char *view = host_memory_map(*handle, span);
    if (!view) error = -LINUX_ENOMEM;
    if (!error) error = host_memory_grow(*handle, view, 0, span);
    if (!error) copy_segments((ImageSink){put_host, view}, file, plan, low, page_size);
    if (view) host_memory_unmap(view, span);
    if (error) host_memory_close(*handle);
    return error;
}

int kernel_image_acquire(GuestMemory *memory, Instance *instance, const KernelImageFile *file, const ElfImage *plan,
                         int64_t *handle, KernelObjectId *object) {
    *object = (KernelObjectId){0};
    if (!instance || !instance->images || !instance->objects || memory->objects != instance->objects ||
        !instance->hold_handle || !instance->fetch_handle || !instance->release_handle || !file->file)
        return -LINUX_ENOTSUP;
    uint64_t low, high;
    int error = kernel_image_span(plan, memory->page_size, &low, &high);
    if (error) return error;
    uint64_t span = high - low;
    KernelStat status;
    // The file must be what was planned.
    if ((error = kernel_file_stat(file->file, &status))) return error;
    if (!same_file(&status, &file->bytes->status)) return -LINUX_ESTALE;
    KernelImageKey key = key_of(&status, memory->page_size, span);
    int64_t hold;
    if (!lookup(instance, &key, object, &hold)) {
        if (!(error = instance->fetch_handle(instance, hold, 0, handle))) return 0;
        kernel_objects_unlisted(memory, *object);
        *object = (KernelObjectId){0};
        return error;
    }
    // None yet: this process copies it, and publishes the copy when it is the file's.
    if ((error = build(file, plan, low, span, memory->page_size, handle))) return error;
    if (kernel_file_stat(file->file, &status) || !same_file(&status, &file->bytes->status) ||
        !kernel_file_settled(&status, file->bytes->read_ns, granularity(file->file)) ||
        instance->hold_handle(instance, *handle, &hold))
        return 0;
    const GuestFdResource *resource = guest_file_resource(file->file);
    const GuestFdResource *host = resource ? guest_resource_host_file(resource) : NULL;
    int persistent = host && host->ops && host->ops->host_identity && host == resource; // the stat is the host file's
    if (publish(instance, &key, persistent, 0, hold, object)) instance->release_handle(instance, hold);
    return 0;
}

int kernel_image_identity(Instance *instance, uint64_t slot, uint64_t generation, KernelImageKey *key,
                          int *persistent) {
    if (!instance || !instance->images || slot >= KERNEL_IMAGES) return -LINUX_ENOENT;
    lock(instance);
    const KernelImageSlot *found = &instance->images->slots[slot];
    int error = found->used && found->generation == generation ? 0 : -LINUX_ENOENT;
    if (!error) {
        *key = found->key;
        *persistent = (int)found->persistent;
    }
    unlock(instance);
    return error;
}

// ---- The direct way: the loader maps the file's own pages ---------------------------------------------
//
// Where the file's bytes are a host file's (KernelFileOps.backing: a host file, or an image file
// system's pack from the file's data) and the host maps a private mapping of a file at any page
// (MmHost.file_granule), each segment is that file's pages, mapped where
// the image puts them, as Linux's loader maps an ELF file: nothing is copied, a page is read when the
// guest first touches it, the pages the guest never writes stay the host's page cache, which every
// process and every instance of the program shares and the host may drop and read again. A segment
// whose memory goes on past its bytes (bss) has the rest of its last file page zeroed, which makes
// that page the process's own; the pages after it stay the zeroed memory the caller placed. The
// regions name the image all the same (KernelImageSlot.direct: a slot without bytes), so that what
// knows code by its image (the engine's shared translations, refactor/27) knows it so here too.
// A host that maps files only in coarser granules (Windows) maps one view of the whole file instead,
// where the file starts on a granule with room after it, as runtime/tools/pack_rootfs.py packs large
// ELF files (map_view). refactor/26-shared-images.md, section 8.

// The image's name in the instance for a process that maps its file itself: a hold of its object
// (*object). 0, or a negative Linux errno (no name: the regions then name nothing).
static int name_direct(Instance *instance, const KernelImageKey *key, int persistent, KernelObjectId *object) {
    for (int tries = 0; tries < 2; ++tries) {
        lock(instance);
        KernelImageSlot *slot = find(instance->images, key);
        int error = -LINUX_ENOENT;
        if (slot) {
            KernelObjectKey name = object_key(instance->images, slot);
            if (!(error = kernel_object_get(instance->objects, &name, object))) slot->last_use = ++instance->images->clock;
        }
        unlock(instance);
        if (slot) return error;
        error = publish(instance, key, persistent, 1, -1, object);
        if (error != -LINUX_EEXIST) return error;
    }
    return -LINUX_EEXIST;
}

void kernel_image_segment(const ElfImage *plan, size_t i, uint64_t page, KernelImageSegment *segment) {
    uint64_t mask = page - 1, address = plan->regions[i].start.value;
    *segment = (KernelImageSegment){.address = address, .offset = plan->file_segments[i].offset,
                                    .bytes = plan->file_segments[i].size, .end = address + plan->regions[i].size};
    uint64_t lead = address & mask;
    if (segment->bytes && (segment->offset & mask) == lead) {
        segment->address -= lead;
        segment->offset -= lead;
        segment->bytes += lead;
    }
}

// Page by page (a host that maps files at any page): each segment the file's pages where the image
// puts it, the bss's first part on its last file page zeroed. Records the regions.
static int map_segments(const MmSpace *space, const ElfImage *plan, const MmSource *source, uint64_t at,
                        uint64_t base, uint64_t low, unsigned permissions, KernelObjectId object) {
    GuestMemory *memory = space->memory;
    uint64_t page = memory->page_size, mask = page - 1;
    int error = 0;
    for (size_t i = 0; i < plan->region_count && !error; ++i) {
        KernelImageSegment segment;
        kernel_image_segment(plan, i, page, &segment);
        if (!segment.bytes) continue;
        uint64_t start = base + (segment.address - low), size = (segment.bytes + mask) & ~mask;
        error = space->host->map(space, start, size, mm_host_access(permissions), MM_REPLACE, source,
                                 at + segment.offset);
        // The process holds the object once; every region of the image names it, and the file.
        if (!error)
            error = mm_record_map_file(space, start, size, permissions, object, start - base, source, at + segment.offset);
        uint64_t end = segment.address + segment.bytes;
        if (!error && segment.end > end && (end & mask))
            guest_memory_fill(memory, base + (end - low), 0, (size_t)(page - (end & mask)));
    }
    return error;
}

// One view of the whole file from the image's start (a host that maps files only in granules
// coarser than a page, Windows: MmHost.file_granule), as far as a segment lies in the file where it
// lies in the image (the code and the read-only data, as linkers lay them out); the segments that do
// not (most often the writable data, a page further in memory than in the file) are copied into
// place, and what the view shows of other bytes where the image has its bss, or past the file's end,
// is zeroed. The view ends on the granule after the last segment in place, or with the image; the
// memory the caller placed holds the rest. Records the view's region.
static int map_view(const MmSpace *space, const KernelImageFile *file, const ElfImage *plan, const MmSource *source,
                    uint64_t at, uint64_t base, uint64_t low, uint64_t span, unsigned permissions,
                    KernelObjectId object) {
    GuestMemory *memory = space->memory;
    uint64_t page = memory->page_size, mask = page - 1, granule = space->host->file_granule;
    uint64_t view = 0, length = file->bytes->size;
    // The view maps the file's byte f at base + f (the image's first page is the file's first).
    for (size_t i = 0; i < plan->region_count; ++i) {
        KernelImageSegment segment;
        kernel_image_segment(plan, i, page, &segment);
        if (segment.bytes && segment.address - low == segment.offset)
            view = (segment.offset + segment.bytes + granule - 1) / granule * granule;
    }
    if (view > span) view = span;
    if (!view || at % granule || base % granule || at + view > source->length) return -LINUX_ENOTSUP;
    int error = space->host->map(space, base, view, mm_host_access(permissions), MM_REPLACE, source, at);
    if (!error) error = kernel_object_valid(object) ? mm_record_map_object(memory, base, view, permissions, object, 0)
                                                    : mm_record_map(memory, base, view, permissions);
    for (size_t i = 0; i < plan->region_count && !error; ++i) {
        KernelImageSegment segment;
        kernel_image_segment(plan, i, page, &segment);
        uint64_t offset = segment.offset, bytes = segment.bytes;
        if (!bytes) continue;
        uint64_t start = segment.address - low, own = offset < length ? length - offset : 0;
        if (own > bytes) own = bytes;
        int in_place = start == offset;
        if (!in_place) guest_memory_write(memory, base + start, file->bytes->data + offset, (size_t)own);
        // What the image holds past the segment's bytes, on their last page and through the bss: zero,
        // where the view shows other bytes there (the next file's in a pack, or a segment copied out
        // of place). A segment in place keeps the rest of its last page as Linux maps it: the file's.
        uint64_t end = start + own, page_end = (start + bytes + mask) & ~mask, zero_to = segment.end - low;
        // With a bss, or out of place, or past the file's end: through the last page at least, as
        // Linux's loader zeroes it (padzero) and as map_segments does.
        if (!in_place || own < bytes || zero_to > start + bytes) zero_to = zero_to > page_end ? zero_to : page_end;
        if (zero_to > view) zero_to = view;
        if (end < zero_to) guest_memory_fill(memory, base + end, 0, (size_t)(zero_to - end));
    }
    return error;
}

// The image of `plan` mapped from its file's bytes in place, where the file is an image's (they last:
// kernel_imagefs_contents) and the host reads such bytes in place (MmHost.reads_in_place): a page the
// process never writes stays the file's, one copy for every process that runs it. Over the memory the
// caller placed, as fill_direct; -LINUX_ENOTSUP when not taken.
static int fill_in_place(const MmSpace *space, const KernelImageFile *file, const ElfImage *plan, uint64_t base,
                         uint64_t low, uint64_t span, unsigned permissions) {
    GuestMemory *memory = space->memory;
    uint64_t page = memory->page_size, mask = page - 1;
    const GuestFdResource *resource = file->file ? guest_file_resource(file->file) : NULL;
    const void *bytes;
    size_t size;
    if (!space->host->reads_in_place || !space->host->file_granule || page % space->host->file_granule ||
        !resource || kernel_imagefs_contents(resource, &bytes, &size) || size != file->bytes->size)
        return -LINUX_ENOTSUP;
    for (size_t i = 0; i < plan->region_count; ++i) // each segment's bytes at its address's place on a page
        if (plan->file_segments[i].size && (plan->file_segments[i].offset & mask) != (plan->regions[i].start.value & mask))
            return -LINUX_ENOTSUP;
    MmSource source = {.host_file = -1, .contents = bytes, .length = size, .lasting = 1};
    int error = map_segments(space, plan, &source, 0, base, low, permissions, (KernelObjectId){0});
    if (!error) return 0;
    // Back to the memory the caller placed, for the copy.
    int placed = !space->host->map(space, base, span, mm_host_access(permissions), MM_REPLACE, NULL, 0) &&
                 !mm_record_map(memory, base, span, permissions);
    return placed ? -LINUX_ENOTSUP : error;
}

int kernel_image_direct(GuestMemory *memory, Instance *instance, const KernelImageFile *file, const ElfImage *plan,
                        uint64_t granule, KernelImageDirect *direct) {
    uint64_t page = memory->page_size, mask = page - 1, low, high;
    const GuestFdResource *resource = file->file ? guest_file_resource(file->file) : NULL;
    const GuestFdResource *host = resource ? guest_resource_host_file(resource) : NULL;
    KernelImageDirect found = {0};
    *direct = (KernelImageDirect){.host_file = -1};
    if (!granule || !host || !host->ops || !host->ops->backing || kernel_image_span(plan, page, &low, &high) ||
        host->ops->backing(host->metadata, &found.host_file, &found.at, &found.size) ||
        found.at % (granule < page ? page : granule))
        return -LINUX_ENOTSUP;
    // Each segment's bytes start where its address does on a page, as every linker lays them out.
    for (size_t i = 0; i < plan->region_count; ++i)
        if (plan->file_segments[i].size && (plan->file_segments[i].offset & mask) != (plan->regions[i].start.value & mask))
            return -LINUX_ENOTSUP;
    // The file must be what was planned; and named in the instance when its identity stays its bytes'.
    KernelStat status;
    if (kernel_file_stat(file->file, &status) || !same_file(&status, &file->bytes->status)) return -LINUX_ENOTSUP;
    KernelImageKey key = key_of(&status, page, high - low);
    // The stat names the file in every instance when it is the host file's own (KernelFileOps.host_identity).
    int persistent = host->ops->host_identity && host == resource;
    if (!(instance && instance->images && instance->objects && memory->objects == instance->objects &&
          kernel_file_settled(&status, file->bytes->read_ns, granularity(file->file)) &&
          !name_direct(instance, &key, persistent, &found.object)))
        found.object = (KernelObjectId){0};
    *direct = found;
    return 0;
}

// The image of `plan` mapped from its file's own pages from `base` (its first page, `low` in the
// file's addresses), over the memory the caller placed: 0, or a negative Linux errno, with the range
// as the caller made it again (zeroed, read and write) when the error is -LINUX_ENOTSUP, the
// direct way not taken.
static int fill_direct(const MmSpace *space, Instance *instance, const KernelImageFile *file, const ElfImage *plan,
                       uint64_t base, uint64_t low, uint64_t span, unsigned permissions) {
    GuestMemory *memory = space->memory;
    uint64_t page = memory->page_size, granule = space->host->file_granule;
    KernelImageDirect direct;
    if (kernel_image_direct(memory, instance, file, plan, granule, &direct)) return -LINUX_ENOTSUP;
    MmSource source = {.host_file = direct.host_file, .length = direct.size, .writable = 1};
    int error = page % granule ? map_view(space, file, plan, &source, direct.at, base, low, span, permissions,
                                          direct.object)
                               : map_segments(space, plan, &source, direct.at, base, low, permissions, direct.object);
    // On an error, back to the memory the caller placed, for the copy.
    int placed = error && !space->host->map(space, base, span, mm_host_access(permissions), MM_REPLACE, NULL, 0) &&
                 !mm_record_map(memory, base, span, permissions);
    if (error && kernel_object_valid(direct.object)) kernel_objects_unlisted(memory, direct.object); // no region names it now
    return !error ? 0 : placed ? -LINUX_ENOTSUP : error;
}

int kernel_image_fill(const MmSpace *space, Instance *instance, const KernelImageFile *file, const ElfImage *plan,
                      uint64_t base) {
    GuestMemory *memory = space->memory;
    uint64_t low, high;
    int error = kernel_image_span(plan, memory->page_size, &low, &high);
    if (error) return error;
    uint64_t span = high - low;
    size_t index;
    if (!mm_find_region(memory, base, &index)) return -LINUX_EINVAL;
    unsigned permissions = guest_region_at(memory, index)->permissions;
    if ((error = fill_direct(space, instance, file, plan, base, low, span, permissions)) != -LINUX_ENOTSUP) return error;
    if ((error = fill_in_place(space, file, plan, base, low, span, permissions)) != -LINUX_ENOTSUP) return error;
    int64_t handle = -1;
    KernelObjectId object;
    if (!kernel_image_acquire(memory, instance, file, plan, &handle, &object)) {
        MmSource source = {.host_file = handle, .length = span, .writable = 1};
        int mapped = !space->host->map(space, base, span, mm_host_access(permissions), MM_REPLACE, &source, 0);
        // The region names the copy's memory object as a file (MmFile) where the host keeps one.
        if (mapped) error = mm_record_map_file(space, base, span, permissions, object, 0, &source, 0);
        host_memory_close(handle);
        if (mapped && !error) return 0;
        kernel_objects_unlisted(memory, object); // a hold no region names goes
        if (mapped) return error;
        // A host that maps no private view of a host handle (or not this one): the copy as before,
        // into memory as the caller made it, which a failed map may have taken.
        if ((error = space->host->map(space, base, span, mm_host_access(permissions), MM_REPLACE, NULL, 0)))
            return error;
    }
    kernel_image_copy(memory, base, file, plan);
    return 0;
}

void kernel_image_copy(const GuestMemory *memory, uint64_t base, const KernelImageFile *file, const ElfImage *plan) {
    GuestSink sink = {memory, base};
    uint64_t page_size = memory->page_size;
    copy_segments((ImageSink){put_guest, &sink}, file, plan, plan->regions[0].start.value & ~(page_size - 1), page_size);
}

int kernel_image_mappings(GuestMemory *memory, const KernelImageFile *file, const ElfImage *plan, uint64_t bias) {
    if (!file || !file->bytes || !plan->file_segments) return 0;
    const KernelStat *st = &file->bytes->status;
    GuestMapping mapping = {.file = file->file, .dev = st->dev, .ino = st->ino};
    if (!mapping.ino && file->file) mapping = mm_file_mapping(file->file, 0);
    if (!mapping.ino && !mapping.file) return 0;
    uint64_t page = memory->page_size, mask = page - 1;
    for (size_t i = 0; i < plan->region_count; ++i) {
        KernelImageSegment segment;
        kernel_image_segment(plan, i, page, &segment);
        if (!segment.bytes || (segment.address & mask) || (segment.offset & mask)) continue;
        mapping.offset = segment.offset;
        int error = mm_record_mapping(memory, bias + segment.address, (segment.bytes + mask) & ~mask, mapping);
        if (error) return error;
    }
    return 0;
}

static uint64_t linux_protection(unsigned permissions) {
    return (permissions & GUEST_READ ? 1 : 0) | (permissions & GUEST_WRITE ? 2 : 0) | (permissions & GUEST_EXEC ? 4 : 0);
}

int64_t kernel_image_load(const MmSpace *space, Instance *instance, const KernelImageFile *file, ElfImage *plan,
                          uint64_t hint, int exact) {
    uint64_t mask = space->memory->page_size - 1, low, high;
    int error = kernel_image_span(plan, space->memory->page_size, &low, &high);
    if (error) return error;
    int64_t base = mm_place(space, plan->fixed ? low : hint, high - low, GUEST_READ | GUEST_WRITE, plan->fixed || exact);
    if (base < 0) return base;
    if ((error = kernel_image_fill(space, instance, file, plan, (uint64_t)base))) goto failure;
    uint64_t bias = (uint64_t)base - low, previous_end = (uint64_t)base;
    if ((error = kernel_image_mappings(space->memory, file, plan, bias))) goto failure;
    for (size_t i = 0; i < plan->region_count; ++i) {
        uint64_t start = (plan->regions[i].start.value & ~mask) + bias;
        if (start > previous_end && (error = mm_unmap(space, previous_end, start - previous_end))) goto failure;
        previous_end = ((plan->regions[i].start.value + plan->regions[i].size + mask) & ~mask) + bias;
    }
    for (size_t i = 0; i < plan->region_count; ++i) {
        uint64_t start = (plan->regions[i].start.value & ~mask) + bias;
        uint64_t end = ((plan->regions[i].start.value + plan->regions[i].size + mask) & ~mask) + bias;
        if ((error = mm_protect(space, start, end - start, linux_protection(plan->regions[i].permissions))))
            goto failure;
    }
    plan->entry.value += bias;
    plan->phdr.value += bias;
    return (int64_t)bias;
failure:
    mm_unmap(space, (uint64_t)base, high - low);
    return error;
}

MmSpace kernel_image_space(MmSpace view, GuestMachine machine) {
    if (machine == GUEST_AARCH32) view.high = GUEST_AARCH32_VECTORS_BASE + view.memory->page_size;
    return view;
}

int kernel_image_map_vectors(MmSpace view) {
    const uint64_t page = view.memory->page_size;
    MmSpace space = kernel_image_space(view, GUEST_AARCH32);
    int64_t address = mm_place(&space, GUEST_AARCH32_VECTORS_BASE, page, GUEST_READ | GUEST_WRITE, 1);
    if (address < 0) return (int)address;
    unsigned char contents[4096];
    if (page != sizeof(contents) || guest_aarch32_vectors_build(contents, sizeof(contents)) ||
        guest_copy_out(view.memory, GUEST_AARCH32_VECTORS_BASE, contents, sizeof(contents)))
        return -LINUX_ENOMEM;
    return mm_protect(&space, GUEST_AARCH32_VECTORS_BASE, page, 1 | 4); // PROT_READ | PROT_EXEC
}
