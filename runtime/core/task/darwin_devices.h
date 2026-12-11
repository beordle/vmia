#ifndef VMIA_DARWIN_DEVICES_H
#define VMIA_DARWIN_DEVICES_H

#include "abi/darwin/iokit.h"
#include "core/host_audio.h"

#include <stddef.h>
#include <stdint.h>

// Independent virtual Darwin IOKit device models:
//   - AppleARMBacklight: virtual display backlight (corebrightnessd / DisplayServices)
//   - VMIAAmbientLightSensor: virtual ALS HID sensor (AmbientDisplayAgent / corebrightnessd)
//   - AppleVirtIOSound: native macOS VirtIO Sound device matched by Apple's built-in
//     /System/Library/Audio/Plug-Ins/HAL/AppleVirtIOSound.driver (zero rootfs changes)

typedef struct {
    const DarwinIOProperty *properties;
    size_t count;
} DarwinDevicePropertyTable;

DarwinDevicePropertyTable darwin_device_backlight_properties(void);
DarwinDevicePropertyTable darwin_device_als_properties(void);
DarwinDevicePropertyTable darwin_device_virtio_sound_properties(void);

int darwin_device_backlight_conforms(const char *class_name);
int darwin_device_als_conforms(const char *class_name);
int darwin_device_virtio_sound_conforms(const char *class_name);

// Virtual AppleARMBacklightUserClient IOConnectCallMethod handler.
uint32_t darwin_device_backlight_call_method(const DarwinIOMethod *method,
                                             uint8_t *out_struct, size_t out_struct_cap, size_t *out_struct_size,
                                             uint64_t *out_scalars, uint32_t *out_scalar_count);

// Virtual AppleVirtIOSoundUserClient IOConnectCallMethod / AsyncMethod handler.
// Bridges VirtIO Sound PCM streams (0 = Output, 1 = Input) directly to HostAudio.
uint32_t darwin_device_virtio_sound_call_method(const HostAudio *audio, const DarwinIOMethod *method,
                                                uint8_t *out_struct, size_t out_struct_cap, size_t *out_struct_size,
                                                uint64_t *out_scalars, uint32_t *out_scalar_count);

#endif
