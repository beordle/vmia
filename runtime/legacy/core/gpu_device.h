#ifndef ELF_RUNTIME_CORE_GPU_DEVICE_H
#define ELF_RUNTIME_CORE_GPU_DEVICE_H

#include "device_slot.h"

typedef DeviceSlotPhase GpuDevicePhase;
typedef DeviceSlot GpuDevice;

#define GPU_DEVICE_ABSENT DEVICE_SLOT_ABSENT
#define GPU_DEVICE_ATTACHED DEVICE_SLOT_ATTACHED
#define GPU_DEVICE_DRAINING DEVICE_SLOT_DRAINING
#define GPU_DEVICE_REMOVING DEVICE_SLOT_REMOVING
#define GPU_DEVICE_CHECKPOINT_HELD DEVICE_SLOT_CHECKPOINT_HELD
#define GPU_DEVICE_RECOVERING DEVICE_SLOT_RECOVERING
#define GPU_DEVICE_REATTACHING DEVICE_SLOT_REATTACHING

// Commit a prepared backend and return its session-local generation. Zero
// means the slot is unavailable. Scope device handles and async replies to the
// owning session and this generation.
uint64_t gpu_device_attach(GpuDevice *device);
bool gpu_device_can_attach(const GpuDevice *device);
bool gpu_device_accepts_work(const GpuDevice *device, uint64_t generation);

// Stop admitting work. The backend settles outstanding work or reports it lost,
// then calls drained. This invalidates the old device and permits the guest
// adapter to report removal. Call removed once the guest side is safe to save.
// A stale or out-of-order acknowledgment leaves the slot unchanged.
bool gpu_device_begin_remove(GpuDevice *device, uint64_t generation);
bool gpu_device_drained(GpuDevice *device, uint64_t generation);
bool gpu_device_removed(GpuDevice *device, uint64_t generation);

// Unexpected loss invalidates the generation immediately. After clients retire
// their old device, the controller can try to attach a replacement. A failed
// backend start leaves the slot ready to retry with the same pending generation.
bool gpu_device_backend_lost(GpuDevice *device, uint64_t generation);
bool gpu_device_recovery_ready(GpuDevice *device, uint64_t generation);

enum { GPU_DEVICE_CHECKPOINT_SIZE = DEVICE_SLOT_RECORD_SIZE };

// Saving requires an empty slot. The versioned record stores only the last
// generation, in little-endian order. Hold the slot empty during session capture.
bool gpu_device_checkpoint_begin(GpuDevice *device, unsigned char out[GPU_DEVICE_CHECKPOINT_SIZE]);

// Restore into a fresh slot. Keep it empty until the destination session is ready.
bool gpu_device_checkpoint_restore(GpuDevice *device, const unsigned char *record, size_t length);

// Release after capture (including abort) or after the destination is ready.
// With no subsequent attach, the session continues with an empty slot.
bool gpu_device_checkpoint_release(GpuDevice *device);

#endif
