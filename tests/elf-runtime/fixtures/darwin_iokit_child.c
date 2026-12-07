#include <CoreFoundation/CoreFoundation.h>
#include <CoreGraphics/CGGeometry.h>
#include <IOKit/IOKitLib.h>
#include <IOSurface/IOSurface.h>
#include <dlfcn.h>
#include <mach/mach.h>
#include <fcntl.h>
#include <spawn.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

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

static int verify_virtual_display(void) {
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
    dlclose(framework);
    if (failed)
        fprintf(stderr, "IOMobileFramebuffer: displays=%ld, main display size=%gx%g\n", count, size.width, size.height);
    else
        puts("Original IOMobileFramebuffer opened one 1280x720 guest display");
    return failed;
}

static IOSurfaceRef create_surface(int row) {
    const void *keys[] = {
        kIOSurfaceName, kIOSurfaceWidth, kIOSurfaceHeight, kIOSurfaceBytesPerElement, kIOSurfacePixelFormat,
        kIOSurfaceBytesPerRow,
    };
    const int data[] = {97, 33, 4, 0x42475241, row}; // BGRA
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
    IOSurfaceRef surface = create_surface(0), second = create_surface(397);
    if (!surface || !second || !IOSurfaceGetID(surface) || IOSurfaceGetID(surface) == IOSurfaceGetID(second) ||
        IOSurfaceGetWidth(surface) != 97 || IOSurfaceGetHeight(surface) != 33 ||
        IOSurfaceGetBytesPerRow(surface) != 512 || IOSurfaceGetAllocSize(surface) != 32768 ||
        IOSurfaceGetBytesPerElement(surface) != 4 || IOSurfaceGetPixelFormat(surface) != 0x42475241 ||
        IOSurfaceGetBytesPerRow(second) != 397 || IOSurfaceGetAllocSize(second) != 16384 ||
        create_surface(387)) return 1;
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
    IOSurfaceRef shared = create_surface(0), queued = create_surface(0);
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

int main(int argc, char **argv) {
    if (argc == 3 && !strcmp(argv[1], "surface-receiver")) return surface_receiver(atoi(argv[2]));
    mach_port_t main_port;
    if (IOMainPort(MACH_PORT_NULL, &main_port) || !main_port) return 1;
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
    if (verify_virtual_display()) return 14;
    if (verify_surface_service(main_port)) return 11;
    if (verify_surface_pixels()) return 12;
    int transfer = verify_surface_transfer(argv[0]);
    if (transfer) {
        fprintf(stderr, "IOSurface transfer verification failed at %d\n", transfer);
        return 13;
    }
    if (IOObjectRelease(root) || IOObjectRelease(platform) || IOObjectRelease(path_entry) ||
        mach_port_deallocate(mach_task_self(), main_port)) return 10;

    static const char message[] = "Darwin child wrote this\n";
    return write(9, message, sizeof(message) - 1) != sizeof(message) - 1;
}
