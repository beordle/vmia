#ifndef VMIA_CORE_INSTANCE_CAMERA_H
#define VMIA_CORE_INSTANCE_CAMERA_H

#include "core/event/wake.h"
#include "core/fd/fd_table.h"
#include "core/guest.h"
#include "device_slot.h"

#include <stdatomic.h>

struct Instance;

enum { KERNEL_CAMERA_EVENTS = 32, KERNEL_CAMERA_MAJOR = 81 };
enum { KERNEL_CAMERA_WIDTH = 64, KERNEL_CAMERA_HEIGHT = 48,
       KERNEL_CAMERA_FRAME_SIZE = KERNEL_CAMERA_WIDTH * KERNEL_CAMERA_HEIGHT * 2 };
#define KERNEL_CAMERA_SYSFS_PATH "devices/virtual/video4linux/video0"

typedef struct {
    _Atomic uint32_t lock;
    DeviceSlot device;
    KernelWakePoint changed;
    uint64_t event_head;
    uint8_t events[KERNEL_CAMERA_EVENTS]; // 1 is attach, 0 is detach
} KernelCamera;

// These calls operate on the instance's single simulated USB capture slot. A
// host control command owns the physical-presence changes.
int kernel_camera_set(struct Instance *instance, bool present);
uint64_t kernel_camera_generation(struct Instance *instance);
uint64_t kernel_camera_event_head(struct Instance *instance);
int kernel_camera_event_read(struct Instance *instance, uint64_t *cursor,
                             uint64_t *sequence, bool *present, bool peek);
bool kernel_camera_event_pending(struct Instance *instance, uint64_t cursor);

int kernel_camera_checkpoint_begin(struct Instance *instance, unsigned char record[DEVICE_SLOT_RECORD_SIZE],
                                   bool *has_record, uint64_t *event_head);
int kernel_camera_checkpoint_restore(struct Instance *instance, const unsigned char *record, size_t length,
                                     uint64_t event_head);
void kernel_camera_checkpoint_end(struct Instance *instance);

int kernel_camera_open(struct Instance *instance, unsigned flags, GuestFdResource *out);
void kernel_camera_stat(KernelStat *status);
bool kernel_camera_file(const GuestFdResource *file);
int64_t kernel_camera_ioctl(const GuestFdResource *file, const GuestMemory *memory,
                            uint32_t request, uint64_t address);
extern const struct KernelSnapshotFileKind kernel_camera_snapshot_kind;

#endif
