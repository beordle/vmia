#include "personality/darwin/surface.h"
#include "personality/darwin/windowserver.h"
#include "core/linux_errno.h"
#include "core/host_memory.h"
#include "core/instance/instance.h"
#include "core/mm/mm.h"
#include "personality/darwin/state.h"
#include "personality/darwin/shared.h"
#include "core/snapshot/format.h"
#include "core/snapshot/session_coord.h"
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
    uint32_t last_presented_seed;
    uint32_t host_id;
    uint32_t guest_id; // preserved guest IOSurfaceID across snapshot restore when object index changes
    void *host_ref;
    int (*copy_host_pixels)(void *host_ref, uint8_t *dst, uint32_t width, uint32_t height, uint32_t dst_stride);
    void (*release_host)(void *host_ref);
} DarwinSurface;

typedef struct {
    DarwinSurfaceLayout layout;
    uint32_t host_id;
    uint32_t guest_id;
} DarwinSurfaceMeta;

static uint32_t surface_id(const DarwinSurface *surface) {
    return surface->host_id ? surface->host_id : surface->guest_id ? surface->guest_id : surface->object.index;
}

enum { SEED_OFFSET = 12, SURFACE_STATE_OFFSET = 128, SURFACE_CASTING_OFFSET = 0x2c };

static int64_t unmap_surface_range(KernelTask *task, uint64_t address, uint64_t size) {
    GuestSyscall unmap = {.number = 215, .args = {address, size}};
    return kernel_darwin_linux_syscall(task, &unmap).value;
}

static DarwinSurface *find_surface(const DarwinAbiState *state, uint32_t connection, uint32_t id) {
    for (DarwinSurface *surface = state->surfaces; surface; surface = surface->next)
        if (surface->connection == connection && surface_id(surface) == id) return surface;
    return NULL;
}

static DarwinSurface *find_surface_object(const DarwinAbiState *state, uint32_t connection, KernelObjectId object) {
    for (DarwinSurface *surface = state->surfaces; surface; surface = surface->next)
        if (surface->connection == connection && kernel_object_same(object, surface->object)) return surface;
    return NULL;
}

KernelObjectId kernel_darwin_surface_find(const DarwinAbiState *state, uint32_t connection, uint32_t id) {
    const DarwinSurface *surface = find_surface(state, connection, id);
    return surface && surface->users ? surface->object : (KernelObjectId){0};
}

uint32_t kernel_darwin_surface_window_id(const DarwinAbiState *state, uint32_t connection, uint32_t id) {
    const DarwinSurface *surface = find_surface(state, connection, id);
    return surface ? surface->layout.window_id : 0;
}

// A send right may outlive the creator's mapping. Read the original layout from
// the backing's private metadata page, never from the guest's control page.
int kernel_darwin_surface_send(KernelTask *task, const DarwinHost *darwin, KernelObjectId object,
                               uint32_t *endpoint) {
    Instance *instance = task->process->instance;
    uint64_t page = task->process->memory->page_size;
    if (!darwin->service_surface) return DARWIN_KERN_INVALID_ARGUMENT;
    // Fast path: when the surface is still mapped in this process, read directly from its guest
    // span without fetch_handle + host_memory_map + host_memory_unmap (avoids per-frame TLB shootdowns).
    // Pin s->users and drop abi_lock across service_surface() so the 16 MiB host IOSurface copy
    // and IOKit RPC do not stall other threads waiting on abi_lock.
    for (DarwinSurface *s = kernel_darwin_state(task->process)->surfaces; s; s = s->next) {
        if (s->users && kernel_object_same(object, s->object)) {
            if (!s->host_id && s->layout.plane_count <= DARWIN_SURFACE_MAX_PLANES) {
                const void *span = guest_memory_span(task->process->memory, s->mapping + page, s->layout.size);
                if (span) {
                    DarwinSurfaceLayout layout = s->layout;
                    uint32_t conn = s->connection, sid = surface_id(s);
                    ++s->users;
                    kernel_darwin_wait_unlock(task, darwin);
                    kernel_gpu_flush(&kernel_darwin_state(task->process)->gpu);
                    int result = darwin->service_surface(&layout, span, endpoint);
                    kernel_darwin_wait_lock(task, darwin);
                    DarwinSurface *cur = find_surface(kernel_darwin_state(task->process), conn, sid);
                    if (cur && cur->users) {
                        --cur->users;
                        if (!cur->users && cur->pending_unmaps)
                            (void)kernel_darwin_surface_drop(task, conn, sid);
                    }
                    return result;
                }
            }
            break;
        }
    }
    KernelObjectKey key;
    int64_t handle;
    if (!instance || !instance->fetch_handle ||
        kernel_object_key(instance->objects, object, &key) || key.kind != KERNEL_OBJECT_BACKED_SURFACE ||
        key.key[1] <= 2 * page || key.key[1] > 2 * page + 64 * 1024 * 1024 ||
        instance->fetch_handle(instance, (int64_t)key.key[0], 0, &handle)) return DARWIN_KERN_INVALID_ARGUMENT;
    uint8_t *view = host_memory_map(handle, key.key[1]);
    host_memory_close(handle);
    if (!view) return DARWIN_KERN_NO_SPACE;
    DarwinSurfaceMeta meta = *(const DarwinSurfaceMeta *)view;
    int result = DARWIN_KERN_NOT_SUPPORTED;
    if (!meta.host_id && meta.layout.size == key.key[1] - 2 * page &&
        meta.layout.plane_count <= DARWIN_SURFACE_MAX_PLANES) {
        kernel_darwin_wait_unlock(task, darwin);
        kernel_gpu_flush(&kernel_darwin_state(task->process)->gpu);
        result = darwin->service_surface(&meta.layout, view + 2 * page, endpoint);
        kernel_darwin_wait_lock(task, darwin);
    }
    host_memory_unmap(view, key.key[1]);
    return result;
}

int kernel_darwin_surface_backing_fd(KernelTask *task, uint64_t guest_va,
                                     int *out_fd, uint64_t *out_offset, uint64_t *out_total_size) {
    if (!task || !guest_va || !out_fd || !out_offset || !out_total_size) return -1;
    Instance *instance = task->process->instance;
    if (!instance || !instance->objects || !instance->fetch_handle) return -1;
    uint64_t page = task->process->memory->page_size;
    for (const DarwinSurface *s = kernel_darwin_state(task->process)->surfaces; s; s = s->next) {
        if (!s->users) continue;
        uint64_t pixels_start = s->mapping + page;
        uint64_t pixels_end = s->mapping + s->length;
        if (guest_va >= pixels_start && guest_va < pixels_end) {
            KernelObjectKey key;
            int64_t handle = -1;
            if (kernel_object_key(instance->objects, s->object, &key) ||
                key.kind != KERNEL_OBJECT_BACKED_SURFACE ||
                instance->fetch_handle(instance, (int64_t)key.key[0], 0, &handle))
                return -1;
            *out_fd = (int)handle;
            *out_offset = 2 * page + (guest_va - pixels_start);
            *out_total_size = key.key[1];
            return 0;
        }
    }
    return -1;
}

static void surface_info(const GuestMemory *memory, const DarwinSurface *surface, DarwinSurfaceInfo *info) {
    const DarwinSurfaceLayout *layout = &surface->layout;
    uint32_t id = surface_id(surface);
    *info = (DarwinSurfaceInfo){
        .pixels = surface->mapping + memory->page_size, .control = surface->mapping,
        .state = surface->mapping + SURFACE_STATE_OFFSET, .id = id,
        .size = layout->size, .width = layout->width, .height = layout->height, .bytes_per_row = layout->bytes_per_row,
        .pixel_format = layout->pixel_format, .mapped_size = layout->size,
        .plane_count = layout->plane_count,
        .elements = 0x01010000u | layout->bytes_per_element,
        .identity = ((uint64_t)surface->object.generation << 32) | id,
    };
    for (uint32_t p = 0; p < layout->plane_count && p < DARWIN_SURFACE_MAX_PLANES; ++p) {
        const DarwinSurfacePlaneLayout *pl = &layout->planes[p];
        info->planes[p] = (DarwinSurfacePlaneInfo){
            .width = pl->width, .height = pl->height,
            .offset = pl->offset, .base_offset = pl->offset,
            .bytes_per_row = pl->bytes_per_row, .size = pl->size,
            .elements = pl->elements ? pl->elements : (0x01010000u | pl->bytes_per_element),
        };
    }
}

static uint32_t map_surface(KernelTask *task, const DarwinHost *darwin, uint32_t connection,
                             int64_t handle, const KernelObjectKey *key, KernelObjectId object,
                             const DarwinSurfaceLayout *layout, uint32_t host_id, uint32_t guest_id, void *host_ref,
                             uint64_t host_base, uint64_t host_alloc_size, DarwinSurfaceInfo *info) {
    GuestMemory *memory = task->process->memory;
    DarwinSurface *surface = calloc(1, sizeof(*surface));
    if (!surface) return DARWIN_IO_RETURN_NO_MEMORY;
    if (kernel_object_backing_reference(memory->objects, object)) {
        free(surface);
        return DARWIN_IO_RETURN_NO_MEMORY;
    }
    uint64_t length = memory->page_size + layout->size;
    const MmSource source = {.host_file = handle, .object = *key, .writable = 1};
    int64_t address = darwin->map_shared_object(&source, memory->page_size, length, DARWIN_PROT_DEFAULT);
    if (address < 0) {
        kernel_object_receipt_drop(memory->objects, object);
        free(surface);
        return DARWIN_IO_RETURN_VM_ERROR;
    }
    if (host_ref && host_base && darwin->remap_host_into_guest) {
        uint64_t remap_size = layout->size;
        uint64_t host_mapped = (host_alloc_size + memory->page_size - 1) & ~(memory->page_size - 1);
        if (host_mapped && host_mapped < remap_size)
            remap_size = host_mapped;
        if (remap_size &&
            darwin->remap_host_into_guest(memory, (uint64_t)address + memory->page_size, host_base, remap_size, NULL)) {
            if (darwin->surface_release_host) darwin->surface_release_host(host_ref);
            host_ref = NULL;
            host_id = 0;
        }
    }
    *surface = (DarwinSurface){
        .next = kernel_darwin_state(task->process)->surfaces, .object = object, .connection = connection,
        .mapping = (uint64_t)address, .length = length, .layout = *layout, .users = 1,
        .host_id = host_id, .guest_id = guest_id, .host_ref = host_ref,
        .copy_host_pixels = darwin->surface_copy_host_pixels,
        .release_host = darwin->surface_release_host,
    };
    kernel_darwin_state(task->process)->surfaces = surface;
    kernel_darwin_state(task->process)->memory_instance = task->process->instance;
    surface_info(memory, surface, info);
    return 0;
}

typedef struct {
    KernelObjectKey key;
    KernelObjectId object;
    int64_t handle;
    uint32_t guest_id;
} DarwinSurfaceBacking;

static uint32_t create_surface_backing(Instance *instance, const GuestMemory *memory, uint64_t page,
                                       const DarwinSurfaceLayout *layout, uint32_t host_id,
                                       const uint8_t *pixels, uint32_t stride,
                                       DarwinSurfaceBacking *backing) {
    // The first page carries the kernel's geometry. Only the control and pixel pages enter guest VM.
    uint64_t size = 2 * page + layout->size;
    int64_t handle;
    if (host_memory_create(size, &handle)) return DARWIN_IO_RETURN_NO_MEMORY;
    uint32_t guest_id = 0;
    KernelDarwinShared *dshared = kernel_darwin_shared(instance);
    if (!host_id && dshared) {
        guest_id = atomic_fetch_add(&dshared->next_surface_id, 1u) + 1u;
        if (!guest_id) guest_id = atomic_fetch_add(&dshared->next_surface_id, 1u) + 1u;
    }
    uint8_t *view = host_memory_map(handle, size);
    int error = view ? host_memory_grow(handle, view, 0, size) : -LINUX_ENOMEM;
    if (!error) {
        *(DarwinSurfaceMeta *)view = (DarwinSurfaceMeta){.layout = *layout, .host_id = host_id, .guest_id = guest_id};
        view[page + SURFACE_CASTING_OFFSET] = layout->pixel_size_casting_allowed;
        if (pixels) {
            for (uint32_t row = 0; row < layout->height; ++row)
                memcpy(view + 2 * page + row * (size_t)layout->bytes_per_row, pixels + row * (size_t)stride,
                       layout->bytes_per_row);
        } else if (layout->address && memory) {
            uint64_t copy_len = layout->alloc_size ? layout->alloc_size
                                                   : (uint64_t)layout->bytes_per_row * layout->height;
            if (copy_len > layout->size) copy_len = layout->size;
            if (copy_len && guest_copy_in(memory, layout->address, view + 2 * page, (size_t)copy_len)) {
                memset(view + 2 * page, 0, (size_t)copy_len);
            }
        }
    }
    host_memory_unmap(view, size);
    if (!error) {
        backing->handle = handle;
        backing->guest_id = guest_id;
        error = kernel_instance_register_backing(instance, KERNEL_OBJECT_BACKED_SURFACE, handle, size,
                                                        &backing->key, &backing->object);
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
    kernel_instance_reap_backings(instance);
    uint32_t host_id = 0;
    void *host_ref = NULL;
    uint64_t host_base = 0, host_alloc_size = 0;
    DarwinSurfaceLayout resolved = *layout;
    if (darwin->surface_create_host && darwin->remap_host_into_guest) {
        if (darwin->surface_create_host(&resolved,
                                        &host_id, &host_ref, &host_base, &host_alloc_size)) {
            resolved = *layout;
            host_id = 0;
            host_ref = NULL;
            host_base = 0;
            host_alloc_size = 0;
        }
    }
    layout = &resolved;
    DarwinSurfaceBacking backing;
    uint32_t status = create_surface_backing(instance, memory, memory->page_size, layout, host_id, NULL, 0, &backing);
    if (status) {
        if (host_ref && darwin->surface_release_host) darwin->surface_release_host(host_ref);
        return status;
    }
    status = map_surface(task, darwin, connection, backing.handle, &backing.key, backing.object, layout,
                         host_id, backing.guest_id, host_ref, host_base, host_alloc_size, info);
    host_memory_close(backing.handle);
    if (status) {
        if (host_ref && darwin->surface_release_host) darwin->surface_release_host(host_ref);
        kernel_objects_unlisted(memory, backing.object);
        kernel_instance_reap_backings(instance);
    } else if (layout->window_id) {
        if (layout->scale >= 1 && layout->scale <= 3 &&
            layout->width >= layout->scale && layout->height >= layout->scale) {
            kernel_darwin_windowserver_set_window_logical_size(
                layout->window_id, layout->width / layout->scale, layout->height / layout->scale);
        }
        kernel_darwin_windowserver_set_window_origin(layout->window_id, layout->screen_x, layout->screen_y);
        if (layout->popup_parent_wid) {
            kernel_darwin_windowserver_set_popup(layout->window_id, layout->popup_parent_wid,
                                                 layout->popup_x, layout->popup_y);
        }
    }
    return status;
}

static DarwinSurfaceLayout scanout_layout_for(const Instance *instance, uint64_t page) {
    uint32_t width = DARWIN_FRAMEBUFFER_WIDTH, height = DARWIN_FRAMEBUFFER_HEIGHT;
    if (instance && kernel_darwin_shared(instance)) {
        uint64_t mode = atomic_load(&kernel_darwin_shared(instance)->display_mode);
        uint32_t mw = (uint32_t)(mode & 0xffffu), mh = (uint32_t)((mode >> 16) & 0xffffu);
        if (mw >= 320 && mw <= DARWIN_SURFACE_MAX_DIMENSION && mh >= 240 && mh <= DARWIN_SURFACE_MAX_DIMENSION) {
            width = mw;
            height = mh;
        }
    }
    const uint32_t row = width * 4;
    return (DarwinSurfaceLayout){
        .width = width, .height = height, .bytes_per_element = 4,
        .bytes_per_row = row, .pixel_format = UINT32_C(0x42475241), // BGRA
        .size = ((uint64_t)row * height + page - 1) & ~(page - 1),
        .pixel_size_casting_allowed = 1,
    };
}

static uint32_t copy_frame_backing(KernelTask *task, const DarwinHost *darwin, KernelObjectId source,
                                   const DarwinSurfaceLayout *source_layout, KernelObjectId *copy) {
    Instance *instance = task->process->instance;
    uint64_t page = task->process->memory->page_size;
    DarwinSurfaceLayout layout = scanout_layout_for(instance, page);
    KernelObjectKey key;
    int64_t source_handle;
    if (kernel_object_key(instance->objects, source, &key) || key.kind != KERNEL_OBJECT_BACKED_SURFACE ||
        key.key[1] != 2 * page + source_layout->size ||
        instance->fetch_handle(instance, (int64_t)key.key[0], 0, &source_handle)) return DARWIN_IO_RETURN_NOT_FOUND;
    uint8_t *view = host_memory_map(source_handle, key.key[1]);
    uint32_t status = DARWIN_IO_RETURN_VM_ERROR;
    if (view) {
        DarwinSurfaceBacking backing;
        status = create_surface_backing(instance, NULL, page, &layout, 0, view + 2 * page, source_layout->bytes_per_row,
                                        &backing);
        if (!status) {
            if (darwin && darwin->scanout_present)
                darwin->scanout_present(view + 2 * page, layout.width, layout.height, source_layout->bytes_per_row);
            *copy = backing.object;
            host_memory_close(backing.handle);
        }
        host_memory_unmap(view, key.key[1]);
    }
    host_memory_close(source_handle);
    return status;
}

int kernel_darwin_surface_layout(KernelTask *task, uint32_t id, DarwinSurfaceLayout *out) {
    if (!task || !task->process || !out) return -LINUX_EINVAL;
    const DarwinSurface *surface = kernel_darwin_state(task->process)->surfaces;
    for (; surface; surface = surface->next)
        if (surface_id(surface) == id && surface->users) {
            *out = surface->layout;
            return 0;
        }
    return -LINUX_ENOENT;
}

uint32_t kernel_darwin_scanout_present(KernelTask *task, const DarwinHost *darwin, uint32_t id) {
    Instance *instance = task->process->instance;
    if (!instance || !kernel_darwin_shared(instance) || !instance->objects || !instance->processes ||
        !instance->fetch_handle || !instance->hold_handle || !instance->release_handle) return DARWIN_IO_RETURN_UNSUPPORTED;
    KernelPidRecord caller;
    if (kernel_ptable_get(instance->processes, task->process->pid, &caller)) return DARWIN_IO_RETURN_NOT_PERMITTED;
    const DarwinSurface *surface = kernel_darwin_state(task->process)->surfaces;
    for (; surface; surface = surface->next)
        if (surface_id(surface) == id && surface->users) break;
    if (!surface) return DARWIN_IO_RETURN_NOT_FOUND;
    const DarwinSurfaceLayout *layout = &surface->layout;
    const DarwinSurfaceLayout display = scanout_layout_for(instance, task->process->memory->page_size);
    if (layout->width != display.width || layout->height != display.height ||
        layout->bytes_per_element != display.bytes_per_element || layout->pixel_format != display.pixel_format ||
        layout->bytes_per_row < display.bytes_per_row || layout->size < (uint64_t)layout->bytes_per_row * layout->height)
        return DARWIN_IO_RETURN_UNSUPPORTED;
    if (surface->write_locks) return DARWIN_IO_RETURN_BUSY;

    // Pure-GPU zero-copy scanout fast path (e.g. Android Vulkan AHardwareBuffer):
    // bypasses copy_frame_backing and all CPU pixel copies when active.
    if (darwin && darwin->scanout_present_gpu && !surface->host_ref && surface->mapping) {
        uint64_t page = task->process->memory->page_size;
        if (surface->length >= page + display.size) {
            const void *pixels_va = guest_memory_data(task->process->memory, surface->mapping + page);
            if (pixels_va && darwin->scanout_present_gpu(pixels_va, display.width, display.height)) {
                return 0;
            }
        }
    }

    KernelObjectId next;
    uint32_t status;
    if (surface->host_ref && surface->copy_host_pixels) {
        uint64_t page = task->process->memory->page_size;
        DarwinSurfaceBacking backing;
        status = create_surface_backing(instance, NULL, page, &display, 0, NULL, 0, &backing);
        if (!status) {
            uint64_t total = 2 * page + display.size;
            uint8_t *view = host_memory_map(backing.handle, total);
            if (!view || surface->copy_host_pixels(surface->host_ref, view + 2 * page,
                                                   display.width, display.height, display.bytes_per_row))
                status = DARWIN_IO_RETURN_VM_ERROR;
            if (!status && view && darwin && darwin->scanout_present)
                darwin->scanout_present(view + 2 * page, display.width, display.height, display.bytes_per_row);
            if (view) host_memory_unmap(view, total);
            host_memory_close(backing.handle);
            if (!status) next = backing.object;
            else {
                kernel_object_put(instance->objects, backing.object);
                kernel_instance_reap_backings(instance);
            }
        }
    } else {
        status = copy_frame_backing(task, darwin, surface->object, layout, &next);
    }
    if (status) return status;
    int error = kernel_object_inflight_take(instance->objects, next);
    kernel_object_put(instance->objects, next);
    if (error) {
        kernel_instance_reap_backings(instance);
        return DARWIN_IO_RETURN_NO_RESOURCES;
    }
    KernelDarwinScanout *scanout = &kernel_darwin_shared(instance)->scanout;
    kernel_ptable_lock_word(instance->processes, &scanout->lock);
    KernelObjectId previous = scanout->surface;
    scanout->surface = next;
    scanout->publisher = caller.identity;
    scanout->pixel_offset = 2 * task->process->memory->page_size;
    scanout->width = display.width;
    scanout->height = display.height;
    scanout->stride = display.bytes_per_row;
    kernel_ptable_unlock_word(&scanout->lock);
    if (kernel_darwin_windowserver_has_frame_target()) {
        KernelObjectKey key;
        int64_t handle = -1;
        if (!kernel_object_key(instance->objects, next, &key) &&
            key.kind == KERNEL_OBJECT_BACKED_SURFACE &&
            !instance->fetch_handle(instance, (int64_t)key.key[0], 0, &handle) &&
            handle >= 0) {
            uint64_t page = task->process->memory->page_size;
            uint64_t total = 2 * page + display.size;
            uint8_t *view = host_memory_map(handle, total);
            if (view) {
                kernel_darwin_windowserver_present_host_pixels(
                    0, id, display.width, display.height, display.bytes_per_row,
                    display.pixel_format, view + 2 * page, display.size);
                host_memory_unmap(view, total);
            }
            host_memory_close(handle);
        }
    }
    kernel_object_inflight_drop(instance->objects, previous);
    kernel_instance_reap_backings(instance);
    return 0;
}

uint32_t kernel_darwin_scanout_copy(KernelTask *task, KernelObjectId *copy) {
    Instance *instance = task->process->instance;
    if (!instance || !kernel_darwin_shared(instance) || !instance->objects || !instance->processes ||
        !instance->fetch_handle || !instance->hold_handle || !instance->release_handle) return DARWIN_IO_RETURN_UNSUPPORTED;
    KernelPidRecord caller;
    if (kernel_ptable_get(instance->processes, task->process->pid, &caller)) return DARWIN_IO_RETURN_NOT_PERMITTED;
    KernelDarwinScanout *scanout = &kernel_darwin_shared(instance)->scanout;
    kernel_ptable_lock_word(instance->processes, &scanout->lock);
    KernelObjectId source = scanout->surface;
    uint32_t status = 0;
    if (!kernel_object_valid(source)) status = DARWIN_IO_RETURN_NOT_FOUND;
    else if (scanout->publisher != caller.identity) status = DARWIN_IO_RETURN_NOT_PERMITTED;
    else if (kernel_object_receipt_take(instance->objects, source)) status = DARWIN_IO_RETURN_NO_RESOURCES;
    kernel_ptable_unlock_word(&scanout->lock);
    if (status) return status;

    DarwinSurfaceLayout layout = scanout_layout_for(instance, task->process->memory->page_size);
    status = copy_frame_backing(task, NULL, source, &layout, copy);
    kernel_object_receipt_drop(instance->objects, source);
    kernel_instance_reap_backings(instance);
    return status;
}

uint32_t kernel_darwin_surface_lookup(KernelTask *task, const DarwinHost *darwin, uint32_t connection,
                                     KernelObjectId object, DarwinSurfaceInfo *info) {
    GuestMemory *memory = task->process->memory;
    Instance *instance = task->process->instance;
    KernelObjectKey key;
    if (!memory->objects || !instance || !instance->fetch_handle || !darwin->map_shared_object)
        return DARWIN_IO_RETURN_UNSUPPORTED;
    if (kernel_object_key(memory->objects, object, &key) || key.kind != KERNEL_OBJECT_BACKED_SURFACE)
        return DARWIN_IO_RETURN_NOT_FOUND;
    DarwinSurface *surface = find_surface_object(kernel_darwin_state(task->process), connection, object);
    if (surface) {
        if (surface->users == UINT32_MAX) return DARWIN_IO_RETURN_NO_MEMORY;
        ++surface->users;
        surface_info(memory, surface, info);
        return 0;
    }
    int64_t handle;
    if (instance->fetch_handle(instance, (int64_t)key.key[0], 0, &handle)) return DARWIN_IO_RETURN_NOT_FOUND;
    const DarwinSurfaceMeta *metadata = host_memory_map(handle, memory->page_size);
    uint32_t status = DARWIN_IO_RETURN_VM_ERROR;
    if (metadata) {
        DarwinSurfaceMeta meta = *metadata;
        host_memory_unmap((void *)metadata, memory->page_size);
        if (key.key[1] >= 2 * memory->page_size && meta.layout.size == key.key[1] - 2 * memory->page_size) {
            void *host_ref = NULL;
            uint64_t host_base = 0, host_alloc_size = 0;
            uint32_t host_id = meta.host_id;
            if (host_id && darwin->surface_lookup_host && darwin->remap_host_into_guest) {
                if (darwin->surface_lookup_host(host_id, &host_ref, &host_base, &host_alloc_size)) {
                    host_ref = NULL;
                    host_base = 0;
                    host_alloc_size = 0;
                }
            }
            status = map_surface(task, darwin, connection, handle, &key, object, &meta.layout,
                                 host_id, meta.guest_id, host_ref, host_base, host_alloc_size, info);
            if (status && host_ref && darwin->surface_release_host)
                darwin->surface_release_host(host_ref);
        }
    }
    host_memory_close(handle);
    return status;
}

// The guest can replace or split its VMAs. Retire only views of this surface, even
// if part of the original address range now belongs to another allocation.
static uint32_t reclaim(KernelTask *task, const DarwinSurface *surface) {
    const GuestMemory *memory = task->process->memory;
    const uint64_t end = surface->mapping + surface->length;
    uint64_t cursor = surface->mapping;
    GuestRegion region;
    while (cursor < end && mm_region_at_or_after(memory, cursor, &region)) {
        uint64_t start = region.start.value;
        if (start >= end) break;
        if (start >= surface->mapping && region.offset == memory->page_size + start - surface->mapping &&
            kernel_object_same(region.object, surface->object)) {
            uint64_t size = region.size < end - start ? region.size : end - start;
            if (unmap_surface_range(task, start, size)) return DARWIN_IO_RETURN_VM_ERROR;
            cursor = start + size;
        } else {
            uint64_t next = start + region.size;
            if (next <= cursor) break;
            cursor = next;
        }
    }
    return 0;
}

uint32_t kernel_darwin_surface_drop(KernelTask *task, uint32_t connection, uint32_t id) {
    DarwinSurface **entry = &kernel_darwin_state(task->process)->surfaces;
    while (*entry) {
        DarwinSurface *surface = *entry;
        if (surface->connection != connection || (id && id != surface_id(surface))) {
            entry = &surface->next;
            continue;
        }
        uint32_t status = reclaim(task, surface);
        if (status) return status;
        *entry = surface->next;
        uint32_t dropped_wid = surface->layout.window_id;
        if (surface->host_ref && surface->release_host) surface->release_host(surface->host_ref);
        kernel_object_receipt_drop(task->process->memory->objects, surface->object);
        free(surface);
        kernel_instance_reap_backings(task->process->instance);
        if (dropped_wid) {
            int still_referenced = 0;
            for (const DarwinSurface *other = kernel_darwin_state(task->process)->surfaces; other; other = other->next) {
                if (other->layout.window_id == dropped_wid) {
                    still_referenced = 1;
                    break;
                }
            }
            if (!still_referenced) {
                darwin_windowserver_unregister_window(&kernel_darwin_state(task->process)->windowserver, dropped_wid);
                kernel_darwin_windowserver_notify_destroy(dropped_wid);
            }
        }
        if (id) return 0;
    }
    return id ? DARWIN_IO_RETURN_NOT_FOUND : 0;
}

void kernel_darwin_surface_cancel_view(KernelTask *task, uint32_t connection, uint32_t id) {
    DarwinSurface *surface = find_surface(kernel_darwin_state(task->process), connection, id);
    if (surface && !--surface->users && !surface->pending_unmaps)
        kernel_darwin_surface_drop(task, connection, id);
}

uint32_t kernel_darwin_surface_trap(KernelTask *task, uint32_t connection,
                                   const uint64_t args[8]) {
    enum { INCR_USE = 0, DECR_USE = 1, LOCK = 2, UNLOCK = 3, RELEASE = 4, DESTROY_MAPPING = 5,
           REMOVE_CV_BRIDGED = 8, READ_ONLY = 1, AVOID_SYNC = 2 };
    uint32_t selector = (uint32_t)args[1], id = (uint32_t)args[2];
    if (selector == INCR_USE || selector == DECR_USE || selector == REMOVE_CV_BRIDGED) {
        DarwinSurface *surface = find_surface(kernel_darwin_state(task->process), connection, id);
        return surface ? 0 : DARWIN_IO_RETURN_NOT_FOUND;
    }
    if (selector < LOCK || selector > DESTROY_MAPPING) return DARWIN_IO_RETURN_UNSUPPORTED;
    DarwinSurface *surface = find_surface(kernel_darwin_state(task->process), connection, id);
    if (!surface) return DARWIN_IO_RETURN_NOT_FOUND;
    if (selector == DESTROY_MAPPING) {
        if (!surface->pending_unmaps) return DARWIN_IO_RETURN_BAD_ARGUMENT;
        if (surface->pending_unmaps == 1 && !surface->users)
            return kernel_darwin_surface_drop(task, connection, id);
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
        !kernel_object_same(guest_region_at(memory, index)->object, surface->object) ||
        guest_region_at(memory, index)->offset + seed_address - guest_region_at(memory, index)->start.value !=
            memory->page_size + SEED_OFFSET ||
        guest_memory_prefix(memory, (GuestAddress){seed_address}, sizeof(uint32_t), GUEST_READ | GUEST_WRITE) !=
            sizeof(uint32_t)) return DARWIN_IO_RETURN_VM_ERROR;
    if (guest_memory_prefix(memory, (GuestAddress){args[4]}, sizeof(uint32_t), GUEST_WRITE) != sizeof(uint32_t))
        return DARWIN_IO_RETURN_BAD_ARGUMENT;
    _Atomic uint32_t *shared_seed = guest_memory_data(memory, seed_address);
    uint32_t seed = locking && !read_only ? atomic_fetch_add(shared_seed, 1) + 1 : atomic_load(shared_seed);
    if (guest_copy_out(memory, args[4], &seed, sizeof(seed))) return DARWIN_IO_RETURN_BAD_ARGUMENT;
    if (locking) ++*locks;
    else {
        --*locks;
        if (!read_only && *locks == 0 &&
            surface->layout.bytes_per_element == 4 &&
            surface->layout.pixel_format == UINT32_C(0x42475241)) {
            kernel_darwin_windowserver_present_window(
                memory, surface->layout.window_id, id, surface->layout.width, surface->layout.height,
                surface->layout.bytes_per_row, surface->layout.pixel_format,
                surface->mapping + memory->page_size, surface->layout.size);
        }
    }
    return 0;
}

int kernel_darwin_surface_present_object_for_window(KernelTask *task, KernelObjectId object, uint32_t window_id) {
    kernel_gpu_flush(&kernel_darwin_state(task->process)->gpu);
    const DarwinAbiState *state = kernel_darwin_state(task->process);
    const GuestMemory *memory = task->process->memory;
    for (const DarwinSurface *s = state->surfaces; s; s = s->next) {
        if (!kernel_object_same(object, s->object)) continue;
        uint32_t eff_wid = s->layout.window_id ? s->layout.window_id : window_id;
        kernel_darwin_windowserver_present_window(
            memory, eff_wid, surface_id(s), s->layout.width, s->layout.height,
            s->layout.bytes_per_row, s->layout.pixel_format,
            s->mapping + memory->page_size, s->layout.size);
        return 0;
    }
    return -1;
}

int kernel_darwin_surface_present_object(KernelTask *task, KernelObjectId object) {
    return kernel_darwin_surface_present_object_for_window(task, object, 0);
}

int kernel_darwin_surface_present_dirty(KernelTask *task, uint32_t window_id) {
    DarwinAbiState *state = kernel_darwin_state(task->process);
    const GuestMemory *memory = task->process->memory;
    if (!state->surfaces) return 0;
    kernel_gpu_flush(&state->gpu);
    int presented = 0;
    for (DarwinSurface *s = state->surfaces; s; s = s->next) {
        // Compositor-owned surfaces carry an explicit VMIAWindowID and present directly
        // on IOSurfaceUnlock; skip them here so CARenderServer commits for other windows
        // never cross-contaminate or duplicate frames.
        if (s->layout.window_id) continue;
        if (!s->users || s->layout.width < 64 || s->layout.height < 64) continue;
        if (s->layout.pixel_format != 0x42475241u && s->layout.pixel_format != 0x42475258u &&
            s->layout.pixel_format != 0x52474241u) continue;
        uint32_t seed = 0;
        (void)guest_copy_in(memory, s->mapping + SEED_OFFSET, &seed, sizeof(seed));
        if (seed != s->last_presented_seed || s->last_presented_seed == 0) {
            s->last_presented_seed = seed ? seed : 1u;
            kernel_darwin_windowserver_present_window(
                memory, window_id, surface_id(s), s->layout.width, s->layout.height,
                s->layout.bytes_per_row, s->layout.pixel_format,
                s->mapping + memory->page_size, s->layout.size);
            ++presented;
        }
    }
    return presented;
}

void kernel_darwin_surface_forget(DarwinAbiState *state, int release) {
    // Fork and exec rebuild the Mach namespace. The VM owns the corresponding mappings.
    while (state->surfaces) {
        DarwinSurface *surface = state->surfaces;
        state->surfaces = surface->next;
        if (release && surface->host_ref && surface->release_host) surface->release_host(surface->host_ref);
        if (release) kernel_object_receipt_drop(state->memory_instance->objects, surface->object);
        free(surface);
    }
}

void kernel_darwin_surfaces_snapshot_save(SnapshotWriter *out, const DarwinAbiState *state) {
    if (!out || !state) return;
    uint32_t count = 0;
    for (const DarwinSurface *s = state->surfaces; s; s = s->next) {
        if (!s->host_id && s->users) ++count;
    }
    snapshot_put_u32(out, count);
    for (const DarwinSurface *s = state->surfaces; s; s = s->next) {
        if (s->host_id || !s->users) continue;
        snapshot_put_u32(out, s->object.index);
        snapshot_put_u32(out, s->object.generation);
        snapshot_put_u32(out, surface_id(s));
        snapshot_put_u64(out, s->mapping);
        snapshot_put_u64(out, s->length);
        snapshot_put_u32(out, s->connection);
        snapshot_put_u32(out, s->read_locks);
        snapshot_put_u32(out, s->write_locks);
        snapshot_put_u32(out, s->users);
        snapshot_put_u32(out, s->pending_unmaps);
        snapshot_put_u32(out, s->last_presented_seed);
        snapshot_put_bytes(out, &s->layout, sizeof(s->layout));
    }
}

int kernel_darwin_surfaces_snapshot_restore(SnapshotReader *in, KernelProcess *process) {
    if (!in || !process) return 0;
    DarwinAbiState *state = kernel_darwin_state(process);
    if (!state) return 0;
    uint32_t count = snapshot_get_u32(in);
    if (in->error || count > 4096) return -LINUX_EINVAL;
    Instance *inst = process->instance;
    if (count && !state->memory_instance) state->memory_instance = inst;
    DarwinSurface **tail = &state->surfaces;
    while (*tail) tail = &(*tail)->next;
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t old_idx = snapshot_get_u32(in);
        uint32_t old_gen = snapshot_get_u32(in);
        uint32_t saved_id = snapshot_get_u32(in);
        uint64_t mapping = snapshot_get_u64(in);
        uint64_t length = snapshot_get_u64(in);
        uint32_t connection = snapshot_get_u32(in);
        uint32_t read_locks = snapshot_get_u32(in);
        uint32_t write_locks = snapshot_get_u32(in);
        uint32_t users = snapshot_get_u32(in);
        uint32_t pending_unmaps = snapshot_get_u32(in);
        uint32_t last_presented_seed = snapshot_get_u32(in);
        DarwinSurfaceLayout layout;
        snapshot_get_bytes(in, &layout, sizeof(layout));
        if (in->error) return in->error;

        KernelObjectId new_id = {0};
        if (old_idx && inst && inst->objects && inst->snapshot_coord) {
            const KernelSnapshotObjectMove *moved =
                snapshot_coord_object_moved(inst->snapshot_coord, old_idx, old_gen);
            if (moved && kernel_object_backing_attach(inst->objects, moved->new_id) == 0)
                new_id = moved->new_id;
        }
        DarwinSurface *s = calloc(1, sizeof(*s));
        if (!s) return -LINUX_ENOMEM;
        s->object = new_id;
        s->guest_id = saved_id;
        if (saved_id && kernel_object_valid(new_id) && inst && inst->objects && inst->fetch_handle) {
            KernelObjectKey key;
            int64_t bh = -1;
            if (!kernel_object_key(inst->objects, new_id, &key) &&
                key.kind == KERNEL_OBJECT_BACKED_SURFACE &&
                !inst->fetch_handle(inst, (int64_t)key.key[0], 0, &bh) && bh >= 0) {
                uint64_t page = process->memory ? process->memory->page_size : 4096;
                DarwinSurfaceMeta *meta = host_memory_map(bh, page);
                if (meta) {
                    meta->guest_id = saved_id;
                    host_memory_unmap(meta, page);
                }
                host_memory_close(bh);
            }
        }
        KernelDarwinShared *dshared = kernel_darwin_shared(inst);
        if (dshared && saved_id) {
            uint32_t cur = atomic_load(&dshared->next_surface_id);
            while (cur < saved_id && !atomic_compare_exchange_weak(&dshared->next_surface_id, &cur, saved_id)) {}
        }
        s->mapping = mapping;
        s->length = length;
        s->connection = connection;
        s->read_locks = read_locks;
        s->write_locks = write_locks;
        s->users = users;
        s->pending_unmaps = pending_unmaps;
        s->last_presented_seed = last_presented_seed;
        s->layout = layout;
        *tail = s;
        tail = &s->next;
    }
    return 0;
}
