#include "core/fd/shared_status.h"

#include "core/errno_map.h"
#include "core/instance/instance.h"

void kernel_shared_status_init(KernelSharedStatus *status, unsigned flags, uint64_t identity) {
    *status = (KernelSharedStatus){.flags = flags, .identity = identity};
}

unsigned kernel_shared_status_flags(const KernelSharedStatus *status) {
    return status->status ? atomic_load_explicit(&status->status->flags, memory_order_relaxed) : status->flags;
}

void kernel_shared_status_set_flags(KernelSharedStatus *status, unsigned mask, unsigned flags) {
    if (!status->status) {
        status->flags = (status->flags & ~mask) | (flags & mask);
        return;
    }
    uint32_t old = atomic_load_explicit(&status->status->flags, memory_order_relaxed);
    while (!atomic_compare_exchange_weak(&status->status->flags, &old, (old & ~mask) | (flags & mask))) {}
}

uint64_t kernel_shared_status_identity(const KernelSharedStatus *status) {
    return status->status ? atomic_load_explicit(&status->status->identity, memory_order_relaxed) : status->identity;
}

void kernel_shared_status_set_identity(KernelSharedStatus *status, uint64_t identity) {
    if (status->status) atomic_store(&status->status->identity, identity);
    else status->identity = identity;
}

uint64_t kernel_shared_status_position(const KernelSharedStatus *status) {
    return status->status ? atomic_load_explicit(&status->status->position, memory_order_relaxed) : status->position;
}

void kernel_shared_status_set_position(KernelSharedStatus *status, uint64_t position) {
    if (status->status) atomic_store_explicit(&status->status->position, position, memory_order_relaxed);
    else status->position = position;
}

int kernel_shared_status_share(KernelSharedStatus *status, Instance *instance, int create, KernelObjectId *id) {
    if (!status->status) {
        if (!create || !instance || !instance->objects || !instance->description_files) return 0;
        int error = kernel_description_status_create(instance->objects, status->flags, status->identity, &status->id,
                                                     &status->status);
        if (error) return error;
        atomic_store_explicit(&status->status->position, status->position, memory_order_relaxed);
        status->objects = instance->objects;
        status->wrappers = instance->description_files;
        if (status->wrapper) guest_description_publish(status->wrappers, status->id.index, status->wrapper);
    }
    *id = status->id;
    return 1;
}

int kernel_shared_status_adopt(KernelSharedStatus *status, Instance *instance, KernelObjectId id) {
    KernelDescriptionStatus *shared = instance && instance->description_files
                                          ? kernel_description_status(instance->objects, id) : NULL;
    if (!shared) return -LINUX_ESTALE;
    *status = (KernelSharedStatus){.objects = instance->objects, .id = id, .status = shared,
                                   .wrappers = instance->description_files};
    return 0;
}

void kernel_shared_status_created(KernelSharedStatus *status, GuestFileDescription *wrapper) {
    status->wrapper = wrapper;
    if (status->status) guest_description_publish(status->wrappers, status->id.index, wrapper);
}

int kernel_shared_status_fork_prepare(KernelSharedStatus *status, Instance *instance, int32_t child, int undo) {
    KernelObjectId id;
    int shared = undo ? status->status != NULL : kernel_shared_status_share(status, instance, 1, &id);
    return shared > 0 ? kernel_object_hold(status->objects, status->id, child, undo) : shared;
}

void kernel_shared_status_close(KernelSharedStatus *status) {
    if (!status->status) return;
    if (status->wrapper) guest_description_forget(status->wrappers, status->id.index, status->wrapper);
    kernel_object_put(status->objects, status->id);
    status->status = NULL;
}
