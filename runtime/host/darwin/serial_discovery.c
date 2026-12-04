#include "serial.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#if __has_include(<IOKit/serial/IOSerialKeys.h>)
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/serial/IOSerialKeys.h>

static void property_string(io_registry_entry_t entry, CFStringRef key, char *result, size_t size) {
    CFTypeRef value = IORegistryEntryCreateCFProperty(entry, key, kCFAllocatorDefault, 0);
    if (value) {
        if (CFGetTypeID(value) == CFStringGetTypeID())
            (void)CFStringGetCString(value, result, (CFIndex)size, kCFStringEncodingUTF8);
        CFRelease(value);
    }
}

static unsigned property_number(io_registry_entry_t entry, CFStringRef key) {
    CFTypeRef value = IORegistryEntryCreateCFProperty(entry, key, kCFAllocatorDefault, 0);
    int number = 0;
    if (value) {
        if (CFGetTypeID(value) == CFNumberGetTypeID()) (void)CFNumberGetValue(value, kCFNumberIntType, &number);
        CFRelease(value);
    }
    return (unsigned)number;
}

static void print_serial(io_service_t service, const char *path) {
    io_registry_entry_t entry = service;
    IOObjectRetain(entry);
    while (entry && !IOObjectConformsTo(entry, "IOUSBHostDevice") && !IOObjectConformsTo(entry, "IOUSBDevice")) {
        io_registry_entry_t parent = IO_OBJECT_NULL;
        IORegistryEntryGetParentEntry(entry, kIOServicePlane, &parent);
        IOObjectRelease(entry);
        entry = parent;
    }
    if (!entry) {
        printf("%s\tserial\n", path);
        return;
    }
    char serial[128] = "";
    property_string(entry, CFSTR("USB Serial Number"), serial, sizeof(serial));
    printf("%s\tusb\t%04x:%04x", path, property_number(entry, CFSTR("idVendor")),
           property_number(entry, CFSTR("idProduct")));
    if (*serial) printf("\t%s", serial);
    putchar('\n');
    IOObjectRelease(entry);
}

static int discover(const char *required, uint64_t *id) {
    CFMutableDictionaryRef match = IOServiceMatching(kIOSerialBSDServiceValue);
    if (!match) return ENOMEM;
    io_iterator_t ports;
    if (IOServiceGetMatchingServices(kIOMainPortDefault, match, &ports) != KERN_SUCCESS) return EIO;
    int error = required ? ENODEV : 0;
    for (io_service_t port; (port = IOIteratorNext(ports)); IOObjectRelease(port)) {
        char path[256] = "";
        property_string(port, CFSTR(kIOCalloutDeviceKey), path, sizeof(path));
        if (!*path) continue;
        if (!required) print_serial(port, path);
        else if (!strcmp(path, required) && IORegistryEntryGetRegistryEntryID(port, id) == KERN_SUCCESS) {
            error = 0;
            IOObjectRelease(port);
            break;
        }
    }
    IOObjectRelease(ports);
    return error;
}

static int still_present(const DarwinSerialPort *port) {
    CFMutableDictionaryRef match = IORegistryEntryIDMatching(port->registry_id);
    if (!match) return 0;
    io_service_t service = IOServiceGetMatchingService(kIOMainPortDefault, match);
    if (!service) return 0;
    char path[256] = "";
    property_string(service, CFSTR(kIOCalloutDeviceKey), path, sizeof(path));
    IOObjectRelease(service);
    return !strcmp(path, port->path);
}
#else
// The compile/link checks can run with Zig's libc SDK, which lacks IOKit.
static int discover(const char *required, uint64_t *id) {
    (void)required;
    (void)id;
    return ENOTSUP;
}
static int still_present(const DarwinSerialPort *port) { (void)port; return 0; }
#endif

int darwin_serial_list(void) { return discover(NULL, NULL); }

static int pseudo_terminal(const char *leaf) {
    if (strncmp(leaf, "ttys", 4) || !leaf[4]) return 0;
    return leaf[4 + strspn(leaf + 4, "0123456789")] == '\0';
}

int darwin_serial_authorize(DarwinSerialConfig *config, const char *host_path, const char *guest_path) {
    if (strncmp(guest_path, "/dev/", 5) || strncmp(host_path, "/dev/", 5) ||
        strchr(host_path + 5, '/') || !host_path[5]) return EINVAL;
    unsigned port = kernel_serial_port(guest_path + 5);
    if (!port) return EINVAL;
    if (kernel_serial_has(config->ports, port)) return EEXIST;
    DarwinSerialPort entry = {0};
    if (strlen(host_path) >= sizeof(entry.path)) return ENAMETOOLONG;
    if (!pseudo_terminal(host_path + 5)) {
        int error = discover(host_path, &entry.registry_id);
        if (error) return error;
    }
    if (lstat(host_path, &entry.identity)) return errno;
    if (!S_ISCHR(entry.identity.st_mode)) return ENOTTY;
    for (unsigned i = 0; i < KERNEL_SERIAL_PORTS; ++i)
        if (kernel_serial_has(config->ports, i + 1) && entry.identity.st_rdev == config->entries[i].identity.st_rdev)
            return EEXIST;
    strcpy(entry.path, host_path);
    config->entries[port - 1] = entry;
    config->ports |= UINT64_C(1) << (port - 1);
    config->present = still_present;
    return 0;
}
