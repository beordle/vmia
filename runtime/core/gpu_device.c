#include "gpu_device.h"

#include <string.h>

static const unsigned char checkpoint_header[] = {'V', 'G', 'P', 1};

uint64_t gpu_device_attach(GpuDevice *device) {
    if (!gpu_device_can_attach(device)) return 0;
    device->phase = GPU_DEVICE_ATTACHED;
    return ++device->generation;
}

bool gpu_device_can_attach(const GpuDevice *device) {
    return (device->phase == GPU_DEVICE_ABSENT || device->phase == GPU_DEVICE_REATTACHING) &&
           device->generation < UINT64_MAX;
}

bool gpu_device_accepts_work(const GpuDevice *device, uint64_t generation) {
    return device->phase == GPU_DEVICE_ATTACHED && device->generation == generation;
}

bool gpu_device_begin_remove(GpuDevice *device, uint64_t generation) {
    if (!gpu_device_accepts_work(device, generation)) return false;
    device->phase = GPU_DEVICE_DRAINING;
    return true;
}

bool gpu_device_drained(GpuDevice *device, uint64_t generation) {
    if (device->phase != GPU_DEVICE_DRAINING || device->generation != generation) return false;
    device->phase = GPU_DEVICE_REMOVING;
    return true;
}

bool gpu_device_removed(GpuDevice *device, uint64_t generation) {
    if (device->phase != GPU_DEVICE_REMOVING || device->generation != generation) return false;
    device->phase = GPU_DEVICE_ABSENT;
    return true;
}

bool gpu_device_backend_lost(GpuDevice *device, uint64_t generation) {
    if (!gpu_device_accepts_work(device, generation)) return false;
    device->phase = GPU_DEVICE_RECOVERING;
    return true;
}

bool gpu_device_recovery_ready(GpuDevice *device, uint64_t generation) {
    if (device->phase != GPU_DEVICE_RECOVERING || device->generation != generation) return false;
    device->phase = GPU_DEVICE_REATTACHING;
    return true;
}

bool gpu_device_checkpoint_begin(GpuDevice *device, unsigned char out[GPU_DEVICE_CHECKPOINT_SIZE]) {
    if (device->phase != GPU_DEVICE_ABSENT) return false;

    memcpy(out, checkpoint_header, sizeof(checkpoint_header));
    for (size_t i = 0; i < sizeof(device->generation); ++i)
        out[sizeof(checkpoint_header) + i] = (unsigned char)(device->generation >> (i * 8));
    device->phase = GPU_DEVICE_CHECKPOINT_HELD;
    return true;
}

bool gpu_device_checkpoint_restore(GpuDevice *device, const unsigned char *record, size_t length) {
    if (device->phase != GPU_DEVICE_ABSENT || device->generation != 0 ||
        length != GPU_DEVICE_CHECKPOINT_SIZE || memcmp(record, checkpoint_header, sizeof(checkpoint_header)))
        return false;

    uint64_t generation = 0;
    for (size_t i = 0; i < sizeof(generation); ++i)
        generation |= (uint64_t)record[sizeof(checkpoint_header) + i] << (i * 8);
    device->generation = generation;
    device->phase = GPU_DEVICE_CHECKPOINT_HELD;
    return true;
}

bool gpu_device_checkpoint_release(GpuDevice *device) {
    if (device->phase != GPU_DEVICE_CHECKPOINT_HELD) return false;
    device->phase = GPU_DEVICE_ABSENT;
    return true;
}
