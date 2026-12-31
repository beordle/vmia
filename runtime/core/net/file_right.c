// Files in flight between guest processes (file_right.h; refactor/14-unix-sockets.md, section 6):
// taking a descriptor's file as a right, and installing a right as a descriptor, for every carrier.

#include "file_right.h"

#include "core/event/epoll.h"
#include "core/event/shared_pipe.h"
#include "core/fd/fd_table.h"
#include "core/fd/files.h"
#include "core/fs/tmpfs.h"
#include "core/gpu/virtgpu.h"
#include "core/instance/instance.h"
#include "core/linux_errno.h"
#include "core/net/socket.h"
#include "core/net/unix.h"
#include "core/net/unix_socket.h"
#include "core/task/shared_file.h"
#include "core/task/task.h"

unsigned kernel_file_right_retired_kinds(const KernelFileRight *right) {
    unsigned mask = 1u << right->kind;
    if (right->kind == KERNEL_FILE_RIGHT_HANDLE && right->inet) mask |= 1u << KERNEL_FILE_RIGHT_SOCKET;
    return mask;
}

// ---- Taking -------------------------------------------------------------------------------------

// A file whose open file description the instance keeps, by its ID.
static int take_description(const KernelFilePlace *place, const GuestFdResource *resource, KernelFileRight *right) {
    const GuestSockets *sockets = place->sockets;
    KernelObjectId id;
    unsigned kind;
    KernelSharedFile shared;
    int status = sockets->kernel_files ? kernel_shared_file_of(sockets->kernel_files, resource, 1, &shared) : 0;
    if (status < 0) return status;
    if (status) {
        *right = (KernelFileRight){.kind = KERNEL_FILE_RIGHT_STATUS, .maker = (uint8_t)shared.maker,
                                   .mount = shared.mount, .description = shared.id, .identity = shared.identity};
        return 0;
    }
    if (kernel_event_file_id(resource, &id)) kind = KERNEL_FILE_RIGHT_EVENT;
    else if (kernel_shared_fifo_file_id(resource, &id)) kind = KERNEL_FILE_RIGHT_FIFO;
    else {
        int made = kernel_tmpfs_share_file(resource, NULL, 0, &id);
        if (made <= 0) return made ? made : -LINUX_EOPNOTSUPP;
        kind = KERNEL_FILE_RIGHT_TMPFS;
    }
    *right = (KernelFileRight){.kind = (uint8_t)kind, .description = id};
    return 0;
}

// A host file: the broker's hold of its handle, with its description where the instance keeps it
// (KernelFileOps.description) and, for a socket, the INET state the handle alone lacks (the
// guest's mark, tags and bound names).
static int take_host_file(const KernelFilePlace *place, const GuestFdResource *resource, int64_t native,
                          KernelFileRight *right) {
    Instance *instance = place->instance;
    int open_flags = resource->ops && resource->ops->get_flags ? resource->ops->get_flags(resource->metadata)
                                                               : KOPEN_RDWR;
    KernelObjectId shared = {0};
    int inet = guest_socket_resource(*resource);
    if (inet) {
        int described = resource->ops && resource->ops->poll_description && instance->description_files
                            ? resource->ops->poll_description(resource->metadata, 1, &shared) : 0;
        if (described <= 0) return described ? described : -LINUX_EOPNOTSUPP;
    } else if (resource->ops && resource->ops->description && instance->description_files) {
        int described = resource->ops->description(resource->metadata, 1, &shared);
        if (described < 0) return described;
        if (!described) shared = (KernelObjectId){0};
    }
    int64_t hold;
    int error = instance->hold_handle(instance, native, &hold);
    if (error) return error;
    const GuestSockets *sockets = place->sockets;
    *right = (KernelFileRight){
        .kind = KERNEL_FILE_RIGHT_HANDLE, .inet = (uint8_t)inet, .read_only = resource->read_only != 0,
        .open_flags = open_flags < 0 ? KOPEN_RDWR : (unsigned)open_flags,
        .mount = sockets->kernel_files ? kernel_files_mount_key(sockets->kernel_files, resource) : 0,
        .hold = hold, .description = shared};
    return 0;
}

int kernel_file_right_take(const KernelFilePlace *place, GuestFileDescription *description, KernelFileRight *right,
                           int *keep) {
    Instance *instance = place->instance;
    *keep = 0;
    if (guest_file_guard_flags(description) & GUEST_FD_GUARD_SOCKET) return -LINUX_EPERM;
    const GuestFdResource *resource = guest_file_resource(description);
    int64_t native = instance && instance->unix_host_handle ? instance->unix_host_handle(resource)
                   : resource->kind == GUEST_FILE_NATIVE ? (int64_t)resource->handle : -1;
    uint32_t ref;
    unsigned flags;
    if (kernel_unix_file(resource, &ref, &flags)) {
        if (!place->unix_view || kernel_unix_file_view(resource) != place->unix_view) return -LINUX_EOPNOTSUPP;
        *right = (KernelFileRight){.kind = KERNEL_FILE_RIGHT_ENDPOINT, .open_flags = flags, .endpoint = ref};
        return 0;
    }
    if (native >= 0 && instance && instance->hold_handle && instance->open_handle)
        return take_host_file(place, resource, native, right);
    if (resource->kind == GUEST_FILE_SOCKET) {
        KernelObjectId id;
        int error = guest_socket_right_export(resource, &id);
        if (!error) {
            *right = (KernelFileRight){.kind = KERNEL_FILE_RIGHT_SOCKET, .description = id};
            *keep = 1;
            return 0;
        }
        if (error == -LINUX_EOPNOTSUPP && instance && !instance->open_handle) {
            guest_file_retain(description);
            *right = (KernelFileRight){.kind = KERNEL_FILE_RIGHT_LOCAL_DESC, .hold = (int64_t)(uintptr_t)description};
            *keep = 1;
            return 0;
        }
        return error;
    }
    uint32_t dmabuf = kernel_gpu_dmabuf_resource(resource);
    if (dmabuf) {
        *right = (KernelFileRight){.kind = KERNEL_FILE_RIGHT_DMABUF, .endpoint = dmabuf};
        return 0;
    }
    if (!instance || !instance->description_files || !place->unix_view || place->unix_view != instance->unix_sockets)
        return -LINUX_EOPNOTSUPP;
    int error = take_description(place, resource, right);
    if (error == -LINUX_EOPNOTSUPP && !instance->open_handle) {
        // One host process runs every guest process: the description itself travels.
        guest_file_retain(description);
        *right = (KernelFileRight){.kind = KERNEL_FILE_RIGHT_LOCAL_DESC, .hold = (int64_t)(uintptr_t)description};
        error = 0;
    }
    if (!error) *keep = 1;
    return error;
}

void kernel_file_right_untake(Instance *instance, const KernelFileRight *right) {
    if (right->kind == KERNEL_FILE_RIGHT_HANDLE && instance && instance->release_handle)
        instance->release_handle(instance, right->hold);
    else if (right->kind == KERNEL_FILE_RIGHT_LOCAL_DESC)
        guest_file_release((GuestFileDescription *)(uintptr_t)right->hold);
}

// ---- Installing ---------------------------------------------------------------------------------

// This process's file of a received description, from its kind of right; the process holds the
// description.
static int adopt_description(const KernelFilePlace *place, const KernelFileRight *right, GuestFdResource *out) {
    const GuestSockets *sockets = place->sockets;
    Instance *instance = place->instance;
    KernelObjectId id = right->description;
    switch (right->kind) {
    case KERNEL_FILE_RIGHT_EVENT: return kernel_event_file_adopt(instance, sockets->files->epolls, id, out);
    case KERNEL_FILE_RIGHT_FIFO: return kernel_shared_fifo_adopt(instance, id, out);
    case KERNEL_FILE_RIGHT_STATUS: {
        KernelSharedFile file = {.maker = right->maker, .mount = right->mount, .id = id, .identity = right->identity};
        KernelTask *task = kernel_current;
        return sockets->kernel_files ? kernel_shared_file_adopt(sockets->kernel_files, task ? task->process : NULL,
                                                                &file, out)
                                     : -LINUX_EOPNOTSUPP;
    }
    default: return -LINUX_EOPNOTSUPP;
    }
}

// The carrier's reference keeps the record live while a fresh process hold is installed. A local
// alias shares the existing wrapper, which already owns the process's single hold.
// Under the process's adopt lock (core/fd/fd_table.h).
static int install_description_adopting(const KernelFilePlace *place, const KernelFileRight *right,
                                        unsigned flags) {
    Instance *instance = place->instance;
    GuestFdTable *files = place->sockets->files;
    KernelObjectId id = right->description;
    GuestFileDescription *wrapper = guest_description_find(instance->description_files, id.index);
    if (wrapper) {
        int fd = guest_fd_add_file(files, wrapper, flags);
        if (fd >= 0) kernel_object_right_installed(instance->objects, id);
        return fd;
    }
    KernelObjects *objects = instance->objects;
    int error = kernel_object_hold(objects, id, objects->processes->self, 0);
    if (error) return error;
    GuestFdResource resource;
    error = adopt_description(place, right, &resource);
    if (error) {
        kernel_object_put(objects, id);
        return error;
    }
    int fd = guest_fd_add(files, resource, flags);
    if (fd >= 0) kernel_object_right_installed(objects, id);
    return fd;
}

static int install_description(const KernelFilePlace *place, const KernelFileRight *right, unsigned flags) {
    Instance *instance = place->instance;
    if (!instance || !instance->description_files) return -LINUX_EOPNOTSUPP;
    guest_description_adopt_lock(instance->description_files);
    int fd = install_description_adopting(place, right, flags);
    guest_description_adopt_unlock(instance->description_files);
    return fd;
}

// A host file in flight (KERNEL_FILE_RIGHT_HANDLE): the broker's copy of its handle, this process's
// file of the mount that opened it in the sender again, and, with `wrappers`, of the description it
// was there (KernelFileOps.join_description): this process's file of that description when it has
// one already, whose handle the broker's copy is not needed for.
static int install_host_file(const KernelFilePlace *place, const KernelFileRight *right, unsigned flags,
                             int take_hold, int *hold_taken, GuestDescriptionFiles *wrappers) {
    Instance *instance = place->instance;
    const GuestSockets *sockets = place->sockets;
    KernelObjectId id = right->description;
    KernelObjects *objects = instance->objects;
    GuestFileDescription *wrapper = wrappers ? guest_description_find(wrappers, id.index) : NULL;
    if (wrapper) {
        int fd = guest_fd_add_file(sockets->files, wrapper, flags);
        if (fd >= 0) kernel_object_right_installed(objects, id);
        return fd;
    }
    int64_t handle;
    int error = instance->fetch_handle(instance, right->hold, take_hold, &handle);
    if (error) return error;
    *hold_taken = take_hold;
    GuestFdResource resource;
    if (right->inet) {
        error = guest_socket_right_adopt(sockets, instance, id, (uintptr_t)handle, &resource);
        int fd = error ? error : guest_fd_add(sockets->files, resource, flags);
        if (fd >= 0) kernel_object_right_installed(objects, id);
        return fd;
    }
    // A file of a mount: that mount's file again, as it was in the sender.
    error = right->mount && sockets->kernel_files
                ? kernel_files_adopt(sockets->kernel_files, right->mount, handle, right->open_flags, &resource)
                : -LINUX_ENOENT;
    if (error == -LINUX_ENOENT) error = instance->open_handle(instance, handle, right->open_flags, &resource);
    if (!error) resource.read_only = right->read_only;
    int joined = 0;
    if (!error && wrappers && resource.ops && resource.ops->join_description &&
        !kernel_object_hold(objects, id, objects->processes->self, 0)) {
        joined = !resource.ops->join_description(resource.metadata, instance, id);
        if (!joined) kernel_object_put(objects, id);
    }
    int fd = error ? error : guest_fd_add(sockets->files, resource, flags);
    if (fd >= 0 && joined) kernel_object_right_installed(objects, id);
    return fd;
}

int kernel_file_right_install(const KernelFilePlace *place, const KernelFileRight *right, unsigned fd_flags,
                              int take_hold, int *hold_taken) {
    Instance *instance = place->instance;
    GuestFdTable *files = place->sockets->files;
    *hold_taken = 0;
    switch (right->kind) {
    case KERNEL_FILE_RIGHT_ENDPOINT:
        return place->unix_view ? kernel_unix_install_right(place->unix_view, files, right->endpoint, right->open_flags,
                                                            (fd_flags & GUEST_FD_CLOEXEC) != 0)
                                : -LINUX_EOPNOTSUPP;
    case KERNEL_FILE_RIGHT_SOCKET:
        return guest_socket_right_install(place->sockets, instance, right->description, fd_flags);
    case KERNEL_FILE_RIGHT_TMPFS:
        return kernel_tmpfs_install_right(instance, files, right->description, fd_flags);
    case KERNEL_FILE_RIGHT_DMABUF:
        return kernel_gpu_dmabuf_install_right(instance, files, right->endpoint, fd_flags);
    case KERNEL_FILE_RIGHT_LOCAL_DESC: {
        GuestFileDescription *description = (GuestFileDescription *)(uintptr_t)right->hold;
        return description ? guest_fd_add_file(files, guest_file_retain(description), fd_flags) : -LINUX_EBADF;
    }
    case KERNEL_FILE_RIGHT_HANDLE: {
        if (!instance || !instance->fetch_handle || !instance->open_handle) return -LINUX_EOPNOTSUPP;
        // A host file whose description is the instance's: finding this process's file of it, or
        // else making one, is one step (core/fd/fd_table.h, guest_description_adopt_lock).
        GuestDescriptionFiles *wrappers = kernel_object_valid(right->description) ? instance->description_files : NULL;
        if (wrappers) guest_description_adopt_lock(wrappers);
        int fd = install_host_file(place, right, fd_flags, take_hold, hold_taken, wrappers);
        if (wrappers) guest_description_adopt_unlock(wrappers);
        return fd;
    }
    default:
        return install_description(place, right, fd_flags);
    }
}

// ---- A carrier's own hold -----------------------------------------------------------------------

int kernel_file_right_hold(Instance *instance, const KernelFileRight *right) {
    if (right->kind == KERNEL_FILE_RIGHT_ENDPOINT)
        return instance->unix_sockets
                   ? kernel_unix_hold(instance->unix_sockets, right->endpoint, KERNEL_TRANSPORT_OWNER_PID)
                   : -LINUX_EOPNOTSUPP;
    return kernel_file_right_has_description(right) ? kernel_object_inflight_take(instance->objects, right->description)
                                                    : 0;
}

void kernel_file_right_release(Instance *instance, const KernelFileRight *right) {
    if (right->kind == KERNEL_FILE_RIGHT_ENDPOINT) {
        if (instance->unix_sockets)
            kernel_unix_drop(instance->unix_sockets, right->endpoint, KERNEL_TRANSPORT_OWNER_PID);
        return;
    }
    if (kernel_file_right_has_description(right) && kernel_object_inflight_drop(instance->objects, right->description)) {
        // The description ended in flight: what the instance keeps of it goes (instance_local.c).
        KernelTransport *view = instance->unix_sockets;
        if (view && view->reap_descriptions) view->reap_descriptions(view->context, kernel_file_right_retired_kinds(right));
    }
    kernel_file_right_untake(instance, right);
}
