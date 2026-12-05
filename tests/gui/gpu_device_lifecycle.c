/* Build with: cc -std=c11 -Wall -Wextra -Werror tests/gui/gpu_device_lifecycle.c runtime/legacy/core/gpu_device.c -o gpu-device-test */
#include "../../runtime/legacy/core/gpu_device.h"

// The assertions also drive the transitions when built with optimization.
#undef NDEBUG
#include <assert.h>
#include <stdio.h>
#include <string.h>

static void migrate_after_removal(void) {
    GpuDevice source = {0}, destination = {0};
    unsigned char record[GPU_DEVICE_CHECKPOINT_SIZE];
    const unsigned char expected[] = {'V', 'G', 'P', 1, 1, 0, 0, 0, 0, 0, 0, 0};
    assert(!gpu_device_accepts_work(&source, 0));
    uint64_t first = gpu_device_attach(&source);
    assert(first == 1 && gpu_device_accepts_work(&source, first));
    assert(!gpu_device_attach(&source));
    assert(!gpu_device_checkpoint_begin(&source, record));
    assert(!gpu_device_begin_remove(&source, first + 1));
    assert(!gpu_device_drained(&source, first));
    assert(!gpu_device_removed(&source, first));

    assert(gpu_device_begin_remove(&source, first));
    assert(!gpu_device_accepts_work(&source, first));
    assert(!gpu_device_checkpoint_begin(&source, record));
    assert(!gpu_device_removed(&source, first));
    assert(!gpu_device_drained(&source, first + 1));
    assert(gpu_device_drained(&source, first));
    assert(!gpu_device_checkpoint_begin(&source, record));
    assert(!gpu_device_removed(&source, first + 1));
    assert(gpu_device_removed(&source, first));

    assert(gpu_device_checkpoint_begin(&source, record));
    assert(memcmp(record, expected, sizeof(record)) == 0);
    assert(!gpu_device_attach(&source));
    assert(!gpu_device_checkpoint_begin(&source, record));
    assert(gpu_device_checkpoint_release(&source));
    assert(!gpu_device_checkpoint_release(&source));
    assert(gpu_device_attach(&source) == first + 1);

    assert(gpu_device_checkpoint_restore(&destination, record, sizeof(record)));
    assert(!gpu_device_attach(&destination));
    assert(gpu_device_checkpoint_release(&destination));
    assert(destination.phase == GPU_DEVICE_ABSENT);
    assert(!gpu_device_accepts_work(&destination, first));
    assert(!gpu_device_checkpoint_restore(&destination, record, sizeof(record)));

    uint64_t second = gpu_device_attach(&destination);
    assert(second == first + 1 && gpu_device_accepts_work(&destination, second));
    assert(!gpu_device_accepts_work(&destination, first));
    assert(!gpu_device_begin_remove(&destination, first));
    assert(gpu_device_begin_remove(&destination, second));
    assert(!gpu_device_drained(&destination, first));
    assert(gpu_device_drained(&destination, second));
    assert(!gpu_device_removed(&destination, first));
    assert(gpu_device_removed(&destination, second));
}

static void restore_portable_record(void) {
    GpuDevice restored = {0};
    unsigned char record[GPU_DEVICE_CHECKPOINT_SIZE] = {'V', 'G', 'P', 1, 1, 2, 3, 4, 5, 6, 7, 8};
    assert(!gpu_device_checkpoint_restore(&restored, record, sizeof(record) - 1));
    record[3] = 2;
    assert(!gpu_device_checkpoint_restore(&restored, record, sizeof(record)));
    record[3] = 1;
    assert(gpu_device_checkpoint_restore(&restored, record, sizeof(record)));
    assert(!gpu_device_checkpoint_restore(&restored, record, sizeof(record)));
    assert(gpu_device_checkpoint_release(&restored));
    assert(gpu_device_attach(&restored) == UINT64_C(0x0807060504030202));
}

static void save_empty_slot(void) {
    GpuDevice device = {0}, restored = {0};
    unsigned char record[GPU_DEVICE_CHECKPOINT_SIZE];
    assert(gpu_device_checkpoint_begin(&device, record));
    assert(gpu_device_checkpoint_restore(&restored, record, sizeof(record)));
    assert(gpu_device_checkpoint_release(&restored));
    assert(gpu_device_attach(&restored) == 1);
}

static void reject_generation_wraparound(void) {
    GpuDevice device = {0};
    const unsigned char record[] = {'V', 'G', 'P', 1, 255, 255, 255, 255, 255, 255, 255, 255};
    assert(gpu_device_checkpoint_restore(&device, record, sizeof(record)));
    assert(gpu_device_checkpoint_release(&device));
    assert(!gpu_device_attach(&device));
    assert(device.phase == GPU_DEVICE_ABSENT);
}

static void recover_after_backend_loss(void) {
    GpuDevice device = {0};
    unsigned char record[GPU_DEVICE_CHECKPOINT_SIZE];
    uint64_t old = gpu_device_attach(&device);
    assert(old == 1 && !gpu_device_backend_lost(&device, old + 1));
    assert(gpu_device_backend_lost(&device, old));
    assert(!gpu_device_backend_lost(&device, old));
    assert(!gpu_device_accepts_work(&device, old));
    assert(!gpu_device_attach(&device));
    assert(!gpu_device_checkpoint_begin(&device, record));
    assert(!gpu_device_recovery_ready(&device, old + 1));
    assert(gpu_device_recovery_ready(&device, old));
    assert(gpu_device_can_attach(&device) && device.generation == old);
    assert(!gpu_device_checkpoint_begin(&device, record));
    uint64_t replacement = gpu_device_attach(&device);
    assert(replacement == old + 1 && gpu_device_accepts_work(&device, replacement));
    assert(!gpu_device_accepts_work(&device, old));
    assert(!gpu_device_recovery_ready(&device, old));
}

static void snapshot_after_usb_camera_unplug(void) {
    DeviceSlot source = {0}, destination = {0};
    GpuDevice gpu = {0};
    unsigned char record[DEVICE_SLOT_RECORD_SIZE];
    uint64_t old = device_slot_attach(&source);

    assert(old && device_slot_accepts_work(&source, old));
    assert(device_slot_backend_lost(&source, old));
    assert(!device_slot_accepts_work(&source, old)); // Late frames are immediately stale.
    assert(!device_slot_checkpoint_begin(&source, DEVICE_SLOT_CAMERA_RECORD, record));
    assert(!device_slot_loss_retired(&source, old + 1));
    assert(device_slot_loss_retired(&source, old));

    assert(device_slot_checkpoint_begin(&source, DEVICE_SLOT_CAMERA_RECORD, record));
    assert(!device_slot_attach(&source)); // Plug notification may arrive while saving.
    assert(!gpu_device_checkpoint_restore(&gpu, record, sizeof(record)));
    assert(device_slot_checkpoint_restore(&destination, DEVICE_SLOT_CAMERA_RECORD, record, sizeof(record)));
    assert(!device_slot_attach(&destination)); // Destination devices wait for session readiness.
    assert(device_slot_checkpoint_release(&destination));
    assert(!device_slot_accepts_work(&destination, old)); // No camera available at the destination.

    uint64_t replacement = device_slot_attach(&destination);
    assert(replacement == old + 1);
    assert(device_slot_accepts_work(&destination, replacement));
    assert(!device_slot_accepts_work(&destination, old));
    assert(!device_slot_backend_lost(&destination, old));
    assert(device_slot_checkpoint_release(&source)); // Abort can reattach the source too.
    assert(device_slot_attach(&source) == old + 1);
}

int main(void) {
    migrate_after_removal();
    restore_portable_record();
    save_empty_slot();
    reject_generation_wraparound();
    recover_after_backend_loss();
    snapshot_after_usb_camera_unplug();
    puts("GPU lifecycle and USB camera unplug/checkpoint model passed");
    return 0;
}
