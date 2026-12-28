// /dev/fb0: the instance's framebuffer (core/instance/screen.h), a Linux fbdev device as a firmware
// framebuffer driver gives it (efifb, simplefb): one mode, fixed at boot, 32 bits a pixel (R, G, B, X
// in memory: what Android's SurfaceFlinger composes for a framebuffer, RGBA_8888, whatever the
// driver's colour offsets say), no panning and no colour map of its own. Its pixels are an unnamed file of the instance's tmpfs,
// which every mapping of the device maps, and which the host's display reads (display/screen.c).

#include "core/instance/screen.h"
#include "core/instance/instance.h"
#include "core/linux_errno.h"
#include "core/fs/tmpfs.h"
#include "core/host_memory.h"
#include "core/fd/fd_events.h"
#include "core/task/task.h"

#include <stdlib.h>
#include <string.h>

enum {
    FBIOGET_VSCREENINFO = 0x4600,
    FBIOPUT_VSCREENINFO = 0x4601,
    FBIOGET_FSCREENINFO = 0x4602,
    FBIOPAN_DISPLAY = 0x4606,
    VAR_SIZE = 160,
    FIX_SIZE = 80,
    FIX_SIZE_IA32 = 68,
    FB_TYPE_PACKED_PIXELS = 0,
    FB_VISUAL_TRUECOLOR = 2,
    FB_ACTIVATE_FORCE = 128,
    PAGE = 4096,
};

static KernelScreen *lock_screen(Instance *instance) {
    if (!instance || !instance->screen) return NULL;
    KernelScreen *screen = instance->screen;
    kernel_ptable_lock_word(instance->processes, &screen->lock);
    if (!screen->width) {
        kernel_ptable_unlock_word(&screen->lock);
        return NULL;
    }
    return screen;
}

static void unlock_screen(KernelScreen *screen) { kernel_ptable_unlock_word(&screen->lock); }

static uint64_t pixels_size(const KernelScreen *screen) {
    return ((uint64_t)screen->line_length * screen->height + PAGE - 1) & ~(uint64_t)(PAGE - 1);
}

int kernel_screen_create(Instance *instance, uint32_t width, uint32_t height) {
    if (!instance || !instance->screen) return -LINUX_ENOSYS;
    if (!width || !height || width > KERNEL_SCREEN_MAX_SIDE || height > KERNEL_SCREEN_MAX_SIDE) return -LINUX_EINVAL;
    KernelScreen *screen = instance->screen;
    uint32_t line_length = width * 4;
    uint64_t size = ((uint64_t)line_length * height + PAGE - 1) & ~(uint64_t)(PAGE - 1);
    uint32_t mount;
    uint64_t ino, identity;
    kernel_ptable_lock_word(instance->processes, &screen->lock);
    int error = screen->width ? -LINUX_EEXIST : 0;
    kernel_ptable_unlock_word(&screen->lock);
    if (error) return error;
    // Held by the screen for as long as the instance is: no IPC_RMID ever lets it go.
    error = kernel_tmpfs_segment_create(instance, size, 0, &mount, &ino, &identity);
    if (error) return error;
    kernel_ptable_lock_word(instance->processes, &screen->lock);
    if (screen->width) error = -LINUX_EEXIST;
    else {
        screen->line_length = line_length;
        screen->mount = mount;
        screen->ino = ino;
        screen->identity = identity;
        screen->slot = 0;
        for (unsigned slot = 0; slot < KERNEL_TOUCH_SLOTS; ++slot) screen->tracking[slot] = -1;
        screen->height = height;
        screen->width = width; // last: the screen is there
    }
    kernel_ptable_unlock_word(&screen->lock);
    if (error) kernel_tmpfs_segment_release(instance, mount, ino);
    return error;
}

bool kernel_screen_present(Instance *instance, uint32_t *width, uint32_t *height) {
    KernelScreen *screen = lock_screen(instance);
    if (!screen) return false;
    if (width) *width = screen->width;
    if (height) *height = screen->height;
    unlock_screen(screen);
    return true;
}

bool kernel_screen_fb_opened(Instance *instance) {
    if (!instance || !instance->screen) return false;
    return atomic_load_explicit(&instance->screen->fb_opened, memory_order_acquire) != 0;
}

int kernel_screen_pixels(Instance *instance, int64_t *handle, uint64_t *size, uint32_t *line_length) {
    KernelScreen *screen = lock_screen(instance);
    if (!screen) return -LINUX_ENODEV;
    uint32_t mount = screen->mount;
    uint64_t ino = screen->ino, bytes = pixels_size(screen);
    *line_length = screen->line_length;
    unlock_screen(screen);
    uint64_t capacity, identity;
    int error = kernel_tmpfs_segment_object(instance, mount, ino, bytes, handle, &capacity, &identity);
    if (!error) *size = bytes;
    return error;
}

// ---- The device file ----------------------------------------------------------------------------

typedef struct {
    Instance *instance;
    unsigned flags;
    int64_t position;
} FbFile;

static void put32(unsigned char *at, uint32_t value) { memcpy(at, &value, 4); }

// struct fb_var_screeninfo of the one mode: what FBIOGET_VSCREENINFO gives.
static void var_of(const KernelScreen *screen, unsigned char var[VAR_SIZE]) {
    memset(var, 0, VAR_SIZE);
    put32(var + 0, screen->width);
    put32(var + 4, screen->height);
    put32(var + 8, screen->width);   // xres_virtual
    put32(var + 12, screen->height); // yres_virtual: one screen, no room to pan
    put32(var + 24, 32);             // bits_per_pixel
    // red, green, blue, transp: {offset, length, msb_right}; R, G, B, X in memory, no alpha.
    put32(var + 32, 0), put32(var + 36, 8);
    put32(var + 44, 8), put32(var + 48, 8);
    put32(var + 56, 16), put32(var + 60, 8);
    put32(var + 88, UINT32_MAX);     // height in mm: unknown, as a firmware framebuffer says
    put32(var + 92, UINT32_MAX);     // width in mm
    // pixclock and the margins stay 0: the refresh rate is not known (fbdev users assume 60 Hz).
}

// struct fb_fix_screeninfo, in the caller's layout (unsigned long is 4 bytes in an IA-32 call).
static size_t fix_of(const KernelScreen *screen, unsigned char fix[FIX_SIZE], int ia32) {
    memset(fix, 0, FIX_SIZE);
    memcpy(fix, "VMIA FB", 8);
    // smem_start, the physical address, stays 0: Linux hides it from the unprivileged too.
    size_t at = ia32 ? 20 : 24;
    put32(fix + at, (uint32_t)pixels_size(screen)); // smem_len
    put32(fix + at + 4, FB_TYPE_PACKED_PIXELS);
    put32(fix + at + 12, FB_VISUAL_TRUECOLOR);
    // xpanstep, ypanstep, ywrapstep: 0, no panning.
    put32(fix + (ia32 ? 44 : 48), screen->line_length);
    return ia32 ? FIX_SIZE_IA32 : FIX_SIZE;
}

static int64_t fb_ioctl(void *object, const GuestMemory *memory, uint32_t request, uint64_t argument) {
    FbFile *file = object;
    KernelScreen *screen = lock_screen(file->instance);
    if (!screen) return -LINUX_ENODEV;
    unsigned char var[VAR_SIZE], fix[FIX_SIZE];
    int64_t result = 0;
    switch (request) {
    case FBIOGET_VSCREENINFO:
        var_of(screen, var);
        unlock_screen(screen);
        return guest_copy_out(memory, argument, var, VAR_SIZE);
    case FBIOGET_FSCREENINFO: {
        size_t size = fix_of(screen, fix, kernel_current && kernel_current->compat_call);
        unlock_screen(screen);
        return guest_copy_out(memory, argument, fix, size);
    }
    case FBIOPUT_VSCREENINFO: {
        unsigned char asked[VAR_SIZE];
        unlock_screen(screen);
        if (guest_copy_in(memory, argument, asked, VAR_SIZE)) return -LINUX_EFAULT;
        screen = lock_screen(file->instance);
        if (!screen) return -LINUX_ENODEV;
        var_of(screen, var);
        unlock_screen(screen);
        // A driver without fb_check_var (efifb, simplefb) keeps its mode: Linux's fb_set_var gives
        // the caller the current one back, whatever it asked, and that is success.
        return guest_copy_out(memory, argument, var, VAR_SIZE);
    }
    case FBIOPAN_DISPLAY:
        // fb_pan_display: a driver without fb_pan_display cannot pan.
        unlock_screen(screen);
        return -LINUX_EINVAL;
    default:
        result = -LINUX_ENOTTY;
        break;
    }
    unlock_screen(screen);
    return result;
}

// read(2) and write(2) of the pixels, as fb_read and fb_write: from the file's position, up to
// smem_len; past it a read is 0 bytes and a write ENOSPC (EFBIG for a start past it).
static int64_t fb_transfer(FbFile *file, void *buffer, size_t length, int64_t offset, int write) {
    if (offset < 0) return -LINUX_EINVAL;
    int64_t handle;
    uint64_t size;
    uint32_t line_length;
    int error = kernel_screen_pixels(file->instance, &handle, &size, &line_length);
    if (error) return error;
    if ((uint64_t)offset >= size) return write ? (length ? -LINUX_EFBIG : 0) : 0;
    if (length > size - (uint64_t)offset) length = (size_t)(size - (uint64_t)offset);
    if (!length) return 0;
    unsigned char *view = host_memory_map(handle, size);
    if (!view) return -LINUX_ENOMEM;
    if (write) {
        memcpy(view + offset, buffer, length);
        host_memory_publish(handle, (uint64_t)offset, length);
    } else {
        host_memory_fetch(handle, (uint64_t)offset, length);
        memcpy(buffer, view + offset, length);
    }
    host_memory_unmap(view, size);
    return (int64_t)length;
}

static int64_t fb_read(void *object, void *buffer, size_t length, unsigned open_flags) {
    (void)open_flags;
    FbFile *file = object;
    if ((file->flags & KOPEN_ACCMODE) == KOPEN_WRONLY) return -LINUX_EBADF;
    int64_t result = fb_transfer(file, buffer, length, file->position, 0);
    if (result > 0) file->position += result;
    return result;
}

static int64_t fb_write(void *object, const void *buffer, size_t length, unsigned open_flags) {
    (void)open_flags;
    FbFile *file = object;
    if ((file->flags & KOPEN_ACCMODE) == KOPEN_RDONLY) return -LINUX_EBADF;
    int64_t result = fb_transfer(file, (void *)buffer, length, file->position, 1);
    if (result > 0) file->position += result;
    return result;
}

static int64_t fb_pread(void *object, void *buffer, size_t length, int64_t offset) {
    return fb_transfer(object, buffer, length, offset, 0);
}

static int64_t fb_pwrite(void *object, const void *buffer, size_t length, int64_t offset) {
    return fb_transfer(object, (void *)buffer, length, offset, 1);
}

// default_llseek: SEEK_SET and SEEK_CUR; SEEK_END from the device's size, which is 0 to the VFS.
static int64_t fb_lseek(void *object, int64_t offset, int whence) {
    FbFile *file = object;
    int64_t base = whence == 0 ? 0 : whence == 1 ? file->position : whence == 2 ? 0 : -1;
    if (base < 0 || (offset < 0 && -offset > base)) return -LINUX_EINVAL;
    file->position = base + offset;
    return file->position;
}

// mmap maps the pixels: an offset and length within smem_len, as fb_mmap allows (there is no MMIO).
static int fb_memory_object(void *object, uint64_t end, uint64_t *offset, int64_t *handle, uint64_t *capacity,
                            uint64_t *inode) {
    FbFile *file = object;
    KernelScreen *screen = lock_screen(file->instance);
    if (!screen) return -LINUX_ENODEV;
    uint32_t mount = screen->mount;
    uint64_t ino = screen->ino, size = pixels_size(screen);
    unlock_screen(screen);
    if (*offset > size || end > size || end < *offset) return -LINUX_EINVAL;
    return kernel_tmpfs_segment_object(file->instance, mount, ino, size, handle, capacity, inode);
}

void kernel_fb_stat(KernelStat *out) {
    // 0666: devfs's own nodes have no owner a user space sets (as /dev/dri/renderD128's).
    *out = (KernelStat){.ino = 520, .mode = 0020666u, .nlink = 1, .rdev_major = KERNEL_FB_MAJOR, .rdev_minor = 0,
                        .rdev = (uint64_t)KERNEL_FB_MAJOR << 8, .blksize = 4096};
}

static int fb_stat(void *object, KernelStat *out) {
    (void)object;
    kernel_fb_stat(out);
    return 0;
}

static int fb_get_flags(void *object) { return (int)((FbFile *)object)->flags; }

static int fb_set_flags(void *object, unsigned flags) {
    FbFile *file = object;
    file->flags = (file->flags & KOPEN_ACCMODE) | (flags & (KOPEN_NONBLOCK | KOPEN_APPEND));
    return 0;
}

static uint32_t fb_poll(void *object) {
    (void)object;
    return GUEST_EVENT_DEFAULT_POLL;
}

static int fb_describe(void *object, char *out, size_t capacity) {
    (void)object;
    if (capacity < sizeof("/dev/fb0")) return -LINUX_ENAMETOOLONG;
    memcpy(out, "/dev/fb0", sizeof("/dev/fb0"));
    return 0;
}

// A fork's copy of the file is the child's as it is: it holds no host state of its own.
static int fb_after_fork(void *object, int in_child) {
    (void)object;
    (void)in_child;
    return 0;
}

static void fb_close(void *object) { free(object); }

static const KernelFileOps fb_ops = {
    .scope = KSCOPE_PROCESS,
    .after_fork = fb_after_fork,
    .read = fb_read,
    .write = fb_write,
    .pread = fb_pread,
    .pwrite = fb_pwrite,
    .lseek = fb_lseek,
    .ioctl_guest = fb_ioctl,
    .memory_object = fb_memory_object,
    .poll_mask = fb_poll,
    .get_flags = fb_get_flags,
    .set_flags = fb_set_flags,
    .stat = fb_stat,
    .describe = fb_describe,
    .close = fb_close,
};

int kernel_fb_open(Instance *instance, unsigned flags, GuestFdResource *out) {
    if (!kernel_screen_present(instance, NULL, NULL)) return -LINUX_ENODEV;
    atomic_store_explicit(&instance->screen->fb_opened, 1, memory_order_release);
    FbFile *file = calloc(1, sizeof(*file));
    if (!file) return -LINUX_ENOMEM;
    file->instance = instance;
    file->flags = flags & (KOPEN_ACCMODE | KOPEN_NONBLOCK | KOPEN_APPEND);
    *out = (GuestFdResource){.metadata = file, .kind = GUEST_FILE_KERNEL, .ops = &fb_ops};
    return 0;
}
