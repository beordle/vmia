#include "host/nommu/map_file.h"
#include "core/fs/imagefs.h"
#include "core/fs/tmpfs.h"
#include "core/host_memory.h"
#include "core/host_sync.h"
#include "core/linux_errno.h"
#include "host/nommu/memory_object.h"

#include <stdlib.h>
#include <string.h>

enum {
    NOMMU_BACKING_LASTING = 1,
    NOMMU_BACKING_OBJECT = 2,
    IMAGE_OBJ_CACHE_MAX = 512,
    IMAGE_OBJ_FILE_MAX = 256u << 20,
    IMAGE_OBJ_IDLE_CAP = 64u << 20,
    IMAGE_OBJ_PARTIAL_MIN = 4u << 20,
};

typedef struct {
    uint64_t dev;
    uint64_t ino;
    uint64_t size;
    WasmObject *object;
    uint8_t is_exec;
} ImageObjEntry;

static KernelMutex image_obj_lock;
static ImageObjEntry image_obj_cache[IMAGE_OBJ_CACHE_MAX];
static size_t image_obj_count;
static uint64_t image_obj_total_bytes;

static void imagefs_evict_idle_nonexec(void) {
    WasmObject *evict[64];
    size_t nevict = 0;
    kernel_mutex_lock(&image_obj_lock);
    if (image_obj_total_bytes > IMAGE_OBJ_IDLE_CAP) {
        size_t kept = 0;
        for (size_t i = 0; i < image_obj_count; ++i) {
            if (!image_obj_cache[i].is_exec && nevict < 64 &&
                wasm_object_is_idle(image_obj_cache[i].object)) {
                image_obj_total_bytes -= image_obj_cache[i].size;
                evict[nevict++] = image_obj_cache[i].object;
            } else {
                image_obj_cache[kept++] = image_obj_cache[i];
            }
        }
        image_obj_count = kept;
    }
    kernel_mutex_unlock(&image_obj_lock);
    for (size_t i = 0; i < nevict; ++i) host_memory_close((int64_t)(uintptr_t)evict[i]);
}

// Lazily materializes an immutable imagefs file into a single shared 64 KiB-aligned WasmObject
// so multiple processes mapping the same .so/.dll/data file share its read-only pages (lasting=1)
// instead of duplicating every page into private per-process chunks.
// The caller holds the object (wasm_object_give): until its mapping keeps the bytes, nothing else says
// that they are used, and another worker may let go of the idle ones meanwhile (imagefs_evict_idle_nonexec).
static WasmObject *imagefs_shared_object(const GuestFdResource *file, uint64_t map_len, int is_exec,
                                         uint64_t *out_size) {
    if (!kernel_imagefs_is_file(file) || !file->ops || !file->ops->stat || !file->ops->pread) return NULL;
    KernelStat status;
    if (file->ops->stat(file->metadata, &status) != 0 || status.size <= 0) return NULL;
    uint64_t file_size = (uint64_t)status.size;
    if (file_size > IMAGE_OBJ_FILE_MAX) return NULL;
    // Avoid eagerly reading an entire huge data/archive/PE file when a caller only maps a small slice
    // (e.g. Wine reading PE headers or Electron reading a small chunk of resources.asar).
    if (!is_exec && file_size > IMAGE_OBJ_PARTIAL_MIN && map_len < file_size / 2) return NULL;

    imagefs_evict_idle_nonexec();

    kernel_mutex_lock(&image_obj_lock);
    for (size_t i = 0; i < image_obj_count; ++i) {
        if (image_obj_cache[i].dev == status.dev && image_obj_cache[i].ino == status.ino &&
            image_obj_cache[i].size == file_size) {
            if (is_exec) image_obj_cache[i].is_exec = 1;
            WasmObject *hit = image_obj_cache[i].object;
            wasm_object_hold(hit);
            kernel_mutex_unlock(&image_obj_lock);
            *out_size = file_size;
            return hit;
        }
    }
    int full = image_obj_count >= IMAGE_OBJ_CACHE_MAX;
    kernel_mutex_unlock(&image_obj_lock);
    if (full) return NULL;

    int64_t handle = 0;
    if (host_memory_create(file_size, &handle) != 0) return NULL;
    WasmObject *obj = wasm_object(handle);
    uint64_t done = 0;
    while (done < file_size) {
        int64_t got = file->ops->pread(file->metadata, obj->bytes + done, (size_t)(file_size - done), (int64_t)done);
        if (got <= 0) break;
        done += (uint64_t)got;
    }
    if (done < file_size) {
        host_memory_close(handle);
        return NULL;
    }

    kernel_mutex_lock(&image_obj_lock);
    for (size_t i = 0; i < image_obj_count; ++i) {
        if (image_obj_cache[i].dev == status.dev && image_obj_cache[i].ino == status.ino &&
            image_obj_cache[i].size == file_size) {
            if (is_exec) image_obj_cache[i].is_exec = 1;
            WasmObject *hit = image_obj_cache[i].object;
            wasm_object_hold(hit);
            kernel_mutex_unlock(&image_obj_lock);
            host_memory_close(handle);
            *out_size = file_size;
            return hit;
        }
    }
    if (image_obj_count < IMAGE_OBJ_CACHE_MAX) {
        image_obj_cache[image_obj_count++] = (ImageObjEntry){
            .dev = status.dev, .ino = status.ino, .size = file_size, .object = obj, .is_exec = (uint8_t)(is_exec != 0),
        };
        image_obj_total_bytes += file_size;
        wasm_object_hold(obj);
        kernel_mutex_unlock(&image_obj_lock);
        *out_size = file_size;
        return obj;
    }
    kernel_mutex_unlock(&image_obj_lock);
    host_memory_close(handle);
    return NULL;
}

int nommu_imagefs_is_lasting(const void *ptr, uint64_t length) {
    if (!ptr) return 0;
    const unsigned char *at = (const unsigned char *)ptr;
    kernel_mutex_lock(&image_obj_lock);
    for (size_t i = 0; i < image_obj_count; ++i) {
        const WasmObject *obj = image_obj_cache[i].object;
        if (obj && obj->bytes && at >= obj->bytes && at <= obj->bytes + image_obj_cache[i].size &&
            length <= (uint64_t)(obj->bytes + image_obj_cache[i].size - at)) {
            kernel_mutex_unlock(&image_obj_lock);
            return 1;
        }
    }
    kernel_mutex_unlock(&image_obj_lock);
    return 0;
}

typedef struct {
    unsigned kind;
    const unsigned char *bytes;
    uint64_t length;
    WasmObject *object;
} NommuBacking;

static int64_t map_memfd_cb(void *context, const uint64_t args[6], const MmSource *source) {
    return mm_map((const MmSpace *)context, args, source);
}

static int64_t map_file_pread(MmFileMap *call, const GuestFdResource *file, const uint64_t args[6],
                              int shared_no_write) {
    enum { LINUX_PROT_EXEC = 4 };
    if (!file->ops || !file->ops->pread || !file->ops->stat) return -LINUX_ENODEV;
    KernelStat status;
    int error = file->ops->stat(file->metadata, &status);
    if (error) return error;
    uint64_t file_size = status.size > 0 ? (uint64_t)status.size : 0;
    // Executable mappings need the whole file's content identity for AOT matching (watch_map).
    int whole = (args[2] & LINUX_PROT_EXEC) && file_size <= (64u << 20);
    uint64_t off = whole ? 0 : args[5];
    uint64_t avail = off < file_size ? file_size - off : 0;
    uint64_t length = whole || args[1] > avail ? avail : args[1];
    unsigned char *copy = malloc(length ? (size_t)length : 1);
    if (!copy) return -LINUX_ENOMEM;
    for (uint64_t done = 0; done < length;) {
        int64_t count = file->ops->pread(file->metadata, copy + done, (size_t)(length - done), (int64_t)(off + done));
        if (count <= 0) {
            length = done;
            break;
        }
        done += (uint64_t)count;
    }
    uint64_t at[6] = {args[0], args[1], args[2], args[3], args[4], whole ? args[5] : 0};
    MmSource source = {.host_file = -1, .contents = copy, .length = length, .shared_no_write = shared_no_write};
    int64_t address = mm_map_backing(call, at, &source);
    free(copy);
    return address;
}

static int64_t map_shared_file(MmFileMap *call, const GuestFdResource *file, const uint64_t args[6]) {
    enum { LINUX_PROT_WRITE = 2 };
    if (kernel_tmpfs_is_memfd(file)) return kernel_tmpfs_object_map(file, args, mm_map_backing, call);
    const void *bytes;
    size_t size;
    if (!kernel_imagefs_contents(file, &bytes, &size)) {
        if (args[2] & LINUX_PROT_WRITE) return -LINUX_EACCES;
        MmSource source = {
            .host_file = -1, .contents = bytes, .length = size, .lasting = 1, .shared_no_write = 1,
        };
        return mm_map_backing(call, args, &source);
    }
    if (file->ops && file->ops->memory_object) {
        int64_t handle;
        uint64_t end = args[5] > UINT64_MAX - args[1] ? UINT64_MAX : args[5] + args[1];
        uint64_t capacity, identity, at[6] = {args[0], args[1], args[2], args[3], args[4], args[5]};
        int error = file->ops->memory_object(file->metadata, end, &at[5], &handle, &capacity, &identity);
        if (error) return error;
        MmSource source = {.host_file = handle, .length = capacity, .object = kernel_object_tmpfs_key(identity)};
        return mm_map_backing(call, at, &source);
    }
    if (args[2] & LINUX_PROT_WRITE) return -LINUX_ENODEV;
    uint64_t shared_size = 0;
    WasmObject *shared_obj = imagefs_shared_object(file, args[1], (args[2] & 4) != 0, &shared_size);
    if (shared_obj) {
        MmSource source = {
            .host_file = -1, .contents = shared_obj->bytes, .length = shared_size, .lasting = 1, .shared_no_write = 1,
        };
        int64_t address = mm_map_backing(call, args, &source);
        wasm_object_give(shared_obj);
        return address;
    }
    return map_file_pread(call, file, args, 1);
}

int64_t nommu_map_open_file(const MmSpace *view, const GuestFdResource *file, const uint64_t args[6],
                            GuestMapping mapping) {
    MmFileMap call = {(void *)view, map_memfd_cb, mapping};
    enum { MAP_TYPE = 0xf, MAP_PRIVATE = 2 };
    if ((args[3] & MAP_TYPE) != MAP_PRIVATE) return map_shared_file(&call, file, args);

    const void *bytes;
    size_t size;
    if (!kernel_imagefs_contents(file, &bytes, &size)) {
        NommuBacking backing = {
            .kind = NOMMU_BACKING_LASTING,
            .bytes = (const unsigned char *)bytes,
            .length = (uint64_t)size,
        };
        MmSource source = {
            .host_file = (int64_t)(uintptr_t)&backing,
            .contents = bytes,
            .length = size,
            .lasting = 1,
        };
        return mm_map_backing(&call, args, &source);
    }

    if (file->ops && file->ops->memory_object) {
        int64_t handle;
        uint64_t end = args[5] > UINT64_MAX - args[1] ? UINT64_MAX : args[5] + args[1];
        uint64_t capacity, identity, at[6] = {args[0], args[1], args[2], args[3], args[4], args[5]};
        if (!file->ops->memory_object(file->metadata, end, &at[5], &handle, &capacity, &identity)) {
            WasmObject *object = wasm_object(handle);
            NommuBacking backing = {
                .kind = NOMMU_BACKING_OBJECT,
                .object = object,
            };
            MmSource source = {
                .host_file = (int64_t)(uintptr_t)&backing,
                .contents = object->bytes,
                .length = object->capacity,
                .lasting = 1,
                .object = kernel_object_tmpfs_key(identity),
            };
            return mm_map_backing(&call, at, &source);
        }
    }

    uint64_t shared_size = 0;
    WasmObject *shared_obj = imagefs_shared_object(file, args[1], (args[2] & 4) != 0, &shared_size);
    if (shared_obj) {
        NommuBacking backing = {
            .kind = NOMMU_BACKING_OBJECT,
            .object = shared_obj,
        };
        MmSource source = {
            .host_file = (int64_t)(uintptr_t)&backing,
            .contents = shared_obj->bytes,
            .length = shared_size,
            .lasting = 1,
        };
        int64_t address = mm_map_backing(&call, args, &source);
        wasm_object_give(shared_obj);
        return address;
    }

    return map_file_pread(&call, file, args, 0);
}

int nommu_file_keep(int64_t host_file, int64_t *handle, uint64_t identity[2]) {
    if (host_file <= 0) return -LINUX_EINVAL;
    const NommuBacking *src = (const NommuBacking *)(uintptr_t)host_file;
    NommuBacking *copy = malloc(sizeof(*copy));
    if (!copy) return -LINUX_ENOMEM;
    *copy = *src;
    if (copy->kind == NOMMU_BACKING_OBJECT && copy->object) {
        wasm_object_hold(copy->object);
        identity[0] = NOMMU_BACKING_OBJECT;
        identity[1] = (uint64_t)(uintptr_t)copy->object;
    } else if (copy->kind == NOMMU_BACKING_LASTING) {
        identity[0] = NOMMU_BACKING_LASTING;
        identity[1] = (uint64_t)(uintptr_t)copy->bytes;
    } else {
        free(copy);
        return -LINUX_EINVAL;
    }
    *handle = (int64_t)(uintptr_t)copy;
    return 0;
}

void nommu_file_drop(int64_t handle) {
    if (handle <= 0) return;
    NommuBacking *backing = (NommuBacking *)(uintptr_t)handle;
    if (backing->kind == NOMMU_BACKING_OBJECT && backing->object)
        wasm_object_give(backing->object);
    free(backing);
}

static int backing_view(const NommuBacking *backing, const unsigned char **bytes, uint64_t *total, int *lasting) {
    if (!backing) return 0;
    if (backing->kind == NOMMU_BACKING_LASTING) {
        *bytes = backing->bytes;
        *total = backing->length;
        *lasting = 1;
        return 1;
    }
    if (backing->kind == NOMMU_BACKING_OBJECT && backing->object) {
        *bytes = backing->object->bytes;
        *total = backing->object->capacity;
        *lasting = 1;
        return 1;
    }
    return 0;
}

int nommu_file_source(int64_t handle, MmSource *out) {
    if (handle <= 0) return -LINUX_ENODEV;
    const NommuBacking *backing = (const NommuBacking *)(uintptr_t)handle;
    const unsigned char *bytes = NULL;
    uint64_t total = 0;
    int lasting = 0;
    if (!backing_view(backing, &bytes, &total, &lasting) || !bytes) return -LINUX_ENODEV;
    *out = (MmSource){.host_file = handle, .contents = bytes, .length = total, .lasting = lasting};
    return 0;
}

int nommu_file_unwritten(const MmSpace *space, uint64_t start, uint64_t size, unsigned char *map) {
    (void)space, (void)start;
    memset(map, 0, (size_t)(size / space->memory->page_size));
    return 0;
}

int nommu_advise_discard(const MmSpace *view, uint64_t start, uint64_t size, unsigned kind,
                         NommuZeroFn zero_fn, NommuFillFn fill_fn) {
    int error = zero_fn(view, start, size);
    if (error || kind != MM_DISCARD_FILE) return error;
    size_t index;
    if (!mm_find_region(view->memory, start, &index)) return 0;
    const GuestRegion *region = guest_region_at(view->memory, index);
    if (!region->file || region->file->drop != nommu_file_drop) return 0;
    const NommuBacking *backing = (const NommuBacking *)(uintptr_t)region->file->handle;
    const unsigned char *bytes = NULL;
    uint64_t total = 0;
    int lasting = 0;
    if (backing_view(backing, &bytes, &total, &lasting) && bytes && region->file_offset + (start - region->start.value) < total) {
        uint64_t file_offset = region->file_offset + (start - region->start.value);
        uint64_t length = total - file_offset < size ? total - file_offset : size;
        return fill_fn(view, start, length, bytes + file_offset, lasting);
    }
    return 0;
}
