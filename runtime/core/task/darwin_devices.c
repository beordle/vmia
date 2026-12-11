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

// ============================================================================
// 3. Virtual VirtIO Sound Device (AppleVirtIOSound + AppleVirtIOSoundUserClient)
//    Matched natively by Apple's built-in /System/Library/Audio/Plug-Ins/HAL/AppleVirtIOSound.driver
//    with zero rootfs modifications.
// ============================================================================

static const uint64_t vsnd_jack_count = 0;
static const uint64_t vsnd_stream_count = 2; // 0 = Output (Speaker), 1 = Input (Microphone)
static const uint64_t vsnd_chmap_count = 0;

static const DarwinIOProperty darwin_dev_virtio_sound_props[] = {
    {"IOClass", "AppleVirtIOSound", DARWIN_IO_PROPERTY_STRING, sizeof("AppleVirtIOSound") - 1},
    {"IOUserClientClass", "AppleVirtIOSoundUserClient", DARWIN_IO_PROPERTY_STRING,
     sizeof("AppleVirtIOSoundUserClient") - 1},
    {"AVIOSoundJackCountKey", &vsnd_jack_count, DARWIN_IO_PROPERTY_NUMBER, sizeof(vsnd_jack_count)},
    {"AVIOSoundStreamCountKey", &vsnd_stream_count, DARWIN_IO_PROPERTY_NUMBER, sizeof(vsnd_stream_count)},
    {"AVIOSoundChannelMapCountKey", &vsnd_chmap_count, DARWIN_IO_PROPERTY_NUMBER, sizeof(vsnd_chmap_count)},
};

DarwinDevicePropertyTable darwin_device_virtio_sound_properties(void) {
    return (DarwinDevicePropertyTable){
        .properties = darwin_dev_virtio_sound_props,
        .count = sizeof(darwin_dev_virtio_sound_props) / sizeof(DarwinIOProperty),
    };
}

int darwin_device_virtio_sound_conforms(const char *class_name) {
    return !strcmp(class_name, "AppleVirtIOSound") ||
           !strcmp(class_name, "IOService") ||
           !strcmp(class_name, "IORegistryEntry") ||
           !strcmp(class_name, "OSObject");
}

// Standard 32-byte VirtIO Sound PCM info struct (virtio_snd_pcm_info).
typedef struct {
    uint32_t hda_fn_nid;
    uint32_t features;
    uint64_t formats;
    uint64_t rates;
    uint8_t direction;    // 0 = OUTPUT, 1 = INPUT
    uint8_t channels_min;
    uint8_t channels_max;
    uint8_t padding[5];
} VirtioSndPcmInfo;

_Static_assert(sizeof(VirtioSndPcmInfo) == 32, "virtio_snd_pcm_info size");

// 24-byte VirtIO Sound PCM set_params payload.
typedef struct {
    uint32_t buffer_bytes;
    uint32_t period_bytes;
    uint32_t features;
    uint8_t channels;
    uint8_t format;
    uint8_t rate;
    uint8_t padding;
    uint64_t reserved;
} VirtioSndPcmSetParams;

enum {
    VSND_SEL_PCM_INFO = 1,
    VSND_SEL_PCM_SET_PARAMS = 3,
    VSND_SEL_PCM_PREPARE = 4,
    VSND_SEL_PCM_START = 5,
    VSND_SEL_PCM_STOP = 6,
    VSND_SEL_PCM_RELEASE = 7,
    VSND_SEL_PCM_XFER = 8,

    VSND_FMT_S16 = 5,
    VSND_RATE_44100 = 6,
    VSND_RATE_48000 = 7,
};

typedef struct {
    uint32_t sample_rate;
    uint32_t channels;
    uint32_t host_stream;
    int running;
} VirtioSndStreamState;

static VirtioSndStreamState vsnd_streams[2] = {
    {.sample_rate = 48000, .channels = 2},
    {.sample_rate = 48000, .channels = 2},
};

uint32_t darwin_device_virtio_sound_call_method(const HostAudio *audio, const DarwinIOMethod *method,
                                                uint8_t *out_struct, size_t out_struct_cap, size_t *out_struct_size,
                                                uint64_t *out_scalars, uint32_t *out_scalar_count) {
    if (out_struct_size) *out_struct_size = 0;
    if (out_scalar_count) *out_scalar_count = 0;
    if (!method) return DARWIN_IO_RETURN_BAD_ARGUMENT;

    uint64_t stream_id = 0;
    if (method->scalar_count >= 1 && method->scalars) memcpy(&stream_id, method->scalars, sizeof(stream_id));

    if (method->selector == VSND_SEL_PCM_INFO) {
        if (stream_id >= 2 || !out_struct || out_struct_cap < sizeof(VirtioSndPcmInfo) ||
            method->output_size < sizeof(VirtioSndPcmInfo))
            return DARWIN_IO_RETURN_BAD_ARGUMENT;
        VirtioSndPcmInfo info = {
            .hda_fn_nid = 0,
            .features = 0,
            .formats = UINT64_C(1) << VSND_FMT_S16,
            .rates = (UINT64_C(1) << VSND_RATE_44100) | (UINT64_C(1) << VSND_RATE_48000),
            .direction = (uint8_t)stream_id, // 0 = OUTPUT, 1 = INPUT
            .channels_min = 2,
            .channels_max = 2,
        };
        memcpy(out_struct, &info, sizeof(info));
        if (out_struct_size) *out_struct_size = sizeof(info);
        return 0;
    }

    if (stream_id >= 2) return DARWIN_IO_RETURN_BAD_ARGUMENT;
    VirtioSndStreamState *st = &vsnd_streams[stream_id];

    if (method->selector == VSND_SEL_PCM_SET_PARAMS) {
        if (method->input && method->input_size >= 16) {
            VirtioSndPcmSetParams params = {0};
            size_t copy = method->input_size < sizeof(params) ? method->input_size : sizeof(params);
            memcpy(&params, method->input, copy);
            st->channels = (params.channels == 1 || params.channels == 2) ? params.channels : 2;
            st->sample_rate = params.rate == VSND_RATE_44100 ? 44100u : 48000u;
        }
        return 0;
    }

    if (method->selector == VSND_SEL_PCM_PREPARE) {
        if (audio && !st->host_stream) {
            int64_t id = 0;
            if (stream_id == 0 && audio->open)
                id = audio->open(audio->ctx, st->sample_rate, st->channels, 16);
            else if (stream_id == 1 && audio->open_input)
                id = audio->open_input(audio->ctx, st->sample_rate, st->channels, 16);
            if (id > 0) st->host_stream = (uint32_t)id;
        }
        return 0;
    }

    if (method->selector == VSND_SEL_PCM_START) {
        st->running = 1;
        return 0;
    }

    if (method->selector == VSND_SEL_PCM_STOP) {
        st->running = 0;
        return 0;
    }

    if (method->selector == VSND_SEL_PCM_RELEASE) {
        st->running = 0;
        if (audio && st->host_stream) {
            if (stream_id == 0 && audio->close) audio->close(audio->ctx, st->host_stream);
            else if (stream_id == 1 && audio->close_input) audio->close_input(audio->ctx, st->host_stream);
            st->host_stream = 0;
        }
        return 0;
    }

    if (method->selector == VSND_SEL_PCM_XFER) {
        if (stream_id == 0 && audio && audio->write && method->input && method->input_size) {
            if (!st->host_stream && audio->open) {
                int64_t id = audio->open(audio->ctx, st->sample_rate, st->channels, 16);
                if (id > 0) st->host_stream = (uint32_t)id;
            }
            if (st->host_stream) (void)audio->write(audio->ctx, st->host_stream, method->input, method->input_size);
        } else if (stream_id == 1 && out_struct && method->output_size && method->output_size <= out_struct_cap) {
            size_t got = 0;
            if (audio && audio->read) {
                if (!st->host_stream && audio->open_input) {
                    int64_t id = audio->open_input(audio->ctx, st->sample_rate, st->channels, 16);
                    if (id > 0) st->host_stream = (uint32_t)id;
                }
                if (st->host_stream) {
                    int64_t n = audio->read(audio->ctx, st->host_stream, out_struct, method->output_size);
                    if (n > 0) got = (size_t)n;
                }
            }
            if (got < method->output_size) memset(out_struct + got, 0, method->output_size - got);
            if (out_struct_size) *out_struct_size = method->output_size;
        }
        return 0;
    }

    if (out_scalars && out_scalar_count && method->output_scalars) {
        memset(out_scalars, 0, method->output_scalars * sizeof(uint64_t));
        *out_scalar_count = method->output_scalars;
    }
    if (out_struct && out_struct_size && method->output_size && method->output_size <= out_struct_cap) {
        memset(out_struct, 0, method->output_size);
        *out_struct_size = method->output_size;
    }
    return 0;
}
