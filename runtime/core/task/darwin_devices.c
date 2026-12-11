#include "core/task/darwin_devices.h"

#include <string.h>

// ============================================================================
// 1. Virtual Display Backlight (AppleARMBacklight)
// ============================================================================

static uint64_t bl_brightness = 512;
static const uint64_t bl_brightness_min = 0;
static const uint64_t bl_brightness_max = 1024;
static const uint64_t bl_nits_min = 2;
static const uint64_t bl_nits_max = 500;
static uint64_t bl_nits_current = 300;
static const uint64_t bl_true = 1;

static const DarwinIOProperty darwin_dev_backlight_props[] = {
    {"IOClass", "AppleARMBacklight", DARWIN_IO_PROPERTY_STRING, sizeof("AppleARMBacklight") - 1},
    {"IOUserClientClass", "AppleARMBacklightUserClient", DARWIN_IO_PROPERTY_STRING,
     sizeof("AppleARMBacklightUserClient") - 1},
    {"backlight-enable", &bl_true, DARWIN_IO_PROPERTY_BOOL, 0},
    {"enable", &bl_true, DARWIN_IO_PROPERTY_BOOL, 0},
    {"brightness", &bl_brightness, DARWIN_IO_PROPERTY_NUMBER, sizeof(bl_brightness)},
    {"brightness-min", &bl_brightness_min, DARWIN_IO_PROPERTY_NUMBER, sizeof(bl_brightness_min)},
    {"brightness-max", &bl_brightness_max, DARWIN_IO_PROPERTY_NUMBER, sizeof(bl_brightness_max)},
    {"linear-brightness", &bl_brightness, DARWIN_IO_PROPERTY_NUMBER, sizeof(bl_brightness)},
    {"linear-brightness-min", &bl_brightness_min, DARWIN_IO_PROPERTY_NUMBER, sizeof(bl_brightness_min)},
    {"linear-brightness-max", &bl_brightness_max, DARWIN_IO_PROPERTY_NUMBER, sizeof(bl_brightness_max)},
    {"nits-min", &bl_nits_min, DARWIN_IO_PROPERTY_NUMBER, sizeof(bl_nits_min)},
    {"nits-max", &bl_nits_max, DARWIN_IO_PROPERTY_NUMBER, sizeof(bl_nits_max)},
    {"nits-current", &bl_nits_current, DARWIN_IO_PROPERTY_NUMBER, sizeof(bl_nits_current)},
};

DarwinDevicePropertyTable darwin_device_backlight_properties(void) {
    return (DarwinDevicePropertyTable){
        .properties = darwin_dev_backlight_props,
        .count = sizeof(darwin_dev_backlight_props) / sizeof(DarwinIOProperty),
    };
}

int darwin_device_backlight_conforms(const char *class_name) {
    return !strcmp(class_name, "AppleARMBacklight") ||
           !strcmp(class_name, "AppleBacklightDisplay") ||
           !strcmp(class_name, "IODisplayParameterHandler") ||
           !strcmp(class_name, "IODisplay") ||
           !strcmp(class_name, "IOService") ||
           !strcmp(class_name, "IORegistryEntry") ||
           !strcmp(class_name, "OSObject");
}

uint32_t darwin_device_backlight_call_method(const DarwinIOMethod *method,
                                             uint8_t *out_struct, size_t out_struct_cap, size_t *out_struct_size,
                                             uint64_t *out_scalars, uint32_t *out_scalar_count) {
    if (out_struct_size) *out_struct_size = 0;
    if (out_scalar_count) *out_scalar_count = 0;
    if (!method) return DARWIN_IO_RETURN_BAD_ARGUMENT;

    // Update virtual brightness when a scalar setter is invoked (selector 1/2), and return
    // current brightness / nits on scalar queries.
    if (method->scalar_count >= 1 && method->scalars) {
        uint64_t val = 0;
        memcpy(&val, method->scalars, sizeof(val));
        if (val <= bl_brightness_max) {
            bl_brightness = val;
            bl_nits_current = bl_nits_min + (val * (bl_nits_max - bl_nits_min)) / bl_brightness_max;
        }
    }
    if (out_scalars && out_scalar_count && method->output_scalars) {
        memset(out_scalars, 0, method->output_scalars * sizeof(uint64_t));
        out_scalars[0] = bl_brightness;
        if (method->output_scalars >= 2) out_scalars[1] = bl_nits_current;
        *out_scalar_count = method->output_scalars;
    }
    if (out_struct && out_struct_size && method->output_size && method->output_size <= out_struct_cap) {
        memset(out_struct, 0, method->output_size);
        *out_struct_size = method->output_size;
    }
    return 0;
}

// ============================================================================
// 2. Virtual Ambient Light Sensor (VMIAAmbientLightSensor / IOHIDEventService)
// ============================================================================

static const uint64_t als_usage_page = 0xff00; // kHIDPage_AppleVendor
static const uint64_t als_usage = 4;           // kHIDUsage_AppleVendor_ALS
static const uint64_t als_vendor = 0x1234;
static const uint64_t als_product = 3;
static const uint64_t als_location_id = 0x102;
static const uint64_t als_true = 1;
static const uint64_t als_report_interval = 250000;
static const uint64_t als_lux = 300;
static const uint64_t als_color_temp = 6500;

static const DarwinIOProperty als_usage_pair[] = {
    {"DeviceUsagePage", &als_usage_page, DARWIN_IO_PROPERTY_NUMBER, sizeof(als_usage_page)},
    {"DeviceUsage", &als_usage, DARWIN_IO_PROPERTY_NUMBER, sizeof(als_usage)},
};
static const DarwinIOProperty als_usage_pairs[] = {
    {NULL, als_usage_pair, DARWIN_IO_PROPERTY_DICT, sizeof(als_usage_pair) / sizeof(DarwinIOProperty)},
};

static const DarwinIOProperty darwin_dev_als_props[] = {
    {"IOClass", "VMIAAmbientLightSensor", DARWIN_IO_PROPERTY_STRING, sizeof("VMIAAmbientLightSensor") - 1},
    {"IOProviderClass", "IOHIDDevice", DARWIN_IO_PROPERTY_STRING, sizeof("IOHIDDevice") - 1},
    {"LocationID", &als_location_id, DARWIN_IO_PROPERTY_NUMBER, sizeof(als_location_id)},
    {"PrimaryUsagePage", &als_usage_page, DARWIN_IO_PROPERTY_NUMBER, sizeof(als_usage_page)},
    {"PrimaryUsage", &als_usage, DARWIN_IO_PROPERTY_NUMBER, sizeof(als_usage)},
    {"VendorID", &als_vendor, DARWIN_IO_PROPERTY_NUMBER, sizeof(als_vendor)},
    {"ProductID", &als_product, DARWIN_IO_PROPERTY_NUMBER, sizeof(als_product)},
    {"Built-In", &als_true, DARWIN_IO_PROPERTY_BOOL, 0},
    {"Transport", "Virtual", DARWIN_IO_PROPERTY_STRING, sizeof("Virtual") - 1},
    {"Product", "VMIA Ambient Light Sensor", DARWIN_IO_PROPERTY_STRING, sizeof("VMIA Ambient Light Sensor") - 1},
    {"HIDServiceSupport", &als_true, DARWIN_IO_PROPERTY_BOOL, 0},
    {"SensorPropertyReportingState", &als_true, DARWIN_IO_PROPERTY_NUMBER, sizeof(als_true)},
    {"ReportInterval", &als_report_interval, DARWIN_IO_PROPERTY_NUMBER, sizeof(als_report_interval)},
    {"AmbientLightLux", &als_lux, DARWIN_IO_PROPERTY_NUMBER, sizeof(als_lux)},
    {"ColorTemperature", &als_color_temp, DARWIN_IO_PROPERTY_NUMBER, sizeof(als_color_temp)},
    {"DeviceUsagePairs", als_usage_pairs, DARWIN_IO_PROPERTY_ARRAY,
     sizeof(als_usage_pairs) / sizeof(DarwinIOProperty)},
    {"IOUserClientClass", "IOHIDEventServiceUserClient", DARWIN_IO_PROPERTY_STRING,
     sizeof("IOHIDEventServiceUserClient") - 1},
};

DarwinDevicePropertyTable darwin_device_als_properties(void) {
    return (DarwinDevicePropertyTable){
        .properties = darwin_dev_als_props,
        .count = sizeof(darwin_dev_als_props) / sizeof(DarwinIOProperty),
    };
}

int darwin_device_als_conforms(const char *class_name) {
    return !strcmp(class_name, "VMIAAmbientLightSensor") ||
           !strcmp(class_name, "AppleSPU") ||
           !strcmp(class_name, "IOHIDEventService") ||
           !strcmp(class_name, "IOHIDDevice") ||
           !strcmp(class_name, "IOService") ||
           !strcmp(class_name, "IORegistryEntry") ||
           !strcmp(class_name, "OSObject");
}
