#include "guest_primitives.h"
#include "aarch64_guest.h"
#include "gpu_ipc.h"
#include "gpu_metal.h"
#include "fixed_native.h"
#include "darwin_guest.h"
#include "shared_cache.h"
#include "darwin_file.h"
#include "proxy_fs.h"
#include "abi/darwin/wire.h"
#include "core/util/debug_options.h"
#include "host/posix/errno_map.h"

#include <errno.h>
#include <unistd.h>
#include <fcntl.h>
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <IOSurface/IOSurface.h>
#include <dispatch/dispatch.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <mach/mach_vm.h>
#include <servers/bootstrap.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <sys/attr.h>
#include <sys/fsgetpath.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <time.h>

static int host_mib(const char *name, int *mib, size_t *count) {
    return sysctlnametomib(name, mib, count) ? -darwin_linux_errno(errno) : 0;
}

static int host_sysctl(const char *name, void *data, size_t *size) {
    return sysctlbyname(name, data, size, NULL, 0) ? -darwin_linux_errno(errno) : 0;
}

static int64_t host_fsgetpath(int32_t fsid0, int32_t fsid1, uint64_t objid, char *buf, size_t size) {
    fsid_t fsid = {.val = {fsid0, fsid1}};
    ssize_t n = fsgetpath(buf, size, &fsid, objid);
    return n < 0 ? -darwin_linux_errno(errno) : (int64_t)n;
}

static int host_register_signature(const GuestMemory *memory, int guest_fd, uint64_t address) {
    int fd = darwin_guest_file(guest_fd);
    fsignatures_t signature;
    if (fd < 0) return -LINUX_EBADF;
    if (guest_copy_in(memory, address, &signature, sizeof(signature))) return -LINUX_EFAULT;
    if (fcntl(fd, F_ADDFILESIGS_RETURN, &signature) < 0) return -darwin_linux_errno(errno);
    return guest_copy_out(memory, address, &signature, sizeof(signature));
}

static int host_validate_library(const GuestMemory *memory, int guest_fd, uint64_t address) {
    int fd = darwin_guest_file(guest_fd);
    fchecklv_t check;
    if (fd < 0) return -LINUX_EBADF;
    if (guest_copy_in(memory, address, &check, sizeof(check))) return -LINUX_EFAULT;
    char message[4096] = {0};
    uint64_t guest_message = (uintptr_t)check.lv_error_message;
    if (check.lv_error_message_size > sizeof(message)) check.lv_error_message_size = sizeof(message);
    check.lv_error_message = check.lv_error_message_size ? message : NULL;
    char resolved[1024] = {0};
    int is_vmia_plugin = 0;
    if (fcntl(fd, F_GETPATH, resolved) == 0) {
        static const char metal_suffix[] = "/VMIAMetal.bundle/Contents/MacOS/VMIAMetal";
        static const char audio_suffix[] = "/VMIAAudio.driver/Contents/MacOS/VMIAAudio";
        static const char camera_suffix[] = "/VMIACamera.plugin/Contents/MacOS/VMIACamera";
        size_t rlen = strlen(resolved);
        size_t mlen = sizeof(metal_suffix) - 1, alen = sizeof(audio_suffix) - 1, clen = sizeof(camera_suffix) - 1;
        is_vmia_plugin = (rlen >= mlen && !strcmp(resolved + rlen - mlen, metal_suffix)) ||
                         (rlen >= alen && !strcmp(resolved + rlen - alen, audio_suffix)) ||
                         (rlen >= clen && !strcmp(resolved + rlen - clen, camera_suffix));
    }
    int lv_res = fcntl(fd, F_CHECK_LV, &check);
    if (lv_res >= 0 || is_vmia_plugin) return 0;
    int error = -darwin_linux_errno(errno);
    if (check.lv_error_message_size && guest_copy_out(memory, guest_message, message, check.lv_error_message_size))
        return -LINUX_EFAULT;
    return error;
}

static int darwin_host_immutable_code(const GuestFdResource *file) {
    int fd = darwin_file_mappable(file);
    struct statfs fs;
    return fd >= 0 && !fstatfs(fd, &fs) && (fs.f_flags & MNT_RDONLY);
}

static int host_remap_private(const GuestMemory *memory, uint64_t target, uint64_t source, uint64_t size) {
    uint64_t done = 0;
    while (done < size) {
        size_t tp = guest_memory_piece(memory, target + done, (size_t)(size - done));
        size_t sp = guest_memory_piece(memory, source + done, (size_t)(size - done));
        size_t piece = tp < sp ? tp : sp;
        if (!piece) return DARWIN_KERN_NO_SPACE;
        mach_vm_address_t destination = (uintptr_t)guest_memory_data(memory, target + done);
        mach_vm_address_t origin = (uintptr_t)guest_memory_data(memory, source + done);
        vm_prot_t current, maximum;
        kern_return_t kr = mach_vm_remap(mach_task_self(), &destination, piece, 0,
                                         VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE, mach_task_self(), origin,
                                         TRUE, &current, &maximum, VM_INHERIT_SHARE);
        if (kr != KERN_SUCCESS) return kr;
        done += piece;
    }
    return KERN_SUCCESS;
}

static int host_reserve_guard_at(const GuestMemory *memory, uint64_t address, uint64_t size) {
    if (memory->window) return DARWIN_KERN_NOT_SUPPORTED;
    if (memory->fixed_backing && address < memory->fixed_end) {
        if (address < memory->fixed_start || size > memory->fixed_end - address)
            return DARWIN_KERN_NO_SPACE;
        // Core already verified that this part of the PROT_NONE backing has no guest mappings.
        return DARWIN_KERN_SUCCESS;
    }
    mach_vm_address_t target = address;
    return mach_vm_map(mach_task_self(), &target, size, 0, VM_FLAGS_FIXED, MEMORY_OBJECT_NULL, 0,
                       FALSE, VM_PROT_NONE, VM_PROT_NONE, VM_INHERIT_COPY);
}

static void host_release_guard_at(const GuestMemory *memory, uint64_t address, uint64_t size) {
    if (memory->fixed_backing && address >= memory->fixed_start && address < memory->fixed_end) return;
    mach_vm_deallocate(mach_task_self(), address, size);
}

static int host_remap_shared(const GuestMemory *memory, uint64_t target, uint64_t source, uint64_t size,
                             uint32_t *maximum) {
    uint64_t done = 0;
    vm_prot_t max_protection = 0;
    while (done < size) {
        size_t tp = guest_memory_piece(memory, target + done, (size_t)(size - done));
        size_t sp = guest_memory_piece(memory, source + done, (size_t)(size - done));
        size_t piece = tp < sp ? tp : sp;
        if (!piece) return DARWIN_KERN_NO_SPACE;
        mach_vm_address_t destination = (uintptr_t)guest_memory_data(memory, target + done);
        mach_vm_address_t origin = (uintptr_t)guest_memory_data(memory, source + done);
        vm_prot_t current;
        kern_return_t kr = mach_vm_remap(mach_task_self(), &destination, piece, 0,
                                         VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE, mach_task_self(), origin,
                                         FALSE, &current, &max_protection, VM_INHERIT_SHARE);
        if (kr != KERN_SUCCESS) return kr;
        done += piece;
    }
    if (maximum) *maximum = (uint32_t)max_protection;
    return KERN_SUCCESS;
}

const DebugOptionInfo guest_primitives_debug_options[] = {
    {"darwin-host-gpu", NULL,
     "let Darwin guests open the host's own IOAccelerator and IOSurfaceRoot (a guest's GPU fault can hang the host's display)"},
    {NULL, NULL, NULL},
};

// Host physical GPU (IOAccelerator) and global IOSurfaceRoot passthrough are OFF by default
// to isolate the host display/GPU from guest command-buffer MMU faults. Opt-in: --debug darwin-host-gpu.
static int host_gpu_passthrough_enabled(void) { return debug_option("darwin-host-gpu") != NULL; }

static int host_iokit_open_accelerator(uint32_t *endpoint) {
    if (!host_gpu_passthrough_enabled()) return DARWIN_KERN_FAILURE;
    CFMutableDictionaryRef matching = IOServiceMatching("IOAccelerator");
    if (!matching) return DARWIN_KERN_NO_SPACE;
    io_service_t service = IOServiceGetMatchingService(kIOMainPortDefault, matching);
    if (!service) return DARWIN_KERN_FAILURE;
    *endpoint = (uint32_t)service;
    return 0;
}

static uint32_t host_iokit_trap(uint32_t endpoint, uint32_t index, uint64_t p1, uint64_t p2,
                                uint64_t p3, uint64_t p4, uint64_t p5, uint64_t p6) {
    if (!host_gpu_passthrough_enabled()) return DARWIN_IO_RETURN_UNSUPPORTED;
    return (uint32_t)IOConnectTrap6(endpoint, index, (uintptr_t)p1, (uintptr_t)p2,
                                    (uintptr_t)p3, (uintptr_t)p4, (uintptr_t)p5, (uintptr_t)p6);
}

static uint32_t host_task_port(void) {
    return (uint32_t)mach_task_self();
}

static int host_remap_host_into_guest(const GuestMemory *memory, uint64_t target, uint64_t host_source,
                                      uint64_t size, uint32_t *maximum) {
    uint64_t done = 0;
    vm_prot_t max_protection = 0;
    while (done < size) {
        size_t piece = guest_memory_piece(memory, target + done, (size_t)(size - done));
        if (!piece) return DARWIN_KERN_NO_SPACE;
        mach_vm_address_t destination = (uintptr_t)guest_memory_data(memory, target + done);
        vm_prot_t current = 0;
        kern_return_t kr = mach_vm_remap(mach_task_self(), &destination, piece, 0,
                                         VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE, mach_task_self(),
                                         (mach_vm_address_t)(host_source + done), FALSE,
                                         &current, &max_protection, VM_INHERIT_SHARE);
        if (kr != KERN_SUCCESS) return kr;
        done += piece;
    }
    if (maximum) *maximum = (uint32_t)max_protection;
    return KERN_SUCCESS;
}

static int host_query_iokit_region(uint64_t host_address, uint64_t *region_base, uint64_t *region_size) {
    if (!host_gpu_passthrough_enabled()) return 0;
    if (host_address < UINT64_C(0x100000000) || host_address >= UINT64_C(0x7000000000)) return 0;
    mach_vm_address_t addr = (mach_vm_address_t)host_address;
    mach_vm_size_t size = 0;
    vm_region_extended_info_data_t info;
    mach_msg_type_number_t count = VM_REGION_EXTENDED_INFO_COUNT;
    mach_port_t object = MACH_PORT_NULL;
    kern_return_t kr = mach_vm_region(mach_task_self(), &addr, &size, VM_REGION_EXTENDED_INFO,
                                      (vm_region_info_t)&info, &count, &object);
    if (object != MACH_PORT_NULL) mach_port_deallocate(mach_task_self(), object);
    if (kr != KERN_SUCCESS || addr > host_address || host_address >= addr + size) return 0;
    if ((info.protection & VM_PROT_EXECUTE) || !(info.protection & VM_PROT_READ)) return 0;
    if (!size || size > UINT64_C(256) * 1024 * 1024) return 0;
    // Only remap actual IOKit / IOAccelerator / IOGPU / IOSurface mappings, never host image __DATA
    // (whose addresses around 0x100000000 can collide with IOGPU GPU virtual addresses!).
    if (info.user_tag != VM_MEMORY_IOKIT && info.user_tag != VM_MEMORY_IOACCELERATOR &&
        info.user_tag != VM_MEMORY_IOSURFACE && (info.user_tag < 98 || info.user_tag > 105))
        return 0;
    *region_base = (uint64_t)addr;
    *region_size = (uint64_t)size;
    return 1;
}

static void host_unmap_host(uint64_t host_address, uint64_t size) {
    if (host_address && size) mach_vm_deallocate(mach_task_self(), (mach_vm_address_t)host_address, size);
}

typedef struct {
    io_connect_t conn;
    uint32_t id;
    uint32_t bytes_per_row;
    uint64_t base;
    uint64_t alloc_size;
} HostSurfaceHandle;

static io_connect_t host_surface_root_connect(void) {
    static io_connect_t cached = 0;
    static pid_t cached_pid = 0;
    pid_t pid = getpid();
    if (cached && cached_pid == pid) return cached;
    cached = 0;
    cached_pid = pid;
    CFMutableDictionaryRef matching = IOServiceMatching("IOSurfaceRoot");
    if (!matching) return 0;
    io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, matching);
    if (!svc) return 0;
    io_connect_t conn = 0;
    kern_return_t kr = IOServiceOpen(svc, mach_task_self(), 0, &conn);
    IOObjectRelease(svc);
    if (kr != KERN_SUCCESS) return 0;
    cached = conn;
    return cached;
}

static int format_surface_xml(const DarwinSurfaceLayout *layout, int is_global, int with_alloc_size,
                              char *xml, size_t cap) {
    char fmt_tag[64] = "";
    if (layout->pixel_format)
        snprintf(fmt_tag, sizeof(fmt_tag), "<key>IOSurfacePixelFormat</key><integer>%u</integer>", layout->pixel_format);
    const char *global_tag = is_global ? "<key>IOSurfaceIsGlobal</key><true/>" : "";
    if (layout->plane_count >= 2 && layout->plane_count <= DARWIN_SURFACE_MAX_PLANES) {
        char planes_xml[1536];
        size_t pos = 0;
        int w = snprintf(planes_xml, sizeof(planes_xml), "<key>IOSurfacePlaneInfo</key><array>");
        if (w <= 0 || (size_t)w >= sizeof(planes_xml)) return -1;
        pos = (size_t)w;
        for (uint32_t p = 0; p < layout->plane_count; ++p) {
            const DarwinSurfacePlaneLayout *pl = &layout->planes[p];
            w = snprintf(planes_xml + pos, sizeof(planes_xml) - pos,
                         "<dict>"
                         "<key>IOSurfacePlaneWidth</key><integer>%u</integer>"
                         "<key>IOSurfacePlaneHeight</key><integer>%u</integer>"
                         "<key>IOSurfacePlaneBytesPerElement</key><integer>%u</integer>"
                         "<key>IOSurfacePlaneBytesPerRow</key><integer>%u</integer>"
                         "</dict>",
                         pl->width, pl->height, pl->bytes_per_element, pl->bytes_per_row);
            if (w <= 0 || (size_t)w >= sizeof(planes_xml) - pos) return -1;
            pos += (size_t)w;
        }
        w = snprintf(planes_xml + pos, sizeof(planes_xml) - pos, "</array>");
        if (w <= 0 || (size_t)w >= sizeof(planes_xml) - pos) return -1;
        int n = snprintf(xml, cap,
                         "<dict>"
                         "<key>IOSurfaceWidth</key><integer>%u</integer>"
                         "<key>IOSurfaceHeight</key><integer>%u</integer>"
                         "%s%s%s"
                         "</dict>",
                         layout->width, layout->height, fmt_tag, planes_xml, global_tag);
        return (n > 0 && (size_t)n < cap) ? n : -1;
    }
    char alloc_tag[96] = "";
    if (with_alloc_size)
        snprintf(alloc_tag, sizeof(alloc_tag), "<key>IOSurfaceAllocSize</key><integer>%llu</integer>",
                 (unsigned long long)layout->size);
    int n = snprintf(xml, cap,
                     "<dict>"
                     "<key>IOSurfaceWidth</key><integer>%u</integer>"
                     "<key>IOSurfaceHeight</key><integer>%u</integer>"
                     "<key>IOSurfaceBytesPerElement</key><integer>%u</integer>"
                     "<key>IOSurfaceBytesPerRow</key><integer>%u</integer>"
                     "%s%s%s"
                     "</dict>",
                     layout->width, layout->height, layout->bytes_per_element, layout->bytes_per_row,
                     fmt_tag, alloc_tag, global_tag);
    return (n > 0 && (size_t)n < cap) ? n : -1;
}

static int host_surface_create(DarwinSurfaceLayout *layout,
                               uint32_t *host_id, void **host_ref, uint64_t *host_base, uint64_t *host_alloc_size) {
    if (!host_gpu_passthrough_enabled()) return -1;
    io_connect_t conn = host_surface_root_connect();
    if (!conn || !layout) return -1;
    char xml[2048];
    int n = format_surface_xml(layout, 1, 1, xml, sizeof(xml));
    if (n <= 0) return -1;
    uint64_t scalar = 0;
    DarwinSurfaceInfo out = {0};
    size_t out_sz = sizeof(out);
    if (IOConnectCallMethod(conn, 0, &scalar, 1, xml, (size_t)n + 1, NULL, NULL, &out, &out_sz) != KERN_SUCCESS)
        return -1;
    if (!out.pixels || !out.id) return -1;
    if (out.plane_count >= 2 && out.plane_count <= DARWIN_SURFACE_MAX_PLANES) {
        if (out.size) {
            uint64_t page = (uint64_t)getpagesize();
            layout->size = (out.size + page - 1) & ~(page - 1);
        }
        if (out.bytes_per_row) layout->bytes_per_row = (uint32_t)out.bytes_per_row;
        layout->plane_count = out.plane_count;
        for (uint32_t p = 0; p < out.plane_count; ++p) {
            layout->planes[p].width = (uint32_t)out.planes[p].width;
            layout->planes[p].height = (uint32_t)out.planes[p].height;
            layout->planes[p].offset = out.planes[p].offset;
            layout->planes[p].bytes_per_row = (uint32_t)out.planes[p].bytes_per_row;
            layout->planes[p].size = out.planes[p].size;
            layout->planes[p].elements = out.planes[p].elements;
            if (out.planes[p].elements & 0xffffu)
                layout->planes[p].bytes_per_element = out.planes[p].elements & 0xffffu;
        }
    }
    HostSurfaceHandle *h = calloc(1, sizeof(*h));
    if (!h) return -1;
    h->conn = conn;
    h->id = out.id;
    h->bytes_per_row = out.bytes_per_row ? (uint32_t)out.bytes_per_row : layout->bytes_per_row;
    h->base = out.pixels;
    h->alloc_size = out.size ? out.size : layout->size;
    *host_id = out.id;
    *host_ref = h;
    *host_base = out.pixels;
    *host_alloc_size = h->alloc_size;
    return 0;
}

static int host_surface_lookup(uint32_t host_id, void **host_ref, uint64_t *host_base, uint64_t *host_alloc_size) {
    if (!host_gpu_passthrough_enabled()) return -1;
    io_connect_t conn = host_surface_root_connect();
    if (!conn || !host_id) return -1;
    uint64_t scalar = host_id;
    uint8_t out[3176] = {0};
    size_t out_sz = sizeof(out);
    if (IOConnectCallMethod(conn, 4, &scalar, 1, NULL, 0, NULL, NULL, out, &out_sz) != KERN_SUCCESS)
        return -1;
    uint64_t pixels = 0, sz = 0, bpr = 0;
    uint32_t sid = 0;
    memcpy(&pixels, out + 0, 8);
    memcpy(&sid, out + 24, 4);
    memcpy(&sz, out + 32, 8);
    memcpy(&bpr, out + 56, 8);
    if (!pixels || !sid) return -1;
    HostSurfaceHandle *h = calloc(1, sizeof(*h));
    if (!h) return -1;
    h->conn = conn;
    h->id = sid;
    h->bytes_per_row = (uint32_t)bpr;
    h->base = pixels;
    h->alloc_size = sz;
    *host_ref = h;
    *host_base = pixels;
    *host_alloc_size = sz;
    return 0;
}

static int host_surface_copy_pixels(void *host_ref, uint8_t *dst, uint32_t width, uint32_t height,
                                    uint32_t dst_stride) {
    if (!host_ref || !dst) return -1;
    const HostSurfaceHandle *h = (const HostSurfaceHandle *)host_ref;
    uint32_t seed = 0;
    if (IOConnectTrap6(h->conn, 2, h->id, 1, (uintptr_t)&seed, 0, 0, 0) != KERN_SUCCESS) return -1;
    const uint8_t *src = (const uint8_t *)(uintptr_t)h->base;
    size_t row_bytes = (size_t)width * 4;
    if (src && h->bytes_per_row >= row_bytes && dst_stride >= row_bytes) {
        for (uint32_t row = 0; row < height; ++row)
            memcpy(dst + (size_t)row * dst_stride, src + (size_t)row * h->bytes_per_row, row_bytes);
    }
    IOConnectTrap6(h->conn, 3, h->id, 1, (uintptr_t)&seed, 0, 0, 0);
    return src ? 0 : -1;
}

static void host_surface_release(void *host_ref) {
    if (!host_ref) return;
    HostSurfaceHandle *h = (HostSurfaceHandle *)host_ref;
    IOConnectTrap6(h->conn, 4, h->id, 0, 0, 0, 0, 0);
    IOConnectTrap6(h->conn, 5, h->id, 0, 0, 0, 0, 0);
    free(h);
}

static int read_host_info(int32_t flavor, int32_t values[12]) {
    _Static_assert(HOST_BASIC_INFO_COUNT == 12 && HOST_PRIORITY_INFO_COUNT == 8, "host_info ABI");
    _Static_assert(HOST_SCHED_INFO_COUNT == 2 && HOST_PREFERRED_USER_ARCH_COUNT == 2, "host_info short replies");
    mach_msg_type_number_t count;
    switch (flavor) {
    case HOST_BASIC_INFO: count = HOST_BASIC_INFO_COUNT; break;
    case HOST_PRIORITY_INFO: count = HOST_PRIORITY_INFO_COUNT; break;
    case HOST_SCHED_INFO: count = HOST_SCHED_INFO_COUNT; break;
    case HOST_PREFERRED_USER_ARCH: count = HOST_PREFERRED_USER_ARCH_COUNT; break;
    default: return -LINUX_EINVAL;
    }
    mach_msg_type_number_t expected = count;
    mach_port_t host = mach_host_self();
    kern_return_t result = host_info(host, flavor, values, &count);
    mach_port_deallocate(mach_task_self(), host);
    return result == KERN_SUCCESS && count == expected ? 0 : -LINUX_EIO;
}

// The kernel supplies a bounded scratch buffer. No guest pointer or guest
// port name crosses into the host RPC.
static int read_host_statistics(int wide, int32_t flavor, int32_t *words, uint32_t *count) {
    mach_port_t host = mach_host_self();
    mach_msg_type_number_t n = *count;
    kern_return_t result = wide ? host_statistics64(host, flavor, words, &n)
                                : host_statistics(host, flavor, words, &n);
    mach_port_deallocate(mach_task_self(), host);
    *count = n;
    return result;
}

static int host_timebase(uint32_t values[2]) {
    mach_timebase_info_data_t info;
    if (mach_timebase_info(&info) != KERN_SUCCESS) return -LINUX_EIO;
    values[0] = info.numer;
    values[1] = info.denom;
    return 0;
}

static int host_file_volume(const GuestFdResource *file, DarwinFileVolume *volume) {
    const ProxyFs *owner = darwin_file_owner(file);
    if (!owner || (file->kind != GUEST_FILE_NATIVE && file->kind != GUEST_FILE_DIRECTORY))
        return -LINUX_EOPNOTSUPP;
    int fd = (int)file->handle;
    struct attrlist list = {.bitmapcount = ATTR_BIT_MAP_COUNT,
                            .volattr = ATTR_VOL_INFO | ATTR_VOL_MOUNTFLAGS | ATTR_VOL_CAPABILITIES};
    DarwinVolumeAttributes native;
    if (fgetattrlist(fd, &list, &native, sizeof(native), 0)) return -darwin_linux_errno(errno);
    if (native.size != sizeof(native)) return -LINUX_EIO;
    if (native.mount_flags & MNT_RDONLY) volume->mount_flags |= DARWIN_MNT_RDONLY;
    if (native.mount_flags & MNT_DONTBROWSE) volume->mount_flags |= DARWIN_MNT_DONTBROWSE;
    if (owner->has_root_device) {
        struct stat status;
        if (fstat(fd, &status)) return -darwin_linux_errno(errno);
        if ((uint64_t)status.st_dev == owner->root_device) volume->mount_flags |= DARWIN_MNT_ROOTFS;
    }

    list.volattr = 0;
    list.forkattr = ATTR_CMNEXT_EXT_FLAGS;
    unsigned char extended[sizeof(uint32_t) + sizeof(volume->extended_flags)];
    if (fgetattrlist(fd, &list, extended, sizeof(extended), FSOPT_ATTR_CMN_EXTENDED))
        return -darwin_linux_errno(errno);
    uint32_t size;
    memcpy(&size, extended, sizeof(size));
    if (size != sizeof(extended)) return -LINUX_EIO;
    uint64_t flags;
    memcpy(&flags, extended + sizeof(size), sizeof(flags));
    if (flags & EF_IS_SYNTHETIC) volume->extended_flags |= DARWIN_EF_IS_SYNTHETIC;

    // The sealed bit applies only to files on the native read-only volume.
    if (native.valid[VOL_CAPABILITIES_FORMAT] & VOL_CAP_FMT_SEALED) {
        volume->volume_format_valid = DARWIN_VOL_CAP_FMT_SEALED;
        if ((native.mount_flags & MNT_RDONLY) && (native.capabilities[VOL_CAPABILITIES_FORMAT] & VOL_CAP_FMT_SEALED))
            volume->volume_format = DARWIN_VOL_CAP_FMT_SEALED;
    }
    return 0;
}

// This transport tag follows ports imported from the render server.
enum { HOST_RENDER_SERVER = 1u << 16 };

// Route A (macOS host-bridge) external Mach service allowlist.
// Enabled explicitly by --gui=host. The guest kernel owns the Mach rights.
static int host_service_flags_for(const char *name, uint32_t *flags) {
    if (!name) return 0;
    if (!strcmp(name, "com.apple.system.notification_center")) {
        *flags = DARWIN_SERVICE_FLAG_NOTIFY;
        return 1;
    }
    if (!darwin_guest_host_display()) return 0;
    if (!strcmp(name, "com.apple.windowserver.active") ||
        !strcmp(name, "com.apple.windowserver") ||
        !strcmp(name, "com.apple.CARenderServer")) {
        *flags = DARWIN_SERVICE_FLAG_WRITABLE_MEM | DARWIN_SERVICE_FLAG_GRAPHICS;
        if (!strcmp(name, "com.apple.CARenderServer")) *flags |= HOST_RENDER_SERVER;
        return 1;
    }
    // --gui=host WindowServer requires app PSN check-in with launchservicesd.
    if (!strcmp(name, "com.apple.coreservices.launchservicesd")) {
        *flags = DARWIN_SERVICE_FLAG_CONNECTIONS;
        return 1;
    }
    if (!strcmp(name, "com.apple.dock.server") ||
        !strcmp(name, "com.apple.fonts") ||
        !strcmp(name, "com.apple.iohideventsystem") ||
        !strcmp(name, "com.apple.tsm.uiserver") ||
        !strcmp(name, "com.apple.DiskArbitration.diskarbitrationd")) {
        *flags = DARWIN_SERVICE_FLAG_NONE;
        return 1;
    }
    return 0;
}

static int host_service_activity_ids(int count, uint64_t *first) {
    if (!darwin_guest_host_display()) return KERN_NOT_SUPPORTED;
    return mach_generate_activity_id(mach_task_self(), count, first);
}

static int host_service_lookup(const char *name, uint32_t user, uint32_t *endpoint, uint32_t *flags) {
    int trace = debug_option("darwin-service-trace") != NULL;
    uint32_t svc_flags = 0;
    // Resolve WindowManagement only in this worker's own login domain.
    // Never route a guest-supplied UID to another user's bootstrap namespace.
    if (user && user == geteuid() && darwin_guest_host_display() &&
        !strcmp(name, "com.apple.windowmanager.server")) {
        svc_flags = DARWIN_SERVICE_FLAG_CONNECTIONS;
    } else if (user || !host_service_flags_for(name, &svc_flags)) {
        if (trace)
            dprintf(STDERR_FILENO, "vmia darwin-service lookup %s -> DENIED\n", name ? name : "(null)");
        return DARWIN_BOOTSTRAP_UNKNOWN_SERVICE;
    }
    mach_port_t port = MACH_PORT_NULL;
    kern_return_t result = bootstrap_look_up(bootstrap_port, name, &port);
    if (trace)
        dprintf(STDERR_FILENO, "vmia darwin-service lookup %s -> kr=%d port=0x%x\n", name, result, (unsigned)port);
    if (result != KERN_SUCCESS) return result;
    if (!MACH_PORT_VALID(port)) return DARWIN_BOOTSTRAP_UNKNOWN_SERVICE;
    if (!strcmp(name, "com.apple.dock.server") || !strcmp(name, "com.apple.windowserver.active"))
        darwin_guest_apply_dock_icon();
    *endpoint = port;
    *flags = svc_flags;
    return 0;
}

static int host_service_has_graphics(void) {
    if (!darwin_guest_host_display()) return 0;
    mach_port_t port = MACH_PORT_NULL;
    kern_return_t result = bootstrap_look_up(bootstrap_port, "com.apple.windowserver.active", &port);
    if (result != KERN_SUCCESS || !MACH_PORT_VALID(port)) return 0;
    mach_port_deallocate(mach_task_self(), port);
    return 1;
}

static int host_service_self_identity(uint32_t *endpoint) {
    if (!darwin_guest_host_display()) return KERN_NOT_SUPPORTED;
    return task_create_identity_token(mach_task_self(), endpoint);
}

static int host_service_connection_create(uint32_t service, uint32_t *endpoint) {
    mach_port_options_t opts = {.flags = MPO_CONNECTION_PORT | MPO_INSERT_SEND_RIGHT,
                                .service_port_name = service};
    return mach_port_construct(mach_task_self(), &opts, 0, endpoint);
}

static void host_service_connection_cancel(uint32_t endpoint) {
    mach_port_destruct(mach_task_self(), endpoint, -1, 0);
}

__attribute__((weak)) extern void vmia_gpu_metal_flush_surfaces(void);

enum {
    HOST_SURF_POOL_MAX = 48,
    HOST_SURF_POOL_MAX_BYTES = 192u * 1024u * 1024u,
    HOST_SURF_POOL_MAX_SINGLE = 32u * 1024u * 1024u,
};

typedef struct {
    int used;
    uint64_t last_seq;
    DarwinSurfaceLayout layout;
    DarwinSurfaceInfo out;
} HostSurfacePoolEntry;

static pthread_mutex_t g_host_surf_pool_lock = PTHREAD_MUTEX_INITIALIZER;
static pid_t g_host_surf_pool_pid = 0;
static uint64_t g_host_surf_pool_seq = 0;
static uint64_t g_host_surf_pool_bytes = 0;
static HostSurfacePoolEntry g_host_surf_pool[HOST_SURF_POOL_MAX];

static int host_surf_layout_equal(const DarwinSurfaceLayout *a, const DarwinSurfaceLayout *b) {
    if (a->width != b->width || a->height != b->height ||
        a->bytes_per_element != b->bytes_per_element || a->bytes_per_row != b->bytes_per_row ||
        a->pixel_format != b->pixel_format || a->size != b->size || a->plane_count != b->plane_count)
        return 0;
    if (a->plane_count >= 2) {
        for (uint32_t p = 0; p < a->plane_count && p < DARWIN_SURFACE_MAX_PLANES; ++p) {
            if (a->planes[p].width != b->planes[p].width || a->planes[p].height != b->planes[p].height ||
                a->planes[p].bytes_per_element != b->planes[p].bytes_per_element ||
                a->planes[p].bytes_per_row != b->planes[p].bytes_per_row ||
                a->planes[p].offset != b->planes[p].offset || a->planes[p].size != b->planes[p].size)
                return 0;
        }
    }
    return 1;
}

// IOSurface's shared kernel/user control page stores the live global use count
// (including active Mach port send rights held by CARenderServer) at offset +24.
// When it reads 0, no external consumer references the surface, so its already-mapped
// pages can be reused safely without page-faulting a fresh allocation.
static int host_surf_is_idle(const DarwinSurfaceInfo *out) {
    if (!out->control) return 0;
    return __atomic_load_n((const uint32_t *)(uintptr_t)(out->control + 24), __ATOMIC_ACQUIRE) == 0;
}

static int host_surf_pool_acquire(const DarwinSurfaceLayout *layout, DarwinSurfaceInfo *out) {
    pid_t pid = getpid();
    pthread_mutex_lock(&g_host_surf_pool_lock);
    if (g_host_surf_pool_pid != pid) {
        memset(g_host_surf_pool, 0, sizeof(g_host_surf_pool));
        g_host_surf_pool_pid = pid;
        g_host_surf_pool_bytes = 0;
        g_host_surf_pool_seq = 0;
    }
    for (int i = 0; i < HOST_SURF_POOL_MAX; ++i) {
        HostSurfacePoolEntry *e = &g_host_surf_pool[i];
        if (e->used && host_surf_layout_equal(&e->layout, layout) && host_surf_is_idle(&e->out)) {
            *out = e->out;
            g_host_surf_pool_bytes -= e->out.size;
            e->used = 0;
            pthread_mutex_unlock(&g_host_surf_pool_lock);
            return 1;
        }
    }
    pthread_mutex_unlock(&g_host_surf_pool_lock);
    return 0;
}

static void host_surf_pool_release(io_connect_t conn, const DarwinSurfaceLayout *layout,
                                   const DarwinSurfaceInfo *out) {
    if (!out->control || !out->id || !out->size || out->size > HOST_SURF_POOL_MAX_SINGLE) {
        (void)IOConnectTrap1(conn, 4, out->id); // RELEASE
        (void)IOConnectTrap1(conn, 5, out->id); // DESTROY_MAPPING
        return;
    }
    uint32_t evict_ids[HOST_SURF_POOL_MAX];
    int evict_count = 0;
    int release_self = 0;
    pid_t pid = getpid();
    pthread_mutex_lock(&g_host_surf_pool_lock);
    if (g_host_surf_pool_pid != pid) {
        release_self = 1;
    } else {
        for (;;) {
            int free_slot = -1;
            for (int i = 0; i < HOST_SURF_POOL_MAX; ++i) {
                if (!g_host_surf_pool[i].used) { free_slot = i; break; }
            }
            if (free_slot >= 0 && g_host_surf_pool_bytes + out->size <= HOST_SURF_POOL_MAX_BYTES) {
                HostSurfacePoolEntry *e = &g_host_surf_pool[free_slot];
                e->used = 1;
                e->last_seq = ++g_host_surf_pool_seq;
                e->layout = *layout;
                e->out = *out;
                g_host_surf_pool_bytes += out->size;
                break;
            }
            // Evict the oldest idle entry to make room.
            int victim = -1;
            uint64_t oldest = UINT64_MAX;
            for (int i = 0; i < HOST_SURF_POOL_MAX; ++i) {
                HostSurfacePoolEntry *e = &g_host_surf_pool[i];
                if (e->used && e->last_seq < oldest && host_surf_is_idle(&e->out)) {
                    oldest = e->last_seq;
                    victim = i;
                }
            }
            if (victim < 0) {
                release_self = 1;
                break;
            }
            evict_ids[evict_count++] = g_host_surf_pool[victim].out.id;
            g_host_surf_pool_bytes -= g_host_surf_pool[victim].out.size;
            g_host_surf_pool[victim].used = 0;
        }
    }
    pthread_mutex_unlock(&g_host_surf_pool_lock);
    for (int i = 0; i < evict_count; ++i) {
        (void)IOConnectTrap1(conn, 4, evict_ids[i]); // RELEASE
        (void)IOConnectTrap1(conn, 5, evict_ids[i]); // DESTROY_MAPPING
    }
    if (release_self) {
        (void)IOConnectTrap1(conn, 4, out->id); // RELEASE
        (void)IOConnectTrap1(conn, 5, out->id); // DESTROY_MAPPING
    }
}

// Publish a private snapshot for the render server. No global surface ID or
// host GPU connection is exposed to the guest. Uses a per-PID IOSurfaceRoot
// IOConnect instead of IOSurfaceCreate(), because IOSurface.framework caches
// its Mach connection port before fork() and returns NULL in forked workers.
static int host_service_surface(const DarwinSurfaceLayout *layout, const uint8_t *pixels, uint32_t *endpoint) {
    if (!layout->width || !layout->height || layout->plane_count > DARWIN_SURFACE_MAX_PLANES)
        return KERN_INVALID_ARGUMENT;
    if (layout->plane_count < 2) {
        uint64_t bytes = (uint64_t)layout->height * layout->bytes_per_row;
        if (!layout->bytes_per_element || bytes > layout->size ||
            (uint64_t)layout->width * layout->bytes_per_element > layout->bytes_per_row) return KERN_INVALID_ARGUMENT;
    } else {
        for (uint32_t p = 0; p < layout->plane_count; ++p) {
            const DarwinSurfacePlaneLayout *pl = &layout->planes[p];
            uint64_t pbytes = (uint64_t)pl->height * pl->bytes_per_row;
            if (!pl->width || !pl->height || !pl->bytes_per_element ||
                (uint64_t)pl->width * pl->bytes_per_element > pl->bytes_per_row ||
                pl->offset > layout->size || pbytes > layout->size - pl->offset)
                return KERN_INVALID_ARGUMENT;
        }
    }
    if (vmia_gpu_metal_flush_surfaces) vmia_gpu_metal_flush_surfaces();
    io_connect_t conn = host_surface_root_connect();
    if (!conn) return KERN_FAILURE;
    DarwinSurfaceInfo out = {0};
    if (!host_surf_pool_acquire(layout, &out)) {
        char xml[2048];
        int n = format_surface_xml(layout, 0, 0, xml, sizeof(xml));
        if (n <= 0) return KERN_INVALID_ARGUMENT;
        uint64_t scalar = 0;
        size_t out_sz = sizeof(out);
        if (IOConnectCallMethod(conn, DARWIN_SURFACE_CREATE, &scalar, 1, xml, (size_t)n + 1,
                                NULL, NULL, &out, &out_sz) != KERN_SUCCESS || !out.pixels || !out.id)
            return KERN_FAILURE;
    }
    int result = KERN_FAILURE;
    uint8_t *base = (uint8_t *)(uintptr_t)out.pixels;
    int copied = 0;
    if (layout->plane_count >= 2) {
        if (out.plane_count == layout->plane_count) {
            copied = 1;
            for (uint32_t p = 0; p < layout->plane_count; ++p) {
                const DarwinSurfacePlaneLayout *pl = &layout->planes[p];
                size_t host_bpr = (size_t)out.planes[p].bytes_per_row;
                size_t row_bytes = (size_t)pl->width * (size_t)pl->bytes_per_element;
                uint64_t dst_off = out.planes[p].offset;
                if (host_bpr < row_bytes || dst_off > out.size ||
                    (uint64_t)host_bpr * (uint64_t)pl->height > out.size - dst_off) {
                    copied = 0;
                    break;
                }
                const uint8_t *src = pixels + pl->offset;
                uint8_t *dst = base + dst_off;
                if (host_bpr == pl->bytes_per_row) {
                    memcpy(dst, src, (size_t)pl->height * host_bpr);
                } else {
                    for (uint32_t y = 0; y < pl->height; ++y)
                        memcpy(dst + (size_t)y * host_bpr, src + (size_t)y * pl->bytes_per_row, row_bytes);
                }
            }
        }
    } else {
        size_t host_bpr = (size_t)out.bytes_per_row;
        size_t row_bytes = (size_t)layout->width * (size_t)layout->bytes_per_element;
        if (host_bpr >= row_bytes && out.size >= (uint64_t)host_bpr * (uint64_t)layout->height) {
            if (host_bpr == layout->bytes_per_row) {
                memcpy(base, pixels, (size_t)layout->height * host_bpr);
            } else {
                for (uint32_t y = 0; y < layout->height; ++y)
                    memcpy(base + (size_t)y * host_bpr, pixels + (size_t)y * layout->bytes_per_row, row_bytes);
            }
            copied = 1;
        }
    }
    if (copied) {
        uint64_t exp_in[2] = {out.id, 0};
        uint64_t out_port = 0;
        uint32_t out_cnt = 1;
        if (IOConnectCallScalarMethod(conn, DARWIN_SURFACE_EXPORT_PORT, exp_in, 2, &out_port, &out_cnt) == KERN_SUCCESS &&
            out_cnt == 1 && out_port <= UINT32_MAX && MACH_PORT_VALID((mach_port_t)out_port)) {
            *endpoint = (uint32_t)out_port;
            result = KERN_SUCCESS;
        }
    }
    if (result == KERN_SUCCESS) {
        host_surf_pool_release(conn, layout, &out);
    } else {
        (void)IOConnectTrap1(conn, 4, out.id); // RELEASE
        (void)IOConnectTrap1(conn, 5, out.id); // DESTROY_MAPPING
    }
    return result;
}

static int host_service_memory_entry(void *view, uint64_t size, int writable, uint32_t *endpoint) {
    memory_object_size_t length = size;
    vm_prot_t access = writable ? VM_PROT_READ | VM_PROT_WRITE : VM_PROT_READ;
    kern_return_t result = mach_make_memory_entry_64(mach_task_self(), &length, (uintptr_t)view,
                                                     access, endpoint, MACH_PORT_NULL);
    if (!result && length != size) {
        mach_port_deallocate(mach_task_self(), *endpoint);
        *endpoint = MACH_PORT_NULL;
        return KERN_INVALID_ARGUMENT;
    }
    return result;
}

static void host_service_release(uint32_t endpoint) {
    mach_port_deallocate(mach_task_self(), endpoint);
}

extern mach_msg_return_t mach_msg2_internal(void *data, uint64_t option64, uint64_t msgh_bits_and_send_size,
                                            uint64_t msgh_remote_and_local_port, uint64_t msgh_voucher_and_id,
                                            uint64_t desc_count_and_rcv_name, uint64_t rcv_size_and_priority,
                                            uint64_t timeout);

// Measure the host call alone. Exclude reply port management and trace I/O.
typedef struct {
    uint64_t wall, cpu;
} ServiceTime;

static ServiceTime service_time(int trace) {
    if (!trace) return (ServiceTime){0};
    return (ServiceTime){clock_gettime_nsec_np(CLOCK_UPTIME_RAW), clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID)};
}

static void trace_service_rpc(uint32_t endpoint, uint32_t id, uint32_t sent, int result,
                              const mach_msg_header_t *reply, ServiceTime start, ServiceTime end,
                              uint32_t requested, uint32_t forwarded) {
    dprintf(STDERR_FILENO, "vmia darwin-service rpc ep=0x%x id=0x%x(%u) sent=%u -> kr=%d rep_id=0x%x rep_sz=%u"
            " wall_ns=%llu cpu_ns=%llu qos_requested=%d qos_forwarded=%d\n", endpoint, id, id, sent, result,
            !result && reply ? (unsigned)reply->msgh_id : 0u, !result && reply ? (unsigned)reply->msgh_size : 0u,
            end.wall - start.wall, end.cpu - start.cpu,
            !!(requested & MACH_SEND_PROPAGATE_QOS), !!(forwarded & MACH_SEND_PROPAGATE_QOS));
}

static int host_service_call(uint32_t endpoint, void *message, uint32_t sent, uint32_t capacity,
                             uint32_t options) {
    mach_msg_header_t *header = message;
    uint32_t req_id = (uint32_t)header->msgh_id;
    int trace = debug_option("darwin-service-trace") != NULL;
    mach_port_t reply = header->msgh_local_port;
    mach_port_options_t allocation = {.flags = MPO_REPLY_PORT};
    kern_return_t result;
    if (capacity) {
        result = mach_port_construct(mach_task_self(), &allocation, 0, &reply);
        if (result) return result;
    }

    uint32_t bits = (header->msgh_bits & MACH_MSGH_BITS_COMPLEX) |
                    MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, reply ? MACH_MSG_TYPE_MAKE_SEND_ONCE : 0);
    header->msgh_bits = bits;
    header->msgh_remote_port = endpoint;
    header->msgh_local_port = reply;
    header->msgh_voucher_port = MACH_PORT_NULL;
    if (req_id >= 2800 && req_id < 2900) {
        uint32_t desc_count = 0;
        if ((bits & MACH_MSGH_BITS_COMPLEX) && sent >= sizeof(mach_msg_header_t) + sizeof(uint32_t))
            memcpy(&desc_count, (const uint8_t *)message + sizeof(mach_msg_header_t), sizeof(desc_count));
        uint64_t opt64 = (uint64_t)(MACH_SEND_MSG | MACH_SEND_TIMEOUT) | (UINT64_C(1) << 33); // MACH64_SEND_KOBJECT_CALL
        if (capacity) opt64 |= (uint64_t)(MACH_RCV_MSG | MACH_RCV_TIMEOUT | (options & MACH_RCV_TRAILER_MASK));
        ServiceTime start = service_time(trace);
        result = mach_msg2_internal(header, opt64,
                                    ((uint64_t)sent << 32) | bits,
                                    ((uint64_t)reply << 32) | endpoint,
                                    ((uint64_t)req_id << 32),
                                    ((uint64_t)reply << 32) | desc_count,
                                    (uint64_t)capacity,
                                    1000);
        ServiceTime end = service_time(trace);
        if (capacity) mach_port_destruct(mach_task_self(), reply, 0, 0);
        if (!result) header->msgh_local_port = MACH_PORT_NULL;
        if (trace) trace_service_rpc(endpoint, req_id, sent, result, capacity ? header : NULL,
                                     start, end, options, (uint32_t)opt64);
        return result;
    }
    if (!capacity) {
        ServiceTime start = service_time(trace);
        result = mach_msg(header, MACH_SEND_MSG | MACH_SEND_TIMEOUT | (reply ? options & MACH_MSG_STRICT_REPLY : 0),
                          sent, 0, 0, 1000, MACH_PORT_NULL);
        if (trace) {
            ServiceTime end = service_time(trace);
            dprintf(STDERR_FILENO, "vmia darwin-service send ep=0x%x id=0x%x(%u) sent=%u -> kr=%d"
                    " wall_ns=%llu cpu_ns=%llu\n", endpoint, req_id, req_id, sent, result,
                    end.wall - start.wall, end.cpu - start.cpu);
        }
        return result;
    }
    // Preserve the caller's request to propagate the host thread's QoS on
    // a synchronous exchange. Never accept a guest priority or voucher.
    mach_msg_option_t forwarded = MACH_SEND_MSG | MACH_RCV_MSG | MACH_SEND_TIMEOUT | MACH_RCV_TIMEOUT |
                                  (options & (MACH_RCV_TRAILER_MASK | MACH_SEND_PROPAGATE_QOS));
    ServiceTime start = service_time(trace);
    result = mach_msg(header, forwarded, sent, capacity, reply, 1000, MACH_PORT_NULL);
    ServiceTime end = service_time(trace);
    mach_port_destruct(mach_task_self(), reply, 0, 0);
    if (!result) header->msgh_local_port = MACH_PORT_NULL;
    if (trace) trace_service_rpc(endpoint, req_id, sent, result, header, start, end, options, forwarded);
    return result;
}

static char *record_inline(char *out, const unsigned char *bytes, uint32_t size) {
    static const char digits[] = "0123456789abcdef";
    for (uint32_t i = 0; i < size; ++i) {
        *out++ = digits[bytes[i] >> 4];
        *out++ = digits[bytes[i] & 15];
    }
    return out;
}

// Capture each exchange as one JSON line. The receive overwrites the request.
// Never follow out-of-line addresses or record a failed receive as a reply.
static int host_service_exchange(uint32_t endpoint, uint32_t flags, void *message, uint32_t sent,
                                 uint32_t capacity, uint32_t options) {
    if (!(flags & DARWIN_SERVICE_FLAG_GRAPHICS) || !debug_option("darwin-mig-record"))
        return host_service_call(endpoint, message, sent, capacity, options);
    mach_msg_header_t *header = message;
    int id = header->msgh_id;
    char *line = malloc(384 + 2 * ((size_t)sent + capacity));
    if (!line) return host_service_call(endpoint, message, sent, capacity, options);
    char *pos = line + snprintf(line, 256, "vmia-mig {\"pid\":%d,\"service\":\"%s\",\"endpoint\":%u,"
                               "\"id\":%d,\"request\":\"", getpid(),
                               flags & HOST_RENDER_SERVER ? "CARenderServer" : "WindowServer", endpoint, id);
    pos = record_inline(pos, message, sent);
    int result = host_service_call(endpoint, message, sent, capacity, options);
    int received = !result && capacity && header->msgh_size >= sizeof(*header) && header->msgh_size <= capacity;
    pos += snprintf(pos, 128, "\",\"kr\":%d,\"reply_id\":%d,\"reply\":\"", result, received ? header->msgh_id : 0);
    if (received) pos = record_inline(pos, message, header->msgh_size);
    memcpy(pos, "\"}\n", 3);
    size_t length = (size_t)(pos - line) + 3;
    for (size_t offset = 0; offset < length;) {
        ssize_t n = write(STDERR_FILENO, line + offset, length - offset);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        offset += (size_t)n;
    }
    free(line);
    return result;
}

static void host_service_discard(void *message) {
    mach_msg_destroy(message);
}

typedef struct {
    dispatch_source_t source;
    mach_port_t endpoint;
    uint32_t guest_name;
} DisplayReceiver;

static void display_receive(void *context) {
    DisplayReceiver *receiver = context;
    const size_t capacity = 64 * 1024 + sizeof(mach_msg_max_trailer_t);
    mach_msg_header_t *header = malloc(capacity);
    if (!header) return;
    while (!dispatch_source_testcancel(receiver->source)) {
        mach_msg_option_t options = MACH_RCV_MSG | MACH_RCV_TIMEOUT | MACH_RCV_TRAILER_ELEMENTS(MACH_RCV_TRAILER_AUDIT);
        if (mach_msg(header, options, 0, (mach_msg_size_t)capacity, receiver->endpoint, 0, MACH_PORT_NULL)) break;
        if (debug_option("darwin-service-trace"))
            dprintf(STDERR_FILENO, "vmia darwin-service received port=0x%x id=0x%x size=%u bits=0x%x\n",
                    receiver->guest_name, (unsigned)header->msgh_id, header->msgh_size, header->msgh_bits);
        if (!fixed_native_ingest_mach(receiver->guest_name, (uintptr_t)receiver, header, (uint32_t)capacity))
            mach_msg_destroy(header);
    }
    free(header);
}

static void service_receiver_cancelled(void *context) {
    DisplayReceiver *receiver = context;
    mach_port_destruct(mach_task_self(), receiver->endpoint, 0, 0);
    dispatch_release(receiver->source);
    free(receiver);
}

static int host_service_receiver_adopt(uint32_t name, uint32_t endpoint, uintptr_t *handle) {
    DisplayReceiver *receiver = calloc(1, sizeof(*receiver));
    if (!receiver) return KERN_RESOURCE_SHORTAGE;
    receiver->endpoint = endpoint;
    receiver->source = dispatch_source_create(DISPATCH_SOURCE_TYPE_MACH_RECV, receiver->endpoint, 0,
                                              dispatch_get_global_queue(DISPATCH_QUEUE_PRIORITY_DEFAULT, 0));
    if (!receiver->source) {
        free(receiver);
        return KERN_RESOURCE_SHORTAGE;
    }
    receiver->guest_name = name;
    dispatch_set_context(receiver->source, receiver);
    dispatch_source_set_event_handler_f(receiver->source, display_receive);
    dispatch_source_set_cancel_handler_f(receiver->source, service_receiver_cancelled);
    *handle = (uintptr_t)receiver;
    dispatch_activate(receiver->source);
    return KERN_SUCCESS;
}

static int host_service_receiver_open(uint32_t name, int reply, uint32_t *endpoint, uintptr_t *handle) {
    mach_port_options_t allocation = {.flags = reply ? MPO_REPLY_PORT : 0};
    kern_return_t result = mach_port_construct(mach_task_self(), &allocation, 0, endpoint);
    if (result) return result;
    result = host_service_receiver_adopt(name, *endpoint, handle);
    if (result) mach_port_destruct(mach_task_self(), *endpoint, 0, 0);
    return result;
}

static void host_service_receiver_close(uintptr_t handle) {
    DisplayReceiver *receiver = (DisplayReceiver *)handle;
    dispatch_source_cancel(receiver->source);
}

static int host_map_memory_entry(uint32_t endpoint, uint64_t address, uint64_t size, uint64_t offset,
                                   uint32_t protection, uint32_t maximum) {
    const GuestMemory *memory = darwin_guest_process() ? darwin_guest_process()->memory : NULL;
    if (!memory) return DARWIN_KERN_INVALID_ARGUMENT;
    uint64_t done = 0;
    while (done < size) {
        size_t piece = guest_memory_piece(memory, address + done, (size_t)(size - done));
        if (!piece) return DARWIN_KERN_NO_SPACE;
        mach_vm_address_t target = (uintptr_t)guest_memory_data(memory, address + done);
        kern_return_t kr = mach_vm_map(mach_task_self(), &target, piece, 0, VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE,
                                       endpoint, offset + done, FALSE, (vm_prot_t)protection,
                                       (vm_prot_t)maximum, VM_INHERIT_SHARE);
        if (kr != KERN_SUCCESS) return kr;
        done += piece;
    }
    return KERN_SUCCESS;
}

static void coalition_write_notice(uint64_t id, uint64_t threshold_bytes) {
    char message[96];
    int size = snprintf(message, sizeof(message), "Darwin coalition %llu reached its %llu MiB write threshold\n",
                        (unsigned long long)id, (unsigned long long)(threshold_bytes >> 20));
    if (size > 0 && (size_t)size < sizeof(message)) fixed_native_console_write(message, (size_t)size);
}

static void host_diag_log(const char *tag, int64_t a, int64_t b, int64_t c) {
    if (getenv("ELFRUN_TRACE_SANDBOX") && !strncmp(tag, "sandbox_", 8)) {
        KernelProcess *proc = darwin_guest_process();
        const char *comm = proc && proc->tasks && proc->tasks->comm[0] ? proc->tasks->comm : "?";
        char msg[256];
        int len = snprintf(msg, sizeof(msg), "vmia-sb: pid=%d comm=%s %s a=%lld b=%lld c=%lld\n",
                           proc ? proc->pid : -1, comm, tag, (long long)a, (long long)b, (long long)c);
        if (len > 0 && (size_t)len < sizeof(msg)) fixed_native_console_write(msg, (size_t)len);
    }
    const char *dir = debug_option("darwin-diag-dir");
    if (!dir || !*dir) dir = getenv("ELFRUN_DARWIN_CRASH_DIR");
    if (!dir || !*dir) return;
    char path[512];
    int n = snprintf(path, sizeof(path), "%s/rpc-errors.log", dir);
    if (n <= 0 || (size_t)n >= sizeof(path)) return;
    int fd = open(path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
    if (fd < 0) return;
    KernelProcess *proc = darwin_guest_process();
    const char *comm = proc && proc->tasks && proc->tasks->comm[0] ? proc->tasks->comm : "?";
    dprintf(fd, "host_pid=%d guest_pid=%d comm=%s %s a=%lld(%#llx) b=%lld(%#llx) c=%lld(%#llx)\n",
            getpid(), proc ? proc->pid : -1, comm,
            tag, (long long)a, (unsigned long long)a,
            (long long)b, (unsigned long long)b,
            (long long)c, (unsigned long long)c);
    close(fd);
}

static int host_service_trace_enabled(void) {
    return debug_option("darwin-service-trace") != NULL;
}

const DarwinHost darwin_guest_primitives = {
    .spawn = darwin_guest_spawn,
    .coalition_write_limit_exceeded = coalition_write_notice,
    .sysctl_mib = host_mib,
    .sysctl_read = host_sysctl,
    .read_host_info = read_host_info,
    .read_host_statistics = read_host_statistics,
    .timebase = host_timebase,
    .absolute_ticks = mach_absolute_time,
    .continuous_ticks = mach_continuous_time,
    .entropy = arc4random_buf,
    .register_signature = host_register_signature,
    .validate_library = host_validate_library,
    .fsgetpath = host_fsgetpath,
    .immutable_code = darwin_host_immutable_code,
    .file_volume = host_file_volume,
    .root_device_status = darwin_guest_root_device_status,
    .sandbox_builtin = darwin_guest_sandbox_builtin,
    .map_shared_cache = darwin_shared_cache_map,
    .map_shared_object = darwin_guest_map_shared_object,
    .unlock_before_wait = darwin_guest_unlock_for_wait,
    .lock_after_wait = darwin_guest_lock_after_wait,
    .service_activity_ids = host_service_activity_ids,
    .service_lookup = host_service_lookup,
    .service_has_graphics = host_service_has_graphics,
    .service_trace_enabled = host_service_trace_enabled,
    .trace_stderr = aarch64_guest_trace_stderr,
    .service_exchange = host_service_exchange,
    .service_discard = host_service_discard,
    .service_receiver_open = host_service_receiver_open,
    .service_receiver_adopt = host_service_receiver_adopt,
    .service_receiver_close = host_service_receiver_close,
    .map_memory_entry = host_map_memory_entry,
    .reserve_guard_at = host_reserve_guard_at,
    .release_guard_at = host_release_guard_at,
    .remap_private = host_remap_private,
    .remap_shared = host_remap_shared,
    .iokit_accelerator_enabled = host_gpu_passthrough_enabled,
    .iokit_open_accelerator = host_iokit_open_accelerator,
    .gpu_backend = &darwin_host_gpu_proxy_backend,
    .iokit_trap = host_iokit_trap,
    .host_task_port = host_task_port,
    .service_self_identity = host_service_self_identity,
    .remap_host_into_guest = host_remap_host_into_guest,
    .query_host_iokit_region = host_query_iokit_region,
    .unmap_host = host_unmap_host,
    .surface_create_host = host_surface_create,
    .surface_lookup_host = host_surface_lookup,
    .surface_copy_host_pixels = host_surface_copy_pixels,
    .surface_release_host = host_surface_release,
    .service_release = host_service_release,
    .service_connection_create = host_service_connection_create,
    .service_connection_cancel = host_service_connection_cancel,
    .service_surface = host_service_surface,
    .service_memory_entry = host_service_memory_entry,
    .thread_start = fixed_native_start_darwin_thread,
    .thread_rendezvous = fixed_native_darwin_rendezvous,
    .futex_wait_until = fixed_native_darwin_futex_wait_until,
    .memory_pressure_subscribe = fixed_native_subscribe_memory_pressure,
    .diag_log = host_diag_log,
};
