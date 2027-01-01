// Darwin IOKit registry, user-client RPCs, HID, IOSurface/Framebuffer clients, and shared events.
// Split from personality/darwin/syscall.c (shared internal helpers in personality/darwin/internal.h).

#include "personality/darwin/internal.h"
#include "abi/darwin/iokit.h"
#include "core/audio/dsp.h"
#include "personality/darwin/devices.h"
#include "personality/darwin/surface.h"
#include "personality/darwin/windowserver.h"
#include "personality/darwin/shared.h"
#include "core/linux_errno.h"
#include "core/event/waiter.h"
#include "core/host_memory.h"
#include "core/instance/instance.h"
#include "core/mm/mm.h"
#include "core/task/clock.h"
#include "core/task/sys_cred.h"
#include "core/task/task.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static unsigned darwin_iokit_first_entry(uint64_t matches) {
    for (unsigned i = IO_REGISTRY_ROOT; i < IO_REGISTRY_END; ++i)
        if (matches & IO_ENTRY_BIT(i)) return i;
    return 0;
}

typedef struct {
    const char *path;
    uint64_t children, parents;
} DarwinRegistryPlaneEntry;

typedef struct {
    const char *name, *class, *superclass;
    DarwinRegistryPlaneEntry planes[IO_PLANE_COUNT];
    const DarwinIOProperty *properties;
    size_t property_count;
    DarwinDevicePropertyTable (*properties_fn)(void);
    const DarwinIOProperty *(*find_property_fn)(const KernelDarwinDevices *dev, const char *key,
                                                DarwinIOProperty *storage);
    int (*conforms_fn)(const char *class_name);
} DarwinRegistryEntry;

static const DarwinIOProperty darwin_lifs_properties[] = {
    {"IOClass", "com_apple_filesystems_lifs", DARWIN_IO_PROPERTY_STRING, sizeof("com_apple_filesystems_lifs") - 1},
    {"IOProviderClass", "IOResources", DARWIN_IO_PROPERTY_STRING, sizeof("IOResources") - 1},
    {"IOUserClientClass", "AppleLIFSUserClient", DARWIN_IO_PROPERTY_STRING, sizeof("AppleLIFSUserClient") - 1},
    {"CFBundleIdentifier", "com.apple.filesystems.lifs", DARWIN_IO_PROPERTY_STRING, sizeof("com.apple.filesystems.lifs") - 1},
};

static const DarwinIOProperty darwin_io_resources_properties[] = {
    {"IOKit", "IOService", DARWIN_IO_PROPERTY_STRING, sizeof("IOService") - 1},
};

static const DarwinIOProperty darwin_vp_keystore_properties[] = {
    {"IOClass", "AppleKeyStore", DARWIN_IO_PROPERTY_STRING, sizeof("AppleKeyStore") - 1},
    {"IOProviderClass", "IOResources", DARWIN_IO_PROPERTY_STRING, sizeof("IOResources") - 1},
    {"IOResourceMatch", "IOKit", DARWIN_IO_PROPERTY_STRING, sizeof("IOKit") - 1},
    {"IOUserClientClass", "AppleKeyStoreUserClient", DARWIN_IO_PROPERTY_STRING,
     sizeof("AppleKeyStoreUserClient") - 1},
    {"CFBundleIdentifier", "com.apple.driver.AppleVPKeyStore", DARWIN_IO_PROPERTY_STRING,
     sizeof("com.apple.driver.AppleVPKeyStore") - 1},
};

static const DarwinIOProperty darwin_vp_credential_properties[] = {
    {"IOClass", "AppleCredentialManager", DARWIN_IO_PROPERTY_STRING,
     sizeof("AppleCredentialManager") - 1},
    {"IOProviderClass", "IOResources", DARWIN_IO_PROPERTY_STRING, sizeof("IOResources") - 1},
    {"IOUserClientClass", "AppleCredentialManagerUserClient", DARWIN_IO_PROPERTY_STRING,
     sizeof("AppleCredentialManagerUserClient") - 1},
    {"CFBundleIdentifier", "com.apple.driver.AppleVPCredentialManager", DARWIN_IO_PROPERTY_STRING,
     sizeof("com.apple.driver.AppleVPCredentialManager") - 1},
};

static const DarwinIOProperty darwin_endpoint_security_properties[] = {
    {"IOClass", "EndpointSecurityDriver", DARWIN_IO_PROPERTY_STRING, sizeof("EndpointSecurityDriver") - 1},
    {"IOProviderClass", "IOResources", DARWIN_IO_PROPERTY_STRING, sizeof("IOResources") - 1},
    {"IOResourceMatch", "IOKit", DARWIN_IO_PROPERTY_STRING, sizeof("IOKit") - 1},
    {"IOMatchCategory", "EndpointSecurityDriver", DARWIN_IO_PROPERTY_STRING, sizeof("EndpointSecurityDriver") - 1},
    {"IOUserClientClass", "EndpointSecurityDriverClient", DARWIN_IO_PROPERTY_STRING,
     sizeof("EndpointSecurityDriverClient") - 1},
    {"CFBundleIdentifier", "com.apple.iokit.EndpointSecurity", DARWIN_IO_PROPERTY_STRING,
     sizeof("com.apple.iokit.EndpointSecurity") - 1},
};

static const uint32_t darwin_io_canvas_width = DARWIN_FRAMEBUFFER_WIDTH;
static const uint32_t darwin_io_canvas_height = DARWIN_FRAMEBUFFER_HEIGHT;
static const DarwinIOProperty darwin_io_display_properties[] = {
    {"device_type", "display-subsystem", DARWIN_IO_PROPERTY_DATA, sizeof("display-subsystem")},
    {"canvas-width", &darwin_io_canvas_width, DARWIN_IO_PROPERTY_DATA, sizeof(darwin_io_canvas_width)},
    {"canvas-height", &darwin_io_canvas_height, DARWIN_IO_PROPERTY_DATA, sizeof(darwin_io_canvas_height)},
};

static const uint64_t darwin_io_fb_refresh = 60;
static const uint64_t darwin_io_fb_layers = 1;
static const DarwinIOProperty darwin_io_framebuffer_properties[] = {
    {"IOMFBDisplayRefresh", &darwin_io_fb_refresh, DARWIN_IO_PROPERTY_NUMBER, sizeof(darwin_io_fb_refresh)},
    {"IOMFBNumLayers", &darwin_io_fb_layers, DARWIN_IO_PROPERTY_NUMBER, sizeof(darwin_io_fb_layers)},
    {"IOMFBUUID", "00000000-0000-0000-0000-000000000001", DARWIN_IO_PROPERTY_STRING,
     sizeof("00000000-0000-0000-0000-000000000001") - 1},
    {"Transport", "DisplayPort", DARWIN_IO_PROPERTY_STRING, sizeof("DisplayPort") - 1},
};

// One input report contains three button bits, five padding bits, two absolute axes, and two scroll bytes (V/H).
static const uint8_t darwin_io_pointer_descriptor[] = {
    0x05, 0x01, 0x09, 0x02, 0xa1, 0x01, // Generic Desktop, Mouse, application collection
    0x09, 0x01, 0xa1, 0x00,             // Pointer, physical collection
    0x05, 0x09, 0x19, 0x01, 0x29, 0x03, // Button usages 1 through 3
    0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x03, 0x81, 0x02,
    0x75, 0x05, 0x95, 0x01, 0x81, 0x01, // Padding to the first byte boundary
    0x05, 0x01, 0x09, 0x30, 0x09, 0x31, // Generic Desktop X and Y (absolute)
    0x15, 0x00, 0x26, 0xff, 0x7f, 0x75, 0x10, 0x95, 0x02, 0x81, 0x02,
    0x09, 0x38,                         // Generic Desktop Wheel (vertical)
    0x15, 0x81, 0x25, 0x7f, 0x75, 0x08, 0x95, 0x01, 0x81, 0x06,
    0x05, 0x0c, 0x0a, 0x38, 0x02,       // Consumer AC Pan (horizontal)
    0x15, 0x81, 0x25, 0x7f, 0x75, 0x08, 0x95, 0x01, 0x81, 0x06,
    0xc0, 0xc0,
};
static const uint64_t darwin_io_hid_usage_page = 1;
static const uint64_t darwin_io_ptr_usage = 2;
static const uint64_t darwin_io_kbd_usage = 6;
static const uint64_t darwin_io_hid_vendor = 0x1234;
static const uint64_t darwin_io_ptr_product_id = 1;
static const uint64_t darwin_io_kbd_product_id = 2;
static const uint64_t darwin_io_hid_builtin = 1;
static const uint64_t darwin_io_hid_ptr_resolution = 400u << 16;
static const uint64_t darwin_io_hid_ptr_buttons = 3;
static const uint64_t darwin_io_hid_report_interval = 8000;
static const uint64_t darwin_io_ptr_location_id = 0x100;
static const uint64_t darwin_io_kbd_location_id = 0x101;
static const DarwinIOProperty darwin_io_ptr_usage_pair[] = {
    {"DeviceUsagePage", &darwin_io_hid_usage_page, DARWIN_IO_PROPERTY_NUMBER, sizeof(darwin_io_hid_usage_page)},
    {"DeviceUsage", &darwin_io_ptr_usage, DARWIN_IO_PROPERTY_NUMBER, sizeof(darwin_io_ptr_usage)},
};
static const DarwinIOProperty darwin_io_ptr_usage_pairs[] = {
    {NULL, darwin_io_ptr_usage_pair, DARWIN_IO_PROPERTY_DICT, sizeof(darwin_io_ptr_usage_pair) / sizeof(DarwinIOProperty)},
};
static const DarwinIOProperty darwin_io_kbd_usage_pair[] = {
    {"DeviceUsagePage", &darwin_io_hid_usage_page, DARWIN_IO_PROPERTY_NUMBER, sizeof(darwin_io_hid_usage_page)},
    {"DeviceUsage", &darwin_io_kbd_usage, DARWIN_IO_PROPERTY_NUMBER, sizeof(darwin_io_kbd_usage)},
};
static const DarwinIOProperty darwin_io_kbd_usage_pairs[] = {
    {NULL, darwin_io_kbd_usage_pair, DARWIN_IO_PROPERTY_DICT, sizeof(darwin_io_kbd_usage_pair) / sizeof(DarwinIOProperty)},
};
static const DarwinIOProperty darwin_io_hid_plugin_types[] = {
    {"0B842ADD-C395-4352-95F6-6585EB515623", "IOHIDFamily.kext/Contents/PlugIns/IOHIDLib.plugin",
     DARWIN_IO_PROPERTY_STRING, sizeof("IOHIDFamily.kext/Contents/PlugIns/IOHIDLib.plugin") - 1},
    {"7DDEECA8-A7B4-11DA-8A0E-0014519758EF", "IOHIDFamily.kext/Contents/PlugIns/IOHIDLib.plugin",
     DARWIN_IO_PROPERTY_STRING, sizeof("IOHIDFamily.kext/Contents/PlugIns/IOHIDLib.plugin") - 1},
    {"FA12FA38-6F1A-11D4-BA0C-0005028F18D5", "IOHIDFamily.kext/Contents/PlugIns/IOHIDLib.plugin",
     DARWIN_IO_PROPERTY_STRING, sizeof("IOHIDFamily.kext/Contents/PlugIns/IOHIDLib.plugin") - 1},
};
static const DarwinIOProperty darwin_io_pointer_properties[] = {
    {"IOClass", "VMIAAbsolutePointer", DARWIN_IO_PROPERTY_STRING, sizeof("VMIAAbsolutePointer") - 1},
    {"IOProviderClass", "IOHIDDevice", DARWIN_IO_PROPERTY_STRING, sizeof("IOHIDDevice") - 1},
    {"LocationID", &darwin_io_ptr_location_id, DARWIN_IO_PROPERTY_NUMBER, sizeof(darwin_io_ptr_location_id)},
    {"HIDPointerAccelerationType", "HIDMouseAcceleration", DARWIN_IO_PROPERTY_STRING, sizeof("HIDMouseAcceleration") - 1},
    {"HIDScrollAccelerationType", "HIDTrackpadScrollAcceleration", DARWIN_IO_PROPERTY_STRING, sizeof("HIDTrackpadScrollAcceleration") - 1},
    {"SupportsGestureScrolling", &darwin_io_hid_builtin, DARWIN_IO_PROPERTY_BOOL, 0},
    {"TrackpadScroll", &darwin_io_hid_builtin, DARWIN_IO_PROPERTY_BOOL, 0},
    {"TrackpadMomentumScroll", &darwin_io_hid_builtin, DARWIN_IO_PROPERTY_BOOL, 0},
    {"TrackpadPinch", &darwin_io_hid_builtin, DARWIN_IO_PROPERTY_BOOL, 0},
    {"TrackpadRotate", &darwin_io_hid_builtin, DARWIN_IO_PROPERTY_BOOL, 0},
    {"ReportDescriptor", darwin_io_pointer_descriptor, DARWIN_IO_PROPERTY_DATA, sizeof(darwin_io_pointer_descriptor)},
    {"PrimaryUsagePage", &darwin_io_hid_usage_page, DARWIN_IO_PROPERTY_NUMBER, sizeof(darwin_io_hid_usage_page)},
    {"PrimaryUsage", &darwin_io_ptr_usage, DARWIN_IO_PROPERTY_NUMBER, sizeof(darwin_io_ptr_usage)},
    {"VendorID", &darwin_io_hid_vendor, DARWIN_IO_PROPERTY_NUMBER, sizeof(darwin_io_hid_vendor)},
    {"ProductID", &darwin_io_ptr_product_id, DARWIN_IO_PROPERTY_NUMBER, sizeof(darwin_io_ptr_product_id)},
    {"Built-In", &darwin_io_hid_builtin, DARWIN_IO_PROPERTY_BOOL, 0},
    {"Transport", "Virtual", DARWIN_IO_PROPERTY_STRING, sizeof("Virtual") - 1},
    {"Product", "VMIAAbsolutePointer", DARWIN_IO_PROPERTY_STRING, sizeof("VMIAAbsolutePointer") - 1},
    {"HIDServiceSupport", &darwin_io_hid_builtin, DARWIN_IO_PROPERTY_BOOL, 0},
    {"HIDPointerResolution", &darwin_io_hid_ptr_resolution, DARWIN_IO_PROPERTY_NUMBER, sizeof(darwin_io_hid_ptr_resolution)},
    {"HIDPointerButtonCount", &darwin_io_hid_ptr_buttons, DARWIN_IO_PROPERTY_NUMBER, sizeof(darwin_io_hid_ptr_buttons)},
    {"ReportInterval", &darwin_io_hid_report_interval, DARWIN_IO_PROPERTY_NUMBER, sizeof(darwin_io_hid_report_interval)},
    {"DeviceUsagePairs", darwin_io_ptr_usage_pairs, DARWIN_IO_PROPERTY_ARRAY,
     sizeof(darwin_io_ptr_usage_pairs) / sizeof(DarwinIOProperty)},
    {"IOUserClientClass", "IOHIDEventServiceUserClient", DARWIN_IO_PROPERTY_STRING,
     sizeof("IOHIDEventServiceUserClient") - 1},
    {"IOCFPlugInTypes", darwin_io_hid_plugin_types, DARWIN_IO_PROPERTY_DICT,
     sizeof(darwin_io_hid_plugin_types) / sizeof(DarwinIOProperty)},
};
// Standard 8-byte USB HID Boot Keyboard report: 1 modifier byte, 1 reserved byte, 6 key usage bytes.
static const uint8_t darwin_io_keyboard_descriptor[] = {
    0x05, 0x01, 0x09, 0x06, 0xa1, 0x01, // Generic Desktop, Keyboard, application collection
    0x05, 0x07, 0x19, 0xe0, 0x29, 0xe7, // Keyboard LeftControl..RightGUI
    0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x08, 0x81, 0x02,
    0x75, 0x08, 0x95, 0x01, 0x81, 0x01, // Reserved byte
    0x05, 0x07, 0x19, 0x00, 0x29, 0x65, // 6 keycodes (0x00..0x65)
    0x15, 0x00, 0x25, 0x65, 0x75, 0x08, 0x95, 0x06, 0x81, 0x00,
    0xc0,
};
static const DarwinIOProperty darwin_io_keyboard_properties[] = {
    {"IOClass", "VMIAKeyboard", DARWIN_IO_PROPERTY_STRING, sizeof("VMIAKeyboard") - 1},
    {"IOProviderClass", "IOHIDDevice", DARWIN_IO_PROPERTY_STRING, sizeof("IOHIDDevice") - 1},
    {"LocationID", &darwin_io_kbd_location_id, DARWIN_IO_PROPERTY_NUMBER, sizeof(darwin_io_kbd_location_id)},
    {"ReportDescriptor", darwin_io_keyboard_descriptor, DARWIN_IO_PROPERTY_DATA, sizeof(darwin_io_keyboard_descriptor)},
    {"PrimaryUsagePage", &darwin_io_hid_usage_page, DARWIN_IO_PROPERTY_NUMBER, sizeof(darwin_io_hid_usage_page)},
    {"PrimaryUsage", &darwin_io_kbd_usage, DARWIN_IO_PROPERTY_NUMBER, sizeof(darwin_io_kbd_usage)},
    {"VendorID", &darwin_io_hid_vendor, DARWIN_IO_PROPERTY_NUMBER, sizeof(darwin_io_hid_vendor)},
    {"ProductID", &darwin_io_kbd_product_id, DARWIN_IO_PROPERTY_NUMBER, sizeof(darwin_io_kbd_product_id)},
    {"Built-In", &darwin_io_hid_builtin, DARWIN_IO_PROPERTY_BOOL, 0},
    {"Transport", "Virtual", DARWIN_IO_PROPERTY_STRING, sizeof("Virtual") - 1},
    {"Product", "VMIAKeyboard", DARWIN_IO_PROPERTY_STRING, sizeof("VMIAKeyboard") - 1},
    {"HIDServiceSupport", &darwin_io_hid_builtin, DARWIN_IO_PROPERTY_BOOL, 0},
    {"ReportInterval", &darwin_io_hid_report_interval, DARWIN_IO_PROPERTY_NUMBER, sizeof(darwin_io_hid_report_interval)},
    {"DeviceUsagePairs", darwin_io_kbd_usage_pairs, DARWIN_IO_PROPERTY_ARRAY,
     sizeof(darwin_io_kbd_usage_pairs) / sizeof(DarwinIOProperty)},
    {"IOUserClientClass", "IOHIDEventServiceUserClient", DARWIN_IO_PROPERTY_STRING,
     sizeof("IOHIDEventServiceUserClient") - 1},
    {"IOCFPlugInTypes", darwin_io_hid_plugin_types, DARWIN_IO_PROPERTY_DICT,
     sizeof(darwin_io_hid_plugin_types) / sizeof(DarwinIOProperty)},
};

static const uint64_t darwin_io_gpu_core_count = 8;
static const uint64_t darwin_io_gpu_true = 1;
static const uint8_t darwin_io_gpu_vendor_id[4] = {0x6b, 0x10, 0x00, 0x00};
static const DarwinIOProperty darwin_io_accelerator_properties[] = {
    {"IOClass", "VMIAAccelerator", DARWIN_IO_PROPERTY_STRING, sizeof("VMIAAccelerator") - 1},
    {"IOMatchCategory", "IOAccelerator", DARWIN_IO_PROPERTY_STRING, sizeof("IOAccelerator") - 1},
    {"MetalPluginName", "VMIAMetal", DARWIN_IO_PROPERTY_STRING, sizeof("VMIAMetal") - 1},
    {"MetalPluginClassName", "VMIAMetalDevice", DARWIN_IO_PROPERTY_STRING, sizeof("VMIAMetalDevice") - 1},
    {"model", "Apple VMIA Virtual GPU", DARWIN_IO_PROPERTY_STRING, sizeof("Apple VMIA Virtual GPU") - 1},
    {"gpu-core-count", &darwin_io_gpu_core_count, DARWIN_IO_PROPERTY_NUMBER, sizeof(darwin_io_gpu_core_count)},
    {"vendor-id", darwin_io_gpu_vendor_id, DARWIN_IO_PROPERTY_DATA, sizeof(darwin_io_gpu_vendor_id)},
    {"CommandSubmissionEnabled", &darwin_io_gpu_true, DARWIN_IO_PROPERTY_BOOL, 0},
    {"IOMatchedAtBoot", &darwin_io_gpu_true, DARWIN_IO_PROPERTY_BOOL, 0},
};

// This describes the VMIA registry. Driver objects and per-host presentation are separate.
static const DarwinRegistryEntry darwin_io_registry[] = {
    [IO_REGISTRY_ROOT] = {.name = "Root", .class = "IORegistryEntry",
                          .planes = {{.children = IO_ENTRY_BIT(IO_PLATFORM)}, {.children = IO_ENTRY_BIT(IO_PLATFORM)}}},
    [IO_PLATFORM] = {
        .name = DARWIN_PLATFORM_TARGET, .class = "IOPlatformExpertDevice",
        .planes = {{"IOService:/",
                    IO_ENTRY_BIT(IO_RESOURCES) | IO_ENTRY_BIT(IO_ARM_IO) | IO_ENTRY_BIT(IO_POINTER) | IO_ENTRY_BIT(IO_KEYBOARD) |
                    IO_ENTRY_BIT(IO_ACCELERATOR) | IO_ENTRY_BIT(IO_PM_ROOT_DOMAIN) | IO_ENTRY_BIT(IO_NVRAM) |
                    IO_ENTRY_BIT(IO_SMC) | IO_ENTRY_BIT(IO_NET_CONTROLLER) | IO_ENTRY_BIT(IO_ALS) | IO_ENTRY_BIT(IO_VIRTIO_SOUND) |
                    IO_ENTRY_BIT(IO_STORAGE_DEVICE) | IO_ENTRY_BIT(IO_USB_CONTROLLER) | IO_ENTRY_BIT(IO_BLUETOOTH) | IO_ENTRY_BIT(IO_MEDIA_KEYS) | IO_ENTRY_BIT(IO_WATCHDOG),
                    IO_ENTRY_BIT(IO_REGISTRY_ROOT)},
                   {"IODeviceTree:/", IO_ENTRY_BIT(IO_ARM_IO) | IO_ENTRY_BIT(IO_NVRAM) | IO_ENTRY_BIT(IO_CHOSEN) | IO_ENTRY_BIT(IO_PRODUCT), IO_ENTRY_BIT(IO_REGISTRY_ROOT)}},
        .properties_fn = darwin_device_platform_properties,
    },
    [IO_RESOURCES] = {
        .name = "IOResources", .class = "IOResources",
        .planes = {{"IOService:/IOResources", IO_ENTRY_BIT(IO_SURFACE_ROOT) | IO_ENTRY_BIT(IO_HID_SYSTEM) |
                    IO_ENTRY_BIT(IO_LIFS) | IO_ENTRY_BIT(IO_APPLE_KEYSTORE) |
                    IO_ENTRY_BIT(IO_APPLE_CREDENTIAL_MANAGER) | IO_ENTRY_BIT(IO_BOOT_POLICY) |
                    IO_ENTRY_BIT(IO_ENDPOINT_SECURITY), IO_ENTRY_BIT(IO_PLATFORM)}},
        .properties = darwin_io_resources_properties,
        .property_count = sizeof(darwin_io_resources_properties) / sizeof(DarwinIOProperty),
    },
    [IO_LIFS] = {
        .name = "com_apple_filesystems_lifs", .class = "com_apple_filesystems_lifs",
        .planes = {{"IOService:/IOResources/com_apple_filesystems_lifs", 0, IO_ENTRY_BIT(IO_RESOURCES)}},
        .properties = darwin_lifs_properties,
        .property_count = sizeof(darwin_lifs_properties) / sizeof(darwin_lifs_properties[0]),
    },
    [IO_APPLE_KEYSTORE] = {
        .name = "AppleKeyStore", .class = "AppleKeyStore",
        .planes = {{"IOService:/IOResources/AppleKeyStore", 0, IO_ENTRY_BIT(IO_RESOURCES)}},
        .properties = darwin_vp_keystore_properties,
        .property_count = sizeof(darwin_vp_keystore_properties) / sizeof(darwin_vp_keystore_properties[0]),
    },
    [IO_APPLE_CREDENTIAL_MANAGER] = {
        .name = "AppleCredentialManager", .class = "AppleCredentialManager",
        .planes = {{"IOService:/IOResources/AppleCredentialManager", 0, IO_ENTRY_BIT(IO_RESOURCES)}},
        .properties = darwin_vp_credential_properties,
        .property_count = sizeof(darwin_vp_credential_properties) / sizeof(darwin_vp_credential_properties[0]),
    },
    [IO_ENDPOINT_SECURITY] = {
        .name = "EndpointSecurityDriver", .class = "EndpointSecurityDriver", .superclass = "IOService",
        .planes = {{"IOService:/IOResources/EndpointSecurityDriver", 0, IO_ENTRY_BIT(IO_RESOURCES)}},
        .properties = darwin_endpoint_security_properties,
        .property_count = sizeof(darwin_endpoint_security_properties) / sizeof(darwin_endpoint_security_properties[0]),
    },
    [IO_SURFACE_ROOT] = {
        .name = "IOSurfaceRoot", .class = "IOSurfaceRoot",
        .planes = {{"IOService:/IOResources/IOSurfaceRoot", 0, IO_ENTRY_BIT(IO_RESOURCES)}},
    },
    [IO_ARM_IO] = {
        .name = "arm-io", .class = "IOPlatformDevice",
        .planes = {{"IOService:/arm-io", IO_ENTRY_BIT(IO_DISPLAY_CONTROLLER), IO_ENTRY_BIT(IO_PLATFORM)},
                   {"IODeviceTree:/arm-io", IO_ENTRY_BIT(IO_DISPLAY_CONTROLLER) | IO_ENTRY_BIT(IO_SMC) | IO_ENTRY_BIT(IO_BACKLIGHT) | IO_ENTRY_BIT(IO_WATCHDOG), IO_ENTRY_BIT(IO_PLATFORM)}},
    },
    [IO_DISPLAY_CONTROLLER] = {
        .name = "display", .class = "IOPlatformDevice",
        .planes = {{"IOService:/arm-io/display", IO_ENTRY_BIT(IO_FRAMEBUFFER) | IO_ENTRY_BIT(IO_BACKLIGHT), IO_ENTRY_BIT(IO_ARM_IO)},
                   {"IODeviceTree:/arm-io/display", 0, IO_ENTRY_BIT(IO_ARM_IO)}},
        .properties = darwin_io_display_properties,
        .property_count = sizeof(darwin_io_display_properties) / sizeof(DarwinIOProperty),
    },
    [IO_FRAMEBUFFER] = {
        .name = "VMIAFramebuffer", .class = "VMIAFramebuffer", .superclass = "IOMobileFramebuffer",
        .planes = {{"IOService:/arm-io/display/VMIAFramebuffer", 0, IO_ENTRY_BIT(IO_DISPLAY_CONTROLLER)}},
        .properties = darwin_io_framebuffer_properties,
        .property_count = sizeof(darwin_io_framebuffer_properties) / sizeof(DarwinIOProperty),
    },
    [IO_POINTER] = {
        .name = "VMIAAbsolutePointer", .class = "VMIAAbsolutePointer", .superclass = "IOHIDDevice",
        .planes = {{"IOService:/VMIAAbsolutePointer", 0, IO_ENTRY_BIT(IO_PLATFORM)}},
        .properties = darwin_io_pointer_properties,
        .property_count = sizeof(darwin_io_pointer_properties) / sizeof(DarwinIOProperty),
    },
    [IO_KEYBOARD] = {
        .name = "VMIAKeyboard", .class = "VMIAKeyboard", .superclass = "IOHIDDevice",
        .planes = {{"IOService:/VMIAKeyboard", 0, IO_ENTRY_BIT(IO_PLATFORM)}},
        .properties = darwin_io_keyboard_properties,
        .property_count = sizeof(darwin_io_keyboard_properties) / sizeof(DarwinIOProperty),
    },
    [IO_HID_SYSTEM] = {
        .name = "IOHIDSystem", .class = "IOHIDSystem",
        .planes = {{"IOService:/IOResources/IOHIDSystem", 0, IO_ENTRY_BIT(IO_RESOURCES)}},
    },
    [IO_ACCELERATOR] = {
        .name = "IOAccelVMIA", .class = "IOAccelVMIA", .superclass = "IOAccelerator",
        .planes = {{"IOService:/IOAccelerator", 0, IO_ENTRY_BIT(IO_PLATFORM)}},
        .properties = darwin_io_accelerator_properties,
        .property_count = sizeof(darwin_io_accelerator_properties) / sizeof(DarwinIOProperty),
    },
    [IO_DIAGNOSTIC_DATA] = {
        .name = "AppleDiagnosticDataAccessReadOnly", .class = "AppleDiagnosticDataAccessReadOnly",
        .planes = {{"IOService:/AppleDiagnosticDataAccessReadOnly", 0, IO_ENTRY_BIT(IO_PLATFORM)}},
    },
    [IO_PM_ROOT_DOMAIN] = {
        .name = "IOPMrootDomain", .class = "IOPMrootDomain", .superclass = "IOService",
        .planes = {
            [IO_SERVICE_PLANE] = {"IOService:/IOPMrootDomain", IO_ENTRY_BIT(IO_POWER_SOURCE), IO_ENTRY_BIT(IO_PLATFORM)},
            [IO_POWER_PLANE] = {"IOPower:/IOPowerConnection/IOPMrootDomain", IO_ENTRY_BIT(IO_POWER_SOURCE), IO_ENTRY_BIT(IO_PLATFORM)},
        },
    },
    [IO_NVRAM] = {
        .name = "options", .class = "IODTNVRAM", .superclass = "IONVRAMController",
        .planes = {
            [IO_SERVICE_PLANE] = {"IOService:/options", 0, IO_ENTRY_BIT(IO_PLATFORM)},
            [IO_DEVICE_TREE_PLANE] = {"IODeviceTree:/options", 0, IO_ENTRY_BIT(IO_PLATFORM)},
        },
        .properties_fn = darwin_device_nvram_properties,
        .find_property_fn = darwin_device_nvram_get,
        .conforms_fn = darwin_device_nvram_conforms,
    },
    [IO_POWER_SOURCE] = {
        .name = "AppleSmartBattery", .class = "AppleSmartBattery", .superclass = "IOPMPowerSource",
        .planes = {
            [IO_SERVICE_PLANE] = {"IOService:/IOPMrootDomain/AppleSmartBattery", 0, IO_ENTRY_BIT(IO_PM_ROOT_DOMAIN)},
            [IO_POWER_PLANE] = {"IOPower:/IOPowerConnection/IOPMrootDomain/AppleSmartBattery", 0, IO_ENTRY_BIT(IO_PM_ROOT_DOMAIN)},
        },
        .properties_fn = darwin_device_power_source_properties,
        .conforms_fn = darwin_device_power_source_conforms,
    },
    [IO_SMC] = {
        .name = "AppleSMC", .class = "AppleSMC", .superclass = "AppleSMCKeys",
        .planes = {
            [IO_SERVICE_PLANE] = {"IOService:/AppleSMC", 0, IO_ENTRY_BIT(IO_PLATFORM)},
            [IO_DEVICE_TREE_PLANE] = {"IODeviceTree:/arm-io/smc", 0, IO_ENTRY_BIT(IO_ARM_IO)},
        },
        .properties_fn = darwin_device_smc_properties,
        .conforms_fn = darwin_device_smc_conforms,
    },
    [IO_NET_CONTROLLER] = {
        .name = "VMIAEthernet", .class = "VMIAEthernetController", .superclass = "IOEthernetController",
        .planes = {
            [IO_SERVICE_PLANE] = {"IOService:/VMIAEthernet", IO_ENTRY_BIT(IO_NET_INTERFACE), IO_ENTRY_BIT(IO_PLATFORM)},
        },
        .properties_fn = darwin_device_net_controller_properties,
        .conforms_fn = darwin_device_net_controller_conforms,
    },
    [IO_NET_INTERFACE] = {
        .name = "en0", .class = "IOEthernetInterface", .superclass = "IONetworkInterface",
        .planes = {
            [IO_SERVICE_PLANE] = {"IOService:/VMIAEthernet/en0", 0, IO_ENTRY_BIT(IO_NET_CONTROLLER)},
        },
        .properties_fn = darwin_device_net_interface_properties,
        .conforms_fn = darwin_device_net_interface_conforms,
    },
    [IO_BACKLIGHT] = {
        .name = "AppleARMBacklight", .class = "AppleARMBacklight", .superclass = "IODisplayParameterHandler",
        .planes = {
            [IO_SERVICE_PLANE] = {"IOService:/arm-io/display/AppleARMBacklight", 0, IO_ENTRY_BIT(IO_DISPLAY_CONTROLLER)},
            [IO_DEVICE_TREE_PLANE] = {"IODeviceTree:/arm-io/backlight", 0, IO_ENTRY_BIT(IO_ARM_IO)},
        },
        .properties_fn = darwin_device_backlight_properties,
        .find_property_fn = darwin_device_backlight_get,
        .conforms_fn = darwin_device_backlight_conforms,
    },
    [IO_ALS] = {
        .name = "VMIAAmbientLightSensor", .class = "VMIAAmbientLightSensor", .superclass = "IOHIDDevice",
        .planes = {
            [IO_SERVICE_PLANE] = {"IOService:/VMIAAmbientLightSensor", 0, IO_ENTRY_BIT(IO_PLATFORM)},
        },
        .properties_fn = darwin_device_als_properties,
        .conforms_fn = darwin_device_als_conforms,
    },
    [IO_VIRTIO_SOUND] = {
        .name = "AppleVirtIOSound", .class = "AppleVirtIOSound", .superclass = "IOService",
        .planes = {
            [IO_SERVICE_PLANE] = {"IOService:/AppleVirtIOSound", 0, IO_ENTRY_BIT(IO_PLATFORM)},
        },
        .properties_fn = darwin_device_virtio_sound_properties,
        .conforms_fn = darwin_device_virtio_sound_conforms,
    },
    [IO_WATCHDOG] = {
        .name = "IOWatchdog", .class = "IOWatchdog", .superclass = "IOService",
        .planes = {
            [IO_SERVICE_PLANE] = {"IOService:/IOWatchdog", 0, IO_ENTRY_BIT(IO_PLATFORM)},
            [IO_DEVICE_TREE_PLANE] = {"IODeviceTree:/arm-io/wdt", 0, IO_ENTRY_BIT(IO_ARM_IO)},
        },
        .properties_fn = darwin_device_watchdog_properties,
        .conforms_fn = darwin_device_watchdog_conforms,
    },
    [IO_CHOSEN] = {
        .name = "chosen", .class = "IOService", .superclass = "IORegistryEntry",
        .planes = {
            [IO_DEVICE_TREE_PLANE] = {"IODeviceTree:/chosen",
                                      IO_ENTRY_BIT(IO_MANIFEST_PROPS) | IO_ENTRY_BIT(IO_CHOSEN_ASMB),
                                      IO_ENTRY_BIT(IO_PLATFORM)},
        },
        .properties_fn = darwin_device_chosen_properties,
        .conforms_fn = darwin_device_chosen_conforms,
    },
    [IO_MANIFEST_PROPS] = {
        .name = "manifest-properties", .class = "IOService", .superclass = "IORegistryEntry",
        .planes = {
            [IO_DEVICE_TREE_PLANE] = {"IODeviceTree:/chosen/manifest-properties", 0, IO_ENTRY_BIT(IO_CHOSEN)},
        },
        .properties_fn = darwin_device_manifest_properties,
        .conforms_fn = darwin_device_chosen_conforms,
    },
    [IO_CHOSEN_ASMB] = {
        .name = "asmb", .class = "IOService", .superclass = "IORegistryEntry",
        .planes = {
            [IO_DEVICE_TREE_PLANE] = {"IODeviceTree:/chosen/asmb", 0, IO_ENTRY_BIT(IO_CHOSEN)},
        },
        .properties_fn = darwin_device_asmb_properties,
        .conforms_fn = darwin_device_chosen_conforms,
    },
    [IO_PRODUCT] = {
        .name = "product", .class = "IOPlatformDevice", .superclass = "IOService",
        .planes = {
            [IO_DEVICE_TREE_PLANE] = {"IODeviceTree:/product", 0, IO_ENTRY_BIT(IO_PLATFORM)},
        },
        .properties_fn = darwin_device_product_properties,
        .conforms_fn = darwin_device_chosen_conforms,
    },
    [IO_STORAGE_DEVICE] = {
        .name = "VMIAVirtIOBlock", .class = "VMIAVirtIOBlock", .superclass = "IOBlockStorageDevice",
        .planes = {
            [IO_SERVICE_PLANE] = {"IOService:/VMIAVirtIOBlock", IO_ENTRY_BIT(IO_APFS_CONTAINER), IO_ENTRY_BIT(IO_PLATFORM)},
        },
        .properties_fn = darwin_device_storage_device_properties,
        .conforms_fn = darwin_device_storage_device_conforms,
    },
    [IO_APFS_CONTAINER] = {
        .name = "AppleAPFSContainer", .class = "AppleAPFSContainer", .superclass = "IOService",
        .planes = {
            [IO_SERVICE_PLANE] = {"IOService:/VMIAVirtIOBlock/AppleAPFSContainer", IO_ENTRY_BIT(IO_MEDIA), IO_ENTRY_BIT(IO_STORAGE_DEVICE)},
        },
    },
    [IO_MEDIA] = {
        .name = "Macintosh HD", .class = "AppleAPFSVolume", .superclass = "IOMedia",
        .planes = {
            [IO_SERVICE_PLANE] = {"IOService:/VMIAVirtIOBlock/AppleAPFSContainer/Macintosh HD", 0, IO_ENTRY_BIT(IO_APFS_CONTAINER)},
        },
        .properties_fn = darwin_device_media_properties,
        .conforms_fn = darwin_device_media_conforms,
    },
    [IO_USB_CONTROLLER] = {
        .name = "VMIAUSBHostController", .class = "VMIAUSBHostController", .superclass = "IOUSBHostController",
        .planes = {
            [IO_SERVICE_PLANE] = {"IOService:/VMIAUSBHostController", 0, IO_ENTRY_BIT(IO_PLATFORM)},
        },
        .properties_fn = darwin_device_usb_controller_properties,
        .conforms_fn = darwin_device_usb_controller_conforms,
    },
    [IO_BLUETOOTH] = {
        .name = "VMIABluetoothHCI", .class = "VMIABluetoothHCI", .superclass = "IOBluetoothHCIController",
        .planes = {
            [IO_SERVICE_PLANE] = {"IOService:/VMIABluetoothHCI", 0, IO_ENTRY_BIT(IO_PLATFORM)},
        },
        .properties_fn = darwin_device_bluetooth_properties,
        .conforms_fn = darwin_device_bluetooth_conforms,
    },
    [IO_MEDIA_KEYS] = {
        .name = "VMIAConsumerHID", .class = "VMIAConsumerHID", .superclass = "IOHIDDevice",
        .planes = {
            [IO_SERVICE_PLANE] = {"IOService:/VMIAConsumerHID", 0, IO_ENTRY_BIT(IO_PLATFORM)},
        },
        .properties_fn = darwin_device_consumer_hid_properties,
        .conforms_fn = darwin_device_consumer_hid_conforms,
    },
    [IO_BOOT_POLICY] = {
        .name = "BootPolicy", .class = "BootPolicy", .superclass = "IOService",
        .planes = {
            [IO_SERVICE_PLANE] = {"IOService:/IOResources/BootPolicy", 0, IO_ENTRY_BIT(IO_RESOURCES)},
        },
        .properties_fn = darwin_device_boot_policy_properties,
        .conforms_fn = darwin_device_boot_policy_conforms,
    },
};

static DarwinDevicePropertyTable darwin_iokit_entry_properties(unsigned object) {
    const DarwinRegistryEntry *entry = &darwin_io_registry[object];
    if (entry->properties_fn) return entry->properties_fn();
    return (DarwinDevicePropertyTable){
        .properties = entry->properties,
        .count = entry->property_count,
    };
}

static int darwin_iokit_plane(const char *name) {
    if (!strcmp(name, "IOService")) return IO_SERVICE_PLANE;
    if (!strcmp(name, "IODeviceTree")) return IO_DEVICE_TREE_PLANE;
    if (!strcmp(name, "IOPower")) return IO_POWER_PLANE;
    return -1;
}

static void darwin_iokit_resolve_property(const KernelDarwinDevices *dev, unsigned object, DarwinIOProperty *prop) {
    if (object == IO_PLATFORM && !strcmp(prop->key, "IOPlatformUUID"))
        prop->value = darwin_device_identity(dev)->platform_string;
}

static const DarwinIOProperty *darwin_iokit_find_property(const KernelDarwinDevices *dev, unsigned object,
                                                          const char *key, DarwinIOProperty *storage) {
    const DarwinRegistryEntry *entry = &darwin_io_registry[object];
    if (entry->find_property_fn) return entry->find_property_fn(dev, key, storage);
    DarwinDevicePropertyTable table = darwin_iokit_entry_properties(object);
    for (size_t i = 0; i < table.count; ++i)
        if (!strcmp(table.properties[i].key, key)) {
            *storage = table.properties[i];
            darwin_iokit_resolve_property(dev, object, storage);
            return storage;
        }
    return NULL;
}

enum { IO_WALK_RECURSIVE = 1, IO_WALK_PARENTS = 2 };

// The registry is immutable and fits in a 64-bit mask. Replaying the
// depth-first walk avoids storing pointers or a traversal stack in a port.
// For a registry iterator iokit_matches describes the start, plane and
// flags. iokit_remaining excludes each entry after a successful reply.
static unsigned darwin_iokit_walk(unsigned start, unsigned plane, unsigned flags,
                                  uint64_t remaining, uint64_t *seen) {
    const DarwinRegistryPlaneEntry *location = &darwin_io_registry[start].planes[plane];
    uint64_t links = flags & IO_WALK_PARENTS ? location->parents : location->children;
    for (unsigned i = IO_REGISTRY_ROOT; i < IO_REGISTRY_END; ++i) {
        uint64_t bit = IO_ENTRY_BIT(i);
        if (!(links & bit) || (*seen & bit)) continue;
        *seen |= bit;
        if (remaining & bit) return i;
        if (flags & IO_WALK_RECURSIVE) {
            unsigned child = darwin_iokit_walk(i, plane, flags, remaining, seen);
            if (child) return child;
        }
    }
    return 0;
}

static const DarwinIOProperty *darwin_iokit_search_property(const KernelDarwinDevices *dev, unsigned object,
                                                            const char *key, int plane, uint32_t options,
                                                            DarwinIOProperty *storage) {
    const DarwinRegistryEntry *entry = &darwin_io_registry[object];
    const DarwinIOProperty *property = darwin_iokit_find_property(dev, object, key, storage);
    if (property || !(options & IO_WALK_RECURSIVE) || plane < 0) return property;
    const DarwinRegistryPlaneEntry *location = &entry->planes[plane];
    uint64_t links = options & IO_WALK_PARENTS ? location->parents : location->children;
    for (unsigned index = IO_REGISTRY_ROOT; index < IO_REGISTRY_END; ++index) {
        if (!(links & IO_ENTRY_BIT(index))) continue;
        property = darwin_iokit_search_property(dev, index, key, plane, options, storage);
        if (property) return property;
    }
    return NULL;
}

static int darwin_iokit_conforms(unsigned object, const char *class) {
    if (!strcmp(class, "OSObject")) return 1;
    if (object == IO_ITERATOR) return !strcmp(class, "OSIterator");
    if ((object == IO_POINTER || object == IO_KEYBOARD) && !strcmp(class, "IOHIDEventService")) return 1;
    const DarwinRegistryEntry *entry = &darwin_io_registry[object];
    if (entry->conforms_fn) return entry->conforms_fn(class);
    return !strcmp(class, entry->class) || (entry->superclass && !strcmp(class, entry->superclass)) ||
           !strcmp(class, "IORegistryEntry") ||
           (object != IO_REGISTRY_ROOT && !strcmp(class, "IOService"));
}

static const char *darwin_iokit_superclass(const char *class) {
    if (!class || !*class || !strcmp(class, "OSObject")) return NULL;
    if (!strcmp(class, "IORegistryEntry")) return "OSObject";
    if (!strcmp(class, "IOService")) return "IORegistryEntry";
    if (!strcmp(class, "IOUserClient")) return "IOService";
    for (unsigned entry = IO_REGISTRY_ROOT; entry < IO_REGISTRY_END; ++entry) {
        const DarwinRegistryEntry *e = &darwin_io_registry[entry];
        if (e->class && !strcmp(class, e->class)) {
            if (e->superclass && strcmp(class, e->superclass)) return e->superclass;
            return strcmp(class, "IORegistryEntry") ? "IOService" : "OSObject";
        }
    }
    static const struct { const char *sub, *super; } base_classes[] = {
        {"IOAccelerator", "IOService"},
        {"IOGraphicsAccelerator2", "IOService"},
        {"IOAcceleratorFamily2", "IOGraphicsAccelerator2"},
        {"IOGPU", "IOAccelerator"},
        {"IOGPUFamily", "IOGraphicsAccelerator2"},
        {"IOMobileFramebuffer", "IOService"},
        {"IOHIDDevice", "IOService"},
        {"IOHIDEventService", "IOService"},
        {"IONVRAMController", "IOService"},
        {"IOPMPowerSource", "IOService"},
        {"AppleSMCKeys", "IOService"},
        {"IOEthernetController", "IONetworkController"},
        {"IONetworkController", "IOService"},
        {"IONetworkInterface", "IOService"},
        {"IODisplayParameterHandler", "IOService"},
        {"IOBlockStorageDevice", "IOService"},
        {"IOMedia", "IOStorage"},
        {"IOStorage", "IOService"},
        {"IOUSBHostController", "IOService"},
        {"IOBluetoothHCIController", "IOService"},
        {"IOPlatformDevice", "IOService"},
        {"IOPlatformExpertDevice", "IOPlatformDevice"},
        {"IOResources", "IOService"},
        {"IOHIDLibUserClient", "IOUserClient"},
        {"IOHIDEventServiceUserClient", "IOUserClient"},
        {"IOHIDUserClient", "IOUserClient"},
        {"IOHIDParamUserClient", "IOUserClient"},
        {"IOAccelSharedUserClient", "IOUserClient"},
        {"VMIAAcceleratorUserClient", "IOUserClient"},
        {"IOMobileFramebufferUserClient", "IOUserClient"},
        {"IOSurfaceRootUserClient", "IOUserClient"},
        {"RootDomainUserClient", "IOUserClient"},
        {"AppleSMCClient", "IOUserClient"},
        {"AppleARMBacklightUserClient", "IOUserClient"},
        {"AppleVirtIOSoundUserClient", "IOUserClient"},
        {"IOWatchdogUserClient", "IOUserClient"},
        {"AppleLIFSUserClient", "IOUserClient"},
        {"AppleAPFSUserClient", "IOUserClient"},
        {"AppleKeyStoreUserClient", "IOUserClient"},
        {"AppleCredentialManagerUserClient", "IOUserClient"},
    };
    for (size_t i = 0; i < sizeof(base_classes) / sizeof(base_classes[0]); ++i) {
        if (!strcmp(class, base_classes[i].sub)) return base_classes[i].super;
    }
    return NULL;
}

static int darwin_iokit_reply(const GuestMemory *memory, uint64_t address, uint32_t capacity,
                              DarwinMachHeader header, uint32_t status, const void *data, size_t size);

static int darwin_iokit_port_reply(KernelTask *task, const DarwinHost *darwin, uint64_t address, uint32_t capacity,
                                  DarwinMachHeader header, unsigned object, uint64_t matches) {
    if (capacity < sizeof(DarwinMachPortReply)) return 0x10004004; // MACH_RCV_TOO_LARGE
    DarwinAbiState *state = kernel_darwin_state(task->process);
    if (object == IO_ACCELERATOR && darwin && darwin->iokit_accelerator_enabled &&
        darwin->iokit_accelerator_enabled() && darwin->iokit_open_accelerator) {
        uint32_t endpoint = 0;
        if (darwin->iokit_open_accelerator(&endpoint))
            return darwin_iokit_reply(task->process->memory, address, capacity, header, DARWIN_IO_RETURN_NO_DEVICE, NULL, 0);
        uint32_t name = darwin_receive_port(state, 0, 0, 0);
        if (!name) {
            if (darwin->service_release) darwin->service_release(endpoint);
            return DARWIN_KERN_NO_SPACE;
        }
        DarwinPort *port = darwin_port(state, name);
        darwin_port_set_kind(state, port, DARWIN_PORT_SERVICE);
        port->endpoint = endpoint;
        port->service_flags = DARWIN_SERVICE_FLAG_NONE;
        port->iokit_object = IO_ACCELERATOR;
        int result = darwin_port_reply(task->process->memory, address, header.local_port, port->name, header.id);
        if (!result) ++port->send_refs;
        else {
            if (darwin->service_release) darwin->service_release(endpoint);
            darwin_port_clear(state, port);
        }
        return result;
    }
    DarwinPort *port = NULL;
    if (object != IO_ITERATOR && object != IO_REGISTRY_ITERATOR) {
        for (uint16_t cur = state->iokit_port_head; cur;) {
            DarwinPort *candidate = darwin_port_at(state, (size_t)(cur - 1u));
            cur = candidate->kind_next;
            if (candidate->kind == DARWIN_PORT_IOKIT && candidate->iokit_object == object) {
                port = candidate;
                break;
            }
        }
    }
    int created = !port;
    if (created) {
        uint32_t name = darwin_receive_port(state, 0, 0, 0);
        if (!name) return DARWIN_KERN_NO_SPACE;
        port = darwin_port(state, name);
        darwin_port_set_kind(state, port, DARWIN_PORT_IOKIT);
        port->iokit_object = (uint16_t)object;
        port->iokit_matches = matches;
        port->iokit_remaining = object == IO_REGISTRY_ITERATOR ? UINT64_MAX : matches;
    }
    if (port->send_refs == UINT16_MAX) return DARWIN_KERN_NO_SPACE;
    int result = darwin_port_reply(task->process->memory, address, header.local_port, port->name, header.id);
    if (!result) ++port->send_refs;
    else if (created) darwin_port_clear(state, port);
    return result;
}

uint32_t darwin_iokit_import_port(DarwinAbiState *state, const DarwinHost *darwin, uint16_t object) {
    if (object == IO_ACCELERATOR && darwin && darwin->iokit_accelerator_enabled &&
        darwin->iokit_accelerator_enabled() && darwin->iokit_open_accelerator) {
        uint32_t endpoint = 0;
        if (darwin->iokit_open_accelerator(&endpoint)) return 0;
        uint32_t name = darwin_receive_port(state, 0, 0, 0);
        if (!name) {
            if (darwin->service_release) darwin->service_release(endpoint);
            return 0;
        }
        DarwinPort *port = darwin_port(state, name);
        darwin_port_set_kind(state, port, DARWIN_PORT_SERVICE);
        port->endpoint = endpoint;
        port->service_flags = DARWIN_SERVICE_FLAG_NONE;
        port->iokit_object = IO_ACCELERATOR;
        port->send_refs = 1;
        return name;
    }
    DarwinPort *port = NULL;
    if (object != IO_ITERATOR && object != IO_REGISTRY_ITERATOR) {
        for (uint16_t cur = state->iokit_port_head; cur;) {
            DarwinPort *candidate = darwin_port_at(state, (size_t)(cur - 1u));
            cur = candidate->kind_next;
            if (candidate->kind == DARWIN_PORT_IOKIT && candidate->iokit_object == object) {
                port = candidate;
                break;
            }
        }
    }
    if (!port) {
        uint32_t name = darwin_receive_port(state, 0, 0, 0);
        if (!name) return 0;
        port = darwin_port(state, name);
        darwin_port_set_kind(state, port, DARWIN_PORT_IOKIT);
        port->iokit_object = object;
    }
    if (port->send_refs == UINT16_MAX) return 0;
    ++port->send_refs;
    return port->name;
}

static int darwin_iokit_reply(const GuestMemory *memory, uint64_t address, uint32_t capacity,
                             DarwinMachHeader header, uint32_t status, const void *data, size_t size) {
    struct {
        DarwinMachHeader header;
        uint8_t ndr[8];
        uint32_t status;
        uint8_t data[DARWIN_IO_INBAND_MAX + 32];
    } reply = {.header = header, .ndr = {[4] = 1}, .status = status};
    const uint32_t trailer[] = {0, 8};
    if (size > sizeof(reply.data) - sizeof(trailer)) return DARWIN_KERN_INVALID_ARGUMENT;
    if (size) memcpy(reply.data, data, size);
    memcpy(reply.data + size, trailer, sizeof(trailer));
    reply.header.size = sizeof(DarwinMachHeader) + sizeof(reply.ndr) + sizeof(reply.status) + (uint32_t)size;
    size_t total = reply.header.size + sizeof(trailer);
    if (total > capacity) return 0x10004004;
    return guest_copy_out(memory, address, &reply, total) ? DARWIN_KERN_INVALID_ADDRESS : 0;
}

static int darwin_iokit_string_reply(const GuestMemory *memory, uint64_t address, uint32_t capacity,
                                    DarwinMachHeader header, const char *value) {
    struct { uint32_t offset, count; char value[DARWIN_IO_PATH_MAX]; } body = {0};
    body.count = (uint32_t)strlen(value) + 1;
    memcpy(body.value, value, body.count);
    size_t size = 8 + ((body.count + 3) & ~3u);
    return darwin_iokit_reply(memory, address, capacity, header, 0, &body, size);
}

static const uint8_t darwin_iokit_ndr[8] = {[4] = 1};

static int darwin_iokit_open(KernelTask *task, const DarwinHost *darwin, uint64_t address, uint32_t sent,
                             uint32_t capacity, DarwinMachHeader header, unsigned object, const uint8_t *bytes) {
    typedef struct {
        DarwinMachHeader header;
        uint32_t descriptors;
        DarwinMachPortDescriptor owner;
        DarwinMachOolDescriptor properties;
        uint8_t ndr[8];
        uint32_t type;
        uint8_t property_ndr[8];
        uint32_t property_size;
    } OpenRequest;
    _Static_assert(sizeof(OpenRequest) == 80, "IOServiceOpen request");
    typedef struct {
        DarwinMachHeader header;
        uint32_t descriptors;
        DarwinMachPortDescriptor connection;
        uint8_t ndr[8];
        uint32_t status, trailer_type, trailer_size;
    } OpenReply;
    _Static_assert(sizeof(OpenReply) == 60, "IOServiceOpen reply and trailer");

    if (sent != sizeof(OpenRequest)) return DARWIN_KERN_INVALID_ARGUMENT;
    OpenRequest request;
    memcpy(&request, bytes, sizeof(request));
    const GuestMemory *memory = task->process->memory;
    uint32_t status = 0;
    if (!(request.header.bits & 0x80000000u) || request.descriptors != 2 ||
        request.owner.name != DARWIN_TASK_SELF || request.owner.type || request.owner.disposition != MACH_COPY_SEND ||
        request.properties.type != 1 || request.properties.address || request.properties.size || request.property_size ||
        memcmp(request.ndr, darwin_iokit_ndr, sizeof(request.ndr)) ||
        memcmp(request.property_ndr, darwin_iokit_ndr, sizeof(request.property_ndr))) {
        status = DARWIN_IO_RETURN_BAD_ARGUMENT;
    } else if ((object == IO_POINTER || object == IO_KEYBOARD || object == IO_MEDIA_KEYS) ?
               (request.type != DARWIN_HID_CONNECT_MANAGER &&
                request.type != DARWIN_HID_CONNECT_EVENT_SERVICE && request.type != 0) :
               (object == IO_HID_SYSTEM || object == IO_WATCHDOG) ? request.type > 1 :
               ((object != IO_SURFACE_ROOT && object != IO_FRAMEBUFFER && object != IO_PM_ROOT_DOMAIN &&
                 object != IO_ACCELERATOR && object != IO_SMC &&
                 object != IO_BACKLIGHT && object != IO_VIRTIO_SOUND && object != IO_LIFS &&
                 object != IO_APFS_CONTAINER && object != IO_APPLE_KEYSTORE &&
                 object != IO_APPLE_CREDENTIAL_MANAGER && object != IO_BOOT_POLICY &&
                 object != IO_ENDPOINT_SECURITY) || request.type)) {
        status = DARWIN_IO_RETURN_UNSUPPORTED;
    } else if ((object == IO_POINTER || object == IO_KEYBOARD || object == IO_MEDIA_KEYS) &&
               kernel_cred_guest_id(task, KERNEL_UID_MAP, kernel_task_cred(task)->euid) != 0 &&
               kernel_cred_guest_id(task, KERNEL_UID_MAP, kernel_task_cred(task)->euid) != 88 &&
               kernel_cred_guest_id(task, KERNEL_UID_MAP, kernel_task_cred(task)->euid) != 261) {
        status = DARWIN_IO_RETURN_NOT_PERMITTED;
    } else {
        static const char *const client_classes[] = {
            "IOSurfaceRootUserClient", "IOUserClient", "IOService", "IORegistryEntry", "OSObject", NULL,
        };
        static const char *const service_classes[] = {"IOSurfaceRoot", NULL};
        static const char *const framebuffer_classes[] = {
            "IOMobileFramebufferUserClient", "IOUserClient", "IOService", "IORegistryEntry", "OSObject", NULL,
        };
        static const char *const framebuffer_services[] = {"VMIAFramebuffer", "IOMobileFramebuffer", NULL};
        static const char *const hid_classes[] = {
            "IOHIDLibUserClient", "IOHIDEventServiceUserClient", "IOUserClient", "IOService", "IORegistryEntry", "OSObject", NULL,
        };
        static const char *const hid_services[] = {"VMIAAbsolutePointer", "IOHIDDevice", "IOHIDEventService", NULL};
        static const char *const hid_kbd_services[] = {"VMIAKeyboard", "IOHIDDevice", "IOHIDEventService", NULL};
        static const char *const hid_consumer_services[] = {"VMIAConsumerHID", "IOHIDDevice", "IOHIDEventService", NULL};
        static const char *const hid_system_classes[] = {
            "IOHIDUserClient", "IOHIDParamUserClient", "IOUserClient", "IOService", "IORegistryEntry", "OSObject", NULL,
        };
        static const char *const hid_system_services[] = {"IOHIDSystem", NULL};
        static const char *const pm_classes[] = {
            "RootDomainUserClient", "IOUserClient", "IOService", "IORegistryEntry", "OSObject", NULL,
        };
        static const char *const pm_services[] = {"IOPMrootDomain", "IOService", NULL};
        static const char *const accel_classes[] = {
            "IOAccelSharedUserClient", "VMIAAcceleratorUserClient", "IOUserClient", "IOService", "IORegistryEntry", "OSObject", NULL,
        };
        static const char *const accel_services[] = {"IOAccelerator", "VMIAAccelerator", "IOService", NULL};
        static const char *const smc_classes[] = {
            "AppleSMCClient", "IOUserClient", "IOService", "IORegistryEntry", "OSObject", NULL,
        };
        static const char *const smc_services[] = {"AppleSMC", "AppleSMCKeys", "IOService", NULL};
        static const char *const bl_classes[] = {
            "AppleARMBacklightUserClient", "IOUserClient", "IOService", "IORegistryEntry", "OSObject", NULL,
        };
        static const char *const bl_services[] = {"AppleARMBacklight", "IODisplayParameterHandler", "IOService", NULL};
        static const char *const vsnd_classes[] = {
            "AppleVirtIOSoundUserClient", "IOUserClient", "IOService", "IORegistryEntry", "OSObject", NULL,
        };
        static const char *const vsnd_services[] = {"AppleVirtIOSound", "IOService", NULL};
        static const char *const wdt_classes[] = {
            "IOWatchdogUserClient", "IOUserClient", "IOService", "IORegistryEntry", "OSObject", NULL,
        };
        static const char *const wdt_services[] = {"IOWatchdog", "AppleARMWatchdogTimer", "IOService", NULL};
        static const char *const lifs_classes[] = {
            "AppleLIFSUserClient", "IOUserClient", "IOService", "IORegistryEntry", "OSObject", NULL,
        };
        static const char *const lifs_services[] = {"com_apple_filesystems_lifs", "IOService", NULL};
        static const char *const apfs_classes[] = {
            "AppleAPFSUserClient", "IOUserClient", "IOService", "IORegistryEntry", "OSObject", NULL,
        };
        static const char *const apfs_services[] = {"AppleAPFSContainer", "IOService", NULL};
        static const char *const aks_classes[] = {
            "AppleKeyStoreUserClient", "IOUserClient", "IOService", "IORegistryEntry", "OSObject", NULL,
        };
        static const char *const aks_services[] = {"AppleKeyStore", "IOService", NULL};
        static const char *const acm_classes[] = {
            "AppleCredentialManagerUserClient", "IOUserClient", "IOService", "IORegistryEntry", "OSObject", NULL,
        };
        static const char *const acm_services[] = {"AppleCredentialManager", "IOService", NULL};
        static const char *const bp_classes[] = {
            "BootPolicyUserClient", "IOUserClient", "IOService", "IORegistryEntry", "OSObject", NULL,
        };
        static const char *const bp_services[] = {"BootPolicy", "IOService", NULL};
        static const char *const es_classes[] = {
            "EndpointSecurityDriverClient", "IOUserClient", "IOService", "IORegistryEntry", "OSObject", NULL,
        };
        static const char *const es_services[] = {"EndpointSecurityDriver", "IOService", NULL};
        DarwinSandboxIOClient client = {client_classes, service_classes};
        if (object == IO_APFS_CONTAINER) client = (DarwinSandboxIOClient){apfs_classes, apfs_services};
        if (object == IO_LIFS) client = (DarwinSandboxIOClient){lifs_classes, lifs_services};
        if (object == IO_FRAMEBUFFER) client = (DarwinSandboxIOClient){framebuffer_classes, framebuffer_services};
        if (object == IO_POINTER) client = (DarwinSandboxIOClient){hid_classes, hid_services};
        if (object == IO_KEYBOARD) client = (DarwinSandboxIOClient){hid_classes, hid_kbd_services};
        if (object == IO_MEDIA_KEYS) client = (DarwinSandboxIOClient){hid_classes, hid_consumer_services};
        if (object == IO_HID_SYSTEM) client = (DarwinSandboxIOClient){hid_system_classes, hid_system_services};
        if (object == IO_PM_ROOT_DOMAIN) client = (DarwinSandboxIOClient){pm_classes, pm_services};
        if (object == IO_ACCELERATOR) client = (DarwinSandboxIOClient){accel_classes, accel_services};
        if (object == IO_SMC) client = (DarwinSandboxIOClient){smc_classes, smc_services};
        if (object == IO_BACKLIGHT) client = (DarwinSandboxIOClient){bl_classes, bl_services};
        if (object == IO_VIRTIO_SOUND) client = (DarwinSandboxIOClient){vsnd_classes, vsnd_services};
        if (object == IO_WATCHDOG) client = (DarwinSandboxIOClient){wdt_classes, wdt_services};
        if (object == IO_APPLE_KEYSTORE) client = (DarwinSandboxIOClient){aks_classes, aks_services};
        if (object == IO_APPLE_CREDENTIAL_MANAGER) client = (DarwinSandboxIOClient){acm_classes, acm_services};
        if (object == IO_BOOT_POLICY) client = (DarwinSandboxIOClient){bp_classes, bp_services};
        if (object == IO_ENDPOINT_SECURITY) client = (DarwinSandboxIOClient){es_classes, es_services};
        if (kernel_ptable_darwin_sandbox_iokit_open(kernel_cred_table(task->process), task->process->pid, &client))
            status = DARWIN_IO_RETURN_NOT_PERMITTED;
    }
    if (status) return darwin_iokit_reply(memory, address, capacity, header, status, NULL, 0);
    if (capacity < sizeof(OpenReply)) return 0x10004004; // MACH_RCV_TOO_LARGE
    DarwinAbiState *state = kernel_darwin_state(task->process);
    if (object == IO_ACCELERATOR && !state->gpu_ready) {
        kernel_gpu_context_init(&state->gpu, darwin ? darwin->gpu_backend : NULL);
        if (state->gpu.backend && state->gpu.backend->context_create && !state->gpu.backend_ctx) {
            kernel_gpu_context_destroy(&state->gpu);
            return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_NO_DEVICE, NULL, 0);
        }
        state->gpu_ready = 1;
    }
    uint32_t name = darwin_receive_port(state, 0, 0, 0);
    if (!name) return DARWIN_KERN_NO_SPACE;
    DarwinPort *port = darwin_port(state, name);
    darwin_port_set_kind(state, port, DARWIN_PORT_IOKIT);
    port->iokit_object = IO_SURFACE_CLIENT;
    if (object == IO_FRAMEBUFFER) port->iokit_object = IO_FRAMEBUFFER_CLIENT;
    if (object == IO_POINTER)
        port->iokit_object = request.type == DARWIN_HID_CONNECT_MANAGER ? IO_HID_CLIENT : IO_HID_EVENT_POINTER_CLIENT;
    if (object == IO_KEYBOARD)
        port->iokit_object = request.type == DARWIN_HID_CONNECT_MANAGER ? IO_HID_KBD_CLIENT : IO_HID_EVENT_KBD_CLIENT;
    if (object == IO_MEDIA_KEYS)
        port->iokit_object = IO_HID_EVENT_CONSUMER_CLIENT;
    if (object == IO_HID_SYSTEM) port->iokit_object = IO_HID_SYSTEM_CLIENT;
    if (object == IO_PM_ROOT_DOMAIN) port->iokit_object = IO_PM_ROOT_DOMAIN_CLIENT;
    if (object == IO_SMC) port->iokit_object = IO_SMC_CLIENT;
    if (object == IO_BACKLIGHT) port->iokit_object = IO_BACKLIGHT_CLIENT;
    if (object == IO_VIRTIO_SOUND) port->iokit_object = IO_VIRTIO_SOUND_CLIENT;
    if (object == IO_LIFS) port->iokit_object = IO_LIFS_CLIENT;
    if (object == IO_APFS_CONTAINER) port->iokit_object = IO_APFS_CLIENT;
    if (object == IO_APPLE_KEYSTORE) port->iokit_object = IO_APPLE_KEYSTORE_CLIENT;
    if (object == IO_APPLE_CREDENTIAL_MANAGER) port->iokit_object = IO_APPLE_CREDENTIAL_MANAGER_CLIENT;
    if (object == IO_WATCHDOG) port->iokit_object = IO_WATCHDOG_CLIENT;
    if (object == IO_BOOT_POLICY) port->iokit_object = IO_BOOT_POLICY_CLIENT;
    if (object == IO_ENDPOINT_SECURITY) port->iokit_object = IO_ENDPOINT_SECURITY_CLIENT;
    if (object == IO_ACCELERATOR) port->iokit_object = IO_ACCELERATOR_CLIENT;
    port->send_refs = 1;
    header.bits |= 0x80000000u;
    header.size = offsetof(OpenReply, trailer_type);
    OpenReply reply = {.header = header, .descriptors = 1, .connection = {.name = name, .disposition = MACH_MOVE_SEND},
                        .ndr = {[4] = 1}, .trailer_size = 8};
    if (!guest_copy_out(memory, address, &reply, sizeof(reply))) return DARWIN_KERN_SUCCESS;
    darwin_port_clear(state, port);
    return DARWIN_KERN_INVALID_ADDRESS;
}

static int darwin_surface_info_rpc(KernelTask *task, const DarwinHost *darwin,
                                  uint32_t connection, uint64_t address, uint32_t capacity, DarwinMachHeader header,
                                  const DarwinIOMethod *request) {
    const GuestMemory *memory = task->process->memory;
    int lookup = request->selector == DARWIN_SURFACE_LOOKUP_PORT;
    if (request->scalar_count != 1 || request->output_scalars || request->output_size < DARWIN_SURFACE_INFO_SIZE)
        return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_BAD_ARGUMENT, NULL, 0);
    uint64_t scalar;
    memcpy(&scalar, request->scalars, sizeof(scalar));
    struct {
        uint32_t size;
        DarwinSurfaceInfo info;
        uint32_t scalar_count, ool_size[2];
    } body = {.size = sizeof(body.info)};
    uint32_t status;
    if (lookup) {
        const DarwinPort *port = scalar <= UINT32_MAX ? darwin_port(kernel_darwin_state(task->process), (uint32_t)scalar) : NULL;
        if (request->input_size) status = DARWIN_IO_RETURN_BAD_ARGUMENT;
        else if (!port || port->kind != DARWIN_PORT_SURFACE || !port->send_refs) status = DARWIN_IO_RETURN_NOT_FOUND;
        else status = kernel_darwin_surface_lookup(task, darwin, connection, port->object, &body.info);
    } else {
        DarwinSurfaceLayout layout;
        status = scalar ? DARWIN_IO_RETURN_UNSUPPORTED :
                 darwin_iokit_surface_layout(request->input, request->input_size, memory->page_size, &layout);
        if (!status) status = kernel_darwin_surface_create(task, darwin, connection, &layout, &body.info);
    }
    if (status) return darwin_iokit_reply(memory, address, capacity, header, status, NULL, 0);
    int result = darwin_iokit_reply(memory, address, capacity, header, 0, &body, sizeof(body));
    if (result) kernel_darwin_surface_cancel_view(task, connection, body.info.id);
    return result;
}

static int darwin_surface_export_rpc(KernelTask *task, const DarwinHost *darwin, uint32_t connection,
                                     uint64_t address, uint32_t capacity, DarwinMachHeader header,
                                     const DarwinIOMethod *request) {
    const GuestMemory *memory = task->process->memory;
    if (request->scalar_count != 2 || request->input_size || request->output_size || request->output_scalars != 1)
        return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_BAD_ARGUMENT, NULL, 0);
    uint64_t scalars[2];
    memcpy(scalars, request->scalars, sizeof(scalars));
    if (scalars[0] > UINT32_MAX || scalars[1])
        return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_BAD_ARGUMENT, NULL, 0);
    DarwinAbiState *state = kernel_darwin_state(task->process);
    KernelObjectId object = kernel_darwin_surface_find(state, connection, (uint32_t)scalars[0]);
    if (!kernel_object_valid(object))
        return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_NOT_FOUND, NULL, 0);
    uint32_t name = darwin_import_object_port(state, task->process->instance, object);
    if (!name) return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_NO_MEMORY, NULL, 0);
    const struct {
        uint32_t size, scalar_count;
        uint64_t port, ool_size;
    } body = {.scalar_count = 1, .port = name};
    int result = darwin_iokit_reply(memory, address, capacity, header, 0, &body, sizeof(body));
    if (result) {
        const uint64_t drop[6] = {DARWIN_TASK_SELF, name, 0, UINT32_MAX};
        darwin_port_mod_refs(state, darwin, drop);
    }
    return result;
}

static void darwin_iokit_send_async_complete(KernelTask *task, const DarwinHost *darwin,
                                             uint32_t wake_port_name, const uint64_t refs[8],
                                             uint32_t async_result,
                                             const uint64_t *async_args, uint32_t async_arg_count) {
    DarwinPort *wake_target = darwin_port(kernel_darwin_state(task->process), wake_port_name);
    if (!wake_target || wake_target->kind != DARWIN_PORT_RECEIVE) return;
    if (async_arg_count > 16) async_arg_count = 16;
    uint32_t content_sz = 4u + async_arg_count * (uint32_t)sizeof(uint64_t);
    uint32_t body_bytes = 72u + content_sz;
    uint32_t aligned_body = (body_bytes + 3u) & ~3u;
    DarwinMachPacket *pkt = darwin_mach_packet_alloc(kernel_darwin_state(task->process), aligned_body);
    if (!pkt) return;
    pkt->header = (DarwinMachHeader){
        .bits = MACH_MOVE_SEND << 8,
        .size = (uint32_t)sizeof(DarwinMachHeader) + aligned_body,
        .local_port = wake_target->name,
        .id = 53, // kOSNotificationMessageID (OSNotificationHeader64)
    };
    uint32_t msg_type = 150; // kIOAsyncCompletionNotificationType
    memcpy(pkt->body + 0, &content_sz, 4);
    memcpy(pkt->body + 4, &msg_type, 4);
    memcpy(pkt->body + 8, refs, 8 * sizeof(uint64_t));
    memcpy(pkt->body + 72, &async_result, 4);
    if (async_arg_count && async_args)
        memcpy(pkt->body + 76, async_args, (size_t)async_arg_count * sizeof(uint64_t));
    darwin_mach_enqueue(task, darwin, wake_target, pkt);
}

static DarwinSharedEvent *darwin_shared_event_find(DarwinAbiState *state, uint32_t event_port) {
    if (!event_port) return NULL;
    for (size_t i = 0; i < DARWIN_SHARED_EVENTS_MAX; ++i)
        if (state->shared_events[i].active && state->shared_events[i].port_name == event_port)
            return &state->shared_events[i];
    return NULL;
}

static DarwinSharedEventListener *darwin_shared_event_listener_find(DarwinAbiState *state, uint64_t listener_obj) {
    if (!listener_obj) return NULL;
    for (size_t i = 0; i < DARWIN_SHARED_EVENT_LISTENERS_MAX; ++i)
        if (state->shared_event_listeners[i].active &&
            state->shared_event_listeners[i].listener_obj == listener_obj)
            return &state->shared_event_listeners[i];
    return NULL;
}

uint32_t darwin_shared_event_signal(KernelTask *task, const DarwinHost *darwin,
                                           uint32_t event_port, uint64_t new_value) {
    DarwinAbiState *state = kernel_darwin_state(task->process);
    const GuestMemory *memory = task->process->memory;
    DarwinSharedEvent *ev = darwin_shared_event_find(state, event_port);
    if (ev && ev->value_va) {
        if (guest_copy_out(memory, ev->value_va, &new_value, sizeof(new_value)))
            return DARWIN_IO_RETURN_VM_ERROR;
    }
    for (size_t i = 0; i < DARWIN_SHARED_EVENT_WAITERS_MAX; ++i) {
        DarwinSharedEventWaiter *w = &state->shared_event_waiters[i];
        if (!w->active || w->event_port != event_port || new_value < w->target_value) continue;
        DarwinSharedEventListener *l = darwin_shared_event_listener_find(state, w->listener_obj);
        if (l) {
            uint64_t args[3] = {w->block_copy, w->event_obj, new_value};
            darwin_iokit_send_async_complete(task, darwin, l->wake_port, l->refs, 0, args, 3);
        }
        w->active = 0;
    }
    return 0;
}

uint32_t darwin_shared_event_wait(KernelTask *task, uint32_t event_port,
                                         uint64_t target_value, uint64_t timeout_ms) {
    (void)timeout_ms;
    DarwinAbiState *state = kernel_darwin_state(task->process);
    const GuestMemory *memory = task->process->memory;
    DarwinSharedEvent *ev = darwin_shared_event_find(state, event_port);
    if (!ev || !ev->value_va) return 0;
    uint64_t cur = 0;
    if (guest_copy_in(memory, ev->value_va, &cur, sizeof(cur))) return DARWIN_IO_RETURN_VM_ERROR;
    return cur >= target_value ? 0 : 0xe00002d6u; // kIOReturnTimeout
}

static int darwin_surface_client_rpc(KernelTask *task, const DarwinHost *darwin,
                                     DarwinPort *port, uint64_t address,
                                     uint32_t capacity, DarwinMachHeader header, uint32_t id,
                                     const uint8_t *args, size_t size) {
    const GuestMemory *memory = task->process->memory;
    if (id == DARWIN_IO_SERVICE_CLOSE && !size && port->iokit_object == IO_SURFACE_CLIENT) {
        if (capacity < sizeof(DarwinMachStatusReply)) return 0x10004004; // MACH_RCV_TOO_LARGE
        if (guest_memory_prefix(memory, (GuestAddress){address}, sizeof(DarwinMachStatusReply), GUEST_WRITE) !=
            sizeof(DarwinMachStatusReply)) return DARWIN_KERN_INVALID_ADDRESS;
        uint32_t status = kernel_darwin_surface_drop(task, port->name, 0);
        if (status) return darwin_iokit_reply(memory, address, capacity, header, status, NULL, 0);
        int result = darwin_iokit_reply(memory, address, capacity, header, 0, NULL, 0);
        if (!result) port->iokit_object = IO_CLOSED_CLIENT;
        return result;
    }
    if (port->iokit_object != IO_SURFACE_CLIENT || id != DARWIN_IO_CONNECT_METHOD)
        return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_UNSUPPORTED, NULL, 0);
    DarwinIOMethod request;
    if (!darwin_iokit_method(args, size, &request))
        return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_BAD_ARGUMENT, NULL, 0);
    if (request.selector == DARWIN_SURFACE_CREATE || request.selector == DARWIN_SURFACE_LOOKUP_PORT)
        return darwin_surface_info_rpc(task, darwin, port->name, address, capacity, header, &request);
    if (request.selector == DARWIN_SURFACE_EXPORT_PORT)
        return darwin_surface_export_rpc(task, darwin, port->name, address, capacity, header, &request);
    if (request.selector == 9) { // kIOSurfaceMethodSetValue
        if (request.input && request.input_size >= 8) {
            static const char k_min[] = "VMIAMinimize";
            const size_t k_min_len = sizeof(k_min) - 1;
            const uint8_t *buf = request.input + 8;
            size_t len = request.input_size - 8;
            int is_min = 0;
            for (size_t i = 0; i + k_min_len <= len; ++i) {
                if (memcmp(buf + i, k_min, k_min_len) == 0) {
                    is_min = 1;
                    break;
                }
            }
            if (is_min) {
                uint32_t sid = 0;
                memcpy(&sid, request.input, sizeof(sid));
                uint32_t wid = kernel_darwin_surface_window_id(kernel_darwin_state(task->process), port->name, sid);
                if (!wid) wid = kernel_darwin_windowserver_active_wid();
                if (wid) kernel_darwin_windowserver_notify_minimize(wid);
            }
        }
        return darwin_iokit_reply(memory, address, capacity, header, 0, NULL, 0);
    }
    if (request.selector == 36) { // IOSurfaceSharedEventCreate
        if (request.output_scalars < 2 || request.output_scalars > 16)
            return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_BAD_ARGUMENT, NULL, 0);
        DarwinAbiState *state = kernel_darwin_state(task->process);
        size_t slot = DARWIN_SHARED_EVENTS_MAX;
        for (size_t i = 0; i < DARWIN_SHARED_EVENTS_MAX; ++i) {
            if (!state->shared_events[i].active) { slot = i; break; }
        }
        if (slot == DARWIN_SHARED_EVENTS_MAX)
            return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_NO_MEMORY, NULL, 0);
        if (!state->shared_event_page) {
            int64_t page_va = darwin_map_shareable(task, darwin, memory->page_size);
            if (page_va < 0)
                return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_NO_MEMORY, NULL, 0);
            state->shared_event_page = (uint64_t)page_va;
        }
        uint32_t ev_port = darwin_receive_port(state, 0x10u, 1, 0); // MPO_INSERT_SEND_RIGHT
        if (!ev_port)
            return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_NO_MEMORY, NULL, 0);
        uint64_t options = 0;
        if (request.scalar_count >= 1 && request.scalars) memcpy(&options, request.scalars, sizeof(options));
        uint64_t value_va = state->shared_event_page + slot * 64u;
        uint64_t zero = 0;
        (void)guest_copy_out(memory, value_va, &zero, sizeof(zero));
        state->shared_events[slot] = (DarwinSharedEvent){
            .active = 1,
            .port_name = ev_port,
            .options = (uint32_t)options,
            .trace_id = ++state->shared_event_next_trace_id,
            .value_va = value_va,
        };
        uint64_t out_scalars[16] = {0};
        out_scalars[0] = ev_port;
        out_scalars[1] = value_va;
        uint8_t out_body[256] = {0};
        uint32_t out_sz = 0, out_sc = request.output_scalars;
        memcpy(out_body, &out_sz, 4);
        memcpy(out_body + 4, &out_sc, 4);
        memcpy(out_body + 8, out_scalars, (size_t)out_sc * sizeof(uint64_t));
        return darwin_iokit_reply(memory, address, capacity, header, 0, out_body,
                                  8 + (size_t)out_sc * sizeof(uint64_t) + 8);
    }
    if (request.selector == 38) { // IOSurfaceSharedEventGetInfo
        if (request.scalar_count < 1 || !request.scalars || request.output_scalars > 16)
            return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_BAD_ARGUMENT, NULL, 0);
        uint64_t ev_port = 0;
        memcpy(&ev_port, request.scalars, sizeof(ev_port));
        DarwinSharedEvent *ev = darwin_shared_event_find(kernel_darwin_state(task->process), (uint32_t)ev_port);
        uint64_t out_scalars[16] = {0};
        if (ev) {
            out_scalars[2] = ev->trace_id;
            out_scalars[3] = (ev->options & 1u) ? 1u : 0u;
        }
        uint8_t out_body[256] = {0};
        uint32_t out_sz = 0, out_sc = request.output_scalars;
        memcpy(out_body, &out_sz, 4);
        memcpy(out_body + 4, &out_sc, 4);
        if (out_sc) memcpy(out_body + 8, out_scalars, (size_t)out_sc * sizeof(uint64_t));
        return darwin_iokit_reply(memory, address, capacity, header, 0, out_body,
                                  8 + (size_t)out_sc * sizeof(uint64_t) + 8);
    }
    if (request.selector == 39) { // IOSurfaceSharedEventNotifyEventListener
        if (request.scalar_count < 5 || !request.scalars)
            return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_BAD_ARGUMENT, NULL, 0);
        uint64_t in[5];
        memcpy(in, request.scalars, sizeof(in));
        uint32_t ev_port = (uint32_t)in[0];
        uint64_t listener_obj = in[1], event_obj = in[2], block_copy = in[3], target_value = in[4];
        DarwinAbiState *state = kernel_darwin_state(task->process);
        DarwinSharedEventListener *l = darwin_shared_event_listener_find(state, listener_obj);
        if (!l) return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_NOT_FOUND, NULL, 0);
        DarwinSharedEvent *ev = darwin_shared_event_find(state, ev_port);
        uint64_t cur_val = target_value;
        int already_signaled = 1;
        if (ev && ev->value_va && !guest_copy_in(memory, ev->value_va, &cur_val, sizeof(cur_val)))
            already_signaled = (cur_val >= target_value);
        if (already_signaled) {
            uint64_t cb_args[3] = {block_copy, event_obj, cur_val};
            darwin_iokit_send_async_complete(task, darwin, l->wake_port, l->refs, 0, cb_args, 3);
        } else {
            size_t slot = DARWIN_SHARED_EVENT_WAITERS_MAX;
            for (size_t i = 0; i < DARWIN_SHARED_EVENT_WAITERS_MAX; ++i) {
                if (!state->shared_event_waiters[i].active) { slot = i; break; }
            }
            if (slot == DARWIN_SHARED_EVENT_WAITERS_MAX)
                return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_NO_MEMORY, NULL, 0);
            state->shared_event_waiters[slot] = (DarwinSharedEventWaiter){
                .active = 1,
                .event_port = ev_port,
                .listener_obj = listener_obj,
                .event_obj = event_obj,
                .block_copy = block_copy,
                .target_value = target_value,
            };
        }
        uint8_t out_body[16] = {0};
        return darwin_iokit_reply(memory, address, capacity, header, 0, out_body, sizeof(out_body));
    }
    if (request.selector == 41) { // IOSurfaceSharedEventRemoveEventListener
        if (request.scalar_count < 1 || !request.scalars)
            return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_BAD_ARGUMENT, NULL, 0);
        uint64_t listener_obj = 0;
        memcpy(&listener_obj, request.scalars, sizeof(listener_obj));
        DarwinAbiState *state = kernel_darwin_state(task->process);
        for (size_t i = 0; i < DARWIN_SHARED_EVENT_LISTENERS_MAX; ++i)
            if (state->shared_event_listeners[i].active &&
                state->shared_event_listeners[i].listener_obj == listener_obj)
                state->shared_event_listeners[i].active = 0;
        for (size_t i = 0; i < DARWIN_SHARED_EVENT_WAITERS_MAX; ++i)
            if (state->shared_event_waiters[i].active &&
                state->shared_event_waiters[i].listener_obj == listener_obj)
                state->shared_event_waiters[i].active = 0;
        uint8_t out_body[16] = {0};
        return darwin_iokit_reply(memory, address, capacity, header, 0, out_body, sizeof(out_body));
    }
    if (request.selector == 57) { // kIOSurfaceMethodSetCoreVideoBridgedKeys
        if (request.output_scalars > 16 || request.output_size > 1024)
            return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_BAD_ARGUMENT, NULL, 0);
        uint8_t out_body[1280] = {0};
        uint32_t out_sz = request.output_size, out_sc = request.output_scalars;
        memcpy(out_body, &out_sz, 4);
        size_t off = 4 + ((out_sz + 3u) & ~3u);
        memcpy(out_body + off, &out_sc, 4);
        off += 4 + (size_t)out_sc * sizeof(uint64_t) + 8;
        return darwin_iokit_reply(memory, address, capacity, header, 0, out_body, off);
    }
    if (request.selector != DARWIN_SURFACE_LIMITS)
        return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_UNSUPPORTED, NULL, 0);
    enum { LIMIT_WORDS = 10 };
    if (request.scalar_count || request.input_size || request.output_scalars ||
        request.output_size < LIMIT_WORDS * sizeof(uint32_t))
        return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_BAD_ARGUMENT, NULL, 0);

    // IOSurface encodes limits and alignment masks in its v1.0 connection information.
    // The base and plane offset align to a page of this guest's virtual memory.
    uint32_t page = (uint32_t)memory->page_size;
    const struct {
        uint32_t size, limits[LIMIT_WORDS], scalar_count, ool_size[2];
    } body = {.size = sizeof(body.limits), .limits = {DARWIN_SURFACE_MAX_DIMENSION - 1, DARWIN_SURFACE_ROW_ALIGNMENT - 1,
        DARWIN_SURFACE_MAX_ROW, 0, page, 0, page, 0, 65536, 0}};
    return darwin_iokit_reply(memory, address, capacity, header, 0, &body, sizeof(body));
}

static int darwin_framebuffer_client_rpc(KernelTask *task, const DarwinHost *darwin, DarwinPort *port, uint64_t address,
                                        uint32_t capacity, DarwinMachHeader header, uint32_t id,
                                        const uint8_t *args, size_t size) {
    const GuestMemory *memory = task->process->memory;
    if (id == DARWIN_IO_SERVICE_CLOSE && !size) {
        int result = darwin_iokit_reply(memory, address, capacity, header, 0, NULL, 0);
        if (!result) port->iokit_object = IO_CLOSED_CLIENT;
        return result;
    }
    if (id != DARWIN_IO_CONNECT_METHOD)
        return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_UNSUPPORTED, NULL, 0);
    DarwinIOMethod request;
    if (!darwin_iokit_method(args, size, &request))
        return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_BAD_ARGUMENT, NULL, 0);
    if (request.selector == 12 || request.selector == 15 || request.selector == 22 || request.selector == 25 ||
        request.selector == 28 || request.selector == 29 || request.selector == 33 || request.selector == 50 ||
        request.selector == 55 || request.selector == 57 || request.selector == 72 || request.selector == 74 ||
        request.selector == 79 || request.selector == 88) {
        if (request.output_scalars > 16 || request.output_size > 1024)
            return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_BAD_ARGUMENT, NULL, 0);
        uint8_t out_body[1280] = {0};
        size_t off = 0;
        uint32_t out_sz = request.output_size;
        memcpy(out_body + off, &out_sz, 4);
        if (request.selector == 29 && out_sz >= 8) {
            /* IOMobileFramebufferGetDisplayArea returns panel_physical_size as float[2]
             * in portrait/panel-native {height_in, width_in} order; SkyLight's
             * internal_panel path swaps panelPhysicalSize x/y back to landscape. */
            float area[2] = {(float)DARWIN_FRAMEBUFFER_HEIGHT / 96.0f, (float)DARWIN_FRAMEBUFFER_WIDTH / 96.0f};
            memcpy(out_body + 4, area, sizeof(area));
        }
        off += 4 + ((out_sz + 3u) & ~3u);
        uint32_t out_sc = request.output_scalars;
        memcpy(out_body + off, &out_sc, 4);
        off += 4;
        uint64_t vals[16] = {0};
        if (request.selector == 25 && out_sc >= 1) vals[0] = 1; // GetDigitalOutState: connected
        if (request.selector == 28 && out_sc >= 1) vals[0] = 0x00480000u; // GetDotPitch: 72.0 (16.16)
        if (request.selector == 29 && out_sc >= 2) { vals[0] = 340; vals[1] = 190; } // GetDisplayArea (mm)
        if (out_sc) memcpy(out_body + off, vals, out_sc * sizeof(uint64_t));
        off += (size_t)out_sc * sizeof(uint64_t) + 8;
        return darwin_iokit_reply(memory, address, capacity, header, 0, out_body, off);
    }
    uint32_t inputs, outputs;
    switch (request.selector) {
    case DARWIN_FRAMEBUFFER_GET_DISPLAY_SIZE: inputs = 0; outputs = 2; break;
    case DARWIN_FRAMEBUFFER_SWAP_BEGIN: inputs = 0; outputs = 1; break;
    case DARWIN_FRAMEBUFFER_SWAP_END: inputs = 0; outputs = 0; break;
    case DARWIN_FRAMEBUFFER_SWAP_WAIT: inputs = 3; outputs = 0; break;
    case DARWIN_FRAMEBUFFER_COPY_DISPLAYED_SURFACE: inputs = 1; outputs = 1; break;
    default: return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_UNSUPPORTED, NULL, 0);
    }
    if (request.scalar_count != inputs || request.output_scalars != outputs || request.output_size ||
        (request.selector != DARWIN_FRAMEBUFFER_SWAP_END && request.input_size))
        return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_BAD_ARGUMENT, NULL, 0);
    struct { uint32_t size, count; uint64_t scalars_and_ool_size[3]; } body = {.count = outputs};
    size_t body_size = 2 * sizeof(uint32_t) + (outputs + 1) * sizeof(uint64_t);
    size_t reply_size = sizeof(DarwinMachStatusReply) + body_size;
    if (capacity < reply_size) return MACH_RECEIVE_TOO_LARGE;
    if (guest_memory_prefix(memory, (GuestAddress){address}, reply_size, GUEST_WRITE) != reply_size)
        return DARWIN_KERN_INVALID_ADDRESS;

    uint32_t status = 0, surface_port = 0;
    uint64_t scalars[3];
    memcpy(scalars, request.scalars, inputs * sizeof(uint64_t));
    switch (request.selector) {
    case DARWIN_FRAMEBUFFER_GET_DISPLAY_SIZE: {
        uint32_t dw = DARWIN_FRAMEBUFFER_WIDTH, dh = DARWIN_FRAMEBUFFER_HEIGHT;
        if (task->process->instance && kernel_darwin_shared(task->process->instance)) {
            uint64_t mode = atomic_load(&kernel_darwin_shared(task->process->instance)->display_mode);
            uint32_t mw = (uint32_t)(mode & 0xffffu), mh = (uint32_t)((mode >> 16) & 0xffffu);
            if (mw >= 320 && mw <= DARWIN_SURFACE_MAX_DIMENSION && mh >= 240 && mh <= DARWIN_SURFACE_MAX_DIMENSION) {
                dw = mw;
                dh = mh;
            }
        }
        body.scalars_and_ool_size[0] = dw;
        body.scalars_and_ool_size[1] = dh;
        break;
    }
    case DARWIN_FRAMEBUFFER_SWAP_BEGIN:
        if (port->framebuffer_pending_swap) status = DARWIN_IO_RETURN_BUSY;
        else if (port->framebuffer_completed_swap == UINT32_MAX) status = DARWIN_IO_RETURN_NO_RESOURCES;
        else body.scalars_and_ool_size[0] = port->framebuffer_completed_swap + 1;
        break;
    case DARWIN_FRAMEBUFFER_SWAP_END: {
        uint32_t surface = 0;
        status = darwin_iokit_framebuffer_swap(request.input, request.input_size, port->framebuffer_pending_swap, &surface);
        if (!status && surface) {
            int gpu_done = 0;
            if (darwin && darwin->scanout_present_gpu && request.input_size >= 0xb0u) {
                uint64_t guest_va = 0;
                uint32_t gw = 0, gh = 0;
                memcpy(&guest_va, request.input + 0xa0, sizeof(guest_va));
                memcpy(&gw, request.input + 0xa8, sizeof(gw));
                memcpy(&gh, request.input + 0xac, sizeof(gh));
                if (guest_va && gw >= 320 && gw <= DARWIN_SURFACE_MAX_DIMENSION &&
                    gh >= 240 && gh <= DARWIN_SURFACE_MAX_DIMENSION) {
                    const void *pixels_va = guest_memory_data(memory, guest_va);
                    if (pixels_va && darwin->scanout_present_gpu(pixels_va, gw, gh)) {
                        gpu_done = 1;
                    }
                }
            }
            if (!gpu_done) {
                status = kernel_darwin_scanout_present(task, darwin, surface);
            }
            if (status && darwin && darwin->diag_log) {
                DarwinSurfaceLayout layout = {0};
                if (!kernel_darwin_surface_layout(task, surface, &layout))
                    darwin->diag_log("scanout_reject",
                                     ((int64_t)layout.width << 32) | layout.height,
                                     layout.pixel_format,
                                     ((int64_t)layout.bytes_per_element << 32) | layout.bytes_per_row);
                else
                    darwin->diag_log("scanout_reject", surface, status, 0);
            }
        }
        if (!status) {
            port->framebuffer_completed_swap = port->framebuffer_pending_swap;
            port->framebuffer_pending_swap = 0;
        }
        break;
    }
    case DARWIN_FRAMEBUFFER_SWAP_WAIT:
        if (!scalars[0] || scalars[0] > UINT32_MAX || scalars[1] > UINT32_MAX) status = DARWIN_IO_RETURN_BAD_ARGUMENT;
        else if (scalars[0] == port->framebuffer_pending_swap) status = DARWIN_IO_RETURN_BUSY;
        else if (scalars[0] > port->framebuffer_completed_swap) status = DARWIN_IO_RETURN_NOT_FOUND;
        break;
    case DARWIN_FRAMEBUFFER_COPY_DISPLAYED_SURFACE: {
        KernelObjectId surface;
        status = scalars[0] ? DARWIN_IO_RETURN_UNSUPPORTED : kernel_darwin_scanout_copy(task, &surface);
        if (!status) {
            Instance *instance = task->process->instance;
            surface_port = darwin_import_object_port(kernel_darwin_state(task->process), instance, surface);
            kernel_object_put(instance->objects, surface);
            if (!surface_port) {
                kernel_instance_reap_backings(instance);
                status = DARWIN_IO_RETURN_NO_RESOURCES;
            }
            body.scalars_and_ool_size[0] = surface_port;
        }
        break;
    }
    }
    if (status) return darwin_iokit_reply(memory, address, capacity, header, status, NULL, 0);
    int result = darwin_iokit_reply(memory, address, capacity, header, 0, &body, body_size);
    if (!result && request.selector == DARWIN_FRAMEBUFFER_SWAP_BEGIN)
        port->framebuffer_pending_swap = (uint32_t)body.scalars_and_ool_size[0];
    if (result && surface_port) {
        const uint64_t drop[6] = {DARWIN_TASK_SELF, surface_port, 0, UINT32_MAX};
        darwin_port_mod_refs(kernel_darwin_state(task->process), darwin, drop);
    }
    return result;
}

static int darwin_hid_client_rpc(KernelTask *task, DarwinPort *port, uint64_t address, uint32_t capacity,
                                 DarwinMachHeader header, uint32_t id, const uint8_t *args, size_t size) {
    const GuestMemory *memory = task->process->memory;
    if (id == DARWIN_IO_SERVICE_CLOSE && !size) {
        int result = darwin_iokit_reply(memory, address, capacity, header, 0, NULL, 0);
        if (!result) port->iokit_object = IO_CLOSED_CLIENT;
        return result;
    }
    if (id != DARWIN_IO_CONNECT_METHOD)
        return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_UNSUPPORTED, NULL, 0);
    DarwinIOMethod request;
    if (!darwin_iokit_method(args, size, &request))
        return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_BAD_ARGUMENT, NULL, 0);
    if (request.selector == 13 || request.selector == 14) { // CLIPBOARD_GET (13) / CLIPBOARD_SET (14)
        Instance *instance = task->process->instance;
        if (!instance || !kernel_darwin_shared(instance) || !instance->processes)
            return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_NO_DEVICE, NULL, 0);
        KernelDarwinClipboard *cb = &kernel_darwin_shared(instance)->clipboard;
        if (request.selector == 13) {
            if (request.scalar_count != 1 || request.input_size || request.output_scalars != 2 ||
                request.output_size > DARWIN_IO_INBAND_MAX)
                return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_BAD_ARGUMENT, NULL, 0);
            uint64_t prev = 0;
            memcpy(&prev, request.scalars, sizeof(prev));
            uint8_t out_body[4 + DARWIN_IO_INBAND_MAX + 4 + 16 + 8];
            uint32_t out_len = 0;
            uint64_t out_scalars[2] = {0, 0};
            uint32_t status = 0;
            kernel_ptable_lock_word(instance->processes, &cb->lock);
            uint64_t serial = atomic_load(&cb->serial);
            if (!serial || serial == prev) {
                status = DARWIN_IO_RETURN_NOT_FOUND;
            } else {
                out_len = cb->length;
                if (out_len > KERNEL_DARWIN_CLIPBOARD_MAX) out_len = KERNEL_DARWIN_CLIPBOARD_MAX;
                if (out_len > request.output_size) out_len = request.output_size;
                memcpy(out_body, &out_len, 4);
                if (out_len) memcpy(out_body + 4, cb->text, out_len);
                out_scalars[0] = serial;
                out_scalars[1] = cb->origin;
            }
            kernel_ptable_unlock_word(&cb->lock);
            if (status) return darwin_iokit_reply(memory, address, capacity, header, status, NULL, 0);
            size_t off = 4 + ((out_len + 3u) & ~3u);
            if (off > 4 + out_len) memset(out_body + 4 + out_len, 0, off - (4 + out_len));
            uint32_t sc = 2;
            memcpy(out_body + off, &sc, 4);
            memcpy(out_body + off + 4, out_scalars, 16);
            memset(out_body + off + 20, 0, 8);
            return darwin_iokit_reply(memory, address, capacity, header, 0, out_body, off + 28);
        }
        // CLIPBOARD_SET (14)
        if (request.scalar_count || request.input_size > KERNEL_DARWIN_CLIPBOARD_MAX ||
            request.output_size || request.output_scalars > 1)
            return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_BAD_ARGUMENT, NULL, 0);
        kernel_ptable_lock_word(instance->processes, &cb->lock);
        if (request.input_size) memcpy(cb->text, request.input, request.input_size);
        cb->length = request.input_size;
        cb->origin = 2; // guest
        uint64_t serial = atomic_load(&cb->serial) + 1;
        atomic_store(&cb->serial, serial);
        kernel_ptable_unlock_word(&cb->lock);
        struct { uint32_t size, sc; uint64_t val, ool; } body = {.sc = request.output_scalars, .val = serial};
        size_t bsz = request.output_scalars ? sizeof(body) : 16;
        return darwin_iokit_reply(memory, address, capacity, header, 0, &body, bsz);
    }
    if (request.input_size || request.output_scalars)
        return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_BAD_ARGUMENT, NULL, 0);
    int is_kbd = (port->iokit_object == IO_HID_KBD_CLIENT || port->iokit_object == IO_HID_KBD_OPEN_CLIENT);
    if (request.selector == DARWIN_HID_OPEN || request.selector == DARWIN_HID_CLOSE) {
        int opening = request.selector == DARWIN_HID_OPEN;
        uint64_t options = 0;
        if (opening && request.scalar_count == 1) memcpy(&options, request.scalars, sizeof(options));
        if (request.scalar_count != (uint32_t)opening || request.output_size || options)
            return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_BAD_ARGUMENT, NULL, 0);
        const uint32_t empty_output[4] = {0};
        int result = darwin_iokit_reply(memory, address, capacity, header, 0, empty_output, sizeof(empty_output));
        if (!result) {
            if (is_kbd) port->iokit_object = opening ? IO_HID_KBD_OPEN_CLIENT : IO_HID_KBD_CLIENT;
            else port->iokit_object = opening ? IO_HID_OPEN_CLIENT : IO_HID_CLIENT;
        }
        return result;
    }
    if (request.selector == DARWIN_HID_COPY_POINTER_REPORTS && !is_kbd) {
        if (port->iokit_object != IO_HID_OPEN_CLIENT)
            return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_NOT_OPEN, NULL, 0);
        if (request.scalar_count != 1 || request.output_size < sizeof(DarwinHIDPointerBatch))
            return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_BAD_ARGUMENT, NULL, 0);
        Instance *instance = task->process->instance;
        KernelDarwinDevices *devices = kernel_darwin_devices(instance);
        if (!devices)
            return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_NO_DEVICE, NULL, 0);
        uint64_t cursor;
        memcpy(&cursor, request.scalars, sizeof(cursor));
        uint64_t end = atomic_load(&devices->pointer_sequence);
        DarwinHIDPointerBatch batch = {0};
        // A new or lagging reader starts at the current state. Reserve one
        // slot for the producer, which writes before publishing its sequence.
        if (cursor > end || end - cursor >= KERNEL_DARWIN_POINTER_HISTORY) cursor = end - 1;
        uint64_t count = end - cursor;
        size_t limit = sizeof(batch.reports) / sizeof(batch.reports[0]);
        batch.count = count < limit ? count : limit;
        batch.sequence = cursor + batch.count;
        for (size_t i = 0; i < batch.count; ++i)
            batch.reports[i] = atomic_load(&devices->pointer_reports[(cursor + 1 + i) % KERNEL_DARWIN_POINTER_HISTORY]);
        if (atomic_load(&devices->pointer_sequence) - cursor >= KERNEL_DARWIN_POINTER_HISTORY)
            return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_BUSY, NULL, 0);
        struct {
            uint32_t size;
            uint8_t data[sizeof(batch)];
            uint32_t scalar_count, ool_size[2];
        } body = {.size = sizeof(batch)};
        memcpy(body.data, &batch, sizeof(batch));
        return darwin_iokit_reply(memory, address, capacity, header, 0, &body, sizeof(body));
    }
    if (request.selector != DARWIN_HID_GET_REPORT)
        return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_UNSUPPORTED, NULL, 0);
    uint32_t report_size = is_kbd ? 8u : 5u;
    uint64_t input[3];
    if (request.scalar_count != 3 || request.output_size < report_size)
        return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_BAD_ARGUMENT, NULL, 0);
    memcpy(input, request.scalars, sizeof(input));
    if (input[0] || input[1]) // Input report, default report ID.
        return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_UNSUPPORTED, NULL, 0);
    if (is_kbd ? (port->iokit_object != IO_HID_KBD_OPEN_CLIENT) : (port->iokit_object != IO_HID_OPEN_CLIENT))
        return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_NOT_OPEN, NULL, 0);
    Instance *instance = task->process->instance;
    if (is_kbd) {
        if (!instance || !kernel_darwin_shared(instance))
            return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_NO_DEVICE, NULL, 0);
        uint64_t report = atomic_load(&kernel_darwin_shared(instance)->keyboard);
        struct {
            uint32_t size;
            uint8_t report[8];
            uint32_t scalar_count, ool_size[2];
        } body = {.size = 8};
        memcpy(body.report, &report, 8);
        return darwin_iokit_reply(memory, address, capacity, header, 0, &body, sizeof(body));
    }
    if (!instance || !kernel_darwin_shared(instance))
        return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_NO_DEVICE, NULL, 0);
    uint64_t pointer = atomic_load(&kernel_darwin_shared(instance)->pointer);
    uint32_t out_len = request.output_size >= 7u ? 7u : 5u;
    const struct {
        uint32_t size;
        uint8_t report[8]; // MIG pads the inline report to four bytes.
        uint32_t scalar_count, ool_size[2];
    } body = {.size = out_len, .report = {
        (uint8_t)(pointer >> 32), (uint8_t)pointer, (uint8_t)(pointer >> 8),
        (uint8_t)(pointer >> 16), (uint8_t)(pointer >> 24),
        (uint8_t)(pointer >> 40), (uint8_t)(pointer >> 48), 0,
    }};
    return darwin_iokit_reply(memory, address, capacity, header, 0, &body, sizeof(body));
}

#pragma pack(push, 4)
typedef struct {
    DarwinMachHeader header;
    uint32_t descriptors;
    DarwinMachOolDescriptor properties;
    uint8_t ndr[8];
    uint64_t buffer_size;
    uint32_t ool_size;
    uint32_t trailer_type, trailer_size;
} DarwinIOPropertyReply;

static int darwin_iokit_method_struct_reply(const GuestMemory *memory, uint64_t address, uint32_t capacity,
                                          DarwinMachHeader header, const uint8_t *out_struct, size_t out_struct_size,
                                          const uint64_t *out_scalars, uint32_t out_scalar_count, uint64_t ool_written) {
    uint8_t body[1280] = {0};
    if (out_struct_size > 1024 || out_scalar_count > 16) return DARWIN_IO_RETURN_BAD_ARGUMENT;
    uint32_t sz = (uint32_t)out_struct_size;
    memcpy(body, &sz, 4);
    if (sz) memcpy(body + 4, out_struct, sz);
    size_t off = 4 + ((sz + 3u) & ~3u);
    memcpy(body + off, &out_scalar_count, 4);
    off += 4;
    if (out_scalar_count) {
        memcpy(body + off, out_scalars, out_scalar_count * sizeof(uint64_t));
        off += out_scalar_count * sizeof(uint64_t);
    }
    memcpy(body + off, &ool_written, sizeof(ool_written));
    off += sizeof(ool_written);
    return darwin_iokit_reply(memory, address, capacity, header, 0, body, off);
}
#pragma pack(pop)

_Static_assert(sizeof(DarwinIOPropertyReply) == 72, "Darwin IOKit property reply");

static int darwin_watchdog_client_rpc(KernelTask *task, DarwinPort *port, uint64_t address, uint32_t capacity,
                                      DarwinMachHeader header, uint32_t id, const uint8_t *args, size_t size) {
    const GuestMemory *memory = task->process->memory;
    if (id == DARWIN_IO_SERVICE_CLOSE && !size) {
        int result = darwin_iokit_reply(memory, address, capacity, header, 0, NULL, 0);
        if (!result) port->iokit_object = IO_CLOSED_CLIENT;
        return result;
    }
    if (id != DARWIN_IO_CONNECT_METHOD)
        return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_UNSUPPORTED, NULL, 0);
    DarwinIOMethod request;
    if (!darwin_iokit_method(args, size, &request) || request.output_scalars > 16 || request.output_size > 1024)
        return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_BAD_ARGUMENT, NULL, 0);
    uint8_t out_struct[1024] = {0};
    size_t out_struct_size = 0;
    uint64_t out_scalars[16] = {0};
    uint32_t out_scalar_count = 0;
    uint32_t status = darwin_device_watchdog_call_method(&request, out_struct, sizeof(out_struct), &out_struct_size,
                                                         out_scalars, &out_scalar_count);
    if (status) return darwin_iokit_reply(memory, address, capacity, header, status, NULL, 0);
    return darwin_iokit_method_struct_reply(memory, address, capacity, header,
                                            out_struct, out_struct_size, out_scalars, out_scalar_count, 0);
}

static int darwin_boot_policy_client_rpc(KernelTask *task, DarwinPort *port, uint64_t address, uint32_t capacity,
                                        DarwinMachHeader header, uint32_t id, const uint8_t *args, size_t size) {
    const GuestMemory *memory = task->process->memory;
    if (id == DARWIN_IO_SERVICE_CLOSE && !size) {
        int result = darwin_iokit_reply(memory, address, capacity, header, 0, NULL, 0);
        if (!result) port->iokit_object = IO_CLOSED_CLIENT;
        return result;
    }
    if (id != DARWIN_IO_CONNECT_METHOD)
        return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_UNSUPPORTED, NULL, 0);
    DarwinIOMethod request;
    uint64_t output_address = 0, output_capacity = 0;
    if (!darwin_iokit_method_output(args, size, &request, &output_address, &output_capacity) ||
        request.output_scalars > 16 || request.output_size > 1024 ||
        output_capacity > 65536 || (output_capacity && output_address > UINT64_MAX - output_capacity))
        return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_BAD_ARGUMENT, NULL, 0);
    uint8_t out_struct[1024] = {0};
    size_t out_struct_size = 0;
    uint32_t status = darwin_device_boot_policy_call_method(&request, (size_t)output_capacity,
                                                           out_struct, sizeof(out_struct), &out_struct_size);
    if (status) return darwin_iokit_reply(memory, address, capacity, header, status, NULL, 0);
    uint64_t ool_written = 0;
    if (output_capacity) {
        if (out_struct_size > output_capacity ||
            (out_struct_size && guest_copy_out(memory, output_address, out_struct, out_struct_size)))
            return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_BAD_ARGUMENT, NULL, 0);
        ool_written = out_struct_size;
        out_struct_size = 0;
    }
    return darwin_iokit_method_struct_reply(memory, address, capacity, header,
                                            out_struct, out_struct_size, NULL, 0, ool_written);
}

static int darwin_endpoint_security_client_rpc(KernelTask *task, DarwinPort *port, uint64_t address,
                                               uint32_t capacity, DarwinMachHeader header, uint32_t id,
                                               const uint8_t *args, size_t size) {
    const GuestMemory *memory = task->process->memory;
    if (id == DARWIN_IO_SERVICE_CLOSE && !size) {
        int result = darwin_iokit_reply(memory, address, capacity, header, 0, NULL, 0);
        if (!result) port->iokit_object = IO_CLOSED_CLIENT;
        return result;
    }
    if (id != DARWIN_IO_CONNECT_METHOD)
        return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_UNSUPPORTED, NULL, 0);
    DarwinIOMethod request;
    uint64_t output_address = 0, output_capacity = 0;
    if (!darwin_iokit_method_output(args, size, &request, &output_address, &output_capacity) ||
        request.output_scalars > 16 || request.output_size > 1024 ||
        output_capacity > 65536 || (output_capacity && output_address > UINT64_MAX - output_capacity))
        return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_BAD_ARGUMENT, NULL, 0);
    uint64_t out_scalars[16] = {0};
    uint8_t out_struct[1024] = {0};
    size_t out_struct_size = request.output_size;
    uint64_t ool_written = 0;
    if (output_capacity) {
        size_t chunk = output_capacity > sizeof(out_struct) ? sizeof(out_struct) : (size_t)output_capacity;
        for (uint64_t off = 0; off < output_capacity; off += chunk) {
            size_t n = output_capacity - off < chunk ? (size_t)(output_capacity - off) : chunk;
            if (guest_copy_out(memory, output_address + off, out_struct, n))
                return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_BAD_ARGUMENT, NULL, 0);
        }
        ool_written = output_capacity;
        out_struct_size = 0;
    }
    return darwin_iokit_method_struct_reply(memory, address, capacity, header,
                                            out_struct, out_struct_size, out_scalars, request.output_scalars,
                                            ool_written);
}

static int darwin_smc_client_rpc(KernelTask *task, DarwinPort *port, uint64_t address, uint32_t capacity,
                                 DarwinMachHeader header, uint32_t id, const uint8_t *args, size_t size) {
    const GuestMemory *memory = task->process->memory;
    if (id == DARWIN_IO_SERVICE_CLOSE && !size) {
        int result = darwin_iokit_reply(memory, address, capacity, header, 0, NULL, 0);
        if (!result) port->iokit_object = IO_CLOSED_CLIENT;
        return result;
    }
    if (id != DARWIN_IO_CONNECT_METHOD)
        return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_UNSUPPORTED, NULL, 0);
    DarwinIOMethod request;
    if (!darwin_iokit_method(args, size, &request) || request.output_scalars > 16 || request.output_size > 1024)
        return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_BAD_ARGUMENT, NULL, 0);
    uint8_t out_struct[1024] = {0};
    size_t out_struct_size = 0;
    uint64_t out_scalars[16] = {0};
    uint32_t out_scalar_count = 0;
    KernelDarwinDevices *dev = kernel_darwin_devices(task->process->instance);
    uint32_t status = darwin_device_smc_call_method(dev, &request, out_struct, sizeof(out_struct), &out_struct_size,
                                                    out_scalars, &out_scalar_count);
    if (status) return darwin_iokit_reply(memory, address, capacity, header, status, NULL, 0);
    uint8_t body[1280] = {0};
    uint32_t sz = (uint32_t)out_struct_size;
    memcpy(body, &sz, 4);
    if (sz) memcpy(body + 4, out_struct, sz);
    size_t off = 4 + ((sz + 3u) & ~3u);
    memcpy(body + off, &out_scalar_count, 4);
    off += 4;
    if (out_scalar_count) {
        memcpy(body + off, out_scalars, (size_t)out_scalar_count * sizeof(uint64_t));
        off += (size_t)out_scalar_count * sizeof(uint64_t);
    }
    off += 8;
    return darwin_iokit_reply(memory, address, capacity, header, 0, body, off);
}

static int darwin_backlight_client_rpc(KernelTask *task, DarwinPort *port, uint64_t address, uint32_t capacity,
                                       DarwinMachHeader header, uint32_t id, const uint8_t *args, size_t size) {
    const GuestMemory *memory = task->process->memory;
    if (id == DARWIN_IO_SERVICE_CLOSE && !size) {
        int result = darwin_iokit_reply(memory, address, capacity, header, 0, NULL, 0);
        if (!result) port->iokit_object = IO_CLOSED_CLIENT;
        return result;
    }
    if (id != DARWIN_IO_CONNECT_METHOD)
        return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_UNSUPPORTED, NULL, 0);
    DarwinIOMethod request;
    if (!darwin_iokit_method(args, size, &request) || request.output_scalars > 16 || request.output_size > 1024)
        return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_BAD_ARGUMENT, NULL, 0);
    uint8_t out_struct[1024] = {0};
    size_t out_struct_size = 0;
    uint64_t out_scalars[16] = {0};
    uint32_t out_scalar_count = 0;
    KernelDarwinDevices *dev = kernel_darwin_devices(task->process->instance);
    uint32_t status = darwin_device_backlight_call_method(dev, &request, out_struct, sizeof(out_struct),
                                                          &out_struct_size, out_scalars, &out_scalar_count);
    if (status) return darwin_iokit_reply(memory, address, capacity, header, status, NULL, 0);
    uint8_t body[1280] = {0};
    uint32_t sz = (uint32_t)out_struct_size;
    memcpy(body, &sz, 4);
    if (sz) memcpy(body + 4, out_struct, sz);
    size_t off = 4 + ((sz + 3u) & ~3u);
    memcpy(body + off, &out_scalar_count, 4);
    off += 4;
    if (out_scalar_count) {
        memcpy(body + off, out_scalars, (size_t)out_scalar_count * sizeof(uint64_t));
        off += (size_t)out_scalar_count * sizeof(uint64_t);
    }
    off += 8;
    return darwin_iokit_reply(memory, address, capacity, header, 0, body, off);
}

static int darwin_virtio_sound_client_rpc(KernelTask *task, DarwinPort *port, uint64_t address, uint32_t capacity,
                                          DarwinMachHeader header, uint32_t id, const uint8_t *args, size_t size) {
    const GuestMemory *memory = task->process->memory;
    if (id == DARWIN_IO_SERVICE_CLOSE && !size) {
        int result = darwin_iokit_reply(memory, address, capacity, header, 0, NULL, 0);
        if (!result) port->iokit_object = IO_CLOSED_CLIENT;
        return result;
    }
    if (id != DARWIN_IO_CONNECT_METHOD)
        return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_UNSUPPORTED, NULL, 0);
    DarwinIOMethod request;
    if (!darwin_iokit_method(args, size, &request) || request.output_scalars > 16 || request.output_size > 1024)
        return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_BAD_ARGUMENT, NULL, 0);
    KernelDarwinDevices *dev = kernel_darwin_devices(task->process->instance);
    const HostAudio *audio = task->process->instance ? kernel_audio_host(task->process->instance->audio) : NULL;
    uint8_t out_struct[1024] = {0};
    size_t out_struct_size = 0;
    uint64_t out_scalars[16] = {0};
    uint32_t out_scalar_count = 0;
    uint32_t status = darwin_device_virtio_sound_call_method(dev, audio, &request, out_struct, sizeof(out_struct),
                                                             &out_struct_size, out_scalars, &out_scalar_count);
    if (status) return darwin_iokit_reply(memory, address, capacity, header, status, NULL, 0);
    uint8_t body[1280] = {0};
    uint32_t sz = (uint32_t)out_struct_size;
    memcpy(body, &sz, 4);
    if (sz) memcpy(body + 4, out_struct, sz);
    size_t off = 4 + ((sz + 3u) & ~3u);
    memcpy(body + off, &out_scalar_count, 4);
    off += 4;
    if (out_scalar_count) {
        memcpy(body + off, out_scalars, (size_t)out_scalar_count * sizeof(uint64_t));
        off += (size_t)out_scalar_count * sizeof(uint64_t);
    }
    off += 8;
    return darwin_iokit_reply(memory, address, capacity, header, 0, body, off);
}

static int darwin_iokit_property_rpc(KernelTask *task, uint64_t address, uint32_t capacity,
                                     DarwinMachHeader header, unsigned object, const uint8_t *args, size_t arg_size,
                                     int dictionary) {
    const GuestMemory *memory = task->process->memory;
    KernelProcessTable *table = kernel_cred_table(task->process);
    int32_t pid = task->process->pid;
    const KernelDarwinDevices *dev = kernel_darwin_devices(task->process->instance);
    DarwinIOProperty nvram_props[40];
    DarwinIOProperty dynamic_prop = {0};
    DarwinDevicePropertyTable ptable = darwin_iokit_entry_properties(object);
    const DarwinIOProperty *properties = ptable.properties;
    size_t count = ptable.count;
    if (dictionary && object == IO_NVRAM) {
        count = darwin_device_nvram_list(dev, nvram_props, sizeof(nvram_props) / sizeof(nvram_props[0]));
        properties = nvram_props;
    }
    uint32_t status = 0;
    struct { uint64_t address, size; } buffer;
    if (!dictionary) {
        const char *plane = darwin_iokit_read_string(&args, &arg_size, DARWIN_IO_NAME_MAX);
        const char *key = darwin_iokit_read_string(&args, &arg_size, DARWIN_IO_NAME_MAX);
        uint32_t options;
        if (!plane || !key || arg_size != sizeof(options) + sizeof(buffer)) {
            status = DARWIN_IO_RETURN_BAD_ARGUMENT;
        } else if (kernel_ptable_darwin_sandbox_iokit_property(table, pid, key)) {
            status = DARWIN_IO_RETURN_NOT_PERMITTED;
        } else {
            memcpy(&options, args, sizeof(options));
            args += sizeof(options);
            arg_size -= sizeof(options);
            properties = darwin_iokit_search_property(dev, object, key, darwin_iokit_plane(plane), options, &dynamic_prop);
            status = properties ? 0 : DARWIN_IO_RETURN_NOT_FOUND;
            count = 1;
        }
    }
    if (!status && arg_size != sizeof(buffer)) status = DARWIN_IO_RETURN_BAD_ARGUMENT;
    if (status) return darwin_iokit_reply(memory, address, capacity, header, status, NULL, 0);

    // The registry's property lists are fixed. A dictionary exposes only the permitted keys.
    DarwinIOProperty visible[dictionary && count ? count : 1];
    if (dictionary) {
        size_t allowed = 0;
        for (size_t i = 0; i < count; ++i)
            if (!kernel_ptable_darwin_sandbox_iokit_property(table, pid, properties[i].key)) {
                visible[allowed] = properties[i];
                darwin_iokit_resolve_property(dev, object, &visible[allowed]);
                ++allowed;
            }
        properties = visible;
        count = allowed;
    }
    uint8_t data[DARWIN_IO_INBAND_MAX];
    uint32_t size = (uint32_t)darwin_iokit_properties(data, sizeof(data), properties, count, dictionary);
    if (!size) return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_NO_MEMORY, NULL, 0);
    if (capacity < sizeof(DarwinIOPropertyReply)) return 0x10004004; // MACH_RCV_TOO_LARGE
    memcpy(&buffer, args, sizeof(buffer));
    DarwinIOPropertyReply reply = {
        .header = header, .descriptors = 1, .properties = {.type = 1}, .ndr = {[4] = 1}, .trailer_size = 8,
    };
    reply.header.bits |= 0x80000000u; // MACH_MSGH_BITS_COMPLEX
    reply.header.size = offsetof(DarwinIOPropertyReply, trailer_type);
    uint64_t mapping = 0;
    if (buffer.address && size <= buffer.size) {
        if (guest_copy_out(memory, buffer.address, data, size))
            return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_VM_ERROR, NULL, 0);
        reply.buffer_size = size;
    } else {
        GuestSyscall map = {.number = 222, .args = {0, size, 3, 2 | LINUX_MAP_ANONYMOUS, UINT64_MAX, 0}};
        int64_t base = kernel_darwin_linux_syscall(task, &map).value;
        if (base < 0)
            return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_NO_MEMORY, NULL, 0);
        mapping = (uint64_t)base;
        if (guest_copy_out(memory, mapping, data, size)) {
            darwin_mach_unmap(task, mapping, size);
            return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_VM_ERROR, NULL, 0);
        }
        reply.properties.address = mapping;
        reply.properties.deallocate = 1;
        reply.properties.size = reply.ool_size = size;
    }
    if (!guest_copy_out(memory, address, &reply, sizeof(reply))) return DARWIN_KERN_SUCCESS;
    if (mapping) darwin_mach_unmap(task, mapping, size);
    return DARWIN_KERN_INVALID_ADDRESS;
}

static uint64_t darwin_iokit_select(KernelTask *task, const DarwinIOSelector *match) {
    uint64_t matches = 0;
    if (match->unmatched) return 0;
    const KernelDarwinDevices *devices = kernel_darwin_devices(task->process->instance);
    if (*match->property_exists && kernel_ptable_darwin_sandbox_iokit_property(
            kernel_cred_table(task->process), task->process->pid, match->property_exists)) return 0;
    for (uint32_t p = 0; p < match->prop_count; ++p)
        if (kernel_ptable_darwin_sandbox_iokit_property(kernel_cred_table(task->process),
                                                        task->process->pid, match->props[p].key)) return 0;
    for (unsigned object = IO_PLATFORM; object < IO_REGISTRY_END; ++object) {
        const DarwinRegistryEntry *entry = &darwin_io_registry[object];
        if (match->entry_id && ((UINT64_C(1) << 32) | (uint64_t)object) != match->entry_id) continue;
        if (*match->provider_class && !darwin_iokit_conforms(object, match->provider_class)) continue;
        if (*match->name && strcmp(match->name, entry->name)) continue;
        DarwinIOProperty dynamic_prop = {0};
        if (*match->property_exists && !darwin_iokit_find_property(devices, object, match->property_exists, &dynamic_prop))
            continue;
        if (*match->resource && (object != IO_RESOURCES || !darwin_iokit_find_property(NULL, object, match->resource, &dynamic_prop))) continue;
        int props_ok = 1;
        for (uint32_t p = 0; p < match->prop_count; ++p) {
            // Only platform identity is immutable per instance. Other selectors
            // continue to match the device defaults, not unsynchronized mutable state.
            const DarwinIOProperty *prop = darwin_iokit_find_property(object == IO_PLATFORM ? devices : NULL,
                                                                       object, match->props[p].key, &dynamic_prop);
            if (!prop) { props_ok = 0; break; }
            if (match->props[p].type == DARWIN_IO_PROPERTY_BOOL) {
                if ((prop->type != DARWIN_IO_PROPERTY_BOOL && prop->type != DARWIN_IO_PROPERTY_NUMBER) || !prop->value ||
                    ((*(const uint64_t *)prop->value != 0) != (match->props[p].number != 0))) { props_ok = 0; break; }
            } else if (match->props[p].type == DARWIN_IO_PROPERTY_NUMBER) {
                if (prop->type != DARWIN_IO_PROPERTY_NUMBER || !prop->value ||
                    *(const uint64_t *)prop->value != match->props[p].number) { props_ok = 0; break; }
            } else if (match->props[p].type == DARWIN_IO_PROPERTY_STRING) {
                size_t slen = strlen(match->props[p].string);
                int bsd_data_alias = (object == IO_MEDIA && !strcmp(match->props[p].key, "BSD Name") &&
                                      !strcmp(match->props[p].string, "disk1s2"));
                if (!bsd_data_alias &&
                    (prop->type != DARWIN_IO_PROPERTY_STRING || !prop->value ||
                     prop->size != slen || memcmp(prop->value, match->props[p].string, slen))) { props_ok = 0; break; }
            } else {
                props_ok = 0;
                break;
            }
        }
        if (!props_ok) continue;
        matches |= IO_ENTRY_BIT(object);
    }
    return matches;
}

// IOParentMatch is a strict ancestor test in the service plane. A provider
// may be several levels up, and a service can have more than one parent.
static int darwin_iokit_has_parent(unsigned object, uint64_t providers) {
    uint64_t seen = IO_ENTRY_BIT(object);
    uint64_t pending = darwin_io_registry[object].planes[IO_SERVICE_PLANE].parents;
    while (pending & ~seen) {
        unsigned parent = darwin_iokit_first_entry(pending & ~seen);
        if (!parent) break;
        if (providers & IO_ENTRY_BIT(parent)) return 1;
        seen |= IO_ENTRY_BIT(parent);
        pending |= darwin_io_registry[parent].planes[IO_SERVICE_PLANE].parents;
    }
    return 0;
}

// A class lookup with no matching instance can be an optional capability
// probe. Record it separately from failures to decode the match dictionary.
static void darwin_iokit_record_miss(DarwinAbiState *state, const char *provider) {
    if (!*provider) return;
    for (unsigned i = 0; i < DARWIN_IO_MISSES; ++i) {
        DarwinIOMiss *miss = &state->io_misses[i];
        if (!strcmp(miss->provider, provider)) {
            ++miss->count;
            return;
        }
    }
    size_t n = 0;
    for (; provider[n]; ++n) {
        unsigned char c = provider[n];
        if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
              (c >= '0' && c <= '9') || c == '_')) return;
    }
    DarwinIOMiss *miss = &state->io_misses[state->io_miss_next++ % DARWIN_IO_MISSES];
    memcpy(miss->provider, provider, n + 1);
    miss->count = 1;
}

static int darwin_iokit_matching_entries(KernelTask *task, const uint8_t *bytes, uint32_t length,
                                         int flat_properties, uint64_t *matches) {
    DarwinIOMatch match;
    if (!darwin_iokit_match(bytes, length, &match, flat_properties)) return 0;
    *matches = darwin_iokit_select(task, &match.service);
    if (*matches && match.parent.present) {
        uint64_t providers = darwin_iokit_select(task, &match.parent);
        for (unsigned object = IO_PLATFORM; object < IO_REGISTRY_END; ++object) {
            if ((*matches & IO_ENTRY_BIT(object)) && !darwin_iokit_has_parent(object, providers))
                *matches &= ~IO_ENTRY_BIT(object);
        }
    }
    if (!*matches && !flat_properties)
        darwin_iokit_record_miss(kernel_darwin_state(task->process), match.service.provider_class);
    return 1;
}

static int darwin_iokit_matching_notification(KernelTask *task, uint64_t address, uint32_t capacity,
                                            DarwinMachHeader header, const uint8_t *args, size_t size) {
    typedef struct {
        DarwinMachHeader header;
        uint32_t descriptors;
        DarwinMachPortDescriptor wake;
        uint8_t ndr[8];
    } NotificationRequest;
    _Static_assert(sizeof(NotificationRequest) == 48, "IOKit matching notification header");
    const GuestMemory *memory = task->process->memory;
    if (size < sizeof(NotificationRequest)) return DARWIN_KERN_INVALID_ARGUMENT;
    NotificationRequest request;
    memcpy(&request, args, sizeof(request));
    if (!(request.header.bits & 0x80000000u) || request.descriptors != 1 || request.wake.type ||
        request.wake.disposition != MACH_MAKE_SEND ||
        !kernel_darwin_receive_port(kernel_darwin_state(task->process), request.wake.name) ||
        memcmp(request.ndr, darwin_iokit_ndr, sizeof(request.ndr))) return DARWIN_KERN_INVALID_ARGUMENT;
    args += sizeof(request);
    size -= sizeof(request);
    const char *kind = darwin_iokit_read_string(&args, &size, DARWIN_IO_NAME_MAX);
    if (!kind || size < 8) return DARWIN_KERN_INVALID_ARGUMENT;
    uint32_t match_size, refs;
    memcpy(&match_size, args, sizeof(match_size));
    if (match_size > DARWIN_IO_INBAND_MAX) return DARWIN_KERN_INVALID_ARGUMENT;
    size_t padded = (match_size + 3u) & ~3u;
    if (padded > size - 8) return DARWIN_KERN_INVALID_ARGUMENT;
    memcpy(&refs, args + 4 + padded, sizeof(refs));
    if (refs > 8 || size - padded - 8 != refs * sizeof(uint64_t)) return DARWIN_KERN_INVALID_ARGUMENT;

    uint64_t matches = 0;
    const int is_terminate = !strcmp(kind, "IOServiceTerminate") || !strcmp(kind, "IOServiceWillTerminate");
    if ((!is_terminate && strcmp(kind, "IOServiceFirstMatch") && strcmp(kind, "IOServiceMatched") &&
         strcmp(kind, "IOServicePublish") && strcmp(kind, "IOServiceFirstPublish")) ||
        !darwin_iokit_matching_entries(task, args + 4, match_size, 0, &matches))
        return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_UNSUPPORTED, NULL, 0);
    if (is_terminate) matches = 0;
    // A fixed registry has only the initially matched services to drain.
    return darwin_iokit_port_reply(task, NULL, address, capacity, header, IO_ITERATOR, matches);
}

static int darwin_iokit_interest_notification(KernelTask *task, uint64_t address, uint32_t capacity,
                                              DarwinMachHeader header, const uint8_t *args, size_t size) {
    typedef struct {
        DarwinMachHeader header;
        uint32_t descriptors;
        DarwinMachPortDescriptor wake;
        uint8_t ndr[8];
    } NotificationRequest;
    _Static_assert(sizeof(NotificationRequest) == 48, "IOKit interest notification header");
    if (size < sizeof(NotificationRequest)) return DARWIN_KERN_INVALID_ARGUMENT;
    NotificationRequest request;
    memcpy(&request, args, sizeof(request));
    if (!(request.header.bits & 0x80000000u) || request.descriptors != 1 || request.wake.type ||
        request.wake.disposition != MACH_MAKE_SEND ||
        !kernel_darwin_receive_port(kernel_darwin_state(task->process), request.wake.name) ||
        memcmp(request.ndr, darwin_iokit_ndr, sizeof(request.ndr))) return DARWIN_KERN_INVALID_ARGUMENT;
    args += sizeof(request);
    size -= sizeof(request);
    const char *interest = darwin_iokit_read_string(&args, &size, DARWIN_IO_NAME_MAX);
    if (!interest || size < 4) return DARWIN_KERN_INVALID_ARGUMENT;
    uint32_t refs;
    memcpy(&refs, args, sizeof(refs));
    if (refs > 8 || size - 4 != refs * sizeof(uint64_t)) return DARWIN_KERN_INVALID_ARGUMENT;
    // VMIA does not synthesize sleep/wake power transitions; return a valid notifier object.
    return darwin_iokit_port_reply(task, NULL, address, capacity, header, IO_ITERATOR, 0);
}

static void darwin_hid_queue_push(KernelTask *task, const DarwinHost *darwin, int idx,
                                  const void *data, uint32_t len) {
    DarwinAbiState *state = kernel_darwin_state(task->process);
    const GuestMemory *memory = task->process->memory;
    uint64_t base = state->hid_queues[idx].queue_addr;
    uint32_t qsize = state->hid_queues[idx].queue_size;
    if (!base || !qsize || !len) return;
    uint32_t head = 0, tail = 0;
    if (guest_copy_in(memory, base + 4, &head, 4) || guest_copy_in(memory, base + 8, &tail, 4)) return;
    if (head >= qsize || tail >= qsize) return;
    uint32_t entry_size = 4u + ((len + 3u) & ~3u);
    uint32_t write_off = tail;
    uint32_t new_tail = tail + entry_size;
    if (tail >= head) {
        if (qsize - tail < entry_size) {
            if (head <= entry_size) return; // queue full
            uint32_t zero = 0;
            (void)guest_copy_out(memory, base + 12 + tail, &zero, 4);
            write_off = 0;
            new_tail = entry_size;
        } else if (new_tail == qsize) {
            if (head == 0) return; // queue full
            new_tail = 0;
        }
    } else {
        if (head - tail <= entry_size) return; // queue full
    }
    if (guest_copy_out(memory, base + 12 + write_off, &len, 4) ||
        guest_copy_out(memory, base + 12 + write_off + 4, data, len) ||
        guest_copy_out(memory, base + 8, &new_tail, 4))
        return;
    uint32_t wake_name = state->hid_queues[idx].wake_port;
    if (!wake_name) return;
    DarwinPort *target = kernel_darwin_receive_port(state, wake_name);
    if (!target) return;
    DarwinMachPacket *packet = darwin_mach_packet_alloc(state, 0);
    if (!packet) return;
    packet->header = (DarwinMachHeader){
        .bits = MACH_COPY_SEND << 8,
        .size = sizeof(DarwinMachHeader),
        .local_port = target->name,
        .id = 0,
    };
    darwin_mach_enqueue(task, darwin, target, packet);
}

static void darwin_hid_emit_keyboard(KernelTask *task, const DarwinHost *darwin,
                                     uint64_t ts, uint16_t usage, uint32_t down) {
    uint8_t ev[60];
    memset(ev, 0, sizeof(ev));
    uint32_t opts = 1, count = 1, sz = 0x20, type = 3, press = down ? 1u : 0u;
    uint16_t page = 0x07;
    uint64_t sender = (UINT64_C(1) << 32) | (uint64_t)IO_KEYBOARD;
    memcpy(ev + 0x00, &ts, 8);
    memcpy(ev + 0x08, &sender, 8);
    memcpy(ev + 0x10, &opts, 4);
    memcpy(ev + 0x18, &count, 4);
    memcpy(ev + 0x1c, &sz, 4);
    memcpy(ev + 0x20, &type, 4);
    memcpy(ev + 0x24, &opts, 4);
    memcpy(ev + 0x2c, &page, 2);
    memcpy(ev + 0x2e, &usage, 2);
    memcpy(ev + 0x30, &down, 4);
    memcpy(ev + 0x38, &press, 4);
    darwin_hid_queue_push(task, darwin, 1, ev, sizeof(ev));
}

static void darwin_hid_emit_consumer_key(KernelTask *task, const DarwinHost *darwin,
                                         uint64_t ts, uint16_t page, uint16_t usage, uint32_t down) {
    DarwinAbiState *state = kernel_darwin_state(task->process);
    int idx = state->hid_queues[2].queue_addr ? 2 : 1;
    if (!state->hid_queues[idx].queue_addr) return;
    uint8_t ev[60];
    memset(ev, 0, sizeof(ev));
    uint32_t opts = 1, count = 1, sz = 0x20, type = 3, press = down ? 1u : 0u;
    uint64_t sender = (UINT64_C(1) << 32) | (uint64_t)(idx == 2 ? IO_MEDIA_KEYS : IO_KEYBOARD);
    memcpy(ev + 0x00, &ts, 8);
    memcpy(ev + 0x08, &sender, 8);
    memcpy(ev + 0x10, &opts, 4);
    memcpy(ev + 0x18, &count, 4);
    memcpy(ev + 0x1c, &sz, 4);
    memcpy(ev + 0x20, &type, 4);
    memcpy(ev + 0x24, &opts, 4);
    memcpy(ev + 0x2c, &page, 2);
    memcpy(ev + 0x2e, &usage, 2);
    memcpy(ev + 0x30, &down, 4);
    memcpy(ev + 0x38, &press, 4);
    darwin_hid_queue_push(task, darwin, idx, ev, sizeof(ev));
}

static void darwin_hid_emit_scroll_precise(KernelTask *task, const DarwinHost *darwin,
                                           uint64_t ts, int32_t sx, int32_t sy, uint32_t flags) {
    if (!kernel_darwin_state(task->process)->hid_queues[0].queue_addr) return;
    uint8_t ev[56];
    memset(ev, 0, sizeof(ev));
    uint32_t phase = flags & 0xffu;
    uint32_t momentum = (flags >> 8) & 0xffu;
    int is_pixel = (flags & (1u << 16)) != 0;
    uint32_t ev_opts = is_pixel ? 0x00010000u : 0x00000001u;
    uint32_t data_opts = (is_pixel ? 0x00010004u : 0x00000001u) | (phase << 24);
    if (momentum == 1u) data_opts |= 0x00020000u;      // momentum begin
    else if (momentum == 2u) data_opts |= 0x00040000u; // momentum continue
    else if (momentum == 3u) data_opts |= 0x00080000u; // momentum end
    uint32_t count = 1, sz = 0x1c, stype = 6;
    uint64_t sender = (UINT64_C(1) << 32) | (uint64_t)IO_POINTER;
    memcpy(ev + 0x00, &ts, 8);
    memcpy(ev + 0x08, &sender, 8);
    memcpy(ev + 0x10, &ev_opts, 4);
    memcpy(ev + 0x18, &count, 4);
    memcpy(ev + 0x1c, &sz, 4);
    memcpy(ev + 0x20, &stype, 4);
    memcpy(ev + 0x24, &data_opts, 4);
    memcpy(ev + 0x2c, &sx, 4);
    memcpy(ev + 0x30, &sy, 4);
    darwin_hid_queue_push(task, darwin, 0, ev, sizeof(ev));
}

static void darwin_hid_emit_scale(KernelTask *task, const DarwinHost *darwin,
                                  uint64_t ts, int32_t scale_x, uint32_t phase) {
    if (!kernel_darwin_state(task->process)->hid_queues[0].queue_addr) return;
    uint8_t ev[56];
    memset(ev, 0, sizeof(ev));
    uint32_t count = 1, sz = 0x1c, stype = 7, data_opts = (phase & 0xffu) << 24;
    uint64_t sender = (UINT64_C(1) << 32) | (uint64_t)IO_POINTER;
    memcpy(ev + 0x00, &ts, 8);
    memcpy(ev + 0x08, &sender, 8);
    memcpy(ev + 0x18, &count, 4);
    memcpy(ev + 0x1c, &sz, 4);
    memcpy(ev + 0x20, &stype, 4);
    memcpy(ev + 0x24, &data_opts, 4);
    memcpy(ev + 0x2c, &scale_x, 4);
    darwin_hid_queue_push(task, darwin, 0, ev, sizeof(ev));
}

static void darwin_hid_emit_rotation(KernelTask *task, const DarwinHost *darwin,
                                     uint64_t ts, int32_t rot_z, uint32_t phase) {
    if (!kernel_darwin_state(task->process)->hid_queues[0].queue_addr) return;
    uint8_t ev[56];
    memset(ev, 0, sizeof(ev));
    uint32_t count = 1, sz = 0x1c, stype = 5, data_opts = (phase & 0xffu) << 24;
    uint64_t sender = (UINT64_C(1) << 32) | (uint64_t)IO_POINTER;
    memcpy(ev + 0x00, &ts, 8);
    memcpy(ev + 0x08, &sender, 8);
    memcpy(ev + 0x18, &count, 4);
    memcpy(ev + 0x1c, &sz, 4);
    memcpy(ev + 0x20, &stype, 4);
    memcpy(ev + 0x24, &data_opts, 4);
    memcpy(ev + 0x34, &rot_z, 4);
    darwin_hid_queue_push(task, darwin, 0, ev, sizeof(ev));
}

static void darwin_hid_emit_swipe(KernelTask *task, const DarwinHost *darwin,
                                  uint64_t ts, uint32_t mask, int32_t progress, uint32_t flags) {
    if (!kernel_darwin_state(task->process)->hid_queues[0].queue_addr) return;
    uint8_t ev[68];
    memset(ev, 0, sizeof(ev));
    int is_dock = (flags & (1u << 16)) != 0;
    uint32_t count = 1, sz = 0x28, stype = is_dock ? 23u : 16u;
    uint32_t data_opts = (flags & 0xffu) << 24;
    uint32_t flavor = is_dock ? 0x00030000u : 0x00050000u;
    uint64_t sender = (UINT64_C(1) << 32) | (uint64_t)IO_POINTER;
    memcpy(ev + 0x00, &ts, 8);
    memcpy(ev + 0x08, &sender, 8);
    memcpy(ev + 0x18, &count, 4);
    memcpy(ev + 0x1c, &sz, 4);
    memcpy(ev + 0x20, &stype, 4);
    memcpy(ev + 0x24, &data_opts, 4);
    memcpy(ev + 0x38, &mask, 4);
    memcpy(ev + 0x3c, &flavor, 4);
    memcpy(ev + 0x40, &progress, 4);
    darwin_hid_queue_push(task, darwin, 0, ev, sizeof(ev));
}

static void darwin_hid_emit_zoom_toggle(KernelTask *task, const DarwinHost *darwin, uint64_t ts) {
    if (!kernel_darwin_state(task->process)->hid_queues[0].queue_addr) return;
    uint8_t ev[44];
    memset(ev, 0, sizeof(ev));
    uint32_t count = 1, sz = 0x10, stype = 22;
    uint64_t sender = (UINT64_C(1) << 32) | (uint64_t)IO_POINTER;
    memcpy(ev + 0x00, &ts, 8);
    memcpy(ev + 0x08, &sender, 8);
    memcpy(ev + 0x18, &count, 4);
    memcpy(ev + 0x1c, &sz, 4);
    memcpy(ev + 0x20, &stype, 4);
    darwin_hid_queue_push(task, darwin, 0, ev, sizeof(ev));
}

void darwin_hid_poll(KernelTask *task, const DarwinHost *darwin) {
    DarwinAbiState *state = kernel_darwin_state(task->process);
    Instance *instance = task->process->instance;
    if (!instance) return;
    uint64_t ts = darwin && darwin->absolute_ticks ? darwin->absolute_ticks() : (uint64_t)kernel_clock_monotonic_ns();
    if (state->hid_queues[0].queue_addr && kernel_darwin_shared(instance)) {
        uint64_t raw = atomic_load(&kernel_darwin_shared(instance)->pointer);
        if (!state->hid_queues[0].has_last) {
            state->hid_queues[0].last_raw = raw;
            state->hid_queues[0].has_last = 1;
        } else if (raw != state->hid_queues[0].last_raw) {
            uint64_t prev = state->hid_queues[0].last_raw;
            state->hid_queues[0].last_raw = raw;
            uint32_t x = (uint32_t)(raw & 0xffffu), y = (uint32_t)((raw >> 16) & 0xffffu);
            uint32_t px = (uint32_t)(prev & 0xffffu), py = (uint32_t)((prev >> 16) & 0xffffu);
            uint32_t btn = (uint32_t)((raw >> 32) & 7u), pbtn = (uint32_t)((prev >> 32) & 7u);
            int8_t dv = (int8_t)((uint8_t)(raw >> 40) - (uint8_t)(prev >> 40));
            int8_t dh = (int8_t)((uint8_t)(raw >> 48) - (uint8_t)(prev >> 48));
            int32_t dx = (int32_t)((((int64_t)x - (int64_t)px) * DARWIN_FRAMEBUFFER_WIDTH * 65536) /
                                   DARWIN_HID_POINTER_AXIS_MAX);
            int32_t dy = (int32_t)((((int64_t)y - (int64_t)py) * DARWIN_FRAMEBUFFER_HEIGHT * 65536) /
                                   DARWIN_HID_POINTER_AXIS_MAX);
            if (dx || dy || btn != pbtn) {
                uint8_t ev[108];
                memset(ev, 0, sizeof(ev));
                uint32_t opts = 1, bopts = 1, sz = 0x20, ptype = 17, btype = 2;
                int has_btn = (btn != 0 || pbtn != 0);
                uint32_t count = has_btn ? 2u : 1u;
                uint64_t sender = (UINT64_C(1) << 32) | (uint64_t)IO_POINTER;
                memcpy(ev + 0x00, &ts, 8);
                memcpy(ev + 0x08, &sender, 8);
                memcpy(ev + 0x10, &opts, 4);
                memcpy(ev + 0x18, &count, 4);
                memcpy(ev + 0x1c, &sz, 4);
                memcpy(ev + 0x20, &ptype, 4);
                memcpy(ev + 0x24, &opts, 4);
                memcpy(ev + 0x2c, &dx, 4);
                memcpy(ev + 0x30, &dy, 4);
                memcpy(ev + 0x38, &btn, 4);
                if (has_btn) {
                    uint32_t pressure = btn ? 0x00010000u : 0u;
                    uint32_t bstate = btn ? 1u : 0u;
                    memcpy(ev + 0x3c, &sz, 4);
                    memcpy(ev + 0x40, &btype, 4);
                    memcpy(ev + 0x44, &bopts, 4);
                    ev[0x48] = 1; // depth = 1
                    memcpy(ev + 0x4c, &btn, 4);
                    memcpy(ev + 0x50, &pressure, 4);
                    ev[0x54] = ((btn | pbtn) & 2u) ? 2 : 1;
                    ev[0x55] = btn ? 1 : 0;
                    memcpy(ev + 0x58, &bstate, 4);
                    darwin_hid_queue_push(task, darwin, 0, ev, 108);
                } else {
                    darwin_hid_queue_push(task, darwin, 0, ev, 76);
                }
            }
            if (dv || dh) {
                uint8_t ev[56];
                memset(ev, 0, sizeof(ev));
                uint32_t opts = 1, count = 1, sz = 0x1c, stype = 6;
                int32_t sx = (int32_t)dh * 65536, sy = (int32_t)dv * 65536;
                uint64_t sender = (UINT64_C(1) << 32) | (uint64_t)IO_POINTER;
                memcpy(ev + 0x00, &ts, 8);
                memcpy(ev + 0x08, &sender, 8);
                memcpy(ev + 0x10, &opts, 4);
                memcpy(ev + 0x18, &count, 4);
                memcpy(ev + 0x1c, &sz, 4);
                memcpy(ev + 0x20, &stype, 4);
                memcpy(ev + 0x24, &opts, 4);
                memcpy(ev + 0x2c, &sx, 4);
                memcpy(ev + 0x30, &sy, 4);
                darwin_hid_queue_push(task, darwin, 0, ev, sizeof(ev));
            }
        }
    }
    if (state->hid_queues[1].queue_addr && kernel_darwin_shared(instance)) {
        uint64_t raw = atomic_load(&kernel_darwin_shared(instance)->keyboard);
        if (raw != state->hid_queues[1].last_raw) {
            uint8_t prev[8], cur[8];
            memcpy(prev, &state->hid_queues[1].last_raw, 8);
            memcpy(cur, &raw, 8);
            state->hid_queues[1].last_raw = raw;
            uint8_t mod_diff = prev[0] ^ cur[0];
            for (unsigned b = 0; b < 8; ++b) {
                if (mod_diff & (1u << b))
                    darwin_hid_emit_keyboard(task, darwin, ts, (uint16_t)(0xe0u + b), (cur[0] >> b) & 1u);
            }
            for (int i = 2; i < 8; ++i) {
                if (!prev[i]) continue;
                int still = 0;
                for (int j = 2; j < 8; ++j) if (cur[j] == prev[i]) { still = 1; break; }
                if (!still) darwin_hid_emit_keyboard(task, darwin, ts, prev[i], 0);
            }
            for (int i = 2; i < 8; ++i) {
                if (!cur[i]) continue;
                int was = 0;
                for (int j = 2; j < 8; ++j) if (prev[j] == cur[i]) { was = 1; break; }
                if (!was) darwin_hid_emit_keyboard(task, darwin, ts, cur[i], 1);
            }
        }
    }
    KernelDarwinDevices *devices = kernel_darwin_devices(instance);
    if (devices && (state->hid_queues[0].queue_addr || state->hid_queues[1].queue_addr || state->hid_queues[2].queue_addr)) {
        uint64_t seq = atomic_load_explicit(&devices->hid_event_seq, memory_order_acquire);
        if (!state->hid_event_cursor_init) {
            state->hid_event_cursor = seq;
            state->hid_event_cursor_init = 1;
        } else if (seq > state->hid_event_cursor) {
            if (seq - state->hid_event_cursor > KERNEL_DARWIN_HID_RING_SIZE)
                state->hid_event_cursor = seq - KERNEL_DARWIN_HID_RING_SIZE;
            while (state->hid_event_cursor < seq) {
                uint64_t next = ++state->hid_event_cursor;
                KernelDarwinHidEvent ev = devices->hid_events[next % KERNEL_DARWIN_HID_RING_SIZE];
                switch (ev.kind) {
                case KERNEL_DARWIN_HID_EV_SCROLL:
                    darwin_hid_emit_scroll_precise(task, darwin, ts, ev.x, ev.y, ev.flags);
                    break;
                case KERNEL_DARWIN_HID_EV_SCALE:
                    darwin_hid_emit_scale(task, darwin, ts, ev.x, ev.flags & 0xffu);
                    break;
                case KERNEL_DARWIN_HID_EV_ROTATION:
                    darwin_hid_emit_rotation(task, darwin, ts, ev.y, ev.flags & 0xffu);
                    break;
                case KERNEL_DARWIN_HID_EV_SWIPE:
                    darwin_hid_emit_swipe(task, darwin, ts, (uint32_t)ev.z, ev.x, ev.flags);
                    break;
                case KERNEL_DARWIN_HID_EV_ZOOM_TOGGLE:
                    darwin_hid_emit_zoom_toggle(task, darwin, ts);
                    break;
                case KERNEL_DARWIN_HID_EV_CONSUMER_KEY:
                    darwin_hid_emit_consumer_key(task, darwin, ts, (uint16_t)ev.x, (uint16_t)ev.y, ev.flags ? 1u : 0u);
                    break;
                default:
                    break;
                }
            }
        }
    }
}

static int darwin_hid_system_client_rpc(KernelTask *task, DarwinPort *port, uint64_t address, uint32_t capacity,
                                        DarwinMachHeader header, uint32_t id, const uint8_t *args, size_t size) {
    const GuestMemory *memory = task->process->memory;
    if (id == DARWIN_IO_SERVICE_CLOSE && !size) {
        int result = darwin_iokit_reply(memory, address, capacity, header, 0, NULL, 0);
        if (!result) port->iokit_object = IO_CLOSED_CLIENT;
        return result;
    }
    if (id != DARWIN_IO_CONNECT_METHOD)
        return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_UNSUPPORTED, NULL, 0);
    DarwinIOMethod request;
    if (!darwin_iokit_method(args, size, &request))
        return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_BAD_ARGUMENT, NULL, 0);
    if ((port->iokit_object == IO_HID_EVENT_POINTER_CLIENT || port->iokit_object == IO_HID_EVENT_KBD_CLIENT ||
         port->iokit_object == IO_HID_EVENT_CONSUMER_CLIENT) &&
        request.output_size > 0)
        return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_UNSUPPORTED, NULL, 0);
    if (request.output_scalars > 16 || request.output_size > 4096)
        return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_BAD_ARGUMENT, NULL, 0);
    uint8_t body[4352] = {0};
    size_t offset = 0;
    uint32_t out_size = request.output_size;
    memcpy(body + offset, &out_size, 4);
    offset += 4;
    offset += (out_size + 3u) & ~3u;
    uint32_t out_scalars = request.output_scalars;
    memcpy(body + offset, &out_scalars, 4);
    offset += 4;
    offset += (size_t)out_scalars * sizeof(uint64_t);
    offset += 8; // ool_size[2] = 0
    return darwin_iokit_reply(memory, address, capacity, header, 0, body, offset);
}

typedef struct {
    KernelTask *task;
    const DarwinHost *darwin;
} DarwinGpuResolveCtx;

static void *darwin_gpu_resolve_guest(void *resolve_ctx, uint64_t guest_addr, size_t size) {
    const DarwinGpuResolveCtx *rctx = (const DarwinGpuResolveCtx *)resolve_ctx;
    const GuestMemory *memory = rctx && rctx->task ? rctx->task->process->memory : NULL;
    if (!memory || !guest_addr || !size) return NULL;
    // Verify the guest range is readable in the guest address space before exposing the host pointer.
    uint8_t first = 0, last = 0;
    if (guest_copy_in(memory, guest_addr, &first, 1) ||
        guest_copy_in(memory, guest_addr + size - 1, &last, 1))
        return NULL;
    return guest_memory_data(memory, guest_addr);
}

static int darwin_gpu_resolve_surface_fd(void *resolve_ctx, const VmiaGpuTextureDesc *desc,
                                         int *out_fd, uint64_t *out_offset, uint64_t *out_total_size) {
    const DarwinGpuResolveCtx *rctx = (const DarwinGpuResolveCtx *)resolve_ctx;
    if (!rctx || !rctx->task) return -1;
    KernelTask *task = rctx->task;
    uint64_t addr = desc->guest_pixels_addr;
    DarwinAbiState *state = kernel_darwin_state(task->process);
    int lock_abi = state->abi_lock_ready && !kernel_darwin_thread(task)->abi_lock_held;
    if (lock_abi) kernel_darwin_abi_lock(task->process);
    int surface_found = !kernel_darwin_surface_backing_fd(task, addr, out_fd, out_offset, out_total_size);
    if (lock_abi) kernel_darwin_abi_unlock(task->process);
    if (surface_found) return 0;

    // Simulator local IOSurfaces have no IOSurfaceRoot record. Accept only a
    // whole writable Mach memory entry mapped at this exact pixel address.
    const GuestMemory *memory = task->process->memory;
    Instance *instance = task->process->instance;
    size_t index;
    if (!desc->has_surface || !desc->bytes_per_row || !desc->pixels_size ||
        desc->height > desc->pixels_size / desc->bytes_per_row ||
        !instance || !instance->objects || !instance->fetch_handle || !mm_find_region(memory, addr, &index))
        return -1;
    const GuestRegion *region = guest_region_at(memory, index);
    const unsigned required = GUEST_READ | GUEST_WRITE | GUEST_SHARED;
    KernelObjectKey key;
    int64_t handle = -1;
    if (region->start.value != addr || region->offset || region->size != desc->pixels_size ||
        (region->permissions & required) != required ||
        kernel_object_key(instance->objects, region->object, &key) ||
        key.kind != KERNEL_OBJECT_BACKED_MEMORY || key.key[1] != desc->pixels_size ||
        instance->fetch_handle(instance, (int64_t)key.key[0], 0, &handle))
        return -1;
    *out_fd = (int)handle;
    *out_offset = 0;
    *out_total_size = desc->pixels_size;
    return 0;
}

static uint64_t darwin_gpu_map_shared_fd(void *resolve_ctx, int fd, uint64_t size) {
    const DarwinGpuResolveCtx *rctx = (const DarwinGpuResolveCtx *)resolve_ctx;
    if (!rctx || !rctx->darwin || !rctx->darwin->map_shared_object || fd < 0 || !size) return 0;
    const MmSource source = {.host_file = (int64_t)fd, .writable = 1};
    int64_t addr = rctx->darwin->map_shared_object(&source, 0, size, DARWIN_PROT_DEFAULT);
    return addr > 0 ? (uint64_t)addr : 0;
}

static void darwin_gpu_close_fd(void *resolve_ctx, int fd) {
    (void)resolve_ctx;
    if (fd >= 0) host_memory_close((int64_t)fd);
}

static uint64_t darwin_gpu_now_ns(void *resolve_ctx) {
    (void)resolve_ctx;
    return (uint64_t)kernel_clock_monotonic_ns();
}

static int darwin_gpu_client_rpc(KernelTask *task, const DarwinHost *darwin, DarwinPort *port, uint64_t address, uint32_t capacity,
                                 DarwinMachHeader header, uint32_t id, const uint8_t *args, size_t arg_size) {
    const GuestMemory *memory = task->process->memory;
    if (id == DARWIN_IO_SERVICE_CLOSE && !arg_size) {
        port->iokit_object = IO_CLOSED_CLIENT;
        return darwin_iokit_reply(memory, address, capacity, header, 0, NULL, 0);
    }
    if (id != DARWIN_IO_CONNECT_METHOD)
        return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_BAD_ARGUMENT, NULL, 0);
    DarwinIOMethod request;
    uint64_t output_address, output_capacity;
    if (!darwin_iokit_method_output(args, arg_size, &request, &output_address, &output_capacity) ||
        request.output_size > 1024 ||
        (output_capacity && ((request.selector != VMIA_GPU_OP_GET_LIBRARY_FUNCTIONS &&
                              request.selector != VMIA_GPU_OP_GET_FUNC_REFLECTION) ||
                             output_capacity > 65536 || output_address > UINT64_MAX - output_capacity)))
        return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_BAD_ARGUMENT, NULL, 0);
    uint64_t in_scalars[16] = {0};
    for (uint32_t i = 0; i < request.scalar_count && i < 16; ++i)
        memcpy(&in_scalars[i], request.scalars + i * 8, 8);
    uint64_t out_scalars[16] = {0};
    uint32_t out_scalar_count = request.output_scalars;
    uint8_t out_struct[1024] = {0};
    // Function names can exceed the inline MIG reply. Stage them outside
    // guest memory and copy only the bytes actually returned by Metal.
    size_t out_struct_size = output_capacity ? (size_t)output_capacity : request.output_size;
    uint8_t *output = output_capacity ? malloc(out_struct_size) : out_struct;
    if (!output)
        return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_NO_MEMORY, NULL, 0);
    DarwinGpuResolveCtx rctx = {.task = task, .darwin = darwin};
    KernelGpuResolveOps rops = {
        .ctx = &rctx,
        .resolve_guest = darwin_gpu_resolve_guest,
        .resolve_surface_fd = darwin_gpu_resolve_surface_fd,
        .map_shared_fd = darwin_gpu_map_shared_fd,
        .close_fd = darwin_gpu_close_fd,
        .now_ns = darwin_gpu_now_ns,
    };
    DarwinAbiState *state = kernel_darwin_state(task->process);
    int relock = kernel_darwin_thread(task)->abi_lock_held && state->abi_lock_ready;
    if (relock) kernel_darwin_abi_unlock(task->process);
    // WAIT_FENCE is lock-free on the host backend (shared fence page + wakeup pipe)
    // and must not serialize against concurrent SUBMIT calls on the GPU main thread.
    // For ops that drain the async Vulkan worker, flush lock-free before taking gpu_lock
    // so WindowServer's ws_main_thread never stalls behind an in-flight software draw/JIT.
    if (request.selector == VMIA_GPU_OP_SUBMIT ||
        request.selector == VMIA_GPU_OP_READ_TEXTURE)
        kernel_gpu_flush(&state->gpu);
    int need_gpu_lock = state->gpu_lock_ready &&
                        (request.selector != VMIA_GPU_OP_WAIT_FENCE || state->gpu.restored_pending);
    if (need_gpu_lock) kernel_mutex_lock(&state->gpu_lock);
    if (state->gpu.restored_pending)
        (void)kernel_gpu_ensure_restored(&state->gpu, darwin ? darwin->gpu_backend : NULL, &rops);
    int err = kernel_gpu_dispatch(&state->gpu, request.selector,
                                  &rops,
                                  in_scalars, request.scalar_count,
                                  request.input, request.input_size,
                                  out_scalars, &out_scalar_count,
                                  output, &out_struct_size);
    if (need_gpu_lock) kernel_mutex_unlock(&state->gpu_lock);
    if (relock) kernel_darwin_abi_lock(task->process);
    uint64_t written = 0;
    if (output_capacity) {
        if (!err && (out_struct_size > output_capacity ||
                     (out_struct_size && guest_copy_out(memory, output_address, output, out_struct_size)))) {
            free(output);
            return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_BAD_ARGUMENT, NULL, 0);
        }
        free(output);
        written = out_struct_size;
        out_struct_size = 0;
    }
    if (err)
        return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_UNSUPPORTED, NULL, 0);
    uint8_t body[1280] = {0};
    uint32_t out_sz = (uint32_t)out_struct_size;
    memcpy(body, &out_sz, 4);
    if (out_sz) memcpy(body + 4, out_struct, out_sz);
    size_t offset = 4 + ((out_sz + 3u) & ~3u);
    memcpy(body + offset, &out_scalar_count, 4);
    offset += 4;
    if (out_scalar_count) memcpy(body + offset, out_scalars, (size_t)out_scalar_count * sizeof(uint64_t));
    offset += (size_t)out_scalar_count * sizeof(uint64_t);
    memcpy(body + offset, &written, sizeof(written));
    offset += sizeof(written);
    return darwin_iokit_reply(memory, address, capacity, header, 0, body, offset);
}

// The virtual container has one unencrypted volume (index 0). macOS
// 26 first asks for the size of its list of unlock records. There is no
// backing key store or host device, so this read always reports zero.
static int darwin_apfs_client_rpc(KernelTask *task, DarwinPort *port, uint64_t address, uint32_t capacity,
                                  DarwinMachHeader header, uint32_t id, const uint8_t *args, size_t size) {
    const GuestMemory *memory = task->process->memory;
    if (id == DARWIN_IO_SERVICE_CLOSE && !size) {
        int result = darwin_iokit_reply(memory, address, capacity, header, 0, NULL, 0);
        if (!result) port->iokit_object = IO_CLOSED_CLIENT;
        return result;
    }
    if (id != DARWIN_IO_CONNECT_METHOD)
        return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_UNSUPPORTED, NULL, 0);
    enum { LIST_UNLOCK_RECORDS_SIZE = 55 };
    DarwinIOMethod method;
    if (!darwin_iokit_method(args, size, &method))
        return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_BAD_ARGUMENT, NULL, 0);
    if (method.selector != LIST_UNLOCK_RECORDS_SIZE)
        return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_UNSUPPORTED, NULL, 0);
    uint32_t index;
    if (method.scalar_count || method.output_scalars || method.input_size != sizeof(index) ||
        method.output_size < sizeof(uint64_t))
        return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_BAD_ARGUMENT, NULL, 0);
    memcpy(&index, method.input, sizeof(index));
    if (index) return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_NOT_FOUND, NULL, 0);
    const uint32_t reply[6] = {sizeof(uint64_t)}; // 8 inline bytes, no scalars or out-of-line output.
    return darwin_iokit_reply(memory, address, capacity, header, 0, reply, sizeof(reply));
}

static int darwin_vp_client_rpc(KernelTask *task, DarwinPort *port, uint64_t address, uint32_t capacity,
                                DarwinMachHeader header, uint32_t id, const uint8_t *args, size_t size) {
    const GuestMemory *memory = task->process->memory;
    if (id == DARWIN_IO_SERVICE_CLOSE && !size) {
        int result = darwin_iokit_reply(memory, address, capacity, header, 0, NULL, 0);
        if (!result) port->iokit_object = IO_CLOSED_CLIENT;
        return result;
    }
    if (id != DARWIN_IO_CONNECT_METHOD)
        return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_UNSUPPORTED, NULL, 0);
    DarwinIOMethod method;
    if (!darwin_iokit_method(args, size, &method))
        return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_BAD_ARGUMENT, NULL, 0);
    unsigned class_index = port->iokit_object == IO_APPLE_CREDENTIAL_MANAGER_CLIENT;
    uint32_t sequence = ++kernel_darwin_state(task->process)->vp_call_counts[class_index];
    DarwinVPCall *call = &kernel_darwin_state(task->process)->vp_calls[class_index][(sequence - 1) % DARWIN_VP_CALLS];
    call->count = sequence;
    call->selector = method.selector;
    call->scalar_count = method.scalar_count;
    call->input_size = method.input_size;
    call->output_scalars = method.output_scalars;
    call->output_size = method.output_size;
    call->command = port->iokit_object == IO_APPLE_CREDENTIAL_MANAGER_CLIENT && method.input_size >= 8 ?
                    method.input[4] : 0;
    call->first_scalar = 0;
    if (port->iokit_object == IO_APPLE_KEYSTORE_CLIENT && method.scalar_count)
        memcpy(&call->first_scalar, method.scalars, sizeof(call->first_scalar));
    call->status = DARWIN_IO_RETURN_UNSUPPORTED;
    if (port->iokit_object == IO_APPLE_KEYSTORE_CLIENT && method.selector == 0 &&
        !method.scalar_count && !method.input_size && !method.output_scalars && !method.output_size) {
        const uint32_t empty[4] = {0};
        call->status = 0;
        return darwin_iokit_reply(memory, address, capacity, header, 0, empty, sizeof(empty));
    }
    if (port->iokit_object == IO_APPLE_KEYSTORE_CLIENT && method.selector == 7 &&
        method.scalar_count == 1 && !method.input_size && method.output_scalars == 1 && !method.output_size) {
        int32_t handle = (int32_t)call->first_scalar;
        if (handle != -6 && handle != -3 && handle != 0) {
            call->status = handle < -3 ? DARWIN_IO_RETURN_NOT_FOUND : DARWIN_IO_RETURN_UNSUPPORTED;
            return darwin_iokit_reply(memory, address, capacity, header, call->status, NULL, 0);
        }
        const struct { uint32_t bytes, scalars; uint64_t state, ool_bytes; } reply = {0, 1, 4, 0};
        call->status = 0;
        return darwin_iokit_reply(memory, address, capacity, header, 0, &reply, sizeof(reply));
    }
    if (port->iokit_object == IO_APPLE_KEYSTORE_CLIENT && (method.selector == 17 || method.selector == 35) &&
        method.scalar_count <= 1 && !method.input_size && !method.output_scalars && method.output_size >= 117) {
        int32_t handle = method.scalar_count ? (int32_t)call->first_scalar : -3;
        if (handle != -6 && handle != -3 && handle != 0) {
            call->status = DARWIN_IO_RETURN_NOT_FOUND;
            return darwin_iokit_reply(memory, address, capacity, header, call->status, NULL, 0);
        }
        // ASN.1 DER SET returned by AppleKeyStore::get_device_state (lock_state=4 unlocked since boot).
        uint8_t der[117] = {
            0x31, 0x73,
            0x30, 0x07, 0x0c, 0x02, 'b', 'h',           0x02, 0x01, (uint8_t)(int8_t)handle,
            0x30, 0x08, 0x0c, 0x03, 'm', 'u', 'a',      0x02, 0x01, 0x0a,
            0x30, 0x07, 0x0c, 0x02, 's', 'b',           0x02, 0x01, 0x00,
            0x30, 0x08, 0x0c, 0x03, 's', 'f', 'a',      0x02, 0x01, 0x00,
            0x30, 0x08, 0x0c, 0x03, 's', 'g', 's',      0x02, 0x01, 0x00,
            0x30, 0x08, 0x0c, 0x03, 's', 'l', 's',      0x02, 0x01, 0x00,
            0x30, 0x08, 0x0c, 0x03, 's', 'm', 's',      0x02, 0x01, 0x00,
            0x30, 0x09, 0x0c, 0x04, 's', 'r', 'c', 'd', 0x02, 0x01, 0x00,
            0x30, 0x07, 0x0c, 0x02, 's', 's',           0x02, 0x01, 0x04,
            0x30, 0x19, 0x0c, 0x05, 'u', 'u', 'u', 'i', 'd',
            0x04, 0x10, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
        };
        uint8_t reply[4 + 120 + 4 + 8] = {0};
        uint32_t out_sz = sizeof(der);
        memcpy(reply, &out_sz, sizeof(out_sz));
        memcpy(reply + 4, der, sizeof(der));
        call->status = 0;
        return darwin_iokit_reply(memory, address, capacity, header, 0, reply, sizeof(reply));
    }
    if (port->iokit_object == IO_APPLE_KEYSTORE_CLIENT && method.selector == 30 &&
        method.scalar_count == 3 && !method.input_size && !method.output_scalars && !method.output_size) {
        uint64_t s[3] = {0};
        memcpy(s, method.scalars, sizeof(s));
        int32_t handle = (int32_t)s[0];
        if ((handle != -3 && handle != 0) || !s[1] || !s[2]) {
            call->status = DARWIN_IO_RETURN_BAD_ARGUMENT;
            return darwin_iokit_reply(memory, address, capacity, header, call->status, NULL, 0);
        }
        const uint32_t empty[4] = {0};
        call->status = 0;
        return darwin_iokit_reply(memory, address, capacity, header, 0, empty, sizeof(empty));
    }
    if (port->iokit_object == IO_APPLE_CREDENTIAL_MANAGER_CLIENT && method.selector == 0 &&
        !method.scalar_count && method.input_size == 9 && !method.output_scalars && method.output_size >= 1 &&
        !memcmp(method.input, "DRCS", 4) && method.input[4] == 0x16) {
        const uint32_t reply[5] = {1}; // One zero feature byte, no scalar or out-of-line output.
        call->status = 0;
        return darwin_iokit_reply(memory, address, capacity, header, 0, reply, sizeof(reply));
    }
    return darwin_iokit_reply(memory, address, capacity, header, call->status, NULL, 0);
}

// LiveFS selects a domain before registering the daemon's receive port.
// Only the default domain exists in the guest. The virtual root is already
// mounted, so there are no filesystem requests to enqueue on this endpoint.
static int darwin_lifs_client_rpc(KernelTask *task, DarwinPort *port, uint64_t address, uint32_t capacity,
                                  DarwinMachHeader header, uint32_t id, const uint8_t *bytes, size_t size) {
    const GuestMemory *memory = task->process->memory;
    enum { SELECT_DOMAIN = 1, DOMAIN_SIZE = 40, PREFIX = sizeof(DarwinMachHeader) + 8 };
    uint32_t status = DARWIN_IO_RETURN_BAD_ARGUMENT;
    if (id == DARWIN_IO_SERVICE_CLOSE && size == sizeof(DarwinMachHeader)) {
        int result = darwin_iokit_reply(memory, address, capacity, header, 0, NULL, 0);
        if (!result) {
            port->lifs.configured = port->lifs.notification = 0;
            port->iokit_object = IO_CLOSED_CLIENT;
        }
        return result;
    }
    if (id == DARWIN_IO_CONNECT_METHOD) {
        DarwinIOMethod method;
        if (size >= PREFIX && !memcmp(bytes + sizeof(DarwinMachHeader), darwin_iokit_ndr, 8) &&
            darwin_iokit_method(bytes + PREFIX, size - PREFIX, &method)) {
            if (method.selector != SELECT_DOMAIN) status = DARWIN_IO_RETURN_UNSUPPORTED;
            else if (!method.scalar_count && !method.output_size && !method.output_scalars &&
                     method.input_size == DOMAIN_SIZE) {
                if (method.input[0]) status = DARWIN_IO_RETURN_UNSUPPORTED;
                else {
                    const uint32_t empty[4] = {0}; // No inline, scalar or out-of-line output.
                    int result = darwin_iokit_reply(memory, address, capacity, header, 0, empty, sizeof(empty));
                    if (!result) port->lifs.configured = 1;
                    return result;
                }
            }
        }
    } else if (id == DARWIN_IO_CONNECT_SET_NOTIFICATION_PORT) {
        struct {
            DarwinMachHeader header;
            uint32_t descriptors;
            DarwinMachPortDescriptor target;
            uint8_t ndr[8];
            uint32_t type, reference[2];
        } request;
        _Static_assert(sizeof(request) == 60, "IOConnectSetNotificationPort request");
        if (size == sizeof(request)) {
            memcpy(&request, bytes, size);
            DarwinPort *target = darwin_port(kernel_darwin_state(task->process), request.target.name);
            if (!port->lifs.configured) status = DARWIN_IO_RETURN_NOT_OPEN;
            else if ((request.header.bits & 0x80000000u) && request.descriptors == 1 &&
                     !request.target.type && request.target.disposition == MACH_MAKE_SEND &&
                     !memcmp(request.ndr, darwin_iokit_ndr, sizeof(request.ndr)) &&
                     !request.type && !request.reference[0] && !request.reference[1] &&
                     target && target->kind == DARWIN_PORT_RECEIVE) {
                int result = darwin_iokit_reply(memory, address, capacity, header, 0, NULL, 0);
                if (!result) port->lifs.notification = request.target.name;
                return result;
            }
        }
    } else status = DARWIN_IO_RETURN_UNSUPPORTED;
    return darwin_iokit_reply(memory, address, capacity, header, status, NULL, 0);
}

int darwin_iokit_rpc(KernelTask *task, const DarwinHost *darwin, DarwinPort *port,
                            uint64_t address, uint32_t local,
                           uint32_t id, uint32_t sent, uint32_t capacity) {
    const GuestMemory *memory = task->process->memory;
    enum { HEADER = sizeof(DarwinMachHeader), NDR = 8,
           MAX_REQUEST = 64 + DARWIN_IO_NAME_MAX + DARWIN_IO_INBAND_MAX + 8 * sizeof(uint64_t) };
    uint8_t request[MAX_REQUEST];
    if (sent < HEADER || sent > sizeof(request)) return DARWIN_KERN_INVALID_ARGUMENT;
    if (guest_copy_in(memory, address, request, sent)) return DARWIN_KERN_INVALID_ADDRESS;
    DarwinMachHeader header = {.bits = 18u << 8, .local_port = local, .id = (int32_t)id + 100};
    unsigned object = port ? port->iokit_object : IO_MAIN;
    if (!port) {
        if (sent != HEADER) return DARWIN_KERN_INVALID_ARGUMENT;
        return darwin_iokit_port_reply(task, darwin, address, capacity, header, IO_MAIN, 0);
    }
    if (object == IO_LIFS_CLIENT)
        return darwin_lifs_client_rpc(task, port, address, capacity, header, id, request, sent);
    if (id == DARWIN_IO_SERVICE_OPEN_EXTENDED)
        return darwin_iokit_open(task, darwin, address, sent, capacity, header, object, request);
    if (id == DARWIN_IO_ADD_MATCH_NOTIFICATION_BIN && object == IO_MAIN)
        return darwin_iokit_matching_notification(task, address, capacity, header, request, sent);
    if (id == DARWIN_IO_ADD_INTEREST_NOTIFICATION_64 && object >= IO_REGISTRY_ROOT && object < IO_REGISTRY_END)
        return darwin_iokit_interest_notification(task, address, capacity, header, request, sent);
    if (id == DARWIN_IO_CONNECT_ASYNC_METHOD &&
        (object == IO_SURFACE_CLIENT || object == IO_FRAMEBUFFER_CLIENT || object == IO_HID_CLIENT ||
         object == IO_HID_OPEN_CLIENT || object == IO_HID_KBD_CLIENT || object == IO_HID_KBD_OPEN_CLIENT ||
         object == IO_HID_EVENT_POINTER_CLIENT || object == IO_HID_EVENT_KBD_CLIENT ||
         object == IO_HID_EVENT_CONSUMER_CLIENT ||
         object == IO_HID_SYSTEM_CLIENT || object == IO_PM_ROOT_DOMAIN_CLIENT ||
         object == IO_VIRTIO_SOUND_CLIENT)) {
        enum { ASYNC_PREFIX = HEADER + 16 }; // msgh_body(4) + wake_port descriptor(12)
        if (sent < ASYNC_PREFIX + NDR + 4 || memcmp(request + ASYNC_PREFIX, darwin_iokit_ndr, NDR))
            return DARWIN_KERN_INVALID_ARGUMENT;
        uint32_t ref_count = 0;
        memcpy(&ref_count, request + ASYNC_PREFIX + NDR, 4);
        if (ref_count > 8 || sent < ASYNC_PREFIX + NDR + 4 + (size_t)ref_count * 8)
            return DARWIN_KERN_INVALID_ARGUMENT;
        size_t moff = ASYNC_PREFIX + NDR + 4 + (size_t)ref_count * 8;
        DarwinIOMethod mreq;
        if (!darwin_iokit_method(request + moff, sent - moff, &mreq) ||
            mreq.output_scalars > 16 || mreq.output_size > 1024)
            return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_BAD_ARGUMENT, NULL, 0);
        if (object == IO_SURFACE_CLIENT && mreq.selector == 40) {
            // IOSurfaceSharedEventAddEventListener: register (listener_obj = refs[2], wake_port, refs[0..7]).
            DarwinMachPortDescriptor wake_desc;
            memcpy(&wake_desc, request + HEADER + 4, sizeof(wake_desc));
            uint64_t refs[8] = {0};
            if (ref_count) memcpy(refs, request + ASYNC_PREFIX + NDR + 4, (size_t)ref_count * sizeof(uint64_t));
            uint64_t listener_obj = refs[2]; // kIOAsyncCalloutRefconIndex
            DarwinAbiState *state = kernel_darwin_state(task->process);
            size_t slot = DARWIN_SHARED_EVENT_LISTENERS_MAX;
            for (size_t i = 0; i < DARWIN_SHARED_EVENT_LISTENERS_MAX; ++i) {
                if (state->shared_event_listeners[i].active &&
                    state->shared_event_listeners[i].listener_obj == listener_obj) {
                    slot = i;
                    break;
                }
                if (slot == DARWIN_SHARED_EVENT_LISTENERS_MAX && !state->shared_event_listeners[i].active)
                    slot = i;
            }
            if (slot == DARWIN_SHARED_EVENT_LISTENERS_MAX)
                return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_NO_MEMORY, NULL, 0);
            state->shared_event_listeners[slot] = (DarwinSharedEventListener){
                .active = 1,
                .wake_port = wake_desc.name,
                .listener_obj = listener_obj,
            };
            memcpy(state->shared_event_listeners[slot].refs, refs, sizeof(refs));
            uint8_t out_body[16] = {0};
            return darwin_iokit_reply(memory, address, capacity, header, 0, out_body, sizeof(out_body));
        }
        if (object == IO_VIRTIO_SOUND_CLIENT) {
            KernelDarwinDevices *dev = kernel_darwin_devices(task->process->instance);
            const HostAudio *audio = task->process->instance ? kernel_audio_host(task->process->instance->audio) : NULL;
            uint8_t out_struct[1024] = {0};
            size_t out_struct_size = 0;
            uint64_t out_scalars[16] = {0};
            uint32_t out_scalar_count = 0;
            uint32_t st = darwin_device_virtio_sound_call_method(dev, audio, &mreq, out_struct, sizeof(out_struct),
                                                                 &out_struct_size, out_scalars, &out_scalar_count);
            if (st) return darwin_iokit_reply(memory, address, capacity, header, st, NULL, 0);
            DarwinMachPortDescriptor wake_desc;
            memcpy(&wake_desc, request + HEADER + 4, sizeof(wake_desc));
            uint64_t refs[8] = {0};
            if (ref_count) memcpy(refs, request + ASYNC_PREFIX + NDR + 4, (size_t)ref_count * sizeof(uint64_t));
            darwin_iokit_send_async_complete(task, darwin, wake_desc.name, refs, st, NULL, 0);
            uint8_t out_body[1280] = {0};
            uint32_t out_sz = (uint32_t)out_struct_size;
            memcpy(out_body, &out_sz, 4);
            if (out_sz) memcpy(out_body + 4, out_struct, out_sz);
            size_t off = 4 + ((out_sz + 3u) & ~3u);
            memcpy(out_body + off, &out_scalar_count, 4);
            off += 4;
            if (out_scalar_count) {
                memcpy(out_body + off, out_scalars, (size_t)out_scalar_count * sizeof(uint64_t));
                off += (size_t)out_scalar_count * sizeof(uint64_t);
            }
            off += 8;
            return darwin_iokit_reply(memory, address, capacity, header, 0, out_body, off);
        }
        uint8_t out_body[1280] = {0};
        uint32_t out_sz = mreq.output_size, out_sc = mreq.output_scalars;
        memcpy(out_body, &out_sz, 4);
        size_t off = 4 + ((out_sz + 3u) & ~3u);
        memcpy(out_body + off, &out_sc, 4);
        off += 4 + (size_t)out_sc * sizeof(uint64_t) + 8;
        return darwin_iokit_reply(memory, address, capacity, header, 0, out_body, off);
    }
    if (id == DARWIN_IO_CONNECT_SET_NOTIFICATION_PORT &&
        (object == IO_FRAMEBUFFER_CLIENT || object == IO_HID_SYSTEM_CLIENT ||
         object == IO_HID_CLIENT || object == IO_HID_OPEN_CLIENT ||
         object == IO_HID_KBD_CLIENT || object == IO_HID_KBD_OPEN_CLIENT ||
         object == IO_HID_EVENT_POINTER_CLIENT || object == IO_HID_EVENT_KBD_CLIENT ||
         object == IO_HID_EVENT_CONSUMER_CLIENT ||
         object == IO_SURFACE_CLIENT ||
         object == IO_PM_ROOT_DOMAIN_CLIENT || object == IO_SMC_CLIENT ||
         object == IO_BACKLIGHT_CLIENT || object == IO_VIRTIO_SOUND_CLIENT ||
         object == IO_WATCHDOG_CLIENT || object == IO_BOOT_POLICY_CLIENT ||
         object == IO_ENDPOINT_SECURITY_CLIENT)) {
        if ((object == IO_HID_EVENT_POINTER_CLIENT || object == IO_HID_EVENT_KBD_CLIENT ||
             object == IO_HID_EVENT_CONSUMER_CLIENT) && sent >= 40) {
            DarwinMachPortDescriptor wake;
            memcpy(&wake, request + HEADER + 4, sizeof(wake));
            int idx = object == IO_HID_EVENT_CONSUMER_CLIENT ? 2 : (object == IO_HID_EVENT_KBD_CLIENT ? 1 : 0);
            kernel_darwin_state(task->process)->hid_queues[idx].wake_port = wake.name;
        }
        return darwin_iokit_reply(memory, address, capacity, header, 0, NULL, 0);
    }
    if (id == DARWIN_IO_CONNECT_MAP_MEMORY_INTO_TASK &&
        (object == IO_HID_EVENT_POINTER_CLIENT || object == IO_HID_EVENT_KBD_CLIENT ||
         object == IO_HID_EVENT_CONSUMER_CLIENT)) {
        int idx = object == IO_HID_EVENT_CONSUMER_CLIENT ? 2 : (object == IO_HID_EVENT_KBD_CLIENT ? 1 : 0);
        DarwinAbiState *st = kernel_darwin_state(task->process);
        if (!st->hid_queues[idx].queue_addr) {
            GuestSyscall map_call = {.number = 222, .args = {0, 16384, 3, 0x22, (uint64_t)-1, 0}};
            int64_t mapped = kernel_darwin_linux_syscall(task, &map_call).value;
            if (mapped < 0) return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_NO_MEMORY, NULL, 0);
            uint32_t hdr[3] = {16320, 0, 0};
            if (guest_copy_out(memory, (uint64_t)mapped, hdr, sizeof(hdr)))
                return darwin_iokit_reply(memory, address, capacity, header, DARWIN_IO_RETURN_VM_ERROR, NULL, 0);
            st->hid_queues[idx].queue_addr = (uint64_t)mapped;
            st->hid_queues[idx].queue_size = 16320;
            st->mach_refill = 1;
        }
        struct { uint64_t addr, size; } out = {st->hid_queues[idx].queue_addr, 16384};
        return darwin_iokit_reply(memory, address, capacity, header, 0, &out, sizeof(out));
    }
    if (id == DARWIN_IO_CONNECT_UNMAP_MEMORY_FROM_TASK &&
        (object == IO_HID_EVENT_POINTER_CLIENT || object == IO_HID_EVENT_KBD_CLIENT ||
         object == IO_HID_EVENT_CONSUMER_CLIENT))
        return darwin_iokit_reply(memory, address, capacity, header, 0, NULL, 0);
    const uint8_t *args = request + HEADER + NDR;
    size_t arg_size = sent >= HEADER + NDR ? sent - HEADER - NDR : 0;
    if (sent != HEADER && (sent < HEADER + NDR || memcmp(request + HEADER, darwin_iokit_ndr, NDR)))
        return DARWIN_KERN_INVALID_ARGUMENT;
    if (object == IO_APFS_CLIENT)
        return darwin_apfs_client_rpc(task, port, address, capacity, header, id, args, arg_size);
    if (object == IO_APPLE_KEYSTORE_CLIENT || object == IO_APPLE_CREDENTIAL_MANAGER_CLIENT)
        return darwin_vp_client_rpc(task, port, address, capacity, header, id, args, arg_size);
    if (object == IO_SURFACE_CLIENT || object == IO_CLOSED_CLIENT)
        return darwin_surface_client_rpc(task, darwin, port, address, capacity, header, id, args, arg_size);
    if (object == IO_FRAMEBUFFER_CLIENT)
        return darwin_framebuffer_client_rpc(task, darwin, port, address, capacity, header, id, args, arg_size);
    if (object == IO_HID_CLIENT || object == IO_HID_OPEN_CLIENT ||
        object == IO_HID_KBD_CLIENT || object == IO_HID_KBD_OPEN_CLIENT)
        return darwin_hid_client_rpc(task, port, address, capacity, header, id, args, arg_size);
    if (object == IO_HID_SYSTEM_CLIENT || object == IO_PM_ROOT_DOMAIN_CLIENT ||
        object == IO_HID_EVENT_POINTER_CLIENT || object == IO_HID_EVENT_KBD_CLIENT ||
        object == IO_HID_EVENT_CONSUMER_CLIENT)
        return darwin_hid_system_client_rpc(task, port, address, capacity, header, id, args, arg_size);
    if (object == IO_ACCELERATOR_CLIENT)
        return darwin_gpu_client_rpc(task, darwin, port, address, capacity, header, id, args, arg_size);
    if (object == IO_SMC_CLIENT)
        return darwin_smc_client_rpc(task, port, address, capacity, header, id, args, arg_size);
    if (object == IO_BACKLIGHT_CLIENT)
        return darwin_backlight_client_rpc(task, port, address, capacity, header, id, args, arg_size);
    if (object == IO_VIRTIO_SOUND_CLIENT)
        return darwin_virtio_sound_client_rpc(task, port, address, capacity, header, id, args, arg_size);
    if (object == IO_WATCHDOG_CLIENT)
        return darwin_watchdog_client_rpc(task, port, address, capacity, header, id, args, arg_size);
    if (object == IO_BOOT_POLICY_CLIENT)
        return darwin_boot_policy_client_rpc(task, port, address, capacity, header, id, args, arg_size);
    if (object == IO_ENDPOINT_SECURITY_CLIENT)
        return darwin_endpoint_security_client_rpc(task, port, address, capacity, header, id, args, arg_size);
    uint32_t status = DARWIN_IO_RETURN_BAD_ARGUMENT;
    if (id == DARWIN_IO_ENTRY_CREATE_ITERATOR && object >= IO_REGISTRY_ROOT && object < IO_REGISTRY_END) {
        const char *plane = darwin_iokit_read_string(&args, &arg_size, DARWIN_IO_NAME_MAX);
        int index = plane ? darwin_iokit_plane(plane) : -1;
        if (index >= 0 && arg_size == sizeof(uint32_t)) {
            uint32_t flags;
            memcpy(&flags, args, sizeof(flags));
            if (!(flags & ~(IO_WALK_RECURSIVE | IO_WALK_PARENTS))) {
                uint32_t walk = object | ((uint32_t)index << 8) | (flags << 16);
                return darwin_iokit_port_reply(task, darwin, address, capacity, header, IO_REGISTRY_ITERATOR, walk);
            }
        }
    } else if (object == IO_MAIN) {
        if (id == DARWIN_IO_OBJECT_GET_SUPERCLASS) {
            const char *class = darwin_iokit_string(args, arg_size, DARWIN_IO_NAME_MAX);
            const char *super = darwin_iokit_superclass(class);
            if (super) return darwin_iokit_string_reply(memory, address, capacity, header, super);
            status = class ? DARWIN_IO_RETURN_NOT_FOUND : DARWIN_IO_RETURN_BAD_ARGUMENT;
        }
        if (id == DARWIN_IO_GET_ROOT_ENTRY && sent == HEADER)
            return darwin_iokit_port_reply(task, darwin, address, capacity, header, IO_REGISTRY_ROOT, 0);
        if (id == DARWIN_IO_SERVER_VERSION && sent == HEADER) {
            const uint32_t version[] = {20140421, 0}; // First revision with in-band binary matching.
            return darwin_iokit_reply(memory, address, capacity, header, 0, version, sizeof(version));
        }
        if (id == DARWIN_IO_ENTRY_FROM_PATH) {
            const char *path = darwin_iokit_string(args, arg_size, DARWIN_IO_PATH_MAX);
            if (path) {
                for (unsigned entry = IO_PLATFORM; entry < IO_REGISTRY_END; ++entry)
                    for (unsigned plane = 0; plane < IO_PLANE_COUNT; ++plane) {
                        const char *entry_path = darwin_io_registry[entry].planes[plane].path;
                        if (entry_path && !strcmp(path, entry_path))
                            return darwin_iokit_port_reply(task, darwin, address, capacity, header, entry, 0);
                    }
                status = DARWIN_IO_RETURN_NO_DEVICE;
            }
        }
        if ((id == DARWIN_IO_MATCH_SERVICE_BIN || id == DARWIN_IO_MATCH_SERVICES_BIN) && arg_size >= 4) {
            uint32_t count;
            memcpy(&count, args, 4);
            if (count <= DARWIN_IO_INBAND_MAX && ((count + 3) & ~3u) == arg_size - 4) {
                uint64_t matches;
                if (!darwin_iokit_matching_entries(task, args + 4, count, 0, &matches)) status = DARWIN_IO_RETURN_UNSUPPORTED;
                else {
                    if (id == DARWIN_IO_MATCH_SERVICE_BIN && matches)
                        return darwin_iokit_port_reply(task, darwin, address, capacity, header, darwin_iokit_first_entry(matches), 0);
                    if (id == DARWIN_IO_MATCH_SERVICES_BIN)
                        return darwin_iokit_port_reply(task, darwin, address, capacity, header, IO_ITERATOR, matches);
                    status = DARWIN_IO_RETURN_NO_DEVICE;
                }
            }
        }
    } else if ((object == IO_ITERATOR || object == IO_REGISTRY_ITERATOR) && sent == HEADER) {
        if (id == DARWIN_IO_ITERATOR_NEXT) {
            unsigned entry = 0;
            if (object == IO_REGISTRY_ITERATOR) {
                unsigned start = port->iokit_matches & 255, plane = (port->iokit_matches >> 8) & 255;
                if (start >= IO_REGISTRY_ROOT && start < IO_REGISTRY_END && plane < IO_PLANE_COUNT) {
                    uint64_t seen = IO_ENTRY_BIT(start);
                    entry = darwin_iokit_walk(start, plane, port->iokit_matches >> 16, port->iokit_remaining, &seen);
                }
            } else {
                entry = darwin_iokit_first_entry(port->iokit_remaining);
            }
            if (entry) {
                int result = darwin_iokit_port_reply(task, darwin, address, capacity, header, entry, 0);
                if (!result) port->iokit_remaining &= ~IO_ENTRY_BIT(entry);
                return result;
            }
            status = DARWIN_IO_RETURN_NO_DEVICE;
        } else if (id == DARWIN_IO_ITERATOR_RESET) {
            int result = darwin_iokit_reply(memory, address, capacity, header, 0, NULL, 0);
            if (!result) port->iokit_remaining = object == IO_REGISTRY_ITERATOR ? UINT64_MAX : port->iokit_matches;
            return result;
        } else if (id == DARWIN_IO_ITERATOR_IS_VALID) {
            const uint32_t valid = 1; // The VMIA registry currently has no mutable devices.
            return darwin_iokit_reply(memory, address, capacity, header, 0, &valid, sizeof(valid));
        }
    } else if (object >= IO_REGISTRY_ROOT && object < IO_REGISTRY_END) {
        const DarwinRegistryEntry *entry = &darwin_io_registry[object];
        if (id == DARWIN_IO_OBJECT_GET_CLASS && sent == HEADER)
            return darwin_iokit_string_reply(memory, address, capacity, header, entry->class);
        if (id == DARWIN_IO_ENTRY_GET_NAME && sent == HEADER)
            return darwin_iokit_string_reply(memory, address, capacity, header, entry->name);
        if (id == DARWIN_IO_ENTRY_GET_PATH || id == DARWIN_IO_ENTRY_GET_NAME_IN_PLANE ||
            id == DARWIN_IO_ENTRY_GET_CHILDREN || id == DARWIN_IO_ENTRY_GET_PARENTS) {
            const char *plane = darwin_iokit_string(args, arg_size, DARWIN_IO_NAME_MAX);
            int index = plane ? darwin_iokit_plane(plane) : -1;
            if (index >= 0) {
                const DarwinRegistryPlaneEntry *location = &entry->planes[index];
                if (id == DARWIN_IO_ENTRY_GET_CHILDREN || id == DARWIN_IO_ENTRY_GET_PARENTS) {
                    uint64_t links = id == DARWIN_IO_ENTRY_GET_CHILDREN ? location->children : location->parents;
                    return darwin_iokit_port_reply(task, darwin, address, capacity, header, IO_ITERATOR, links);
                }
                if (location->path) {
                    const char *value = id == DARWIN_IO_ENTRY_GET_PATH ? location->path : entry->name;
                    return darwin_iokit_string_reply(memory, address, capacity, header, value);
                }
            }
        }
        if (id == DARWIN_IO_ENTRY_GET_ID && sent == HEADER) {
            const uint32_t entry_id[] = {object, 1}; // Stable IDs for the lifetime of this registry.
            return darwin_iokit_reply(memory, address, capacity, header, 0, entry_id, sizeof(entry_id));
        }
        if (id == DARWIN_IO_SERVICE_GET_BUSY_STATE && sent == HEADER && entry->planes[IO_SERVICE_PLANE].path) {
            const uint32_t busy = 0;
            return darwin_iokit_reply(memory, address, capacity, header, 0, &busy, sizeof(busy));
        }
        if (id == DARWIN_IO_SERVICE_GET_STATE && sent == HEADER && entry->planes[IO_SERVICE_PLANE].path) {
            enum { REGISTERED = 2 };
            // The published service is active. No driver matching or asynchronous work has run.
            const uint32_t state[] = {REGISTERED, 0, 0, 0, 0};
            return darwin_iokit_reply(memory, address, capacity, header, 0, state, sizeof(state));
        }
        if (id == DARWIN_IO_OBJECT_CONFORMS_TO) {
            const char *class = darwin_iokit_string(args, arg_size, DARWIN_IO_NAME_MAX);
            if (class) {
                uint32_t matches = (uint32_t)darwin_iokit_conforms(object, class);
                return darwin_iokit_reply(memory, address, capacity, header, 0, &matches, sizeof(matches));
            }
        }
        if (id == DARWIN_IO_MATCH_PROPERTY_TABLE_BIN && arg_size >= 4) {
            uint32_t count;
            memcpy(&count, args, 4);
            if (count <= DARWIN_IO_INBAND_MAX && ((count + 3) & ~3u) == arg_size - 4) {
                uint64_t matches = 0;
                if (!darwin_iokit_matching_entries(task, args + 4, count, 1, &matches))
                    status = DARWIN_IO_RETURN_UNSUPPORTED;
                else {
                    uint32_t matched = (matches & IO_ENTRY_BIT(object)) ? 1u : 0u;
                    return darwin_iokit_reply(memory, address, capacity, header, 0, &matched, sizeof(matched));
                }
            }
        }
        if (id == DARWIN_IO_ENTRY_SET_PROPERTIES && (object == IO_NVRAM || object == IO_BACKLIGHT || object == IO_SMC)) {
            // Accept NVRAM property updates cleanly (mutable in-memory store).
            uint32_t result_code = 0;
            return darwin_iokit_reply(memory, address, capacity, header, 0, &result_code, sizeof(result_code));
        }
        if (id == DARWIN_IO_ENTRY_GET_PROPERTIES_BIN_BUF || id == DARWIN_IO_ENTRY_GET_PROPERTY_BIN_BUF)
            return darwin_iokit_property_rpc(task, address, capacity, header, object, args, arg_size,
                                             id == DARWIN_IO_ENTRY_GET_PROPERTIES_BIN_BUF);
        if (id == DARWIN_IO_ENTRY_GET_PROPERTY) status = DARWIN_IO_RETURN_UNSUPPORTED;
    }
    return darwin_iokit_reply(memory, address, capacity, header, status, NULL, 0);
}
