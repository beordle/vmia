#include "gpu_device.h"

uint64_t gpu_device_attach(GpuDevice *device) {
    return device_slot_attach(device);
}

bool gpu_device_can_attach(const GpuDevice *device) {
    return device_slot_can_attach(device);
}

bool gpu_device_accepts_work(const GpuDevice *device, uint64_t generation) {
    return device_slot_accepts_work(device, generation);
}

bool gpu_device_begin_remove(GpuDevice *device, uint64_t generation) {
    return device_slot_begin_remove(device, generation);
}

bool gpu_device_drained(GpuDevice *device, uint64_t generation) {
    return device_slot_drained(device, generation);
}

bool gpu_device_removed(GpuDevice *device, uint64_t generation) {
    return device_slot_removed(device, generation);
}

bool gpu_device_backend_lost(GpuDevice *device, uint64_t generation) {
    return device_slot_backend_lost(device, generation);
}

bool gpu_device_recovery_ready(GpuDevice *device, uint64_t generation) {
    return device_slot_recovery_ready(device, generation);
}

bool gpu_device_checkpoint_begin(GpuDevice *device, unsigned char out[GPU_DEVICE_CHECKPOINT_SIZE]) {
    return device_slot_checkpoint_begin(device, DEVICE_SLOT_GPU_RECORD, out);
}

bool gpu_device_checkpoint_restore(GpuDevice *device, const unsigned char *record, size_t length) {
    return device_slot_checkpoint_restore(device, DEVICE_SLOT_GPU_RECORD, record, length);
}

bool gpu_device_checkpoint_release(GpuDevice *device) {
    return device_slot_checkpoint_release(device);
}
