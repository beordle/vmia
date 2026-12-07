#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <IOSurface/IOSurface.h>
#include <mach/mach.h>
#include <string.h>
#include <sys/mman.h>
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

int main(void) {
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
    if (verify_surface_service(main_port)) return 11;
    if (verify_surface_pixels()) return 12;
    if (IOObjectRelease(root) || IOObjectRelease(platform) || IOObjectRelease(path_entry) ||
        mach_port_deallocate(mach_task_self(), main_port)) return 10;

    static const char message[] = "Darwin child wrote this\n";
    return write(9, message, sizeof(message) - 1) != sizeof(message) - 1;
}
