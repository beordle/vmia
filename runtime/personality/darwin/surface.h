#ifndef VMIA_CORE_DARWIN_SURFACE_H
#define VMIA_CORE_DARWIN_SURFACE_H

#include "abi/darwin/iokit.h"
#include "personality/darwin/syscall.h"

uint32_t kernel_darwin_surface_create(struct KernelTask *task, const DarwinHost *darwin, uint32_t connection,
                                     const DarwinSurfaceLayout *layout, DarwinSurfaceInfo *info);
uint32_t kernel_darwin_surface_lookup(struct KernelTask *task, const DarwinHost *darwin, uint32_t connection,
                                     KernelObjectId object, DarwinSurfaceInfo *info);
KernelObjectId kernel_darwin_surface_find(const DarwinAbiState *state, uint32_t connection, uint32_t id);
uint32_t kernel_darwin_surface_window_id(const DarwinAbiState *state, uint32_t connection, uint32_t id);
int kernel_darwin_surface_layout(struct KernelTask *task, uint32_t id, DarwinSurfaceLayout *out);
uint32_t kernel_darwin_scanout_present(struct KernelTask *task, const DarwinHost *darwin, uint32_t id);
uint32_t kernel_darwin_scanout_copy(struct KernelTask *task, KernelObjectId *surface);
void kernel_darwin_surface_cancel_view(struct KernelTask *task, uint32_t connection, uint32_t id);
uint32_t kernel_darwin_surface_trap(struct KernelTask *task, uint32_t connection,
                                   const uint64_t args[8]);
uint32_t kernel_darwin_surface_drop(struct KernelTask *task, uint32_t connection, uint32_t id);
void kernel_darwin_surface_forget(DarwinAbiState *state, int release);
int kernel_darwin_surface_send(struct KernelTask *task, const DarwinHost *darwin, KernelObjectId object,
                               uint32_t *endpoint);
int kernel_darwin_surface_backing_fd(struct KernelTask *task, uint64_t guest_va,
                                     int *out_fd, uint64_t *out_offset, uint64_t *out_total_size);
int kernel_darwin_surface_present_object(struct KernelTask *task, KernelObjectId object);
int kernel_darwin_surface_present_object_for_window(struct KernelTask *task, KernelObjectId object, uint32_t window_id);
int kernel_darwin_surface_present_dirty(struct KernelTask *task, uint32_t window_id);

struct SnapshotWriter;
struct SnapshotReader;
struct KernelProcess;
void kernel_darwin_surfaces_snapshot_save(struct SnapshotWriter *out, const DarwinAbiState *state);
int kernel_darwin_surfaces_snapshot_restore(struct SnapshotReader *in, struct KernelProcess *process);

#endif
