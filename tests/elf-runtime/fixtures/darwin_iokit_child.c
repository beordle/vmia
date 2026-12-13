#include <CoreFoundation/CoreFoundation.h>
#include <CoreGraphics/CGGeometry.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/IOBSD.h>
#include <IOSurface/IOSurface.h>
#include <bsm/audit.h>
#include <dlfcn.h>
#include <errno.h>
#include <mach/mach.h>
#include <mach/mig.h>
#include <mach/mig_errors.h>
#include <fcntl.h>
#include <spawn.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/attr.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/sysctl.h>
#include <time.h>
#include <uuid/uuid.h>
#include <sys/wait.h>
#include <unistd.h>

static int check_platform_parent(mach_port_t port, int visible) {
    CFMutableDictionaryRef query = IOServiceMatching("IOResources");
    CFMutableDictionaryRef parent = IOServiceMatching("IOPlatformExpertDevice");
    CFDictionarySetValue(parent, CFSTR("IOPropertyExistsMatch"), CFSTR("model"));
    CFDictionarySetValue(query, CFSTR("IOParentMatch"), parent);
    CFRelease(parent);
    io_service_t result = IOServiceGetMatchingService(port, query);
    if (result) IOObjectRelease(result);
    return !!result != visible;
}

static int check_uuid_match(mach_port_t port, io_service_t platform, CFTypeRef value, int expected) {
    CFMutableDictionaryRef query = IOServiceMatching("IOPlatformExpertDevice");
    if (!query) return 1;
    const void *key = CFSTR("IOPlatformUUID");
    CFDictionaryRef props = CFDictionaryCreate(NULL, &key, &value, 1, &kCFTypeDictionaryKeyCallBacks,
                                               &kCFTypeDictionaryValueCallBacks);
    if (!props) {
        CFRelease(query);
        return 1;
    }
    CFDictionarySetValue(query, CFSTR("IOPropertyMatch"), props);
    CFRelease(props);
    boolean_t matches = 0;
    kern_return_t kr = IOServiceMatchPropertyTable(platform, query, &matches);
    io_service_t found = IOServiceGetMatchingService(port, query);
    int error = kr || !!matches != expected || !!found != expected || (found && !IOObjectIsEqualTo(platform, found));
    if (found) IOObjectRelease(found);
    return error;
}

static int verify_registry_and_audit_policy(io_registry_entry_t platform, io_registry_entry_t resources) {
    struct SandboxProfile;
    void *library = dlopen("/usr/lib/libsandbox.1.dylib", RTLD_LAZY);
    if (!library) return 1;
    struct SandboxProfile *(*compile)(const char *, void *, char **) = dlsym(library, "sandbox_compile_string");
    int (*apply)(struct SandboxProfile *) = dlsym(library, "sandbox_apply");
    void (*release)(struct SandboxProfile *) = dlsym(library, "sandbox_free_profile");
    if (!compile || !apply || !release) return 1;
    struct SandboxProfile *profile = compile(
        "(version 1) (allow default) (deny iokit-get-properties (iokit-property \"model\")) "
        "(deny iokit-get-properties (iokit-property \"IOPlatformUUID\")) (deny system-audit)", NULL, NULL);
    if (!profile) return 1;
    CFTypeRef uuid = IORegistryEntryCreateCFProperty(platform, CFSTR("IOPlatformUUID"), NULL, 0);
    int result = apply(profile);
    release(profile);
    int disclosed = result || !uuid || check_uuid_match(kIOMainPortDefault, platform, uuid, 0);
    if (uuid) CFRelease(uuid);
    if (disclosed) return 1;
    au_asflgs_t flags;
    if (auditon(A_GETSFLAGS, &flags, sizeof(flags)) != -1 || errno != EPERM) return 1;
    CFTypeRef model = IORegistryEntryCreateCFProperty(platform, CFSTR("model"), NULL, 0);
    if (model) {
        CFRelease(model);
        return 1;
    }
    CFMutableDictionaryRef all;
    if (IORegistryEntryCreateCFProperties(platform, &all, NULL, 0)) return 1;
    int exposed = CFDictionaryContainsKey(all, CFSTR("model")) || CFDictionaryContainsKey(all, CFSTR("IOPlatformUUID"));
    CFRelease(all);
    if (exposed) return 1;
    CFMutableDictionaryRef query = IOServiceMatching("IOPlatformExpertDevice");
    if (!query) return 1;
    CFDictionarySetValue(query, CFSTR("IOPropertyExistsMatch"), CFSTR("model"));
    if (IOServiceGetMatchingService(kIOMainPortDefault, query)) return 1;
    if (check_platform_parent(kIOMainPortDefault, 0)) return 1;
    CFTypeRef allowed = IORegistryEntryCreateCFProperty(resources, CFSTR("IOKit"), NULL, 0);
    if (!allowed) return 1;
    CFRelease(allowed);
    return 0;
}

// IOIteratorReset returns void, so also check the MIG reply. A reset can
// rewind the cursor and still report an error to the caller.
static int verify_reset_reply(io_iterator_t iterator) {
    enum { IO_ITERATOR_RESET = 2803 };
    mach_port_t reply = mig_get_reply_port();
    if (!MACH_PORT_VALID(reply)) return 1;
    struct {
        mig_reply_error_t msg;
        mach_msg_trailer_t trailer;
    } buffer = {.msg.Head = {
        .msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, MACH_MSG_TYPE_MAKE_SEND_ONCE),
        .msgh_local_port = reply, .msgh_remote_port = iterator, .msgh_id = IO_ITERATOR_RESET,
    }};
    kern_return_t kr = mach_msg(&buffer.msg.Head, MACH_SEND_MSG | MACH_RCV_MSG | MACH_RCV_TIMEOUT,
                                sizeof(mach_msg_header_t), sizeof(buffer), reply, 5000, MACH_PORT_NULL);
    if (kr) mig_dealloc_reply_port(reply);
    else mig_put_reply_port(reply);
    return kr || buffer.msg.Head.msgh_id != IO_ITERATOR_RESET + 100 ||
           buffer.msg.Head.msgh_size != sizeof(buffer.msg) || buffer.msg.RetCode != KERN_SUCCESS;
}

static int verify_iterator(io_iterator_t iterator, uint64_t expected) {
    if (!iterator || !IOIteratorIsValid(iterator)) return 1;
    for (unsigned pass = 0; pass < 2; ++pass) {
        io_object_t entry = IOIteratorNext(iterator);
        uint64_t id;
        if (!entry || IORegistryEntryGetRegistryEntryID(entry, &id) || id != expected ||
            IOObjectRelease(entry) || IOIteratorNext(iterator)) return 1;
        IOIteratorReset(iterator);
    }
    return IOObjectRelease(iterator) != KERN_SUCCESS;
}

static int verify_properties(io_registry_entry_t root, io_registry_entry_t resources) {
    CFTypeRef service = IORegistryEntryCreateCFProperty(resources, CFSTR("IOKit"), NULL, 0);
    if (!service || !CFEqual(service, CFSTR("IOService"))) return 1;
    CFRelease(service);

    CFMutableDictionaryRef snapshot;
    if (IORegistryEntryCreateCFProperties(resources, &snapshot, NULL, 0)) return 1;
    const void *value = CFDictionaryGetValue(snapshot, CFSTR("IOKit"));
    if (!value || !CFEqual(value, CFSTR("IOService"))) return 1;
    CFRelease(snapshot);
    if (IORegistryEntryCreateCFProperties(root, &snapshot, NULL, 0) || CFDictionaryGetCount(snapshot)) return 1;
    CFRelease(snapshot);

    IOOptionBits options = kIORegistryIterateRecursively | kIORegistryIterateParents;
    CFDataRef model = IORegistryEntrySearchCFProperty(resources, kIOServicePlane, CFSTR("model"), NULL, options);
    if (!model || CFGetTypeID(model) != CFDataGetTypeID() || CFDataGetLength(model) != sizeof("VMIA") ||
        memcmp(CFDataGetBytePtr(model), "VMIA", sizeof("VMIA"))) return 1;
    CFRelease(model);
    service = IORegistryEntrySearchCFProperty(root, kIOServicePlane, CFSTR("IOKit"), NULL, kIORegistryIterateRecursively);
    if (!service || !CFEqual(service, CFSTR("IOService"))) return 1;
    CFRelease(service);

    return IORegistryEntryCreateCFProperty(resources, CFSTR("model"), NULL, 0) ||
           IORegistryEntrySearchCFProperty(resources, "VMIAAbsentPlane", CFSTR("model"), NULL, options) ||
           IORegistryEntrySearchCFProperty(resources, kIOServicePlane, CFSTR("VMIAAbsentProperty"), NULL, options);
}

static int verify_surface_service(mach_port_t main_port) {
    io_service_t service = IOServiceGetMatchingService(main_port, IOServiceNameMatching("IOSurfaceRoot"));
    if (!service || !IOObjectConformsTo(service, "IOSurfaceRoot")) return 1;
    io_connect_t first = IO_OBJECT_NULL, second = IO_OBJECT_NULL, invalid = IO_OBJECT_NULL;
    if (IOServiceOpen(service, mach_task_self(), 1, &invalid) != kIOReturnUnsupported || invalid ||
        IOServiceOpen(service, mach_task_self(), 0, &first) || !first ||
        IOServiceOpen(service, mach_task_self(), 0, &second) || !second || first == second ||
        IOServiceClose(first) || IOServiceClose(second) || IOObjectRelease(service)) return 1;
    return IOSurfaceGetPropertyMaximum(kIOSurfaceWidth) != 16384 ||
           IOSurfaceGetPropertyMaximum(kIOSurfaceBytesPerRow) != 32768 ||
           IOSurfaceGetPropertyAlignment(kIOSurfaceBytesPerRow) != 128 ||
           IOSurfaceGetPropertyAlignment(kIOSurfacePlaneOffset) != (size_t)vm_page_size;
}

static IOSurfaceRef create_surface(int width, int height, int row);

static int surface_pixel_pair(IOSurfaceRef surface, uint32_t first, uint32_t last, int write) {
    if (IOSurfaceGetWidth(surface) != 1280 || IOSurfaceGetHeight(surface) != 720 ||
        IOSurfaceGetBytesPerRow(surface) < 1280 * sizeof(uint32_t)) return 1;
    IOSurfaceLockOptions options = write ? 0 : kIOSurfaceLockReadOnly;
    if (IOSurfaceLock(surface, options, NULL)) return 1;
    uint8_t *base = IOSurfaceGetBaseAddress(surface);
    uint8_t *last_pixel = base + 719 * IOSurfaceGetBytesPerRow(surface) + 1279 * sizeof(uint32_t);
    uint32_t actual_first, actual_last;
    if (write) {
        memcpy(base, &first, sizeof(first));
        memcpy(last_pixel, &last, sizeof(last));
    }
    memcpy(&actual_first, base, sizeof(actual_first));
    memcpy(&actual_last, last_pixel, sizeof(actual_last));
    return IOSurfaceUnlock(surface, options, NULL) || actual_first != first || actual_last != last;
}

static int verify_frame_submission(void *framework, void *display, const char *path) {
    IOReturn (*begin)(void *, uint32_t *) = dlsym(framework, "IOMobileFramebufferSwapBegin");
    IOReturn (*layer)(void *, unsigned, IOSurfaceRef, CGRect, CGRect, unsigned) =
        dlsym(framework, "IOMobileFramebufferSwapSetLayer");
    IOReturn (*end)(void *) = dlsym(framework, "IOMobileFramebufferSwapEnd");
    IOReturn (*wait)(void *, uint32_t, uint32_t) = dlsym(framework, "IOMobileFramebufferSwapWait");
    IOReturn (*copy)(void *, unsigned, IOSurfaceRef *) = dlsym(framework, "IOMobileFramebufferCopyLayerDisplayedSurface");
    if (!begin || !layer || !end || !wait || !copy) return 1;

    // Extra row padding exercises source stride independently of the scanout stride.
    IOSurfaceRef source = create_surface(1280, 720, 5248);
    if (!source) return 1;
    IOSurfaceRef first = NULL, second = NULL;
    uint32_t swap = 0, next = 0;
    const CGRect bounds = {{0, 0}, {1280, 720}};
    if (surface_pixel_pair(source, 0xff443322, 0xff112233, 1) || begin(display, &swap) || !swap ||
        wait(display, swap, 0) != kIOReturnBusy || layer(display, 0, source, bounds, bounds, 0) ||
        IOSurfaceLock(source, 0, NULL) || end(display) != kIOReturnBusy || IOSurfaceUnlock(source, 0, NULL) ||
        end(display) || wait(display, swap, 0) || surface_pixel_pair(source, 0xffaabbcc, 0xffccbbaa, 1) ||
        copy(display, 0, &first) || !first || surface_pixel_pair(first, 0xff443322, 0xff112233, 0) ||
        begin(display, &next) || next == swap || layer(display, 0, source, bounds, bounds, 0) ||
        end(display) || wait(display, next, 0)) return 1;
    CFRelease(source);
    if (copy(display, 0, &second) || !second || surface_pixel_pair(second, 0xffaabbcc, 0xffccbbaa, 0) ||
        surface_pixel_pair(first, 0xff443322, 0xff112233, 0)) return 1;
    CFRelease(first);
    CFRelease(second);

    pid_t observer;
    char *args[] = {(char *)path, "framebuffer-observer", NULL};
    char *env[] = {NULL};
    int status;
    if (posix_spawn(&observer, path, NULL, NULL, args, env) ||
        waitpid(observer, &status, 0) != observer || status) return 1;
    puts("Original IOMobileFramebuffer submitted and read back two isolated BGRA frames");
    return 0;
}

static int verify_virtual_display(const char *path, int observer) {
    void *framework = dlopen("/System/Library/PrivateFrameworks/IOMobileFramebuffer.framework/IOMobileFramebuffer",
                             RTLD_LOCAL | RTLD_NOW);
    if (!framework) return 1;
    CFArrayRef (*create_list)(CFAllocatorRef) = dlsym(framework, "IOMobileFramebufferCreateDisplayList");
    IOReturn (*open_main)(void **) = dlsym(framework, "IOMobileFramebufferGetMainDisplay");
    IOReturn (*get_size)(void *, CGSize *) = dlsym(framework, "IOMobileFramebufferGetDisplaySize");
    if (!create_list || !open_main || !get_size) {
        dlclose(framework);
        return 1;
    }
    CFArrayRef list = create_list(kCFAllocatorDefault);
    CFIndex count = list ? CFArrayGetCount(list) : 0;
    if (list) CFRelease(list);
    void *display = NULL;
    CGSize size = {0};
    int failed = count != 1 || open_main(&display) || !display || get_size(display, &size) ||
                 size.width != 1280 || size.height != 720;
    if (failed) {
        fprintf(stderr, "IOMobileFramebuffer: displays=%ld, main display size=%gx%g\n", count, size.width, size.height);
    } else if (observer) {
        IOReturn (*copy)(void *, unsigned, IOSurfaceRef *) =
            dlsym(framework, "IOMobileFramebufferCopyLayerDisplayedSurface");
        IOSurfaceRef surface = NULL;
        failed = !copy || copy(display, 0, &surface) != kIOReturnNotPermitted || surface;
    } else {
        puts("Original IOMobileFramebuffer opened one 1280x720 guest display");
        failed = verify_frame_submission(framework, display, path);
    }
    dlclose(framework);
    return failed;
}

static IOSurfaceRef create_surface(int width, int height, int row) {
    const void *keys[] = {
        kIOSurfaceName, kIOSurfaceWidth, kIOSurfaceHeight, kIOSurfaceBytesPerElement, kIOSurfacePixelFormat,
        kIOSurfaceBytesPerRow,
    };
    const int data[] = {width, height, 4, 0x42475241, row}; // BGRA
    const void *values[sizeof(keys) / sizeof(keys[0])] = {CFSTR("VMIA pixel buffer")};
    CFIndex count = row ? 6 : 5;
    for (CFIndex i = 1; i < count; ++i) values[i] = CFNumberCreate(NULL, kCFNumberIntType, &data[i - 1]);
    CFDictionaryRef properties = CFDictionaryCreate(NULL, keys, values, count,
        &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    for (CFIndex i = 1; i < count; ++i) CFRelease(values[i]);
    IOSurfaceRef surface = IOSurfaceCreate(properties);
    CFRelease(properties);
    return surface;
}

static int verify_surface_pixels(void) {
    IOSurfaceRef surface = create_surface(97, 33, 0), second = create_surface(97, 33, 397);
    if (!surface || !second || !IOSurfaceGetID(surface) || IOSurfaceGetID(surface) == IOSurfaceGetID(second) ||
        IOSurfaceGetWidth(surface) != 97 || IOSurfaceGetHeight(surface) != 33 ||
        IOSurfaceGetBytesPerRow(surface) != 512 || IOSurfaceGetAllocSize(surface) != 32768 ||
        IOSurfaceGetBytesPerElement(surface) != 4 || IOSurfaceGetPixelFormat(surface) != 0x42475241 ||
        IOSurfaceGetBytesPerRow(second) != 397 || IOSurfaceGetAllocSize(second) != 16384 ||
        create_surface(97, 33, 387)) return 1;
    uint32_t seed;
    if (IOSurfaceGetSeed(surface) || IOSurfaceLock(surface, 0, &seed) || seed != 1 || IOSurfaceGetSeed(surface) != seed)
        return 1;
    unsigned char *pixels = IOSurfaceGetBaseAddress(surface);
    unsigned char *other = IOSurfaceGetBaseAddress(second);
    if (!pixels || !other || pixels == other || (uintptr_t)pixels % vm_page_size || *pixels || *other) return 1;
    pixels[0] = 42;
    pixels[32 * 512 + 96 * 4] = 73;
    if (IOSurfaceLock(surface, 0, &seed) || seed != 2 ||
        IOSurfaceUnlock(surface, 0, &seed) || seed != 2 ||
        IOSurfaceUnlock(surface, 0, &seed) || seed != 2 ||
        IOSurfaceLock(surface, kIOSurfaceLockReadOnly, &seed) || seed != 2 ||
        pixels[0] != 42 || pixels[32 * 512 + 96 * 4] != 73 || *other ||
        IOSurfaceUnlock(surface, kIOSurfaceLockReadOnly, &seed) || seed != 2) return 1;

    // Retiring a surface must leave unrelated mappings at its former address intact.
    unsigned char *replacement = mmap(pixels, vm_page_size, PROT_READ | PROT_WRITE,
                                       MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0);
    if (replacement != pixels) return 1;
    *replacement = 92;
    CFRelease(surface);
    CFRelease(second);
    return *replacement != 92 || munmap(replacement, vm_page_size);
}

enum { SURFACE_READY = 21001, SURFACE_TRANSFER = 21002, SURFACE_TIMEOUT = 5000 };

typedef struct {
    mach_msg_header_t header;
    mach_msg_body_t body;
    mach_msg_port_descriptor_t ports[2];
    mach_msg_trailer_t trailer;
} SurfaceTransfer;

static int surface_receiver(int gate) {
    const mach_port_t task = mach_task_self();
    mach_port_array_t registered;
    mach_msg_type_number_t count;
    mach_port_t reply;
    if (mach_ports_lookup(task, &registered, &count) || !count ||
        mach_port_allocate(task, MACH_PORT_RIGHT_RECEIVE, &reply)) return 21;
    mach_msg_header_t ready = {
        .msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, MACH_MSG_TYPE_MAKE_SEND_ONCE),
        .msgh_size = sizeof(ready), .msgh_remote_port = registered[0], .msgh_local_port = reply,
        .msgh_id = SURFACE_READY,
    };
    if (mach_msg(&ready, MACH_SEND_MSG | MACH_SEND_TIMEOUT, sizeof(ready), 0, MACH_PORT_NULL, SURFACE_TIMEOUT,
                 MACH_PORT_NULL)) return 22;
    char proceed;
    if (read(gate, &proceed, 1) != 1 || proceed != 's' || close(gate)) return 23;

    SurfaceTransfer message;
    if (mach_msg(&message.header, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof(message), reply, SURFACE_TIMEOUT,
                 MACH_PORT_NULL) || message.header.msgh_id != SURFACE_TRANSFER ||
        !(message.header.msgh_bits & MACH_MSGH_BITS_COMPLEX) || message.body.msgh_descriptor_count != 2) return 24;
    IOSurfaceRef surfaces[2];
    for (unsigned i = 0; i < 2; ++i) {
        const mach_msg_port_descriptor_t *port = &message.ports[i];
        if (port->type != MACH_MSG_PORT_DESCRIPTOR || port->disposition != MACH_MSG_TYPE_MOVE_SEND) return 25;
        surfaces[i] = IOSurfaceLookupFromMachPort(port->name);
        if (!surfaces[i] || mach_port_deallocate(task, port->name) || IOSurfaceGetWidth(surfaces[i]) != 97) return 26;
    }

    uint32_t seed;
    if (IOSurfaceLock(surfaces[1], kIOSurfaceLockReadOnly, &seed) || seed != 1 ||
        *(const unsigned char *)IOSurfaceGetBaseAddress(surfaces[1]) != 67 ||
        IOSurfaceUnlock(surfaces[1], kIOSurfaceLockReadOnly, &seed)) return 27;
    if (IOSurfaceLock(surfaces[0], 0, &seed) || seed != 2) return 28;
    unsigned char *pixels = IOSurfaceGetBaseAddress(surfaces[0]);
    if (pixels[0] != 42 || pixels[32 * 512 + 96 * 4] != 73) return 29;
    pixels[0] = 91;
    if (IOSurfaceUnlock(surfaces[0], 0, &seed) || seed != 2) return 30;
    CFRelease(surfaces[1]);
    CFRelease(surfaces[0]);
    return mach_port_mod_refs(task, reply, MACH_PORT_RIGHT_RECEIVE, -1) ? 31 : 0;
}

static int verify_surface_transfer(char *path) {
    const mach_port_t task = mach_task_self();
    IOSurfaceRef shared = create_surface(97, 33, 0), queued = create_surface(97, 33, 0);
    if (!shared || !queued || IOSurfaceLookupFromMachPort(task)) return 1;
    if (IOSurfaceLock(shared, 0, NULL) || IOSurfaceLock(queued, 0, NULL)) return 2;
    unsigned char *pixels = IOSurfaceGetBaseAddress(shared);
    pixels[0] = 42;
    pixels[32 * 512 + 96 * 4] = 73;
    *(unsigned char *)IOSurfaceGetBaseAddress(queued) = 67;
    if (IOSurfaceUnlock(shared, 0, NULL) || IOSurfaceUnlock(queued, 0, NULL)) return 3;
    const mach_port_t shared_port = IOSurfaceCreateMachPort(shared), queued_port = IOSurfaceCreateMachPort(queued);
    if (!MACH_PORT_VALID(shared_port) || !MACH_PORT_VALID(queued_port)) return 4;
    IOSurfaceRef local = IOSurfaceLookupFromMachPort(shared_port);
    if (!local || IOSurfaceGetID(local) != IOSurfaceGetID(shared) ||
        *(const unsigned char *)IOSurfaceGetBaseAddress(local) != 42) return 5;
    CFRelease(local);

    mach_port_t ready_port;
    int gate[2];
    if (mach_port_allocate(task, MACH_PORT_RIGHT_RECEIVE, &ready_port) ||
        mach_port_insert_right(task, ready_port, ready_port, MACH_MSG_TYPE_MAKE_SEND) ||
        mach_ports_register(task, &ready_port, 1) || pipe(gate) || fcntl(gate[1], F_SETFD, FD_CLOEXEC)) return 6;
    char fd[24];
    snprintf(fd, sizeof(fd), "%d", gate[0]);
    char *const args[] = {path, "surface-receiver", fd, NULL};
    char *const env[] = {NULL};
    pid_t child;
    if (posix_spawn(&child, path, NULL, NULL, args, env)) return 7;
    close(gate[0]);

    struct {
        mach_msg_header_t header;
        mach_msg_audit_trailer_t trailer;
    } ready;
    int result = 8;
    if (!mach_msg(&ready.header, MACH_RCV_MSG | MACH_RCV_TIMEOUT |
                  MACH_RCV_TRAILER_ELEMENTS(MACH_RCV_TRAILER_AUDIT), 0, sizeof(ready), ready_port,
                  SURFACE_TIMEOUT, MACH_PORT_NULL) && ready.header.msgh_id == SURFACE_READY &&
        ready.trailer.msgh_audit.val[5] == (uint32_t)child) {
        SurfaceTransfer transfer = {
            .header = {.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_MOVE_SEND_ONCE, 0) | MACH_MSGH_BITS_COMPLEX,
                       .msgh_size = offsetof(SurfaceTransfer, trailer), .msgh_remote_port = ready.header.msgh_remote_port,
                       .msgh_id = SURFACE_TRANSFER},
            .body = {.msgh_descriptor_count = 2},
            .ports = {
                {.name = shared_port, .disposition = MACH_MSG_TYPE_COPY_SEND, .type = MACH_MSG_PORT_DESCRIPTOR},
                {.name = queued_port, .disposition = MACH_MSG_TYPE_MOVE_SEND, .type = MACH_MSG_PORT_DESCRIPTOR},
            },
        };
        if (!mach_msg(&transfer.header, MACH_SEND_MSG | MACH_SEND_TIMEOUT, transfer.header.msgh_size, 0, MACH_PORT_NULL,
                      SURFACE_TIMEOUT, MACH_PORT_NULL)) {
            mach_port_type_t type;
            result = 9;
            if (mach_port_type(task, queued_port, &type) == KERN_INVALID_NAME &&
                !mach_port_deallocate(task, shared_port)) {
                CFRelease(queued);
                if (write(gate[1], "s", 1) == 1) result = 0;
            }
        }
    }
    close(gate[1]);
    int status = 0;
    if (waitpid(child, &status, 0) != child || status || result) {
        fprintf(stderr, "IOSurface transfer: sender=%d receiver=%d\n", result, status);
        return 10;
    }
    uint32_t seed;
    if (IOSurfaceLock(shared, kIOSurfaceLockReadOnly, &seed) || seed != 2 || pixels[0] != 91 ||
        IOSurfaceUnlock(shared, kIOSurfaceLockReadOnly, &seed)) return 11;
    CFRelease(shared);
    return mach_ports_register(task, NULL, 0) || mach_port_deallocate(task, ready_port) ||
           mach_port_mod_refs(task, ready_port, MACH_PORT_RIGHT_RECEIVE, -1);
}

// Disk Arbitration walks from a mounted medium to its block provider.
// Use the same calls on a real boot disk and on the virtual registry.
static int check_block_provider(io_service_t media) {
    const char *plane = kIOServicePlane;
    CFTypeRef icon = IORegistryEntrySearchCFProperty(media, plane, CFSTR("IOMediaIcon"), NULL,
                                                    kIORegistryIterateRecursively | kIORegistryIterateParents);
    int valid_icon = icon && CFGetTypeID(icon) == CFDictionaryGetTypeID() &&
                     CFDictionaryContainsKey(icon, CFSTR("CFBundleIdentifier")) &&
                     CFDictionaryContainsKey(icon, CFSTR("IOBundleResourceFile"));
    if (icon) CFRelease(icon);
    if (!valid_icon) fputs("No inherited media icon dictionary\n", stderr);

    io_iterator_t iter;
    kern_return_t kr = IORegistryEntryCreateIterator(media, plane,
        kIORegistryIterateRecursively | kIORegistryIterateParents, &iter);
    if (kr) {
        fprintf(stderr, "Failed to walk storage parents (%#x)\n", kr);
        return 1;
    }
    io_registry_entry_t direct = 0;
    if (IORegistryEntryGetParentEntry(media, plane, &direct)) return 1;
    io_iterator_t parents;
    uint64_t direct_id;
    if (IORegistryEntryGetRegistryEntryID(direct, &direct_id) ||
        IORegistryEntryCreateIterator(media, plane, kIORegistryIterateParents, &parents) ||
        verify_iterator(parents, direct_id)) return 1;
    for (int pass = 0; pass < 2; ++pass) {
        int count = 0, found = 0;
        for (io_registry_entry_t obj; (obj = IOIteratorNext(iter));) {
            ++count;
            if ((count == 1 && !IOObjectIsEqualTo(obj, direct)) || IOObjectIsEqualTo(media, obj) || count > 128)
                return 1;
            if (IOObjectConformsTo(obj, "IOBlockStorageDevice")) {
                CFTypeRef protocol = IORegistryEntryCreateCFProperty(obj, CFSTR("Protocol Characteristics"), NULL, 0);
                found = protocol && CFGetTypeID(protocol) == CFDictionaryGetTypeID() &&
                        CFDictionaryContainsKey(protocol, CFSTR("Physical Interconnect"));
                if (protocol) CFRelease(protocol);
            }
            IOObjectRelease(obj);
        }
        if (!found) {
            fputs("No block storage provider with protocol characteristics\n", stderr);
            return 1;
        }
        IOIteratorReset(iter);
    }
    IOObjectRelease(direct);
    IOObjectRelease(iter);
    return !valid_icon;
}

// Disk Arbitration asks FSKit to enumerate filesystem extensions at boot.
// The filesystem service is published by IOResources, independently of media.
static int verify_lifs_registry(mach_port_t main_port) {
    io_service_t service = IOServiceGetMatchingService(main_port, IOServiceMatching("com_apple_filesystems_lifs"));
    if (!service) {
        fputs("No LiveFS service in IORegistry\n", stderr);
        return 1;
    }
    CFTypeRef client = IORegistryEntryCreateCFProperty(service, CFSTR("IOUserClientClass"), NULL, 0);
    io_registry_entry_t parent = 0;
    int ok = client && CFEqual(client, CFSTR("AppleLIFSUserClient")) &&
             !IORegistryEntryGetParentEntry(service, kIOServicePlane, &parent) &&
             IOObjectConformsTo(parent, "IOResources");
    if (parent) IOObjectRelease(parent);
    if (client) CFRelease(client);
    IOObjectRelease(service);
    return !ok;
}

// Only the virtual service participates in the default-domain registration
// test. Do not change the native machine's filesystem service.
static int verify_lifs_client(mach_port_t main_port) {
    io_service_t block = IOServiceGetMatchingService(main_port, IOServiceMatching("VMIAVirtIOBlock"));
    if (!block) return 1;
    IOObjectRelease(block);
    io_service_t service = IOServiceGetMatchingService(main_port, IOServiceMatching("com_apple_filesystems_lifs"));
    io_connect_t first = 0, second = 0;
    mach_port_t task = mach_task_self(), notify;
    if (!service || IOServiceOpen(service, task, 0, &first) || IOServiceOpen(service, task, 0, &second) ||
        first == second || mach_port_allocate(task, MACH_PORT_RIGHT_RECEIVE, &notify)) return 1;
    char domain[40] = {0};
    if (IOConnectSetNotificationPort(first, 0, notify, 0) == KERN_SUCCESS ||
        IOConnectCallStructMethod(first, 1, domain, sizeof(domain) - 1, NULL, NULL) == KERN_SUCCESS ||
        IOConnectCallStructMethod(first, 1, domain, sizeof(domain), NULL, NULL) ||
        IOConnectSetNotificationPort(first, 1, notify, 0) == KERN_SUCCESS ||
        IOConnectSetNotificationPort(first, 0, notify, 0) ||
        IOConnectSetNotificationPort(second, 0, notify, 0) == KERN_SUCCESS) return 1;
    return IOServiceClose(first) || IOServiceClose(second) || IOObjectRelease(service) ||
           mach_port_mod_refs(task, notify, MACH_PORT_RIGHT_RECEIVE, -1);
}

// The guest has one virtual, unencrypted volume. Check the registry
// separately from the framework so a missing container is distinguishable
// from a failed query or a successful query returning NULL.
static int verify_apfs_container(io_service_t media, io_service_t container, const char *bsd) {
    io_service_t block = 0;
    if (!IOObjectConformsTo(media, "AppleAPFSVolume") || IOObjectConformsTo(media, "AppleAPFSMedia") ||
        !IOObjectConformsTo(container, "AppleAPFSContainer") ||
        IORegistryEntryGetParentEntry(container, kIOServicePlane, &block)) {
        fputs("Missing APFS volume or container\n", stderr);
        return 1;
    }
    int synthetic = IOObjectConformsTo(block, "VMIAVirtIOBlock");
    IOObjectRelease(block);
    if (!synthetic) return 1;
    io_service_t match = IOServiceGetMatchingService(0, IOServiceMatching("AppleAPFSContainer"));
    int same = match && IOObjectIsEqualTo(match, container);
    if (match) IOObjectRelease(match);
    if (!same) return 1;

    io_connect_t client = 0;
    if (IOServiceOpen(container, mach_task_self(), 0, &client)) return 1;
    uint32_t index = 0;
    uint64_t result = UINT64_MAX;
    size_t size = sizeof(result);
    enum { LIST_SIZE = 55 };
    int failed = IOConnectCallStructMethod(client, LIST_SIZE, &index, sizeof(index), &result, &size) ||
                 size != sizeof(result) || result;
    index = 1;
    size = sizeof(result);
    if (!IOConnectCallStructMethod(client, LIST_SIZE, &index, sizeof(index), &result, &size)) failed = 1;
    index = 0;
    size = sizeof(uint32_t);
    if (!IOConnectCallStructMethod(client, LIST_SIZE, &index, sizeof(index), &result, &size)) failed = 1;
    size = sizeof(result);
    if (!IOConnectCallStructMethod(client, LIST_SIZE, NULL, 0, &result, &size)) failed = 1;
    size = sizeof(result);
    if (!IOConnectCallStructMethod(client, UINT32_MAX, &index, sizeof(index), &result, &size)) failed = 1;
    if (IOServiceClose(client) || failed) return 1;

    void *framework = dlopen("/System/Library/PrivateFrameworks/APFS.framework/APFS", RTLD_NOW);
    int (*list)(const char *, CFArrayRef *) = framework ? dlsym(framework, "APFSVolumeListUUIDsOfUnlockRecords") : NULL;
    if (!list) {
        fputs("APFS framework query unavailable, skipping framework check\n", stderr);
        if (framework) dlclose(framework);
        return 0;
    }
    CFArrayRef records = NULL;
    int error = list(bsd, &records);
    int empty = !error && records && CFGetTypeID(records) == CFArrayGetTypeID() && !CFArrayGetCount(records);
    if (records) CFRelease(records);
    dlclose(framework);
    if (!empty) fprintf(stderr, "Expected an empty virtual volume list, status %#x\n", error);
    return !empty;
}

static int verify_storage(mach_port_t main_port) {
    struct statfs root;
    if (statfs("/", &root) || strncmp(root.f_mntfromname, "/dev/", 5)) return 1;
    io_service_t disk = IOServiceGetMatchingService(main_port, IOBSDNameMatching(main_port, 0, root.f_mntfromname + 5));
    io_service_t media = IOServiceGetMatchingService(main_port, IOServiceMatching("IOMedia"));
    uint64_t disk_id, media_id;
    if (!disk || !media || IORegistryEntryGetRegistryEntryID(disk, &disk_id) ||
        IORegistryEntryGetRegistryEntryID(media, &media_id) || disk_id != media_id ||
        IOServiceGetMatchingService(main_port, IOBSDNameMatching(main_port, 0, "vmia-absent-disk"))) return 1;
    struct attrlist attrs = {.bitmapcount = ATTR_BIT_MAP_COUNT, .volattr = ATTR_VOL_INFO | ATTR_VOL_UUID};
    struct { uint32_t length; uuid_t uuid; } volume = {0};
    if (getattrlist("/", &attrs, &volume, sizeof(volume), 0) || volume.length != sizeof(volume)) return 1;
    CFTypeRef value = IORegistryEntryCreateCFProperty(disk, CFSTR("UUID"), NULL, 0);
    char text[37];
    uuid_t uuid;
    int same = value && CFGetTypeID(value) == CFStringGetTypeID() &&
               CFStringGetCString(value, text, sizeof(text), kCFStringEncodingASCII) &&
               !uuid_parse(text, uuid) && !uuid_is_null(uuid) && !uuid_compare(uuid, volume.uuid);
    if (value) CFRelease(value);
    int provider_error = check_block_provider(media);
    io_registry_entry_t provider = 0;
    io_iterator_t children;
    if (IORegistryEntryGetParentEntry(media, kIOServicePlane, &provider) ||
        IORegistryEntryCreateIterator(provider, kIOServicePlane, kIORegistryIterateRecursively, &children)) {
        provider_error = 1;
    } else {
        // Exercise the VMIA wire reply only on the synthetic service.
        if (verify_apfs_container(media, provider, root.f_mntfromname + 5)) {
            fputs("APFS container check failed\n", stderr);
            provider_error = 1;
        } else if (verify_reset_reply(children)) {
            fputs("Invalid iterator reset reply\n", stderr);
            provider_error = 1;
        }
        if (verify_iterator(children, media_id)) provider_error = 1;
    }
    if (provider) IOObjectRelease(provider);
    IOObjectRelease(disk);
    IOObjectRelease(media);
    if (!same) fputs("Root volume and IOMedia UUID differ\n", stderr);
    return !same || provider_error;
}

// Check both lookup paths against the same positive and negative selector.
static int check_selector(mach_port_t port, const char *class_name, CFStringRef selector, CFStringRef value) {
    io_service_t service = IOServiceGetMatchingService(port, IOServiceMatching(class_name));
    if (!service) return 1;
    int error = 0;
    for (int present = 0; present <= 1 && !error; ++present) {
        CFMutableDictionaryRef query = IOServiceMatching(class_name);
        if (!query) { error = 1; break; }
        CFDictionarySetValue(query, selector, present ? value : CFSTR("VMIAAbsentValue"));
        boolean_t matches = 0;
        kern_return_t kr = IOServiceMatchPropertyTable(service, query, &matches);
        io_service_t found = IOServiceGetMatchingService(port, query);
        error = kr || !!matches != present || !!found != present;
        if (found) IOObjectRelease(found);
    }
    IOObjectRelease(service);
    if (error) fprintf(stderr, "Incorrect registry selector for %s\n", class_name);
    return error;
}

// The public CTL_HW query and MobileGestalt's hardware model must agree.
// Never print the model or release a missing answer.
static int check_hardware_model(void) {
    int mib[] = {CTL_HW, HW_TARGET};
    char numeric[128] = {0}, named[128] = {0}, text[128] = {0};
    size_t n = sizeof(numeric), m = sizeof(named);
    if (sysctl(mib, 2, numeric, &n, NULL, 0) || n < 2 || n > sizeof(numeric) || numeric[n - 1] ||
        sysctlbyname("hw.target", named, &m, NULL, 0) || m != n || memcmp(numeric, named, n)) return 1;
    void *lib = dlopen("/usr/lib/libMobileGestalt.dylib", RTLD_LAZY);
    if (!lib) return 1;
    CFTypeRef (*answer)(CFStringRef, void *) = dlsym(lib, "MGCopyAnswer");
    CFTypeRef model = answer ? answer(CFSTR("HWModelStr"), NULL) : NULL;
    int error = !model || CFGetTypeID(model) != CFStringGetTypeID() ||
                !CFStringGetCString(model, text, sizeof(text), kCFStringEncodingASCII) || strcmp(text, numeric);
    if (model) CFRelease(model);
    dlclose(lib);
    return error;
}

// Native and guest must agree across the syscall, dictionary, key and match paths.
// The optional output is used only for comparing disposable guests across launches.
static int check_platform_identity(mach_port_t port, int report) {
    io_service_t p = IOServiceGetMatchingService(port, IOServiceMatching("IOPlatformExpertDevice"));
    if (!p) return 1;
    CFStringRef key = CFSTR("IOPlatformUUID");
    CFTypeRef value = IORegistryEntryCreateCFProperty(p, key, NULL, 0);
    CFMutableDictionaryRef all = NULL;
    char text[37], session[37];
    uuid_t platform, host, boot;
    size_t n = sizeof(session);
    struct timespec timeout = {1, 0};
    int error = 1;
    if (!value || CFGetTypeID(value) != CFStringGetTypeID() ||
        !CFStringGetCString(value, text, sizeof(text), kCFStringEncodingASCII) ||
        uuid_parse(text, platform) || uuid_is_null(platform) ||
        IORegistryEntryCreateCFProperties(p, &all, NULL, 0) ||
        !CFDictionaryContainsKey(all, key) || !CFEqual(value, CFDictionaryGetValue(all, key))) goto done;
    if (check_uuid_match(port, p, value, 1) ||
        check_uuid_match(port, p, CFSTR("00000000-0000-0000-0000-000000000000"), 0) ||
        gethostuuid(host, &timeout) || uuid_compare(host, platform) ||
        sysctlbyname("kern.bootsessionuuid", session, &n, NULL, 0) || n != sizeof(session) ||
        session[n - 1] || uuid_parse(session, boot) || uuid_is_null(boot) || !uuid_compare(host, boot)) goto done;
    if (report) printf("%s %s\n", text, session);
    error = 0;
done:
    if (all) CFRelease(all);
    if (value) CFRelease(value);
    IOObjectRelease(p);
    if (error) fputs("Inconsistent Darwin platform or boot session identity\n", stderr);
    return error;
}

// A platform-specific name miss only means something if the actual name works.
static int check_platform_name(mach_port_t port) {
    io_service_t platform = IOServiceGetMatchingService(port, IOServiceMatching("IOPlatformExpertDevice"));
    if (!platform) return 1;
    io_name_t name;
    kern_return_t kr = IORegistryEntryGetName(platform, name);
    IOObjectRelease(platform);
    if (kr) return 1;
    CFStringRef current = CFStringCreateWithCString(NULL, name, kCFStringEncodingUTF8);
    if (!current) return 1;
    int error = check_selector(port, "IOPlatformExpertDevice", CFSTR("IONameMatch"), current);
    CFRelease(current);
    return error;
}

// IOParentMatch searches the IOService ancestors, excluding the service itself.
static CFMutableDictionaryRef with_parent(const char *child, const char *ancestor, const char *resource) {
    CFMutableDictionaryRef query = IOServiceMatching(child);
    CFMutableDictionaryRef parent = IOServiceMatching(ancestor);
    if (resource) {
        CFStringRef key = CFStringCreateWithCString(NULL, resource, kCFStringEncodingASCII);
        CFDictionarySetValue(parent, CFSTR("IOResourceMatch"), key);
        CFRelease(key);
    }
    CFDictionarySetValue(query, CFSTR("IOParentMatch"), parent);
    CFRelease(parent);
    return query;
}

// IOCFSerialize may encode the resource value as a reference to the
// identically named symbol in the preceding IOPropertyMatch dictionary.
static int check_resource_reference(mach_port_t port) {
    CFMutableDictionaryRef query = IOServiceMatching("IOSurfaceRoot");
    CFMutableDictionaryRef parent = IOServiceMatching("IOResources");
    CFMutableDictionaryRef props = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks,
                                                           &kCFTypeDictionaryValueCallBacks);
    CFDictionarySetValue(props, CFSTR("IOKit"), CFSTR("IOService"));
    CFDictionarySetValue(parent, CFSTR("IOPropertyMatch"), props);
    CFDictionarySetValue(parent, CFSTR("IOResourceMatch"), CFSTR("IOKit"));
    CFDictionarySetValue(query, CFSTR("IOParentMatch"), parent);
    CFRelease(props);
    CFRelease(parent);
    io_service_t service = IOServiceGetMatchingService(port, query);
    if (service) IOObjectRelease(service);
    else fputs("Incorrect IOResources property and resource match\n", stderr);
    return !service;
}

static int check_parent_match(mach_port_t port) {
    static const struct {
        const char *child, *ancestor, *resource;
        int expected;
    } cases[] = {
        {"IOResources", "IOPlatformExpertDevice", NULL, 1},
        {"IOResources", "IOResources", NULL, 0},
        {"IOSurfaceRoot", "IOPlatformExpertDevice", NULL, 1},
        {"IOSurfaceRoot", "IOResources", "IOKit", 1},
        {"IOSurfaceRoot", "IOResources", "VMIAAbsentResource", 0},
        {"IOSurfaceRoot", "VMIAMissingClass", NULL, 0},
    };
    int error = 0;
    for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        io_service_t service = IOServiceGetMatchingService(port, IOServiceMatching(cases[i].child));
        if (!service) return 1;
        CFMutableDictionaryRef query = with_parent(cases[i].child, cases[i].ancestor, cases[i].resource);
        boolean_t matches = 0;
        kern_return_t kr = IOServiceMatchPropertyTable(service, query, &matches);
        io_iterator_t iter = IO_OBJECT_NULL;
        kern_return_t status = IOServiceGetMatchingServices(port, query, &iter);
        io_service_t found = iter ? IOIteratorNext(iter) : IO_OBJECT_NULL;
        if (kr || status || !!matches != cases[i].expected || !!found != cases[i].expected ||
            (found && !IOObjectIsEqualTo(service, found))) {
            fprintf(stderr, "Incorrect IOParentMatch case %u: table=%d iterator=%d\n", i, matches, !!found);
            error = 1;
        }
        if (found) IOObjectRelease(found);
        if (iter) IOObjectRelease(iter);
        IOObjectRelease(service);
    }
    return error;
}

// A class name alone cannot distinguish AppleSEPKeyStore from AppleVPKeyStore.
// Check the provider selectors separately from the services they would publish.
// This is registry discovery only. It never opens a user client.
static int check_account_services(mach_port_t port) {
    CFMutableDictionaryRef platform = IOServiceMatching("IOPlatformExpertDevice");
    CFDictionarySetValue(platform, CFSTR("IONameMatch"), CFSTR("AppleVirtualPlatformARM"));
    io_service_t vp = IOServiceGetMatchingService(port, platform);
    CFMutableDictionaryRef resources = IOServiceMatching("IOResources");
    CFDictionarySetValue(resources, CFSTR("IOResourceMatch"), CFSTR("IOKit"));
    io_service_t kit = IOServiceGetMatchingService(port, resources);
    printf("IOPlatformExpertDevice AppleVirtualPlatformARM=%d\n", !!vp);
    printf("IOResources IOKit=%d\n", !!kit);
    if (vp) IOObjectRelease(vp);
    if (kit) IOObjectRelease(kit);

    static const struct {
        const char *name, *parent, *resource;
        int required;
    } classes[] = {
        {"AppleKeyStore", "IOResources", "IOKit", 1},
        {"AppleCredentialManager", "IOResources", NULL, 1},
        {"AppleVirtualPlatformARMPE", "IOPlatformExpertDevice", NULL, 0},
        {"AppleSEPManager", NULL, NULL, 0},
    };
    int missing = 0;
    for (unsigned i = 0; i < sizeof(classes) / sizeof(classes[0]); ++i) {
        const char *name = classes[i].name;
        io_service_t service = IOServiceGetMatchingService(port, IOServiceMatching(name));
        char bundle[192] = {0};
        if (service) {
            CFTypeRef id = IORegistryEntryCreateCFProperty(service, CFSTR("CFBundleIdentifier"), NULL, 0);
            if (id && CFGetTypeID(id) == CFStringGetTypeID() &&
                !CFStringGetCString(id, bundle, sizeof(bundle), kCFStringEncodingUTF8)) bundle[0] = 0;
            if (id) CFRelease(id);
        }
        printf("%s present=%d driver=%s", name, !!service, *bundle ? bundle : "-");
        if (classes[i].parent) {
            io_registry_entry_t parent = IO_OBJECT_NULL;
            int direct = service && !IORegistryEntryGetParentEntry(service, kIOServicePlane, &parent) &&
                         IOObjectConformsTo(parent, classes[i].parent);
            io_service_t found = IOServiceGetMatchingService(port, with_parent(name, classes[i].parent,
                                                                             classes[i].resource));
            printf(" parent_%s=%d provider_match=%d", classes[i].parent, direct, !!found);
            if (classes[i].required && (!direct || !found)) missing = 1;
            if (found) IOObjectRelease(found);
            if (parent) IOObjectRelease(parent);
        }
        putchar('\n');
        if (service) IOObjectRelease(service);
    }
    if (missing) fputs("Missing account providers under IOResources\n", stderr);
    return missing;
}

static int check_vp_clients(mach_port_t port) {
    static const char *const names[] = {"AppleKeyStore", "AppleCredentialManager"};
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); ++i) {
        io_service_t service = IOServiceGetMatchingService(port, IOServiceMatching(names[i]));
        if (!service) return 1;
        io_connect_t connection = IO_OBJECT_NULL;
        kern_return_t status = IOServiceOpen(service, mach_task_self(), 0, &connection);
        IOObjectRelease(service);
        if (status != KERN_SUCCESS || !connection) return 2;
        if (!i && IOConnectCallMethod(connection, 0, NULL, 0, NULL, 0, NULL, NULL, NULL, NULL)
                     != KERN_SUCCESS) return 4;
        if (!i) {
            uint64_t bag = (uint64_t)-3, lock_state = 0;
            uint32_t output_count = 1;
            if (IOConnectCallMethod(connection, 7, &bag, 1, NULL, 0,
                                    &lock_state, &output_count, NULL, NULL) != KERN_SUCCESS ||
                output_count != 1 || lock_state != 4) return 5;
            bag = (uint64_t)-504;
            output_count = 1;
            if (IOConnectCallMethod(connection, 7, &bag, 1, NULL, 0,
                                    &lock_state, &output_count, NULL, NULL) != kIOReturnNotFound) return 7;
        } else {
            const uint8_t probe[9] = {'D', 'R', 'C', 'S', 0x16, 0, 0, 2, 2};
            uint8_t answer = 0xff;
            size_t answer_size = sizeof(answer);
            if (IOConnectCallMethod(connection, 0, NULL, 0, probe, sizeof(probe),
                                    NULL, NULL, &answer, &answer_size) != KERN_SUCCESS ||
                answer_size != 1 || answer != 0) return 6;
        }
        if (IOServiceClose(connection) != KERN_SUCCESS) return 3;
    }
    return 0;
}

int main(int argc, char **argv) {
    if (argc == 2 && !strcmp(argv[1], "framebuffer-observer")) return verify_virtual_display(argv[0], 1);
    if (argc == 3 && !strcmp(argv[1], "surface-receiver")) return surface_receiver(atoi(argv[2]));
    mach_port_t main_port;
    if (IOMainPort(MACH_PORT_NULL, &main_port) || !main_port) return 1;
    if (argc == 2 && !strcmp(argv[1], "--identity")) {
        int error = check_platform_identity(main_port, 1);
        return mach_port_deallocate(mach_task_self(), main_port) || error;
    }
    if (argc == 2 && !strcmp(argv[1], "--vp-clients"))
        return check_vp_clients(main_port);
    if (argc == 2 && (!strcmp(argv[1], "--registry") || !strcmp(argv[1], "--account-services"))) {
        int error = check_platform_name(main_port);
        error |= check_platform_identity(main_port, 0);
        if (check_hardware_model()) {
            fputs("Missing or inconsistent hw.target and hardware model\n", stderr);
            error = 1;
        }
        CFStringRef exists = CFSTR("IOPropertyExistsMatch");
        error |= check_selector(main_port, "IOResources", exists, CFSTR("IOKit"));
        error |= check_selector(main_port, "IOPlatformExpertDevice", exists, CFSTR("model"));
        error |= check_parent_match(main_port);
        error |= check_resource_reference(main_port);
        error |= check_platform_parent(main_port, 1);
        if (!strcmp(argv[1], "--account-services")) error |= check_account_services(main_port);
        return mach_port_deallocate(mach_task_self(), main_port) || error;
    }
    if (verify_lifs_registry(main_port)) return 62;
    if (verify_lifs_client(main_port)) {
        fputs("LiveFS client registration failed\n", stderr);
        return 63;
    }
    if (verify_storage(main_port)) {
        fprintf(stderr, "Inconsistent storage identity across statfs, IOMedia and getattrlist\n");
        return 61;
    }
    if (argc == 2 && !strcmp(argv[1], "--storage")) return mach_port_deallocate(mach_task_self(), main_port) != 0;
    io_registry_entry_t root = IORegistryGetRootEntry(main_port);
    io_registry_entry_t platform = IORegistryEntryFromPath(main_port, "IOService:/");
    if (!root || !platform || root == platform) return 2;
    io_name_t name, class;
    if (IORegistryEntryGetName(root, name) || strcmp(name, "Root") ||
        IOObjectGetClass(platform, class) || strcmp(class, "IOPlatformExpertDevice")) return 3;

    io_service_t resources = IOServiceGetMatchingService(main_port, IOServiceMatching("IOResources"));
    io_registry_entry_t path_entry = IORegistryEntryFromPath(main_port, "IOService:/IOResources");
    uint64_t resources_id, path_id, platform_id;
    if (!resources || !path_entry || IORegistryEntryGetRegistryEntryID(resources, &resources_id) ||
        IORegistryEntryGetRegistryEntryID(path_entry, &path_id) || resources_id != path_id ||
        IORegistryEntryGetRegistryEntryID(platform, &platform_id) || resources_id == platform_id) return 4;
    io_string_t path;
    if (IORegistryEntryGetPath(resources, kIOServicePlane, path) || strcmp(path, "IOService:/IOResources") ||
        IORegistryEntryGetNameInPlane(resources, kIOServicePlane, name) || strcmp(name, "IOResources") ||
        IOObjectRelease(resources) || !IOObjectConformsTo(path_entry, "IOService")) return 5;
    if (IORegistryEntryFromPath(main_port, "IOService:/vmia-absent-device") ||
        IOServiceGetMatchingService(main_port, IOServiceMatching("VMIAAbsentService"))) return 6;

    io_iterator_t matching, parents;
    if (IOServiceGetMatchingServices(main_port, IOServiceMatching("IOResources"), &matching) ||
        verify_iterator(matching, resources_id) ||
        IORegistryEntryGetParentIterator(path_entry, kIOServicePlane, &parents) ||
        verify_iterator(parents, platform_id)) return 7;
    if (verify_properties(root, path_entry)) return 8;
    CFMutableDictionaryRef resource_match = IOServiceMatching("IOResources");
    if (!resource_match) return 9;
    CFDictionarySetValue(resource_match, CFSTR("IOResourceMatch"), CFSTR("IOKit"));
    if (IOServiceGetMatchingServices(main_port, resource_match, &matching) ||
        verify_iterator(matching, resources_id)) return 9;
    resource_match = IOServiceMatching("IOResources");
    if (!resource_match) return 9;
    CFDictionarySetValue(resource_match, CFSTR("IOResourceMatch"), CFSTR("VMIAAbsentResource"));
    if (IOServiceGetMatchingService(main_port, resource_match)) return 9;
    if (verify_virtual_display(argv[0], 0)) return 14;
    if (verify_surface_service(main_port)) return 11;
    if (verify_surface_pixels()) return 12;
    int transfer = verify_surface_transfer(argv[0]);
    if (transfer) {
        fprintf(stderr, "IOSurface transfer verification failed at %d\n", transfer);
        return 13;
    }
    if (verify_registry_and_audit_policy(platform, path_entry)) return 15;
    if (IOObjectRelease(root) || IOObjectRelease(platform) || IOObjectRelease(path_entry) ||
        mach_port_deallocate(mach_task_self(), main_port)) return 10;

    static const char message[] = "Darwin child wrote this\n";
    return write(9, message, sizeof(message) - 1) != sizeof(message) - 1;
}
