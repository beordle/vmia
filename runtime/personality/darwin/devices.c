#include "personality/darwin/devices.h"
#include "core/instance/instance.h"
#include "personality/darwin/syscall.h"
#include "personality/darwin/shared.h"

#include <stdatomic.h>
#include <string.h>

static void darwin_dev_lock(KernelDarwinDevices *dev) {
    if (!dev) return;
    uint32_t expected = 0;
    while (!atomic_compare_exchange_weak_explicit(&dev->lock, &expected, 1u,
                                                  memory_order_acquire, memory_order_relaxed))
        expected = 0;
}

static void darwin_dev_unlock(KernelDarwinDevices *dev) {
    if (!dev) return;
    atomic_store_explicit(&dev->lock, 0u, memory_order_release);
}

// ============================================================================
// 1. Virtual Display Backlight (AppleARMBacklight)
// ============================================================================

static const uint64_t bl_brightness_default = 512;
static const uint64_t bl_brightness_min = 0;
static const uint64_t bl_brightness_max = 1024;
static const uint64_t bl_nits_min = 2;
static const uint64_t bl_nits_max = 500;
static const uint64_t bl_nits_default = 300;
static const uint64_t bl_true = 1;

static const DarwinIOProperty darwin_dev_backlight_props[] = {
    {"IOClass", "AppleARMBacklight", DARWIN_IO_PROPERTY_STRING, sizeof("AppleARMBacklight") - 1},
    {"IOUserClientClass", "AppleARMBacklightUserClient", DARWIN_IO_PROPERTY_STRING,
     sizeof("AppleARMBacklightUserClient") - 1},
    {"backlight-enable", &bl_true, DARWIN_IO_PROPERTY_BOOL, 0},
    {"enable", &bl_true, DARWIN_IO_PROPERTY_BOOL, 0},
    {"brightness", &bl_brightness_default, DARWIN_IO_PROPERTY_NUMBER, sizeof(bl_brightness_default)},
    {"brightness-min", &bl_brightness_min, DARWIN_IO_PROPERTY_NUMBER, sizeof(bl_brightness_min)},
    {"brightness-max", &bl_brightness_max, DARWIN_IO_PROPERTY_NUMBER, sizeof(bl_brightness_max)},
    {"linear-brightness", &bl_brightness_default, DARWIN_IO_PROPERTY_NUMBER, sizeof(bl_brightness_default)},
    {"linear-brightness-min", &bl_brightness_min, DARWIN_IO_PROPERTY_NUMBER, sizeof(bl_brightness_min)},
    {"linear-brightness-max", &bl_brightness_max, DARWIN_IO_PROPERTY_NUMBER, sizeof(bl_brightness_max)},
    {"nits-min", &bl_nits_min, DARWIN_IO_PROPERTY_NUMBER, sizeof(bl_nits_min)},
    {"nits-max", &bl_nits_max, DARWIN_IO_PROPERTY_NUMBER, sizeof(bl_nits_max)},
    {"nits-current", &bl_nits_default, DARWIN_IO_PROPERTY_NUMBER, sizeof(bl_nits_default)},
};

const DarwinIOProperty *darwin_device_backlight_get(const KernelDarwinDevices *dev, const char *key,
                                                    DarwinIOProperty *storage) {
    if (!key) return NULL;
    if (dev && dev->bl_initialized && storage) {
        if (!strcmp(key, "brightness") || !strcmp(key, "linear-brightness")) {
            *storage = (DarwinIOProperty){key, &dev->bl_brightness, DARWIN_IO_PROPERTY_NUMBER,
                                          sizeof(dev->bl_brightness)};
            return storage;
        }
        if (!strcmp(key, "nits-current")) {
            *storage = (DarwinIOProperty){key, &dev->bl_nits_current, DARWIN_IO_PROPERTY_NUMBER,
                                          sizeof(dev->bl_nits_current)};
            return storage;
        }
    }
    size_t count = sizeof(darwin_dev_backlight_props) / sizeof(DarwinIOProperty);
    for (size_t i = 0; i < count; ++i)
        if (!strcmp(darwin_dev_backlight_props[i].key, key)) return &darwin_dev_backlight_props[i];
    return NULL;
}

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

uint32_t darwin_device_backlight_call_method(KernelDarwinDevices *dev, const DarwinIOMethod *method,
                                             uint8_t *out_struct, size_t out_struct_cap, size_t *out_struct_size,
                                             uint64_t *out_scalars, uint32_t *out_scalar_count) {
    if (out_struct_size) *out_struct_size = 0;
    if (out_scalar_count) *out_scalar_count = 0;
    if (!method) return DARWIN_IO_RETURN_BAD_ARGUMENT;

    uint64_t brightness = bl_brightness_default;
    uint64_t nits = bl_nits_default;
    darwin_dev_lock(dev);
    if (dev && dev->bl_initialized) {
        brightness = dev->bl_brightness;
        nits = dev->bl_nits_current;
    }
    // Update virtual brightness when a scalar setter is invoked (selector 1/2), and return
    // current brightness / nits on scalar queries.
    if (method->scalar_count >= 1 && method->scalars) {
        uint64_t val = 0;
        memcpy(&val, method->scalars, sizeof(val));
        if (val <= bl_brightness_max) {
            brightness = val;
            nits = bl_nits_min + (val * (bl_nits_max - bl_nits_min)) / bl_brightness_max;
            if (dev) {
                dev->bl_brightness = brightness;
                dev->bl_nits_current = nits;
                dev->bl_initialized = 1;
            }
        }
    }
    darwin_dev_unlock(dev);
    if (out_scalars && out_scalar_count && method->output_scalars) {
        memset(out_scalars, 0, method->output_scalars * sizeof(uint64_t));
        out_scalars[0] = brightness;
        if (method->output_scalars >= 2) out_scalars[1] = nits;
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

uint32_t darwin_device_virtio_sound_call_method(KernelDarwinDevices *dev, const HostAudio *audio,
                                                const DarwinIOMethod *method,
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

    if (stream_id >= KERNEL_DARWIN_VSND_STREAMS) return DARWIN_IO_RETURN_BAD_ARGUMENT;
    KernelDarwinVsndStream local_stream = {.sample_rate = 48000, .channels = 2};
    KernelDarwinVsndStream *st = dev ? &dev->vsnd_streams[stream_id] : &local_stream;
    if (!st->sample_rate) st->sample_rate = 48000;
    if (!st->channels) st->channels = 2;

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


// ============================================================================
// 1. Platform Identity (IOPlatformExpertDevice)
// ============================================================================

// Core-only instances without a Darwin supervisor still have one coherent identity.
static const KernelDarwinIdentity default_identity = {
    .platform = {0, 0, 0, 0, 0, 0, 0x10, 0, 0x80, 0, 0x02, 0x56, 0x4d, 0x49, 0x41, 0x01},
    .platform_string = "00000000-0000-1000-8000-02564D494101",
    .boot_session = "00000000-0000-4000-8000-000000000001",
};

const KernelDarwinIdentity *darwin_device_identity(const KernelDarwinDevices *dev) {
    return dev && dev->identity.platform_string[0] ? &dev->identity : &default_identity;
}

static const char platform_compatible[] = "J375cAP\0Mac13,1\0AppleARM";

static const DarwinIOProperty darwin_dev_platform_props[] = {
    {"model", DARWIN_PLATFORM_MODEL, DARWIN_IO_PROPERTY_DATA, sizeof(DARWIN_PLATFORM_MODEL)},
    {"target-type", DARWIN_PLATFORM_TARGET_TYPE, DARWIN_IO_PROPERTY_DATA, sizeof(DARWIN_PLATFORM_TARGET_TYPE)},
    {"compatible", platform_compatible, DARWIN_IO_PROPERTY_DATA, sizeof(platform_compatible)},
    {"manufacturer", "Apple Inc.", DARWIN_IO_PROPERTY_DATA, sizeof("Apple Inc.")},
    {"product-name", "Mac Studio", DARWIN_IO_PROPERTY_STRING, sizeof("Mac Studio") - 1},
    {"IOPlatformUUID", default_identity.platform_string, DARWIN_IO_PROPERTY_STRING,
     sizeof(default_identity.platform_string) - 1},
    {"IOPlatformSerialNumber", "C02VM0000001", DARWIN_IO_PROPERTY_STRING, sizeof("C02VM0000001") - 1},
};

DarwinDevicePropertyTable darwin_device_platform_properties(void) {
    return (DarwinDevicePropertyTable){
        .properties = darwin_dev_platform_props,
        .count = sizeof(darwin_dev_platform_props) / sizeof(DarwinIOProperty),
    };
}

// ============================================================================
// 2. Virtual NVRAM (IODTNVRAM)
// ============================================================================

static const uint8_t nvram_audio_vol[] = {0x40};
static const uint8_t nvram_audio_db[] = {0x00};
static const uint8_t nvram_prev_lang[] = "en-US:0";
static const uint8_t nvram_csr_config[] = {0x00, 0x00, 0x00, 0x00};
static const uint8_t nvram_auto_boot[] = "true";

static const DarwinIOProperty darwin_dev_nvram_defaults[] = {
    {"IOClass", "IODTNVRAM", DARWIN_IO_PROPERTY_STRING, sizeof("IODTNVRAM") - 1},
    {"boot-args", "", DARWIN_IO_PROPERTY_STRING, 0},
    {"SystemAudioVolume", nvram_audio_vol, DARWIN_IO_PROPERTY_DATA, sizeof(nvram_audio_vol)},
    {"SystemAudioVolumeDB", nvram_audio_db, DARWIN_IO_PROPERTY_DATA, sizeof(nvram_audio_db)},
    {"prev-lang:kbd", nvram_prev_lang, DARWIN_IO_PROPERTY_DATA, sizeof(nvram_prev_lang) - 1},
    {"csr-active-config", nvram_csr_config, DARWIN_IO_PROPERTY_DATA, sizeof(nvram_csr_config)},
    {"auto-boot", nvram_auto_boot, DARWIN_IO_PROPERTY_DATA, sizeof(nvram_auto_boot) - 1},
};

DarwinDevicePropertyTable darwin_device_nvram_properties(void) {
    return (DarwinDevicePropertyTable){
        .properties = darwin_dev_nvram_defaults,
        .count = sizeof(darwin_dev_nvram_defaults) / sizeof(DarwinIOProperty),
    };
}

int darwin_device_nvram_conforms(const char *class_name) {
    return !strcmp(class_name, "IODTNVRAM") ||
           !strcmp(class_name, "IONVRAMController") ||
           !strcmp(class_name, "IOService") ||
           !strcmp(class_name, "IORegistryEntry") ||
           !strcmp(class_name, "OSObject");
}

const DarwinIOProperty *darwin_device_nvram_get(const KernelDarwinDevices *dev, const char *key,
                                                DarwinIOProperty *storage) {
    if (!key) return NULL;
    if (dev && storage) {
        for (size_t i = 0; i < KERNEL_DARWIN_NVRAM_MAX; ++i) {
            if (dev->nvram[i].used && !strcmp(dev->nvram[i].key, key)) {
                *storage = (DarwinIOProperty){
                    .key = dev->nvram[i].key,
                    .value = dev->nvram[i].value,
                    .type = dev->nvram[i].type,
                    .size = dev->nvram[i].size,
                };
                return storage;
            }
        }
    }
    size_t count = sizeof(darwin_dev_nvram_defaults) / sizeof(DarwinIOProperty);
    for (size_t i = 0; i < count; ++i) {
        if (!strcmp(darwin_dev_nvram_defaults[i].key, key))
            return &darwin_dev_nvram_defaults[i];
    }
    return NULL;
}

int darwin_device_nvram_set(KernelDarwinDevices *dev, const char *key,
                            const void *value, uint32_t type, uint32_t size) {
    if (!key || !*key) return -1;
    // Standard Apple sync/delete pseudo-keys succeed as no-ops.
    if (!strcmp(key, "IONVRAM-SYNCNOW-PROPERTY") || !strcmp(key, "IONVRAM-FORCESYNCNOW-PROPERTY"))
        return 0;
    if (!dev) return 0;
    size_t klen = strlen(key);
    if (klen >= KERNEL_DARWIN_NVRAM_KEY_MAX || size > KERNEL_DARWIN_NVRAM_VAL_MAX) return -1;

    darwin_dev_lock(dev);
    KernelDarwinNvramEntry *slot = NULL;
    for (size_t i = 0; i < KERNEL_DARWIN_NVRAM_MAX; ++i) {
        if (dev->nvram[i].used && !strcmp(dev->nvram[i].key, key)) {
            slot = &dev->nvram[i];
            break;
        }
        if (!slot && !dev->nvram[i].used) slot = &dev->nvram[i];
    }
    if (!slot) {
        darwin_dev_unlock(dev);
        return -1;
    }
    slot->used = 1;
    memcpy(slot->key, key, klen + 1);
    if (size && value) memcpy(slot->value, value, size);
    if (type == DARWIN_IO_PROPERTY_STRING && size < KERNEL_DARWIN_NVRAM_VAL_MAX) slot->value[size] = '\0';
    slot->type = type;
    slot->size = size;
    darwin_dev_unlock(dev);
    return 0;
}

size_t darwin_device_nvram_list(const KernelDarwinDevices *dev, DarwinIOProperty *out, size_t max_count) {
    size_t n = 0;
    size_t def_count = sizeof(darwin_dev_nvram_defaults) / sizeof(DarwinIOProperty);
    for (size_t i = 0; i < def_count && n < max_count; ++i) {
        DarwinIOProperty override = {0};
        int has_override = 0;
        if (dev) {
            for (size_t j = 0; j < KERNEL_DARWIN_NVRAM_MAX; ++j) {
                if (dev->nvram[j].used && !strcmp(dev->nvram[j].key, darwin_dev_nvram_defaults[i].key)) {
                    override = (DarwinIOProperty){
                        .key = dev->nvram[j].key,
                        .value = dev->nvram[j].value,
                        .type = dev->nvram[j].type,
                        .size = dev->nvram[j].size,
                    };
                    has_override = 1;
                    break;
                }
            }
        }
        out[n++] = has_override ? override : darwin_dev_nvram_defaults[i];
    }
    if (dev) {
        for (size_t j = 0; j < KERNEL_DARWIN_NVRAM_MAX && n < max_count; ++j) {
            if (!dev->nvram[j].used) continue;
            int is_default = 0;
            for (size_t i = 0; i < def_count; ++i) {
                if (!strcmp(dev->nvram[j].key, darwin_dev_nvram_defaults[i].key)) {
                    is_default = 1;
                    break;
                }
            }
            if (!is_default) {
                out[n++] = (DarwinIOProperty){
                    .key = dev->nvram[j].key,
                    .value = dev->nvram[j].value,
                    .type = dev->nvram[j].type,
                    .size = dev->nvram[j].size,
                };
            }
        }
    }
    return n;
}

// ============================================================================
// 3. Virtual Power Source / Smart Battery (AppleSmartBattery / IOPMPowerSource)
// ============================================================================

static const uint64_t ps_true = 1;
static const uint64_t ps_false = 0;
static const uint64_t ps_capacity_pct = 100;
static const uint64_t ps_raw_capacity = 5000;
static const uint64_t ps_cycle_count = 1;
static const uint64_t ps_voltage_mv = 12600;
static const uint64_t ps_amperage_ma = 0;
static const uint64_t ps_temperature = 3000; // 30.00 C
static const uint64_t ps_time_zero = 0;
static const uint64_t ps_time_unknown = 65535;
static const uint64_t ps_update_time = 1;
static const uint64_t ps_adapter_info = 0;

static const DarwinIOProperty darwin_dev_power_source_props[] = {
    {"IOClass", "AppleSmartBattery", DARWIN_IO_PROPERTY_STRING, sizeof("AppleSmartBattery") - 1},
    {"ExternalConnected", &ps_true, DARWIN_IO_PROPERTY_BOOL, 0},
    {"ExternalChargeCapable", &ps_true, DARWIN_IO_PROPERTY_BOOL, 0},
    {"BatteryInstalled", &ps_true, DARWIN_IO_PROPERTY_BOOL, 0},
    {"IsCharging", &ps_false, DARWIN_IO_PROPERTY_BOOL, 0},
    {"FullyCharged", &ps_true, DARWIN_IO_PROPERTY_BOOL, 0},
    {"AtWarnLevel", &ps_false, DARWIN_IO_PROPERTY_BOOL, 0},
    {"AtCriticalLevel", &ps_false, DARWIN_IO_PROPERTY_BOOL, 0},
    {"CurrentCapacity", &ps_capacity_pct, DARWIN_IO_PROPERTY_NUMBER, sizeof(ps_capacity_pct)},
    {"MaxCapacity", &ps_capacity_pct, DARWIN_IO_PROPERTY_NUMBER, sizeof(ps_capacity_pct)},
    {"DesignCapacity", &ps_raw_capacity, DARWIN_IO_PROPERTY_NUMBER, sizeof(ps_raw_capacity)},
    {"AppleRawCurrentCapacity", &ps_raw_capacity, DARWIN_IO_PROPERTY_NUMBER, sizeof(ps_raw_capacity)},
    {"AppleRawMaxCapacity", &ps_raw_capacity, DARWIN_IO_PROPERTY_NUMBER, sizeof(ps_raw_capacity)},
    {"NominalChargeCapacity", &ps_raw_capacity, DARWIN_IO_PROPERTY_NUMBER, sizeof(ps_raw_capacity)},
    {"CycleCount", &ps_cycle_count, DARWIN_IO_PROPERTY_NUMBER, sizeof(ps_cycle_count)},
    {"Voltage", &ps_voltage_mv, DARWIN_IO_PROPERTY_NUMBER, sizeof(ps_voltage_mv)},
    {"Amperage", &ps_amperage_ma, DARWIN_IO_PROPERTY_NUMBER, sizeof(ps_amperage_ma)},
    {"InstantAmperage", &ps_amperage_ma, DARWIN_IO_PROPERTY_NUMBER, sizeof(ps_amperage_ma)},
    {"Temperature", &ps_temperature, DARWIN_IO_PROPERTY_NUMBER, sizeof(ps_temperature)},
    {"TimeRemaining", &ps_time_zero, DARWIN_IO_PROPERTY_NUMBER, sizeof(ps_time_zero)},
    {"AvgTimeToEmpty", &ps_time_unknown, DARWIN_IO_PROPERTY_NUMBER, sizeof(ps_time_unknown)},
    {"AvgTimeToFull", &ps_time_zero, DARWIN_IO_PROPERTY_NUMBER, sizeof(ps_time_zero)},
    {"UpdateTime", &ps_update_time, DARWIN_IO_PROPERTY_NUMBER, sizeof(ps_update_time)},
    {"AdapterInfo", &ps_adapter_info, DARWIN_IO_PROPERTY_NUMBER, sizeof(ps_adapter_info)},
    {"BatterySerialNumber", "VMIA-BATT-0001", DARWIN_IO_PROPERTY_STRING, sizeof("VMIA-BATT-0001") - 1},
    {"DeviceName", "VMIA Virtual Battery", DARWIN_IO_PROPERTY_STRING, sizeof("VMIA Virtual Battery") - 1},
    {"Manufacturer", "VMIA", DARWIN_IO_PROPERTY_STRING, sizeof("VMIA") - 1},
};

DarwinDevicePropertyTable darwin_device_power_source_properties(void) {
    return (DarwinDevicePropertyTable){
        .properties = darwin_dev_power_source_props,
        .count = sizeof(darwin_dev_power_source_props) / sizeof(DarwinIOProperty),
    };
}

int darwin_device_power_source_conforms(const char *class_name) {
    return !strcmp(class_name, "AppleSmartBattery") ||
           !strcmp(class_name, "IOPMPowerSource") ||
           !strcmp(class_name, "IOService") ||
           !strcmp(class_name, "IORegistryEntry") ||
           !strcmp(class_name, "OSObject");
}

// ============================================================================
// 4. Virtual System Management Controller (AppleSMC + AppleSMCClient)
// ============================================================================

static const uint64_t smc_pmu_primary = 1;
static const uint64_t smc_pmu_zero = 0;

static const DarwinIOProperty darwin_dev_smc_props[] = {
    {"IOClass", "AppleSMC", DARWIN_IO_PROPERTY_STRING, sizeof("AppleSMC") - 1},
    {"IOUserClientClass", "AppleSMCClient", DARWIN_IO_PROPERTY_STRING, sizeof("AppleSMCClient") - 1},
    {"smc-version", "2.0f1", DARWIN_IO_PROPERTY_STRING, sizeof("2.0f1") - 1},
    {"IOPMUPrimary", &smc_pmu_primary, DARWIN_IO_PROPERTY_NUMBER, sizeof(smc_pmu_primary)},
    {"IOPMUBootDebug", &smc_pmu_zero, DARWIN_IO_PROPERTY_NUMBER, sizeof(smc_pmu_zero)},
    {"IOPMUBootErrorStage", &smc_pmu_zero, DARWIN_IO_PROPERTY_NUMBER, sizeof(smc_pmu_zero)},
};

DarwinDevicePropertyTable darwin_device_smc_properties(void) {
    return (DarwinDevicePropertyTable){
        .properties = darwin_dev_smc_props,
        .count = sizeof(darwin_dev_smc_props) / sizeof(DarwinIOProperty),
    };
}

int darwin_device_smc_conforms(const char *class_name) {
    return !strcmp(class_name, "AppleSMC") ||
           !strcmp(class_name, "AppleSMCKeys") ||
           !strcmp(class_name, "IOService") ||
           !strcmp(class_name, "IORegistryEntry") ||
           !strcmp(class_name, "OSObject");
}

// AppleSMCClient SMCKeyData_t structure (80-byte legacy V1 header + up to 120 bytes payload = 168 bytes on macOS 26 libSMC.dylib).
typedef struct {
    uint8_t major;
    uint8_t minor;
    uint8_t build;
    uint8_t reserved;
    uint16_t release;
} SMCKeyDataVers;

typedef struct {
    uint16_t version;
    uint16_t length;
    uint32_t cpuPLimit;
    uint32_t gpuPLimit;
    uint32_t memPLimit;
} SMCKeyDataPLimitData;

typedef struct {
    uint32_t dataSize;
    uint32_t dataType;
    uint8_t dataAttributes;
} SMCKeyDataKeyInfo;

typedef struct {
    uint32_t key;
    SMCKeyDataVers vers;
    SMCKeyDataPLimitData pLimitData;
    SMCKeyDataKeyInfo keyInfo;
    uint8_t result;
    uint8_t status;
    uint8_t data8;
    uint32_t data32;
    uint8_t bytes[120];
} SMCKeyData;

_Static_assert(sizeof(SMCKeyData) == 168, "AppleSMCClient SMCKeyData_t size");

enum {
    SMC_KEY_DATA_LEGACY_SIZE = 80,

    SMC_SELECTOR_OPEN = 0,
    SMC_SELECTOR_CLOSE = 1,
    SMC_SELECTOR_HANDLE_YPC_EVENT = 2,

    SMC_CMD_READ_KEY = 5,
    SMC_CMD_WRITE_KEY = 6,
    SMC_CMD_GET_KEY_FROM_INDEX = 8,
    SMC_CMD_GET_KEY_INFO = 9,

    SMC_RESULT_OK = 0x00,
    SMC_RESULT_KEY_NOT_FOUND = 0x84,
    // libSMC.dylib :: SMCGetKeyFromIndex maps out.result == 0xb8 to return code -4 (end of key table).
    SMC_RESULT_INDEX_OUT_OF_RANGE = 0xb8,
};

#define SMC_FOURCC(a, b, c, d) \
    (((uint32_t)(uint8_t)(a) << 24) | ((uint32_t)(uint8_t)(b) << 16) | \
     ((uint32_t)(uint8_t)(c) << 8) | (uint32_t)(uint8_t)(d))

typedef struct {
    uint32_t key;
    uint32_t data_type;
    uint32_t data_size;
    uint8_t data_attrs;
    uint8_t value[8];
} DarwinSmcKeyEntry;

static const DarwinSmcKeyEntry darwin_smc_keys[] = {
    // Key count (#KEY) — patched dynamically on read
    {SMC_FOURCC('#', 'K', 'E', 'Y'), SMC_FOURCC('u', 'i', '3', '2'), 4, 0x80, {0, 0, 0, 16}},
    // SMC firmware revision
    {SMC_FOURCC('R', 'E', 'V', ' '), SMC_FOURCC('{', 'r', 'e', 'v'), 6, 0x80, {2, 0, 0x0f, 0, 0, 1}},
    // Fan count (0 = fanless)
    {SMC_FOURCC('F', 'N', 'u', 'm'), SMC_FOURCC('u', 'i', '8', ' '), 1, 0x80, {0}},
    // AC / Battery flags
    {SMC_FOURCC('A', 'C', 'I', 'N'), SMC_FOURCC('f', 'l', 'a', 'g'), 1, 0x80, {1}},
    {SMC_FOURCC('A', 'C', 'E', 'N'), SMC_FOURCC('f', 'l', 'a', 'g'), 1, 0x80, {1}},
    {SMC_FOURCC('B', 'A', 'T', 'P'), SMC_FOURCC('f', 'l', 'a', 'g'), 1, 0x80, {0}},
    {SMC_FOURCC('B', 'N', 'u', 'm'), SMC_FOURCC('u', 'i', '8', ' '), 1, 0x80, {1}},
    {SMC_FOURCC('C', 'H', '0', 'B'), SMC_FOURCC('h', 'e', 'x', '_'), 1, 0xc0, {0}},
    // Clamshell lid open (0 = open)
    {SMC_FOURCC('M', 'S', 'L', 'D'), SMC_FOURCC('u', 'i', '8', ' '), 1, 0x80, {0}},
    // Thermal sensors (35.0f IEEE-754 little-endian: 0x420c0000 -> 00 00 0c 42)
    {SMC_FOURCC('T', 'C', '0', 'P'), SMC_FOURCC('f', 'l', 't', ' '), 4, 0x80, {0x00, 0x00, 0x0c, 0x42}},
    {SMC_FOURCC('T', 'p', '0', '1'), SMC_FOURCC('f', 'l', 't', ' '), 4, 0x80, {0x00, 0x00, 0x0c, 0x42}},
    {SMC_FOURCC('T', 's', '0', 'P'), SMC_FOURCC('f', 'l', 't', ' '), 4, 0x80, {0x00, 0x00, 0x0c, 0x42}},
    // System power draw (5.0f IEEE-754 little-endian: 0x40a00000 -> 00 00 a0 40)
    {SMC_FOURCC('P', 'D', 'T', 'R'), SMC_FOURCC('f', 'l', 't', ' '), 4, 0x80, {0x00, 0x00, 0xa0, 0x40}},
    {SMC_FOURCC('P', 'S', 'T', 'R'), SMC_FOURCC('f', 'l', 't', ' '), 4, 0x80, {0x00, 0x00, 0xa0, 0x40}},
    // Watchdog timer keys (writable by watchdogd)
    {SMC_FOURCC('O', 'S', 'W', 'D'), SMC_FOURCC('u', 'i', '1', '6'), 2, 0xc0, {0, 0}},
    {SMC_FOURCC('W', 'D', 'T', '0'), SMC_FOURCC('u', 'i', '3', '2'), 4, 0xc0, {0, 0, 0, 0}},
};

_Static_assert(sizeof(darwin_smc_keys) / sizeof(darwin_smc_keys[0]) <= KERNEL_DARWIN_SMC_KEYS_MAX,
               "SMC key table fits in KernelDarwinDevices");

static int darwin_smc_find_key_index(uint32_t key) {
    size_t count = sizeof(darwin_smc_keys) / sizeof(darwin_smc_keys[0]);
    for (size_t i = 0; i < count; ++i) {
        if (darwin_smc_keys[i].key == key) return (int)i;
    }
    return -1;
}

uint32_t darwin_device_smc_call_method(KernelDarwinDevices *dev, const DarwinIOMethod *method,
                                       uint8_t *out_struct, size_t out_struct_cap, size_t *out_struct_size,
                                       uint64_t *out_scalars, uint32_t *out_scalar_count) {
    if (out_struct_size) *out_struct_size = 0;
    if (out_scalar_count) *out_scalar_count = 0;
    if (!method) return DARWIN_IO_RETURN_BAD_ARGUMENT;

    if (method->selector == SMC_SELECTOR_OPEN || method->selector == SMC_SELECTOR_CLOSE) {
        if (out_scalars && out_scalar_count && method->output_scalars) {
            memset(out_scalars, 0, method->output_scalars * sizeof(uint64_t));
            *out_scalar_count = method->output_scalars;
        }
        return 0;
    }

    if (method->selector == SMC_SELECTOR_HANDLE_YPC_EVENT) {
        if (method->input_size < SMC_KEY_DATA_LEGACY_SIZE || !method->input ||
            !out_struct || out_struct_cap < SMC_KEY_DATA_LEGACY_SIZE ||
            method->output_size < SMC_KEY_DATA_LEGACY_SIZE) {
            return DARWIN_IO_RETURN_BAD_ARGUMENT;
        }
        SMCKeyData in, out;
        memset(&in, 0, sizeof(in));
        size_t in_copy = method->input_size < sizeof(in) ? method->input_size : sizeof(in);
        memcpy(&in, method->input, in_copy);
        memset(&out, 0, sizeof(out));
        out.key = in.key;
        out.data8 = in.data8;
        out.data32 = in.data32;

        size_t key_count = sizeof(darwin_smc_keys) / sizeof(darwin_smc_keys[0]);
        if (in.data8 == SMC_CMD_GET_KEY_FROM_INDEX) {
            if (in.data32 < key_count) {
                out.key = darwin_smc_keys[in.data32].key;
                out.result = SMC_RESULT_OK;
            } else {
                out.result = SMC_RESULT_INDEX_OUT_OF_RANGE;
            }
        } else if (in.data8 == SMC_CMD_GET_KEY_INFO) {
            int idx = darwin_smc_find_key_index(in.key);
            if (idx >= 0) {
                const DarwinSmcKeyEntry *entry = &darwin_smc_keys[idx];
                out.keyInfo.dataSize = entry->data_size;
                out.keyInfo.dataType = entry->data_type;
                out.keyInfo.dataAttributes = entry->data_attrs;
                out.result = SMC_RESULT_OK;
            } else {
                out.result = SMC_RESULT_KEY_NOT_FOUND;
            }
        } else if (in.data8 == SMC_CMD_READ_KEY) {
            int idx = darwin_smc_find_key_index(in.key);
            if (idx >= 0) {
                const DarwinSmcKeyEntry *entry = &darwin_smc_keys[idx];
                out.keyInfo.dataSize = entry->data_size;
                out.keyInfo.dataType = entry->data_type;
                out.keyInfo.dataAttributes = entry->data_attrs;
                if (entry->key == SMC_FOURCC('#', 'K', 'E', 'Y')) {
                    out.bytes[0] = (uint8_t)((key_count >> 24) & 0xff);
                    out.bytes[1] = (uint8_t)((key_count >> 16) & 0xff);
                    out.bytes[2] = (uint8_t)((key_count >> 8) & 0xff);
                    out.bytes[3] = (uint8_t)(key_count & 0xff);
                } else if (dev && dev->smc_override_valid[idx]) {
                    darwin_dev_lock(dev);
                    memcpy(out.bytes, dev->smc_override_value[idx], entry->data_size);
                    darwin_dev_unlock(dev);
                } else {
                    memcpy(out.bytes, entry->value, entry->data_size);
                }
                out.result = SMC_RESULT_OK;
            } else {
                out.result = SMC_RESULT_KEY_NOT_FOUND;
            }
        } else if (in.data8 == SMC_CMD_WRITE_KEY) {
            int idx = darwin_smc_find_key_index(in.key);
            if (idx >= 0 && dev && darwin_smc_keys[idx].data_size <= sizeof(dev->smc_override_value[idx])) {
                darwin_dev_lock(dev);
                memcpy(dev->smc_override_value[idx], in.bytes, darwin_smc_keys[idx].data_size);
                dev->smc_override_valid[idx] = 1;
                darwin_dev_unlock(dev);
            }
            out.result = SMC_RESULT_OK;
        } else {
            out.result = SMC_RESULT_OK;
        }

        size_t out_sz = sizeof(out);
        if (method->output_size < out_sz) out_sz = method->output_size;
        if (out_struct_cap < out_sz) out_sz = out_struct_cap;
        memcpy(out_struct, &out, out_sz);
        if (out_struct_size) *out_struct_size = out_sz;
        return 0;
    }

    // Other AppleSMC selectors (e.g. power/thermal notifications): succeed with zeroed output.
    if (out_struct && out_struct_size && method->output_size && method->output_size <= out_struct_cap) {
        memset(out_struct, 0, method->output_size);
        *out_struct_size = method->output_size;
    }
    if (out_scalars && out_scalar_count && method->output_scalars) {
        memset(out_scalars, 0, method->output_scalars * sizeof(uint64_t));
        *out_scalar_count = method->output_scalars;
    }
    return 0;
}

// ============================================================================
// 5. Virtual Network Interface (VMIAEthernetController + en0 IOEthernetInterface)
// ============================================================================

static const uint8_t net_mac_address[6] = {0x02, 0x56, 0x4d, 0x49, 0x41, 0x01}; // locally administered "VMIA\x01"
static const uint64_t net_link_status = 3;          // kIONetworkLinkValid | kIONetworkLinkActive
static const uint64_t net_link_speed = 1000000000;  // 1 Gbps
static const uint64_t net_true = 1;
static const uint64_t net_if_type_ether = 6;        // IFT_ETHER
static const uint64_t net_if_unit = 0;
static const uint64_t net_mtu = 1500;
static const uint64_t net_packet_filters = 0x11;

// Darwin NET_RT_IFLIST2 uses 4-byte aligned routing messages. The guest layout is
// independent of the host SDK. The virtual Ethernet identity matches IOKit above.
typedef struct {
    uint16_t size;
    uint8_t version, type;
    uint32_t addresses, flags;
    uint16_t index, reserved;
} DarwinRouteHeader;

typedef struct {
    DarwinRouteHeader header;
    uint8_t type, type_len, physical, address_len, header_len, reserved[3];
    uint32_t mtu, metric, baud, rx_units, rx_errors, tx_units, tx_errors, collisions, rx_bytes, tx_bytes;
    uint8_t other[48];
} DarwinInterfaceInfoV1;

_Static_assert(sizeof(DarwinInterfaceInfoV1) == 112 && offsetof(DarwinInterfaceInfoV1, rx_bytes) == 56,
               "Darwin if_msghdr");

typedef struct {
    DarwinRouteHeader header;
    uint32_t queue[4];
    uint8_t type, type_len, physical, address_len, header_len, reserved[3];
    uint32_t mtu, metric;
    uint64_t baud, rx_units, rx_errors, tx_units, tx_errors, collisions, rx_bytes, tx_bytes;
    uint8_t other[48];
} DarwinInterfaceInfo;

_Static_assert(sizeof(DarwinInterfaceInfo) == 160 && offsetof(DarwinInterfaceInfo, rx_bytes) == 96,
               "Darwin if_msghdr2");

static size_t interface_address(uint8_t *out, const KernelNetInterface *device, int ipv6, int loop) {
    unsigned family = ipv6 ? 30 : 2, length = ipv6 ? 28 : 16, offset = ipv6 ? 8 : 4;
    unsigned prefix = ipv6 ? device->ipv6_prefix : device->ipv4_prefix;
    const uint8_t *ip = ipv6 ? device->ipv6 : device->ipv4;
    unsigned mask_length = ipv6 ? 28 : offset + (prefix + 7) / 8;
    unsigned mask_padded = (mask_length + 3) & ~3u;
    unsigned size = 20 + mask_padded + 2 * length;
    // RTM_NEWADDR, RTA_NETMASK | RTA_IFA | RTA_BRD (destination on lo0).
    DarwinRouteHeader header = {(uint16_t)size, 5, 12, 0xa4, 1, (uint16_t)device->index, 0};
    memset(out, 0, size);
    memcpy(out, &header, sizeof(header));
    uint8_t *mask = out + 20, *local = mask + mask_padded, *peer = local + length;
    mask[0] = (uint8_t)mask_length;
    mask[1] = local[1] = peer[1] = (uint8_t)family;
    local[0] = peer[0] = (uint8_t)length;
    for (unsigned i = 0; i < prefix; ++i) mask[offset + i / 8] |= (uint8_t)(0x80 >> (i % 8));
    for (unsigned i = 0; i < (ipv6 ? 16u : 4u); ++i) {
        local[offset + i] = ip[i];
        peer[offset + i] = loop ? ip[i] : (uint8_t)(ip[i] | ~mask[offset + i]);
    }
    return size;
}

size_t darwin_device_iflist(struct Instance *instance, int family, int index, int v2, uint8_t *out) {
    KernelNetTraffic traffic[KNET_INTERFACES];
    kernel_net_snapshot(instance, traffic, NULL, NULL);
    size_t used = 0;
    for (unsigned i = 0; i < KNET_INTERFACES; i++) {
        const KernelNetInterface *device = &kernel_net_identity.interfaces[i];
        if (index && index != device->index) continue;
        int loop = i == KNET_LO;
        KernelNetCount rx = kernel_net_total(traffic + i, KNET_RX), tx = kernel_net_total(traffic + i, KNET_TX);
        uint8_t if_type = loop ? 24 : 6, addr_len = loop ? 0 : 6, hdr_len = loop ? 4 : 14;
        uint32_t if_flags = loop ? 0x8049u : 0x8843u;
        size_t hdr_size;
        if (v2) {
            DarwinInterfaceInfo info = {
                // RTM_IFINFO2, RTA_IFP, IFF_UP | RUNNING | MULTICAST and link-specific flags.
                .header = {sizeof(info) + 20, 5, 0x12, 0x10, if_flags, (uint16_t)device->index, 0},
                .type = if_type, .address_len = addr_len, .header_len = hdr_len,
                .mtu = device->mtu, .baud = loop ? 0 : net_link_speed, .rx_units = rx.units, .tx_units = tx.units,
                .rx_bytes = rx.bytes, .tx_bytes = tx.bytes,
            };
            memcpy(out + used, &info, sizeof(info));
            hdr_size = sizeof(info);
        } else {
            DarwinInterfaceInfoV1 info = {
                // RTM_IFINFO, RTA_IFP, IFF_UP | RUNNING | MULTICAST and link-specific flags.
                .header = {sizeof(info) + 20, 5, 0x0e, 0x10, if_flags, (uint16_t)device->index, 0},
                .type = if_type, .address_len = addr_len, .header_len = hdr_len,
                .mtu = device->mtu, .baud = loop ? 0 : (uint32_t)net_link_speed,
                .rx_units = (uint32_t)rx.units, .tx_units = (uint32_t)tx.units,
                .rx_bytes = (uint32_t)rx.bytes, .tx_bytes = (uint32_t)tx.bytes,
            };
            memcpy(out + used, &info, sizeof(info));
            hdr_size = sizeof(info);
        }
        uint8_t link[20] = {20, 18, (uint8_t)device->index, 0, if_type, 3, addr_len, 0};
        memcpy(link + 8, loop ? "lo0" : "en0", 3);
        if (!loop) memcpy(link + 11, net_mac_address, sizeof(net_mac_address));
        memcpy(out + used + hdr_size, link, sizeof(link));
        used += hdr_size + sizeof(link);
        if (!family || family == 2) used += interface_address(out + used, device, 0, loop);
        if ((!family || family == 30) && device->ipv6_prefix) used += interface_address(out + used, device, 1, loop);
    }
    return used;
}

static const DarwinIOProperty darwin_dev_net_ctrl_props[] = {
    {"IOClass", "VMIAEthernetController", DARWIN_IO_PROPERTY_STRING, sizeof("VMIAEthernetController") - 1},
    {"IOMACAddress", net_mac_address, DARWIN_IO_PROPERTY_DATA, sizeof(net_mac_address)},
    {"IOLinkStatus", &net_link_status, DARWIN_IO_PROPERTY_NUMBER, sizeof(net_link_status)},
    {"IOLinkSpeed", &net_link_speed, DARWIN_IO_PROPERTY_NUMBER, sizeof(net_link_speed)},
    {"IOModel", "VMIA Virtual Ethernet", DARWIN_IO_PROPERTY_STRING, sizeof("VMIA Virtual Ethernet") - 1},
    {"IOVendor", "VMIA", DARWIN_IO_PROPERTY_STRING, sizeof("VMIA") - 1},
    {"IOActiveMedium", "00000026", DARWIN_IO_PROPERTY_STRING, sizeof("00000026") - 1},
};

static const DarwinIOProperty darwin_dev_net_if_props[] = {
    {"IOClass", "IOEthernetInterface", DARWIN_IO_PROPERTY_STRING, sizeof("IOEthernetInterface") - 1},
    {"BSD Name", "en0", DARWIN_IO_PROPERTY_STRING, sizeof("en0") - 1},
    {"IOBuiltin", &net_true, DARWIN_IO_PROPERTY_BOOL, 0},
    {"IOPrimaryInterface", &net_true, DARWIN_IO_PROPERTY_BOOL, 0},
    {"IOInterfaceType", &net_if_type_ether, DARWIN_IO_PROPERTY_NUMBER, sizeof(net_if_type_ether)},
    {"IOInterfaceUnit", &net_if_unit, DARWIN_IO_PROPERTY_NUMBER, sizeof(net_if_unit)},
    {"IOMaxTransferUnit", &net_mtu, DARWIN_IO_PROPERTY_NUMBER, sizeof(net_mtu)},
    {"IOActivePacketFilters", &net_packet_filters, DARWIN_IO_PROPERTY_NUMBER, sizeof(net_packet_filters)},
    {"IOMACAddress", net_mac_address, DARWIN_IO_PROPERTY_DATA, sizeof(net_mac_address)},
};

DarwinDevicePropertyTable darwin_device_net_controller_properties(void) {
    return (DarwinDevicePropertyTable){
        .properties = darwin_dev_net_ctrl_props,
        .count = sizeof(darwin_dev_net_ctrl_props) / sizeof(DarwinIOProperty),
    };
}

DarwinDevicePropertyTable darwin_device_net_interface_properties(void) {
    return (DarwinDevicePropertyTable){
        .properties = darwin_dev_net_if_props,
        .count = sizeof(darwin_dev_net_if_props) / sizeof(DarwinIOProperty),
    };
}

int darwin_device_net_controller_conforms(const char *class_name) {
    return !strcmp(class_name, "VMIAEthernetController") ||
           !strcmp(class_name, "IOEthernetController") ||
           !strcmp(class_name, "IONetworkController") ||
           !strcmp(class_name, "IOService") ||
           !strcmp(class_name, "IORegistryEntry") ||
           !strcmp(class_name, "OSObject");
}

int darwin_device_net_interface_conforms(const char *class_name) {
    return !strcmp(class_name, "IOEthernetInterface") ||
           !strcmp(class_name, "IONetworkInterface") ||
           !strcmp(class_name, "IOService") ||
           !strcmp(class_name, "IORegistryEntry") ||
           !strcmp(class_name, "OSObject");
}

// ============================================================================
// Virtual Block Storage & APFS Volume (IOBlockStorageDevice + IOMedia disk1s1)
// ============================================================================

static const uint64_t stor_true = 1;
static const uint64_t stor_false = 0;
static const uint64_t stor_block_size = 4096;
static const uint64_t stor_size_bytes = UINT64_C(256) << 30;
static const uint64_t stor_bsd_major = 1;
static const uint64_t stor_bsd_minor = 1;
static const uint64_t stor_bsd_unit = 1;

// These are dictionaries on the provider. A medium inherits its icon by
// searching its ancestors in the IOService plane.
static const DarwinIOProperty storage_icon[] = {
    {"CFBundleIdentifier", "com.apple.iokit.IOStorageFamily", DARWIN_IO_PROPERTY_STRING, sizeof("com.apple.iokit.IOStorageFamily") - 1},
    {"IOBundleResourceFile", "Internal.icns", DARWIN_IO_PROPERTY_STRING, sizeof("Internal.icns") - 1},
};

static const DarwinIOProperty storage_protocol[] = {
    {"Physical Interconnect", "Virtual Interface", DARWIN_IO_PROPERTY_STRING, sizeof("Virtual Interface") - 1},
    {"Physical Interconnect Location", "Internal", DARWIN_IO_PROPERTY_STRING, sizeof("Internal") - 1},
};

static const DarwinIOProperty storage_device[] = {
    {"Product Name", "VMIA Virtual SSD", DARWIN_IO_PROPERTY_STRING, sizeof("VMIA Virtual SSD") - 1},
    {"Vendor Name", "VMIA", DARWIN_IO_PROPERTY_STRING, sizeof("VMIA") - 1},
    {"Medium Type", "Solid State", DARWIN_IO_PROPERTY_STRING, sizeof("Solid State") - 1},
};

static const DarwinIOProperty darwin_dev_storage_props[] = {
    {"IOClass", "VMIAVirtIOBlock", DARWIN_IO_PROPERTY_STRING, sizeof("VMIAVirtIOBlock") - 1},
    {"IOMediaIcon", storage_icon, DARWIN_IO_PROPERTY_DICT, sizeof(storage_icon) / sizeof(storage_icon[0])},
    {"Protocol Characteristics", storage_protocol, DARWIN_IO_PROPERTY_DICT, sizeof(storage_protocol) / sizeof(storage_protocol[0])},
    {"Device Characteristics", storage_device, DARWIN_IO_PROPERTY_DICT, sizeof(storage_device) / sizeof(storage_device[0])},
    {"Internal", &stor_true, DARWIN_IO_PROPERTY_BOOL, 0},
    {"Removable", &stor_false, DARWIN_IO_PROPERTY_BOOL, 0},
    {"Preferred Block Size", &stor_block_size, DARWIN_IO_PROPERTY_NUMBER, sizeof(stor_block_size)},
};

// The virtual boot volume is identified by this UUID in both getattrlist
// (16 bytes in network order) and the IOMedia registry (canonical string).
const uint8_t darwin_device_media_uuid[16] = {
    0, 0, 0, 0, 0, 0, 0x10, 0, 0x80, 0, 0x02, 0x56, 0x4d, 0x49, 0x41, 0x10,
};
static const char media_uuid_string[] = "00000000-0000-1000-8000-02564D494110";
static const uint64_t stor_role_data = 0x40; // APFS_VOL_ROLE_DATA

static const DarwinIOProperty darwin_dev_media_props[] = {
    {"IOClass", "AppleAPFSVolume", DARWIN_IO_PROPERTY_STRING, sizeof("AppleAPFSVolume") - 1},
    {"BSD Name", "disk1s1", DARWIN_IO_PROPERTY_STRING, sizeof("disk1s1") - 1},
    {"BSD Major", &stor_bsd_major, DARWIN_IO_PROPERTY_NUMBER, sizeof(stor_bsd_major)},
    {"BSD Minor", &stor_bsd_minor, DARWIN_IO_PROPERTY_NUMBER, sizeof(stor_bsd_minor)},
    {"BSD Unit", &stor_bsd_unit, DARWIN_IO_PROPERTY_NUMBER, sizeof(stor_bsd_unit)},
    {"RoleValue", &stor_role_data, DARWIN_IO_PROPERTY_NUMBER, sizeof(stor_role_data)},
    {"Content", "41504653-0000-11AA-AA11-00306543ECAC", DARWIN_IO_PROPERTY_STRING, sizeof("41504653-0000-11AA-AA11-00306543ECAC") - 1},
    {"Content Hint", "41504653-0000-11AA-AA11-00306543ECAC", DARWIN_IO_PROPERTY_STRING, sizeof("41504653-0000-11AA-AA11-00306543ECAC") - 1},
    {"FullName", "Macintosh HD", DARWIN_IO_PROPERTY_STRING, sizeof("Macintosh HD") - 1},
    {"CaseSensitive", &stor_false, DARWIN_IO_PROPERTY_BOOL, 0},
    {"UUID", media_uuid_string, DARWIN_IO_PROPERTY_STRING, sizeof(media_uuid_string) - 1},
    {"Size", &stor_size_bytes, DARWIN_IO_PROPERTY_NUMBER, sizeof(stor_size_bytes)},
    {"Preferred Block Size", &stor_block_size, DARWIN_IO_PROPERTY_NUMBER, sizeof(stor_block_size)},
    {"Leaf", &stor_true, DARWIN_IO_PROPERTY_BOOL, 0},
    {"Whole", &stor_false, DARWIN_IO_PROPERTY_BOOL, 0},
    {"Writable", &stor_true, DARWIN_IO_PROPERTY_BOOL, 0},
    {"Ejectable", &stor_false, DARWIN_IO_PROPERTY_BOOL, 0},
    {"Removable", &stor_false, DARWIN_IO_PROPERTY_BOOL, 0},
    {"Open", &stor_true, DARWIN_IO_PROPERTY_BOOL, 0},
};

DarwinDevicePropertyTable darwin_device_storage_device_properties(void) {
    return (DarwinDevicePropertyTable){
        .properties = darwin_dev_storage_props,
        .count = sizeof(darwin_dev_storage_props) / sizeof(DarwinIOProperty),
    };
}

DarwinDevicePropertyTable darwin_device_media_properties(void) {
    return (DarwinDevicePropertyTable){
        .properties = darwin_dev_media_props,
        .count = sizeof(darwin_dev_media_props) / sizeof(DarwinIOProperty),
    };
}

int darwin_device_storage_device_conforms(const char *class_name) {
    return !strcmp(class_name, "VMIAVirtIOBlock") ||
           !strcmp(class_name, "IOBlockStorageDevice") ||
           !strcmp(class_name, "IOBlockStorageDriver") ||
           !strcmp(class_name, "IOService") ||
           !strcmp(class_name, "IORegistryEntry") ||
           !strcmp(class_name, "OSObject");
}

int darwin_device_media_conforms(const char *class_name) {
    return !strcmp(class_name, "AppleAPFSVolume") ||
           !strcmp(class_name, "IOMedia") ||
           !strcmp(class_name, "IOStorage") ||
           !strcmp(class_name, "IOService") ||
           !strcmp(class_name, "IORegistryEntry") ||
           !strcmp(class_name, "OSObject");
}

// ============================================================================
// Virtual USB Host Controller, Bluetooth HCI, and Consumer Media-Keys HID
// ============================================================================

static const uint64_t usb_true = 1;
static const uint64_t usb_location_id = 0x01000000;
static const DarwinIOProperty darwin_dev_usb_props[] = {
    {"IOClass", "VMIAUSBHostController", DARWIN_IO_PROPERTY_STRING, sizeof("VMIAUSBHostController") - 1},
    {"locationID", &usb_location_id, DARWIN_IO_PROPERTY_NUMBER, sizeof(usb_location_id)},
    {"Built-In", &usb_true, DARWIN_IO_PROPERTY_BOOL, 0},
    {"USB Product Name", "VMIA Virtual USB Host Controller", DARWIN_IO_PROPERTY_STRING,
     sizeof("VMIA Virtual USB Host Controller") - 1},
};

static const uint64_t bt_powered = 0;
static const uint8_t bt_address[6] = {0x02, 0x56, 0x4d, 0x49, 0x41, 0x02};
static const DarwinIOProperty darwin_dev_bt_props[] = {
    {"IOClass", "VMIABluetoothHCI", DARWIN_IO_PROPERTY_STRING, sizeof("VMIABluetoothHCI") - 1},
    {"BluetoothDeviceAddressData", bt_address, DARWIN_IO_PROPERTY_DATA, sizeof(bt_address)},
    {"ControllerPowerState", &bt_powered, DARWIN_IO_PROPERTY_NUMBER, sizeof(bt_powered)},
    {"Transport", "Virtual", DARWIN_IO_PROPERTY_STRING, sizeof("Virtual") - 1},
};

static const uint64_t cons_usage_page = 0x0c;
static const uint64_t cons_usage = 0x01;
static const uint64_t cons_vendor = 0x1234;
static const uint64_t cons_product = 4;
static const uint64_t cons_location_id = 0x103;
static const uint64_t cons_true = 1;
static const uint64_t cons_report_interval = 8000;

static const DarwinIOProperty cons_usage_pair[] = {
    {"DeviceUsagePage", &cons_usage_page, DARWIN_IO_PROPERTY_NUMBER, sizeof(cons_usage_page)},
    {"DeviceUsage", &cons_usage, DARWIN_IO_PROPERTY_NUMBER, sizeof(cons_usage)},
};
static const DarwinIOProperty cons_usage_pairs[] = {
    {NULL, cons_usage_pair, DARWIN_IO_PROPERTY_DICT, sizeof(cons_usage_pair) / sizeof(DarwinIOProperty)},
};

// Standard USB HID Consumer Control report descriptor (Volume, Mute, Brightness, Media Transport).
static const uint8_t cons_report_descriptor[] = {
    0x05, 0x0c,       // Usage Page (Consumer)
    0x09, 0x01,       // Usage (Consumer Control)
    0xa1, 0x01,       // Collection (Application)
    0x15, 0x00,       // Logical Minimum (0)
    0x25, 0x01,       // Logical Maximum (1)
    0x75, 0x01,       // Report Size (1)
    0x95, 0x09,       // Report Count (9)
    0x09, 0xe9,       // Usage (Volume Increment)
    0x09, 0xea,       // Usage (Volume Decrement)
    0x09, 0xe2,       // Usage (Mute)
    0x09, 0x6f,       // Usage (Display Brightness Increment)
    0x09, 0x70,       // Usage (Display Brightness Decrement)
    0x09, 0xcd,       // Usage (Play/Pause)
    0x09, 0xb5,       // Usage (Scan Next Track)
    0x09, 0xb6,       // Usage (Scan Previous Track)
    0x09, 0xb8,       // Usage (Eject)
    0x81, 0x02,       // Input (Data, Var, Abs)
    0x75, 0x07,       // Report Size (7)
    0x95, 0x01,       // Report Count (1)
    0x81, 0x01,       // Input (Const, Padding)
    0xc0,             // End Collection
};

static const DarwinIOProperty cons_plugin_types[] = {
    {"0B842ADD-C395-4352-95F6-6585EB515623", "IOHIDFamily.kext/Contents/PlugIns/IOHIDLib.plugin",
     DARWIN_IO_PROPERTY_STRING, sizeof("IOHIDFamily.kext/Contents/PlugIns/IOHIDLib.plugin") - 1},
    {"7DDEECA8-A7B4-11DA-8A0E-0014519758EF", "IOHIDFamily.kext/Contents/PlugIns/IOHIDLib.plugin",
     DARWIN_IO_PROPERTY_STRING, sizeof("IOHIDFamily.kext/Contents/PlugIns/IOHIDLib.plugin") - 1},
    {"FA12FA38-6F1A-11D4-BA0C-0005028F18D5", "IOHIDFamily.kext/Contents/PlugIns/IOHIDLib.plugin",
     DARWIN_IO_PROPERTY_STRING, sizeof("IOHIDFamily.kext/Contents/PlugIns/IOHIDLib.plugin") - 1},
};

static const DarwinIOProperty darwin_dev_consumer_hid_props[] = {
    {"IOClass", "VMIAConsumerHID", DARWIN_IO_PROPERTY_STRING, sizeof("VMIAConsumerHID") - 1},
    {"IOProviderClass", "IOHIDDevice", DARWIN_IO_PROPERTY_STRING, sizeof("IOHIDDevice") - 1},
    {"LocationID", &cons_location_id, DARWIN_IO_PROPERTY_NUMBER, sizeof(cons_location_id)},
    {"ReportDescriptor", cons_report_descriptor, DARWIN_IO_PROPERTY_DATA, sizeof(cons_report_descriptor)},
    {"PrimaryUsagePage", &cons_usage_page, DARWIN_IO_PROPERTY_NUMBER, sizeof(cons_usage_page)},
    {"PrimaryUsage", &cons_usage, DARWIN_IO_PROPERTY_NUMBER, sizeof(cons_usage)},
    {"VendorID", &cons_vendor, DARWIN_IO_PROPERTY_NUMBER, sizeof(cons_vendor)},
    {"ProductID", &cons_product, DARWIN_IO_PROPERTY_NUMBER, sizeof(cons_product)},
    {"Built-In", &cons_true, DARWIN_IO_PROPERTY_BOOL, 0},
    {"Transport", "Virtual", DARWIN_IO_PROPERTY_STRING, sizeof("Virtual") - 1},
    {"Product", "VMIA Media Keys", DARWIN_IO_PROPERTY_STRING, sizeof("VMIA Media Keys") - 1},
    {"HIDServiceSupport", &cons_true, DARWIN_IO_PROPERTY_BOOL, 0},
    {"ReportInterval", &cons_report_interval, DARWIN_IO_PROPERTY_NUMBER, sizeof(cons_report_interval)},
    {"DeviceUsagePairs", cons_usage_pairs, DARWIN_IO_PROPERTY_ARRAY,
     sizeof(cons_usage_pairs) / sizeof(DarwinIOProperty)},
    {"IOUserClientClass", "IOHIDEventServiceUserClient", DARWIN_IO_PROPERTY_STRING,
     sizeof("IOHIDEventServiceUserClient") - 1},
    {"IOCFPlugInTypes", cons_plugin_types, DARWIN_IO_PROPERTY_DICT,
     sizeof(cons_plugin_types) / sizeof(DarwinIOProperty)},
};

DarwinDevicePropertyTable darwin_device_usb_controller_properties(void) {
    return (DarwinDevicePropertyTable){
        .properties = darwin_dev_usb_props,
        .count = sizeof(darwin_dev_usb_props) / sizeof(DarwinIOProperty),
    };
}

DarwinDevicePropertyTable darwin_device_bluetooth_properties(void) {
    return (DarwinDevicePropertyTable){
        .properties = darwin_dev_bt_props,
        .count = sizeof(darwin_dev_bt_props) / sizeof(DarwinIOProperty),
    };
}

DarwinDevicePropertyTable darwin_device_consumer_hid_properties(void) {
    return (DarwinDevicePropertyTable){
        .properties = darwin_dev_consumer_hid_props,
        .count = sizeof(darwin_dev_consumer_hid_props) / sizeof(DarwinIOProperty),
    };
}

int darwin_device_usb_controller_conforms(const char *class_name) {
    return !strcmp(class_name, "VMIAUSBHostController") ||
           !strcmp(class_name, "IOUSBHostController") ||
           !strcmp(class_name, "AppleUSBHostController") ||
           !strcmp(class_name, "IOService") ||
           !strcmp(class_name, "IORegistryEntry") ||
           !strcmp(class_name, "OSObject");
}

int darwin_device_bluetooth_conforms(const char *class_name) {
    return !strcmp(class_name, "VMIABluetoothHCI") ||
           !strcmp(class_name, "IOBluetoothHCIController") ||
           !strcmp(class_name, "IOService") ||
           !strcmp(class_name, "IORegistryEntry") ||
           !strcmp(class_name, "OSObject");
}

int darwin_device_consumer_hid_conforms(const char *class_name) {
    return !strcmp(class_name, "VMIAConsumerHID") ||
           !strcmp(class_name, "IOHIDEventService") ||
           !strcmp(class_name, "IOHIDDevice") ||
           !strcmp(class_name, "IOService") ||
           !strcmp(class_name, "IORegistryEntry") ||
           !strcmp(class_name, "OSObject");
}

// ============================================================================
// Virtual Hardware Watchdog (IOWatchdog + IOWatchdogUserClient)
// ============================================================================

static const uint64_t wdt_zero = 0;

static const DarwinIOProperty darwin_dev_watchdog_props[] = {
    {"IOClass", "IOWatchdog", DARWIN_IO_PROPERTY_STRING, sizeof("IOWatchdog") - 1},
    {"IOUserClientClass", "IOWatchdogUserClient", DARWIN_IO_PROPERTY_STRING, sizeof("IOWatchdogUserClient") - 1},
    {"name", "wdt", DARWIN_IO_PROPERTY_DATA, sizeof("wdt")},
    {"compatible", "wdt,t8103", DARWIN_IO_PROPERTY_DATA, sizeof("wdt,t8103")},
    {"function-reset", &wdt_zero, DARWIN_IO_PROPERTY_NUMBER, sizeof(wdt_zero)},
};

DarwinDevicePropertyTable darwin_device_watchdog_properties(void) {
    return (DarwinDevicePropertyTable){
        .properties = darwin_dev_watchdog_props,
        .count = sizeof(darwin_dev_watchdog_props) / sizeof(DarwinIOProperty),
    };
}

int darwin_device_watchdog_conforms(const char *class_name) {
    return !strcmp(class_name, "IOWatchdog") ||
           !strcmp(class_name, "AppleARMWatchdogTimer") ||
           !strcmp(class_name, "IOService") ||
           !strcmp(class_name, "IORegistryEntry") ||
           !strcmp(class_name, "OSObject");
}

uint32_t darwin_device_watchdog_call_method(const DarwinIOMethod *method,
                                            uint8_t *out_struct, size_t out_struct_cap, size_t *out_struct_size,
                                            uint64_t *out_scalars, uint32_t *out_scalar_count) {
    if (!method) return DARWIN_IO_RETURN_BAD_ARGUMENT;
    uint32_t nscalars = method->output_scalars > 16 ? 16 : method->output_scalars;
    for (uint32_t i = 0; i < nscalars; ++i) out_scalars[i] = 0;
    *out_scalar_count = nscalars;
    size_t nstruct = method->output_size > out_struct_cap ? out_struct_cap : method->output_size;
    if (nstruct) memset(out_struct, 0, nstruct);
    *out_struct_size = nstruct;
    return 0;
}

// ============================================================================
// 11. Virtual Apple Silicon DeviceTree /chosen Node (IODeviceTree:/chosen)
// ============================================================================

static const uint8_t chosen_u32_zero[4] = {0, 0, 0, 0};
static const uint8_t chosen_u32_one[4] = {1, 0, 0, 0};
static const uint8_t chosen_chip_id[4] = {0x01, 0x60, 0x00, 0x00}; // Apple M1 Pro (t6001)
static const uint8_t chosen_board_id[4] = {0x08, 0x00, 0x00, 0x00};
static const uint8_t chosen_ecid[8] = {0x1e, 0x80, 0x9a, 0x02, 0x84, 0x19, 0x08, 0x00};
static const uint8_t chosen_boot_nonce[8] = {0x0a, 0x28, 0x37, 0xb4, 0x93, 0x30, 0xf8, 0x75};
static const uint8_t chosen_dram_size[8] = {0x00, 0x00, 0x00, 0x00, 0x04, 0x00, 0x00, 0x00}; // 16 GiB
static const uint8_t chosen_manifest_hash[48] = {
    0x75, 0x4f, 0xd9, 0x3d, 0x46, 0x74, 0xc1, 0x29, 0xd7, 0x35, 0x30, 0x32,
    0x9c, 0x77, 0x33, 0xe1, 0x30, 0x70, 0x5d, 0xd0, 0xb8, 0xa1, 0xb0, 0xb6,
    0xcd, 0xe1, 0xc5, 0xde, 0x1d, 0x56, 0x56, 0xa2, 0x45, 0xbc, 0x06, 0xbd,
    0x0d, 0xba, 0x3d, 0x60, 0x8c, 0x56, 0xfa, 0xf0, 0x92, 0x64, 0x5f, 0xe4,
};
static const uint64_t chosen_num_one = 1;
static const uint8_t chosen_osenv[32] = {0};

static const DarwinIOProperty darwin_dev_chosen_props[] = {
    {"name", "chosen", DARWIN_IO_PROPERTY_DATA, sizeof("chosen")},
    {"osenvironment", chosen_osenv, DARWIN_IO_PROPERTY_DATA, sizeof(chosen_osenv)},
    {"chip-id", chosen_chip_id, DARWIN_IO_PROPERTY_DATA, sizeof(chosen_chip_id)},
    {"board-id", chosen_board_id, DARWIN_IO_PROPERTY_DATA, sizeof(chosen_board_id)},
    {"chip-epoch", chosen_u32_one, DARWIN_IO_PROPERTY_DATA, sizeof(chosen_u32_one)},
    {"unique-chip-id", chosen_ecid, DARWIN_IO_PROPERTY_DATA, sizeof(chosen_ecid)},
    {"die-id", chosen_ecid, DARWIN_IO_PROPERTY_DATA, sizeof(chosen_ecid)},
    {"secure-boot", chosen_u32_one, DARWIN_IO_PROPERTY_DATA, sizeof(chosen_u32_one)},
    {"security-domain", chosen_u32_one, DARWIN_IO_PROPERTY_DATA, sizeof(chosen_u32_one)},
    {"certificate-production-status", chosen_u32_one, DARWIN_IO_PROPERTY_DATA, sizeof(chosen_u32_one)},
    {"certificate-security-mode", chosen_u32_one, DARWIN_IO_PROPERTY_DATA, sizeof(chosen_u32_one)},
    {"effective-production-status-ap", chosen_u32_one, DARWIN_IO_PROPERTY_DATA, sizeof(chosen_u32_one)},
    {"effective-security-mode-ap", chosen_u32_one, DARWIN_IO_PROPERTY_DATA, sizeof(chosen_u32_one)},
    {"effective-production-status-sep", &chosen_num_one, DARWIN_IO_PROPERTY_NUMBER, sizeof(chosen_num_one)},
    {"effective-security-mode-sep", &chosen_num_one, DARWIN_IO_PROPERTY_NUMBER, sizeof(chosen_num_one)},
    {"mix-n-match-prevention-status", chosen_u32_one, DARWIN_IO_PROPERTY_DATA, sizeof(chosen_u32_one)},
    {"production-cert", chosen_u32_one, DARWIN_IO_PROPERTY_DATA, sizeof(chosen_u32_one)},
    {"internal-use-only-unit", chosen_u32_zero, DARWIN_IO_PROPERTY_DATA, sizeof(chosen_u32_zero)},
    {"debug-enabled", chosen_u32_zero, DARWIN_IO_PROPERTY_DATA, sizeof(chosen_u32_zero)},
    {"crypto-hash-method", "sha2-384", DARWIN_IO_PROPERTY_DATA, sizeof("sha2-384")},
    {"image4-supported", "", DARWIN_IO_PROPERTY_DATA, 0},
    {"image4-cert-type", chosen_u32_zero, DARWIN_IO_PROPERTY_DATA, sizeof(chosen_u32_zero)},
    {"boot-manifest-hash", chosen_manifest_hash, DARWIN_IO_PROPERTY_DATA, sizeof(chosen_manifest_hash)},
    {"boot-nonce", chosen_boot_nonce, DARWIN_IO_PROPERTY_DATA, sizeof(chosen_boot_nonce)},
    {"boot-uuid", "B06C6681-11FF-4807-89FF-CC791CA9F7B1", DARWIN_IO_PROPERTY_DATA,
     sizeof("B06C6681-11FF-4807-89FF-CC791CA9F7B1")},
    {"dram-size", chosen_dram_size, DARWIN_IO_PROPERTY_DATA, sizeof(chosen_dram_size)},
};

DarwinDevicePropertyTable darwin_device_chosen_properties(void) {
    return (DarwinDevicePropertyTable){
        .properties = darwin_dev_chosen_props,
        .count = sizeof(darwin_dev_chosen_props) / sizeof(DarwinIOProperty),
    };
}

int darwin_device_chosen_conforms(const char *class_name) {
    return !strcmp(class_name, "IOService") ||
           !strcmp(class_name, "IORegistryEntry") ||
           !strcmp(class_name, "OSObject");
}

static const uint8_t manifest_u64_one[8] = {1, 0, 0, 0, 0, 0, 0, 0};
static const uint8_t manifest_chip[8] = {0x01, 0x60, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
static const uint8_t manifest_bord[8] = {0x08, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
static const uint8_t manifest_snon[20] = {
    0x4c, 0x2a, 0x12, 0xd0, 0x7d, 0xc8, 0x38, 0xf4, 0x8b, 0x25,
    0xe5, 0x77, 0x54, 0xff, 0x03, 0x2f, 0xf8, 0xdf, 0x1c, 0x61,
};
static const uint8_t manifest_srvn[20] = {
    0x56, 0xa7, 0x7f, 0x85, 0x9a, 0xcf, 0x56, 0x5a, 0xb9, 0x25,
    0x98, 0x57, 0xd3, 0x33, 0x74, 0x9f, 0x08, 0xe1, 0xb0, 0x3f,
};
static const uint8_t manifest_snuf[32] = {
    0xdf, 0x5b, 0x66, 0x9c, 0xc5, 0x1e, 0xb8, 0xbc, 0x8c, 0x9d, 0x7d, 0xa4, 0xd1, 0xe6, 0x81, 0x68,
    0xb3, 0xa1, 0xe9, 0xe1, 0xad, 0xdf, 0x36, 0xda, 0x47, 0xc6, 0x02, 0x20, 0x38, 0xb3, 0xa8, 0xd1,
};

static const DarwinIOProperty darwin_dev_manifest_props[] = {
    {"name", "manifest-properties", DARWIN_IO_PROPERTY_DATA, sizeof("manifest-properties")},
    {"CHIP", manifest_chip, DARWIN_IO_PROPERTY_DATA, sizeof(manifest_chip)},
    {"BORD", manifest_bord, DARWIN_IO_PROPERTY_DATA, sizeof(manifest_bord)},
    {"ECID", chosen_ecid, DARWIN_IO_PROPERTY_DATA, sizeof(chosen_ecid)},
    {"SDOM", manifest_u64_one, DARWIN_IO_PROPERTY_DATA, sizeof(manifest_u64_one)},
    {"CEPO", manifest_u64_one, DARWIN_IO_PROPERTY_DATA, sizeof(manifest_u64_one)},
    {"CPRO", chosen_u32_one, DARWIN_IO_PROPERTY_DATA, sizeof(chosen_u32_one)},
    {"CSEC", chosen_u32_one, DARWIN_IO_PROPERTY_DATA, sizeof(chosen_u32_one)},
    {"BNCH", chosen_manifest_hash, DARWIN_IO_PROPERTY_DATA, sizeof(chosen_manifest_hash)},
    {"snon", manifest_snon, DARWIN_IO_PROPERTY_DATA, sizeof(manifest_snon)},
    {"snuf", manifest_snuf, DARWIN_IO_PROPERTY_DATA, sizeof(manifest_snuf)},
    {"srvn", manifest_srvn, DARWIN_IO_PROPERTY_DATA, sizeof(manifest_srvn)},
    {"prtp", "Mac13,1", DARWIN_IO_PROPERTY_DATA, sizeof("Mac13,1")},
    {"tagt", "J375cAP", DARWIN_IO_PROPERTY_DATA, sizeof("J375cAP")},
    {"tatp", "j375c", DARWIN_IO_PROPERTY_DATA, sizeof("j375c")},
    {"sdkp", "macosx", DARWIN_IO_PROPERTY_DATA, sizeof("macosx")},
    {"apmv", "26.0.1", DARWIN_IO_PROPERTY_DATA, sizeof("26.0.1")},
    {"love", "25.1.362.0.0,0", DARWIN_IO_PROPERTY_DATA, sizeof("25.1.362.0.0,0")},
};

DarwinDevicePropertyTable darwin_device_manifest_properties(void) {
    return (DarwinDevicePropertyTable){
        .properties = darwin_dev_manifest_props,
        .count = sizeof(darwin_dev_manifest_props) / sizeof(DarwinIOProperty),
    };
}

static const uint8_t product_id_sha1[20] = {
    0xee, 0x74, 0xa5, 0x03, 0xe0, 0x1e, 0xd3, 0xb4, 0x2e, 0xc1,
    0x6c, 0x63, 0xdf, 0x9b, 0xc4, 0xd6, 0x9e, 0x29, 0x3d, 0x25,
};
static const uint8_t product_graphics_class[8] = "APPLE7\0";

static const DarwinIOProperty darwin_dev_product_props[] = {
    {"name", "product", DARWIN_IO_PROPERTY_DATA, sizeof("product")},
    {"product-name", "Mac Studio", DARWIN_IO_PROPERTY_DATA, sizeof("Mac Studio")},
    {"product-description", "Mac Studio", DARWIN_IO_PROPERTY_DATA, sizeof("Mac Studio")},
    {"product-soc-name", "Apple M1 Ultra", DARWIN_IO_PROPERTY_DATA, sizeof("Apple M1 Ultra")},
    {"unique-model", DARWIN_PLATFORM_TARGET_TYPE, DARWIN_IO_PROPERTY_DATA, sizeof(DARWIN_PLATFORM_TARGET_TYPE)},
    {"fdr-product-type", DARWIN_PLATFORM_MODEL, DARWIN_IO_PROPERTY_DATA, sizeof(DARWIN_PLATFORM_MODEL)},
    {"sub-product-type", DARWIN_PLATFORM_MODEL, DARWIN_IO_PROPERTY_DATA, sizeof(DARWIN_PLATFORM_MODEL)},
    {"compatible-device-fallback", "iPad13,9", DARWIN_IO_PROPERTY_DATA, sizeof("iPad13,9")},
    {"artwork-device-idiom", "mac", DARWIN_IO_PROPERTY_DATA, sizeof("mac")},
    {"artwork-display-gamut", "sRGB", DARWIN_IO_PROPERTY_DATA, sizeof("sRGB")},
    {"partition-style", "macOS", DARWIN_IO_PROPERTY_DATA, sizeof("macOS")},
    {"app-macho-architecture", "arm64", DARWIN_IO_PROPERTY_DATA, sizeof("arm64")},
    {"graphics-featureset-class", product_graphics_class, DARWIN_IO_PROPERTY_DATA, sizeof("APPLE7")},
    {"graphics-featureset-fallbacks", "APPLE6:APPLE5:APPLE4:APPLE3:APPLE3v1:APPLE2:APPLE1:GLES2,0",
     DARWIN_IO_PROPERTY_DATA, sizeof("APPLE6:APPLE5:APPLE4:APPLE3:APPLE3v1:APPLE2:APPLE1:GLES2,0")},
    {"product-id", product_id_sha1, DARWIN_IO_PROPERTY_DATA, sizeof(product_id_sha1)},
    {"has-exclaves", chosen_u32_zero, DARWIN_IO_PROPERTY_DATA, sizeof(chosen_u32_zero)},
    {"exclaves-enabled", chosen_u32_zero, DARWIN_IO_PROPERTY_DATA, sizeof(chosen_u32_zero)},
    {"allow-hactivation", chosen_u32_zero, DARWIN_IO_PROPERTY_DATA, sizeof(chosen_u32_zero)},
    {"ephemeral-data-mode", chosen_u32_zero, DARWIN_IO_PROPERTY_DATA, sizeof(chosen_u32_zero)},
    {"single-stage-boot", chosen_u32_one, DARWIN_IO_PROPERTY_DATA, sizeof(chosen_u32_one)},
    {"dual-iboot-support", chosen_u32_one, DARWIN_IO_PROPERTY_DATA, sizeof(chosen_u32_one)},
    {"public-key-accelerator", chosen_u32_one, DARWIN_IO_PROPERTY_DATA, sizeof(chosen_u32_one)},
    {"has-virtualization", chosen_u32_one, DARWIN_IO_PROPERTY_DATA, sizeof(chosen_u32_one)},
};

DarwinDevicePropertyTable darwin_device_product_properties(void) {
    return (DarwinDevicePropertyTable){
        .properties = darwin_dev_product_props,
        .count = sizeof(darwin_dev_product_props) / sizeof(DarwinIOProperty),
    };
}

static const uint8_t asmb_hrlp[1] = {1};
static const uint8_t asmb_stng[8] = {0x11, 0, 0, 0, 0, 0, 0, 0};

static const DarwinIOProperty darwin_dev_asmb_props[] = {
    {"name", "asmb", DARWIN_IO_PROPERTY_DATA, sizeof("asmb")},
    {"lp-hrlp", asmb_hrlp, DARWIN_IO_PROPERTY_DATA, sizeof(asmb_hrlp)},
    {"lp-stng", asmb_stng, DARWIN_IO_PROPERTY_DATA, sizeof(asmb_stng)},
    {"lp-spih", manifest_snuf, DARWIN_IO_PROPERTY_DATA, sizeof(manifest_snuf)},
    {"lp-rpnh", manifest_snuf, DARWIN_IO_PROPERTY_DATA, sizeof(manifest_snuf)},
    {"lp-nsih", manifest_snuf, DARWIN_IO_PROPERTY_DATA, sizeof(manifest_snuf)},
    {"lp-lpnh", manifest_snuf, DARWIN_IO_PROPERTY_DATA, sizeof(manifest_snuf)},
};

DarwinDevicePropertyTable darwin_device_asmb_properties(void) {
    return (DarwinDevicePropertyTable){
        .properties = darwin_dev_asmb_props,
        .count = sizeof(darwin_dev_asmb_props) / sizeof(DarwinIOProperty),
    };
}

static const uint64_t boot_policy_probe_score = 0;

static const DarwinIOProperty darwin_dev_boot_policy_props[] = {
    {"IOClass", "BootPolicy", DARWIN_IO_PROPERTY_STRING, sizeof("BootPolicy") - 1},
    {"IOMatchCategory", "BootPolicy", DARWIN_IO_PROPERTY_STRING, sizeof("BootPolicy") - 1},
    {"IOProviderClass", "IOResources", DARWIN_IO_PROPERTY_STRING, sizeof("IOResources") - 1},
    {"IOResourceMatch", "IOBSD", DARWIN_IO_PROPERTY_STRING, sizeof("IOBSD") - 1},
    {"IOUserClientClass", "BootPolicyUserClient", DARWIN_IO_PROPERTY_STRING, sizeof("BootPolicyUserClient") - 1},
    {"CFBundleIdentifier", "com.apple.security.BootPolicy", DARWIN_IO_PROPERTY_STRING,
     sizeof("com.apple.security.BootPolicy") - 1},
    {"CFBundleIdentifierKernel", "com.apple.security.BootPolicy", DARWIN_IO_PROPERTY_STRING,
     sizeof("com.apple.security.BootPolicy") - 1},
    {"IOProbeScore", &boot_policy_probe_score, DARWIN_IO_PROPERTY_NUMBER, sizeof(boot_policy_probe_score)},
};

DarwinDevicePropertyTable darwin_device_boot_policy_properties(void) {
    return (DarwinDevicePropertyTable){
        .properties = darwin_dev_boot_policy_props,
        .count = sizeof(darwin_dev_boot_policy_props) / sizeof(DarwinIOProperty),
    };
}

int darwin_device_boot_policy_conforms(const char *class_name) {
    if (!class_name) return 0;
    return !strcmp(class_name, "BootPolicy") ||
           !strcmp(class_name, "IOService") ||
           !strcmp(class_name, "IORegistryEntry") ||
           !strcmp(class_name, "OSObject");
}

uint32_t darwin_device_boot_policy_call_method(const DarwinIOMethod *method, size_t output_capacity,
                                               uint8_t *out_struct, size_t out_struct_cap, size_t *out_struct_size) {
    enum {
        BP_REQ_MAGIC = 0x42506368u,   // 'BPch' command request magic in libbootpolicy _sep_command
        BP_REPLY_MAGIC = 0x42507268u, // 'BPrh' (BP_REQ_MAGIC + 0xf00) reply header
        BP_ERR_UNSUPPORTED = 0x12u,   // Mapped by callers to non-fatal unsupported status
        BP_REPLY_SIZE = 32,
    };
    if (!method || !out_struct || !out_struct_size || out_struct_cap < BP_REPLY_SIZE)
        return DARWIN_IO_RETURN_BAD_ARGUMENT;
    *out_struct_size = 0;
    size_t reply_cap = output_capacity ? output_capacity : method->output_size;
    if (method->selector != 0 || method->scalar_count || method->output_scalars ||
        method->input_size < 8 || reply_cap < BP_REPLY_SIZE)
        return DARWIN_IO_RETURN_BAD_ARGUMENT;
    uint32_t req_magic = 0;
    memcpy(&req_magic, method->input, sizeof(req_magic));
    if (req_magic != BP_REQ_MAGIC) return DARWIN_IO_RETURN_BAD_ARGUMENT;
    memset(out_struct, 0, BP_REPLY_SIZE);
    const uint32_t hdr[2] = {BP_REPLY_MAGIC, BP_ERR_UNSUPPORTED};
    memcpy(out_struct, hdr, sizeof(hdr));
    *out_struct_size = BP_REPLY_SIZE;
    return DARWIN_KERN_SUCCESS;
}
