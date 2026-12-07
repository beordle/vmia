#include "core/task/darwin_surface.h"
#include "core/errno_map.h"
#include "core/host_memory.h"
#include "core/instance/instance.h"
#include "core/mm/mm.h"
#include "core/task/task.h"

#include <stdlib.h>
#include <string.h>

typedef struct DarwinSurface {
    struct DarwinSurface *next;
    KernelObjectId object;
    uint64_t mapping, length;
    uint32_t connection, read_locks, write_locks;
    DarwinSurfaceLayout layout;
    uint32_t users, pending_unmaps;
} DarwinSurface;

enum { SEED_OFFSET = 12, SURFACE_STATE_OFFSET = 128 };

static int64_t unmap_surface_range(KernelTask *task, const GuestHost *host, uint64_t address, uint64_t size) {
    GuestSyscall unmap = {.number = 215, .args = {address, size}};
    return linux_aarch64_syscall(task, host, &unmap).value;
}

static DarwinSurface *find_surface(const DarwinAbiState *state, uint32_t connection, uint32_t id) {
    for (DarwinSurface *surface = state->surfaces; surface; surface = surface->next)
        if (surface->connection == connection && surface->object.index == id) return surface;
    return NULL;
}

KernelObjectId kernel_darwin_surface_find(const DarwinAbiState *state, uint32_t connection, uint32_t id) {
    const DarwinSurface *surface = find_surface(state, connection, id);
    return surface && surface->users ? surface->object : (KernelObjectId){0};
}

static void surface_info(const GuestMemory *memory, const DarwinSurface *surface, DarwinSurfaceInfo *info) {
    const DarwinSurfaceLayout *layout = &surface->layout;
    *info = (DarwinSurfaceInfo){
        .pixels = surface->mapping + memory->page_size, .control = surface->mapping,
        .state = surface->mapping + SURFACE_STATE_OFFSET, .id = surface->object.index,
        .size = layout->size, .width = layout->width, .height = layout->height, .bytes_per_row = layout->bytes_per_row,
        .pixel_format = layout->pixel_format, .mapped_size = layout->size,
        .elements = 0x01010000u | layout->bytes_per_element,
        .identity = ((uint64_t)surface->object.generation << 32) | surface->object.index,
    };
}

static uint32_t map_surface(KernelTask *task, const DarwinHost *darwin, uint32_t connection,
                             int64_t handle, const KernelObjectKey *key, KernelObjectId object,
                             const DarwinSurfaceLayout *layout, DarwinSurfaceInfo *info) {
    GuestMemory *memory = task->process->memory;
    DarwinSurface *surface = calloc(1, sizeof(*surface));
    if (!surface) return DARWIN_IO_RETURN_NO_MEMORY;
    if (kernel_object_surface_reference(memory->objects, object)) {
        free(surface);
        return DARWIN_IO_RETURN_NO_MEMORY;
    }
    uint64_t length = memory->page_size + layout->size;
    const MmSource source = {.host_file = handle, .object = *key, .writable = 1};
    int64_t address = darwin->map_shared_object(&source, memory->page_size, length);
    if (address < 0) {
        kernel_object_receipt_drop(memory->objects, object);
        free(surface);
        return DARWIN_IO_RETURN_VM_ERROR;
    }
    *surface = (DarwinSurface){
        .next = task->process->darwin.surfaces, .object = object, .connection = connection,
        .mapping = (uint64_t)address, .length = length, .layout = *layout, .users = 1,
    };
    task->process->darwin.surfaces = surface;
    task->process->darwin.surface_instance = task->process->instance;
    surface_info(memory, surface, info);
    return 0;
}

typedef struct {
    KernelObjectKey key;
    KernelObjectId object;
    int64_t handle;
} DarwinSurfaceBacking;

static uint32_t create_surface_backing(Instance *instance, uint64_t page, const DarwinSurfaceLayout *layout,
                                       const uint8_t *pixels, uint32_t stride, DarwinSurfaceBacking *backing) {
    // The first page carries the kernel's geometry. Only the control and pixel pages enter guest VM.
    uint64_t size = 2 * page + layout->size;
    int64_t handle;
    if (host_memory_create(size, &handle)) return DARWIN_IO_RETURN_NO_MEMORY;
    uint8_t *view = host_memory_map(handle, size);
    int error = view ? host_memory_grow(handle, view, 0, size) : -LINUX_ENOMEM;
    if (!error) {
        *(DarwinSurfaceLayout *)view = *layout;
        if (pixels)
            for (uint32_t row = 0; row < layout->height; ++row)
                memcpy(view + 2 * page + row * (size_t)layout->bytes_per_row, pixels + row * (size_t)stride,
                       layout->bytes_per_row);
    }
    host_memory_unmap(view, size);
    int64_t hold;
    if (!error) error = instance->hold_handle(instance, handle, &hold);
    if (!error) {
        *backing = (DarwinSurfaceBacking){
            .key = {.kind = KERNEL_OBJECT_DARWIN_SURFACE, .key = {(uint64_t)hold, size}},
            .handle = handle,
        };
        error = kernel_object_get(instance->objects, &backing->key, &backing->object);
        if (error) instance->release_handle(instance, hold);
    }
    if (!error) return 0;
    host_memory_close(handle);
    return DARWIN_IO_RETURN_NO_MEMORY;
}

uint32_t kernel_darwin_surface_create(KernelTask *task, const DarwinHost *darwin, uint32_t connection,
                                     const DarwinSurfaceLayout *layout, DarwinSurfaceInfo *info) {
    GuestMemory *memory = task->process->memory;
    Instance *instance = task->process->instance;
    if (!memory->objects || !instance || !instance->hold_handle || !instance->release_handle ||
        !darwin->map_shared_object) return DARWIN_IO_RETURN_UNSUPPORTED;
    kernel_instance_reap_surfaces(instance);
    DarwinSurfaceBacking backing;
    uint32_t status = create_surface_backing(instance, memory->page_size, layout, NULL, 0, &backing);
    if (status) return status;
    status = map_surface(task, darwin, connection, backing.handle, &backing.key, backing.object, layout, info);
    host_memory_close(backing.handle);
    if (status) {
        kernel_objects_unlisted(memory, backing.object);
        kernel_instance_reap_surfaces(instance);
    }
    return status;
}

static DarwinSurfaceLayout scanout_layout(uint64_t page) {
    const uint32_t row = DARWIN_FRAMEBUFFER_WIDTH * 4;
    return (DarwinSurfaceLayout){
        .width = DARWIN_FRAMEBUFFER_WIDTH, .height = DARWIN_FRAMEBUFFER_HEIGHT, .bytes_per_element = 4,
        .bytes_per_row = row, .pixel_format = UINT32_C(0x42475241), // BGRA
        .size = (row * DARWIN_FRAMEBUFFER_HEIGHT + page - 1) & ~(page - 1),
    };
}

static uint32_t copy_frame_backing(KernelTask *task, KernelObjectId source, const DarwinSurfaceLayout *source_layout,
                                   KernelObjectId *copy) {
    Instance *instance = task->process->instance;
    uint64_t page = task->process->memory->page_size;
    DarwinSurfaceLayout layout = scanout_layout(page);
    KernelObjectKey key;
    int64_t source_handle;
    if (kernel_object_key(instance->objects, source, &key) || key.kind != KERNEL_OBJECT_DARWIN_SURFACE ||
        key.key[1] != 2 * page + source_layout->size ||
        instance->fetch_handle(instance, (int64_t)key.key[0], 0, &source_handle)) return DARWIN_IO_RETURN_NOT_FOUND;
    uint8_t *view = host_memory_map(source_handle, key.key[1]);
    uint32_t status = DARWIN_IO_RETURN_VM_ERROR;
    if (view) {
        DarwinSurfaceBacking backing;
        status = create_surface_backing(instance, page, &layout, view + 2 * page, source_layout->bytes_per_row,
                                        &backing);
        if (!status) {
            *copy = backing.object;
            host_memory_close(backing.handle);
        }
        host_memory_unmap(view, key.key[1]);
    }
    host_memory_close(source_handle);
    return status;
}

uint32_t kernel_darwin_scanout_present(KernelTask *task, uint32_t id) {
    Instance *instance = task->process->instance;
    if (!instance || !instance->darwin_scanout || !instance->objects || !instance->processes ||
        !instance->fetch_handle || !instance->hold_handle || !instance->release_handle) return DARWIN_IO_RETURN_UNSUPPORTED;
    KernelPidRecord caller;
    if (kernel_ptable_get(instance->processes, task->process->pid, &caller)) return DARWIN_IO_RETURN_NOT_PERMITTED;
    const DarwinSurface *surface = task->process->darwin.surfaces;
    for (; surface; surface = surface->next)
        if (surface->object.index == id && surface->users) break;
    if (!surface) return DARWIN_IO_RETURN_NOT_FOUND;
    const DarwinSurfaceLayout *layout = &surface->layout;
    const DarwinSurfaceLayout display = scanout_layout(task->process->memory->page_size);
    if (layout->width != display.width || layout->height != display.height ||
        layout->bytes_per_element != display.bytes_per_element || layout->pixel_format != display.pixel_format ||
        layout->bytes_per_row < display.bytes_per_row || layout->size < (uint64_t)layout->bytes_per_row * layout->height)
        return DARWIN_IO_RETURN_UNSUPPORTED;
    if (surface->write_locks) return DARWIN_IO_RETURN_BUSY;

    KernelObjectId next;
    uint32_t status = copy_frame_backing(task, surface->object, layout, &next);
    if (status) return status;
    int error = kernel_object_inflight_take(instance->objects, next);
    kernel_object_put(instance->objects, next);
    if (error) {
        kernel_instance_reap_surfaces(instance);
        return DARWIN_IO_RETURN_NO_RESOURCES;
    }
    KernelDarwinScanout *scanout = instance->darwin_scanout;
    kernel_ptable_lock_word(instance->processes, &scanout->lock);
    KernelObjectId previous = scanout->surface;
    scanout->surface = next;
    scanout->publisher = caller.identity;
    scanout->pixel_offset = 2 * task->process->memory->page_size;
    scanout->width = display.width;
    scanout->height = display.height;
    scanout->stride = display.bytes_per_row;
    kernel_ptable_unlock_word(&scanout->lock);
    kernel_object_inflight_drop(instance->objects, previous);
    kernel_instance_reap_surfaces(instance);
    return 0;
}

uint32_t kernel_darwin_scanout_copy(KernelTask *task, KernelObjectId *copy) {
    Instance *instance = task->process->instance;
    if (!instance || !instance->darwin_scanout || !instance->objects || !instance->processes ||
        !instance->fetch_handle || !instance->hold_handle || !instance->release_handle) return DARWIN_IO_RETURN_UNSUPPORTED;
    KernelPidRecord caller;
    if (kernel_ptable_get(instance->processes, task->process->pid, &caller)) return DARWIN_IO_RETURN_NOT_PERMITTED;
    KernelDarwinScanout *scanout = instance->darwin_scanout;
    kernel_ptable_lock_word(instance->processes, &scanout->lock);
    KernelObjectId source = scanout->surface;
    uint32_t status = 0;
    if (!kernel_object_valid(source)) status = DARWIN_IO_RETURN_NOT_FOUND;
    else if (scanout->publisher != caller.identity) status = DARWIN_IO_RETURN_NOT_PERMITTED;
    else if (kernel_object_receipt_take(instance->objects, source)) status = DARWIN_IO_RETURN_NO_RESOURCES;
    kernel_ptable_unlock_word(&scanout->lock);
    if (status) return status;

    DarwinSurfaceLayout layout = scanout_layout(task->process->memory->page_size);
    status = copy_frame_backing(task, source, &layout, copy);
    kernel_object_receipt_drop(instance->objects, source);
    kernel_instance_reap_surfaces(instance);
    return status;
}

uint32_t kernel_darwin_surface_lookup(KernelTask *task, const DarwinHost *darwin, uint32_t connection,
                                     KernelObjectId object, DarwinSurfaceInfo *info) {
    GuestMemory *memory = task->process->memory;
    Instance *instance = task->process->instance;
    KernelObjectKey key;
    if (!memory->objects || !instance || !instance->fetch_handle || !darwin->map_shared_object)
        return DARWIN_IO_RETURN_UNSUPPORTED;
    if (kernel_object_key(memory->objects, object, &key) || key.kind != KERNEL_OBJECT_DARWIN_SURFACE)
        return DARWIN_IO_RETURN_NOT_FOUND;
    DarwinSurface *surface = find_surface(&task->process->darwin, connection, object.index);
    if (surface) {
        if (!kernel_object_same(object, surface->object)) return DARWIN_IO_RETURN_NOT_FOUND;
        if (surface->users == UINT32_MAX) return DARWIN_IO_RETURN_NO_MEMORY;
        ++surface->users;
        surface_info(memory, surface, info);
        return 0;
    }
    int64_t handle;
    if (instance->fetch_handle(instance, (int64_t)key.key[0], 0, &handle)) return DARWIN_IO_RETURN_NOT_FOUND;
    const DarwinSurfaceLayout *metadata = host_memory_map(handle, memory->page_size);
    uint32_t status = DARWIN_IO_RETURN_VM_ERROR;
    if (metadata) {
        DarwinSurfaceLayout layout = *metadata;
        host_memory_unmap((void *)metadata, memory->page_size);
        if (key.key[1] >= 2 * memory->page_size && layout.size == key.key[1] - 2 * memory->page_size)
            status = map_surface(task, darwin, connection, handle, &key, object, &layout, info);
    }
    host_memory_close(handle);
    return status;
}

// The guest can replace or split its VMAs. Retire only views of this surface, even
// if part of the original address range now belongs to another allocation.
static uint32_t reclaim(KernelTask *task, const GuestHost *host, const DarwinSurface *surface) {
    const GuestMemory *memory = task->process->memory;
    const uint64_t end = surface->mapping + surface->length;
    for (size_t i = 0; i < memory->region_count;) {
        const GuestRegion *region = &memory->regions[i++];
        uint64_t start = region->start.value;
        if (start < surface->mapping || start >= end || region->offset != memory->page_size + start - surface->mapping ||
            !kernel_object_same(region->object, surface->object)) continue;
        uint64_t size = region->size < end - start ? region->size : end - start;
        if (unmap_surface_range(task, host, start, size)) return DARWIN_IO_RETURN_VM_ERROR;
        i = 0; // The MM may have compacted or reallocated the region list.
    }
    return 0;
}

uint32_t kernel_darwin_surface_drop(KernelTask *task, const GuestHost *host, uint32_t connection, uint32_t id) {
    DarwinSurface **entry = &task->process->darwin.surfaces;
    while (*entry) {
        DarwinSurface *surface = *entry;
        if (surface->connection != connection || (id && id != surface->object.index)) {
            entry = &surface->next;
            continue;
        }
        uint32_t status = reclaim(task, host, surface);
        if (status) return status;
        *entry = surface->next;
        kernel_object_receipt_drop(task->process->memory->objects, surface->object);
        free(surface);
        kernel_instance_reap_surfaces(task->process->instance);
        if (id) return 0;
    }
    return id ? DARWIN_IO_RETURN_NOT_FOUND : 0;
}

void kernel_darwin_surface_cancel_view(KernelTask *task, const GuestHost *host, uint32_t connection, uint32_t id) {
    DarwinSurface *surface = find_surface(&task->process->darwin, connection, id);
    if (surface && !--surface->users && !surface->pending_unmaps)
        kernel_darwin_surface_drop(task, host, connection, id);
}

uint32_t kernel_darwin_surface_trap(KernelTask *task, const GuestHost *host, uint32_t connection,
                                   const uint64_t args[8]) {
    enum { LOCK = 2, UNLOCK = 3, RELEASE = 4, DESTROY_MAPPING = 5, READ_ONLY = 1, AVOID_SYNC = 2 };
    uint32_t selector = (uint32_t)args[1], id = (uint32_t)args[2];
    if (selector < LOCK || selector > DESTROY_MAPPING) return DARWIN_IO_RETURN_UNSUPPORTED;
    DarwinSurface *surface = find_surface(&task->process->darwin, connection, id);
    if (!surface) return DARWIN_IO_RETURN_NOT_FOUND;
    if (selector == DESTROY_MAPPING) {
        if (!surface->pending_unmaps) return DARWIN_IO_RETURN_BAD_ARGUMENT;
        if (surface->pending_unmaps == 1 && !surface->users)
            return kernel_darwin_surface_drop(task, host, connection, id);
        --surface->pending_unmaps;
        return 0;
    }
    if (!surface->users) return DARWIN_IO_RETURN_NOT_FOUND;
    if (selector == RELEASE) {
        if (surface->pending_unmaps == UINT32_MAX) return DARWIN_IO_RETURN_NO_MEMORY;
        --surface->users;
        ++surface->pending_unmaps;
        return 0;
    }

    if (args[3] & ~(uint64_t)(READ_ONLY | AVOID_SYNC)) return DARWIN_IO_RETURN_BAD_ARGUMENT;
    int read_only = (args[3] & READ_ONLY) != 0;
    uint32_t *locks = read_only ? &surface->read_locks : &surface->write_locks;
    int locking = selector == LOCK;
    if (locking ? *locks == UINT32_MAX : !*locks) return DARWIN_IO_RETURN_BAD_ARGUMENT;
    const GuestMemory *memory = task->process->memory;
    uint64_t seed_address = surface->mapping + SEED_OFFSET;
    size_t index;
    if (!mm_find_region(memory, seed_address, &index) ||
        !kernel_object_same(memory->regions[index].object, surface->object) ||
        memory->regions[index].offset + seed_address - memory->regions[index].start.value !=
            memory->page_size + SEED_OFFSET ||
        guest_memory_prefix(memory, (GuestAddress){seed_address}, sizeof(uint32_t), GUEST_READ | GUEST_WRITE) !=
            sizeof(uint32_t)) return DARWIN_IO_RETURN_VM_ERROR;
    if (guest_memory_prefix(memory, (GuestAddress){args[4]}, sizeof(uint32_t), GUEST_WRITE) != sizeof(uint32_t))
        return DARWIN_IO_RETURN_BAD_ARGUMENT;
    _Atomic uint32_t *shared_seed = guest_memory_data(memory, seed_address);
    uint32_t seed = locking && !read_only ? atomic_fetch_add(shared_seed, 1) + 1 : atomic_load(shared_seed);
    if (guest_copy_out(memory, args[4], &seed, sizeof(seed))) return DARWIN_IO_RETURN_BAD_ARGUMENT;
    if (locking) ++*locks;
    else --*locks;
    return 0;
}

void kernel_darwin_surface_forget(DarwinAbiState *state, int release) {
    // Fork and exec rebuild the Mach namespace. The VM owns the corresponding mappings.
    while (state->surfaces) {
        DarwinSurface *surface = state->surfaces;
        state->surfaces = surface->next;
        if (release) kernel_object_receipt_drop(state->surface_instance->objects, surface->object);
        free(surface);
    }
}
