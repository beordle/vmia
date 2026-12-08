#include "core/instance/camera.h"
#include "core/instance/instance.h"
#include "core/linux_errno.h"
#include "core/fd/fd_events.h"
#include "core/snapshot/snapshot.h"
#include "core/task/sys_cred.h"
#include "core/task/task.h"

#include <stdlib.h>
#include <string.h>

// The simulator generates a complete YUYV frame on demand. There is no host
// capture queue or frame buffer to serialize.
enum { VIDEO_CAPTURE = 1, FOURCC_YUYV = 0x56595559, FIELD_NONE = 1,
       CAP_VIDEO_CAPTURE = 1, CAP_READWRITE = 0x01000000 };
#define VIDIOC_QUERYCAP UINT32_C(0x80685600)
#define VIDIOC_ENUM_FMT UINT32_C(0xc0405602)
#define VIDIOC_G_FMT UINT32_C(0xc0d05604)
#define VIDIOC_S_FMT UINT32_C(0xc0d05605)
#define VIDIOC_TRY_FMT UINT32_C(0xc0d05640)

static KernelCamera *lock_camera(Instance *instance) {
    if (!instance || !instance->camera) return NULL;
    KernelCamera *camera = instance->camera;
    kernel_ptable_lock_word(instance->processes, &camera->lock);
    return camera;
}

static void unlock_camera(KernelCamera *camera) { kernel_ptable_unlock_word(&camera->lock); }

int kernel_camera_set(Instance *instance, bool present) {
    KernelCamera *camera = lock_camera(instance);
    if (!camera) return -LINUX_ENODEV;
    DeviceSlot *device = &camera->device;
    int error = 0;
    bool changed = false;
    if (device->phase == DEVICE_SLOT_CHECKPOINT_HELD) {
        error = -LINUX_EBUSY;
    } else if (present && device->phase != DEVICE_SLOT_ATTACHED) {
        changed = device_slot_attach(device) != 0;
        if (!changed) error = device->generation == UINT64_MAX ? -LINUX_EOVERFLOW : -LINUX_EBUSY;
    } else if (!present && device->phase == DEVICE_SLOT_ATTACHED) {
        uint64_t generation = device->generation;
        // The simulator owns no asynchronous buffers. Once work is invalidated
        // there is nothing outstanding before publishing the removal.
        changed = device_slot_backend_lost(device, generation) &&
                  device_slot_loss_retired(device, generation);
    }
    if (changed) {
        camera->events[camera->event_head % KERNEL_CAMERA_EVENTS] = present;
        ++camera->event_head;
    }
    unlock_camera(camera);
    if (changed && instance->wake)
        kernel_wake_notify(instance->wake, &camera->changed, GUEST_EVENT_IN | GUEST_EVENT_HUP);
    if (changed && instance->wake && instance->uevents)
        kernel_wake_notify(instance->wake, &instance->uevents->changed, GUEST_EVENT_IN);
    return error;
}

uint64_t kernel_camera_generation(Instance *instance) {
    KernelCamera *camera = lock_camera(instance);
    if (!camera) return 0;
    uint64_t generation = camera->device.phase == DEVICE_SLOT_ATTACHED ? camera->device.generation : 0;
    unlock_camera(camera);
    return generation;
}

uint64_t kernel_camera_event_head(Instance *instance) {
    KernelCamera *camera = lock_camera(instance);
    if (!camera) return 0;
    uint64_t head = camera->event_head;
    unlock_camera(camera);
    return head;
}

bool kernel_camera_event_pending(Instance *instance, uint64_t cursor) {
    return kernel_camera_event_head(instance) != cursor;
}

int kernel_camera_event_read(Instance *instance, uint64_t *cursor, uint64_t *sequence, bool *present, bool peek) {
    KernelCamera *camera = lock_camera(instance);
    if (!camera) return -LINUX_EAGAIN;
    int error = 0;
    if (*cursor == camera->event_head) {
        error = -LINUX_EAGAIN;
    } else if (camera->event_head - *cursor > KERNEL_CAMERA_EVENTS) {
        *cursor = camera->event_head - KERNEL_CAMERA_EVENTS;
        error = -LINUX_ENOBUFS;
    } else {
        *present = camera->events[*cursor % KERNEL_CAMERA_EVENTS] != 0;
        *sequence = *cursor + 1;
        if (!peek) ++*cursor;
    }
    unlock_camera(camera);
    return error;
}

int kernel_camera_checkpoint_begin(Instance *instance, unsigned char record[DEVICE_SLOT_RECORD_SIZE], bool *has_record,
                                   uint64_t *event_head) {
    *has_record = false;
    *event_head = 0;
    KernelCamera *camera = lock_camera(instance);
    if (!camera) return 0;
    bool held = device_slot_checkpoint_begin(&camera->device, DEVICE_SLOT_CAMERA_RECORD, record);
    *has_record = held && camera->device.generation != 0;
    *event_head = camera->event_head;
    unlock_camera(camera);
    return held ? 0 : -LINUX_EBUSY;
}

int kernel_camera_checkpoint_restore(Instance *instance, const unsigned char *record, size_t length,
                                     uint64_t event_head) {
    KernelCamera *camera = lock_camera(instance);
    if (!camera) return -LINUX_ENODEV;
    bool restored = device_slot_checkpoint_restore(&camera->device, DEVICE_SLOT_CAMERA_RECORD, record, length);
    if (restored) camera->event_head = event_head;
    unlock_camera(camera);
    return restored ? 0 : -LINUX_EINVAL;
}

void kernel_camera_checkpoint_end(Instance *instance) {
    KernelCamera *camera = lock_camera(instance);
    if (!camera) return;
    device_slot_checkpoint_release(&camera->device);
    unlock_camera(camera);
}

typedef struct {
    Instance *instance;
    KernelWakeWatch watch;
    uint64_t generation;
    uint32_t frame;
    unsigned flags;
} CameraFile;

static bool online(const CameraFile *file) {
    return file->generation && kernel_camera_generation(file->instance) == file->generation;
}

static int camera_access(void) {
    KernelTask *task = kernel_current;
    if (!task || !task->process) return 0;
    return kernel_ptable_darwin_sandbox_camera(kernel_cred_table(task->process), task->process->pid);
}

static int64_t camera_read(void *object, void *buffer, size_t size, unsigned open_flags) {
    (void)open_flags;
    CameraFile *file = object;
    int error = camera_access();
    if (error) return error;
    KernelCamera *camera = lock_camera(file->instance);
    if (!camera) return -LINUX_ENODEV;
    if (!device_slot_accepts_work(&camera->device, file->generation)) {
        unlock_camera(camera);
        return -LINUX_ENODEV;
    }
    if ((file->flags & KOPEN_ACCMODE) == KOPEN_WRONLY) {
        unlock_camera(camera);
        return -LINUX_EBADF;
    }
    uint32_t phase = size ? file->frame++ : file->frame;
    uint8_t *pixels = buffer;
    size_t bytes = size > KERNEL_CAMERA_FRAME_SIZE ? KERNEL_CAMERA_FRAME_SIZE : size;
    for (size_t i = 0; i < bytes; ++i) {
        // A moving luminance ramp and neutral chroma, in Y0 U Y1 V order.
        pixels[i] = i & 1 ? 128 : (uint8_t)(16 + ((i / 2 + phase) % 220));
    }
    unlock_camera(camera);
    return (int64_t)bytes;
}

static uint32_t camera_poll(void *object) {
    CameraFile *file = object;
    if (file->watch.point) kernel_wake_arm(file->instance->wake, file->watch.point);
    if (!online(file)) return GUEST_EVENT_ERR | GUEST_EVENT_HUP;
    return (file->flags & KOPEN_ACCMODE) == KOPEN_WRONLY ? 0 : GUEST_EVENT_IN;
}

static KernelWaiterQueue *camera_wait_queue(void *object, int for_write) {
    (void)for_write;
    CameraFile *file = object;
    return file->watch.point ? &file->watch.queue : NULL;
}

static int camera_get_flags(void *object) { return (int)((CameraFile *)object)->flags; }
static int camera_set_flags(void *object, unsigned flags) {
    CameraFile *file = object;
    file->flags = (file->flags & KOPEN_ACCMODE) | (flags & KOPEN_NONBLOCK);
    return 0;
}

void kernel_camera_stat(KernelStat *status) {
    *status = (KernelStat){.ino = 500, .mode = 0020666u, .nlink = 1, .rdev_major = KERNEL_CAMERA_MAJOR,
                           .rdev = KERNEL_CAMERA_MAJOR << 8, .blksize = 4096};
}

static int camera_stat(void *object, KernelStat *status) {
    (void)object;
    kernel_camera_stat(status);
    return 0;
}

static void camera_close(void *object) {
    CameraFile *file = object;
    if (file->watch.point) kernel_wake_unwatch(file->instance->wake, &file->watch);
    free(file);
}

static int camera_snapshot(void *object, SnapshotWriter *out) {
    CameraFile *file = object;
    if (online(file)) return -LINUX_EBUSY;
    snapshot_put_u32(out, KERNEL_SNAPSHOT_FILE_CAMERA);
    snapshot_put_u32(out, file->flags);
    return out->error;
}

static const KernelFileOps camera_ops = {
    .scope = KSCOPE_PROCESS, .check_empty_read = 1, .read = camera_read,
    .poll_mask = camera_poll, .wait_queue = camera_wait_queue,
    .get_flags = camera_get_flags, .set_flags = camera_set_flags, .stat = camera_stat,
    .snapshot = camera_snapshot, .close = camera_close,
};

static int camera_file_create(Instance *instance, uint64_t generation, unsigned flags, GuestFdResource *out) {
    CameraFile *file = calloc(1, sizeof(*file));
    if (!file) return -LINUX_ENOMEM;
    file->instance = instance;
    file->generation = generation;
    file->flags = flags & (KOPEN_ACCMODE | KOPEN_NONBLOCK);
    if (instance && instance->wake) kernel_wake_watch(instance->wake, &file->watch, &instance->camera->changed);
    *out = (GuestFdResource){.metadata = file, .kind = GUEST_FILE_KERNEL, .ops = &camera_ops};
    return 0;
}

int kernel_camera_open(Instance *instance, unsigned flags, GuestFdResource *out) {
    uint64_t generation = kernel_camera_generation(instance);
    if (!generation) return -LINUX_ENOENT;
    int error = camera_access();
    return error ? error : camera_file_create(instance, generation, flags, out);
}

static int camera_restore(KernelSnapshotRestore *restore, uint32_t version, SnapshotReader *in, GuestFdResource *out) {
    (void)restore;
    (void)version;
    unsigned flags = snapshot_get_u32(in);
    if (in->error || (flags & ~(KOPEN_ACCMODE | KOPEN_NONBLOCK)) || (flags & KOPEN_ACCMODE) > KOPEN_RDWR)
        return -LINUX_EINVAL;
    // This descriptor keeps its number and never acquires the replacement
    // camera. A subsequent open of the node obtains the new generation.
    return camera_file_create(NULL, 0, flags, out);
}

const KernelSnapshotFileKind kernel_camera_snapshot_kind = {KERNEL_SNAPSHOT_FILE_CAMERA, 0, camera_restore, NULL};

bool kernel_camera_file(const GuestFdResource *file) { return file->ops == &camera_ops; }

static uint32_t read_word(const unsigned char *arg, size_t offset) {
    uint32_t value;
    memcpy(&value, arg + offset, sizeof(value));
    return value;
}

static void put_word(unsigned char *arg, size_t offset, uint32_t value) {
    memcpy(arg + offset, &value, sizeof(value));
}

int64_t kernel_camera_ioctl(const GuestFdResource *resource, const GuestMemory *memory,
                            uint32_t request, uint64_t address) {
    if (!online(resource->metadata)) return -LINUX_ENODEV;
    unsigned char argument[208] = {0};
    size_t size;
    switch (request) {
    case VIDIOC_QUERYCAP:
        size = 104;
        memcpy(argument, "uvcvideo", 9);
        memcpy(argument + 16, "VMIA simulated USB camera", 26);
        memcpy(argument + 48, "usb-vmia:1", 11);
        put_word(argument, 80, 0x060100); // Linux V4L2 ABI version.
        put_word(argument, 84, CAP_VIDEO_CAPTURE | CAP_READWRITE | UINT32_C(0x80000000));
        put_word(argument, 88, CAP_VIDEO_CAPTURE | CAP_READWRITE);
        break;
    case VIDIOC_ENUM_FMT:
        size = 64;
        if (guest_memory_prefix(memory, (GuestAddress){address}, 8, GUEST_READ) != 8) return -LINUX_EFAULT;
        memcpy(argument, guest_memory_data(memory, address), 8);
        if (read_word(argument, 0) || read_word(argument, 4) != VIDEO_CAPTURE) return -LINUX_EINVAL;
        memcpy(argument + 12, "YUYV 4:2:2", 11);
        put_word(argument, 44, FOURCC_YUYV);
        break;
    case VIDIOC_G_FMT: case VIDIOC_S_FMT: case VIDIOC_TRY_FMT:
        size = 208;
        if (guest_memory_prefix(memory, (GuestAddress){address}, 4, GUEST_READ) != 4) return -LINUX_EFAULT;
        memcpy(argument, guest_memory_data(memory, address), 4);
        if (read_word(argument, 0) != VIDEO_CAPTURE) return -LINUX_EINVAL;
        put_word(argument, 8, KERNEL_CAMERA_WIDTH);
        put_word(argument, 12, KERNEL_CAMERA_HEIGHT);
        put_word(argument, 16, FOURCC_YUYV);
        put_word(argument, 20, FIELD_NONE);
        put_word(argument, 24, KERNEL_CAMERA_WIDTH * 2);
        put_word(argument, 28, KERNEL_CAMERA_FRAME_SIZE);
        put_word(argument, 32, 8); // V4L2_COLORSPACE_SRGB.
        break;
    default:
        return -LINUX_ENOTTY;
    }
    if (guest_memory_prefix(memory, (GuestAddress){address}, size, GUEST_WRITE) != size) return -LINUX_EFAULT;
    memcpy(guest_memory_data(memory, address), argument, size);
    return 0;
}
