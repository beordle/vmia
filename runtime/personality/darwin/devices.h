#ifndef VMIA_DARWIN_DEVICES_H
#define VMIA_DARWIN_DEVICES_H

#include "abi/darwin/iokit.h"
#include "core/host_audio.h"
#include "personality/darwin/shared.h"

#include <stddef.h>
#include <stdint.h>

// Independent virtual Darwin IOKit device models:
//   - Platform identity (IOPlatformExpertDevice properties)
//   - IODTNVRAM (virtual NVRAM variable store)
//   - AppleSmartBattery / IOPMPowerSource (virtual AC + battery telemetry)
//   - AppleSMC (virtual System Management Controller + AppleSMCClient RPC)
//   - VMIAEthernetController + en0 IOEthernetInterface (virtual network interface)
//   - AppleARMBacklight: virtual display backlight (corebrightnessd / DisplayServices)
//   - VMIAAmbientLightSensor: virtual ALS HID sensor (AmbientDisplayAgent / corebrightnessd)
//   - AppleVirtIOSound: native macOS VirtIO Sound device matched by Apple's built-in
//     /System/Library/Audio/Plug-Ins/HAL/AppleVirtIOSound.driver (zero rootfs changes)

typedef struct {
    const DarwinIOProperty *properties;
    size_t count;
} DarwinDevicePropertyTable;

struct Instance;
// At most one if_msghdr2, one IPv4 and one IPv6 address message per interface.
enum { DARWIN_IFLIST_PER_INTERFACE = 180 + 60 + 104 };
size_t darwin_device_iflist(struct Instance *instance, int family, int index, int v2, uint8_t *out);

// The model reported by the virtual platform and CTL_HW.HW_TARGET.
#define DARWIN_PLATFORM_MODEL "Mac13,1"
#define DARWIN_PLATFORM_TARGET "J375cAP"
#define DARWIN_PLATFORM_TARGET_TYPE "J375c"

// Static property tables for each modeled device.
DarwinDevicePropertyTable darwin_device_platform_properties(void);
DarwinDevicePropertyTable darwin_device_nvram_properties(void);
DarwinDevicePropertyTable darwin_device_power_source_properties(void);
DarwinDevicePropertyTable darwin_device_smc_properties(void);
DarwinDevicePropertyTable darwin_device_net_controller_properties(void);
DarwinDevicePropertyTable darwin_device_net_interface_properties(void);
DarwinDevicePropertyTable darwin_device_backlight_properties(void);
DarwinDevicePropertyTable darwin_device_als_properties(void);
DarwinDevicePropertyTable darwin_device_virtio_sound_properties(void);
DarwinDevicePropertyTable darwin_device_storage_device_properties(void);
DarwinDevicePropertyTable darwin_device_media_properties(void);
extern const uint8_t darwin_device_media_uuid[16];
DarwinDevicePropertyTable darwin_device_usb_controller_properties(void);
DarwinDevicePropertyTable darwin_device_bluetooth_properties(void);
DarwinDevicePropertyTable darwin_device_consumer_hid_properties(void);
DarwinDevicePropertyTable darwin_device_watchdog_properties(void);

// Multi-level IOKit class conformance checks for each modeled device.
int darwin_device_nvram_conforms(const char *class_name);
int darwin_device_power_source_conforms(const char *class_name);
int darwin_device_smc_conforms(const char *class_name);
int darwin_device_net_controller_conforms(const char *class_name);
int darwin_device_net_interface_conforms(const char *class_name);
int darwin_device_backlight_conforms(const char *class_name);
int darwin_device_als_conforms(const char *class_name);
int darwin_device_virtio_sound_conforms(const char *class_name);
int darwin_device_storage_device_conforms(const char *class_name);
int darwin_device_media_conforms(const char *class_name);
int darwin_device_usb_controller_conforms(const char *class_name);
int darwin_device_bluetooth_conforms(const char *class_name);
int darwin_device_consumer_hid_conforms(const char *class_name);
int darwin_device_watchdog_conforms(const char *class_name);

struct KernelDarwinDevices;
struct KernelDarwinIdentity;
const struct KernelDarwinIdentity *darwin_device_identity(const struct KernelDarwinDevices *dev);

// Mutable virtual NVRAM key-value store (IODTNVRAM), backed by KernelDarwinShared.devices.
const DarwinIOProperty *darwin_device_nvram_get(const struct KernelDarwinDevices *dev, const char *key,
                                                DarwinIOProperty *storage);
int darwin_device_nvram_set(struct KernelDarwinDevices *dev, const char *key,
                            const void *value, uint32_t type, uint32_t size);
size_t darwin_device_nvram_list(const struct KernelDarwinDevices *dev, DarwinIOProperty *out, size_t max_count);

// Dynamic backlight property lookup (reflects live brightness/nits in KernelDarwinShared.devices).
const DarwinIOProperty *darwin_device_backlight_get(const struct KernelDarwinDevices *dev, const char *key,
                                                    DarwinIOProperty *storage);

// Virtual AppleSMCClient IOConnectCallMethod handler.
uint32_t darwin_device_smc_call_method(struct KernelDarwinDevices *dev, const DarwinIOMethod *method,
                                       uint8_t *out_struct, size_t out_struct_cap, size_t *out_struct_size,
                                       uint64_t *out_scalars, uint32_t *out_scalar_count);

// Virtual AppleARMBacklightUserClient IOConnectCallMethod handler.
uint32_t darwin_device_backlight_call_method(struct KernelDarwinDevices *dev, const DarwinIOMethod *method,
                                             uint8_t *out_struct, size_t out_struct_cap, size_t *out_struct_size,
                                             uint64_t *out_scalars, uint32_t *out_scalar_count);

// Virtual AppleVirtIOSoundUserClient IOConnectCallMethod / AsyncMethod handler.
// Bridges VirtIO Sound PCM streams (0 = Output, 1 = Input) directly to HostAudio.
uint32_t darwin_device_virtio_sound_call_method(struct KernelDarwinDevices *dev, const HostAudio *audio,
                                                const DarwinIOMethod *method,
                                                uint8_t *out_struct, size_t out_struct_cap, size_t *out_struct_size,
                                                uint64_t *out_scalars, uint32_t *out_scalar_count);

// Virtual IOWatchdogUserClient IOConnectCallMethod handler.
uint32_t darwin_device_watchdog_call_method(const DarwinIOMethod *method,
                                            uint8_t *out_struct, size_t out_struct_cap, size_t *out_struct_size,
                                            uint64_t *out_scalars, uint32_t *out_scalar_count);

// Virtual Apple Silicon IODeviceTree:/chosen node (chip-id, board-id, ECID, Image4/AP security properties).
DarwinDevicePropertyTable darwin_device_chosen_properties(void);
int darwin_device_chosen_conforms(const char *class_name);

// Virtual Apple Silicon IODeviceTree:/chosen/manifest-properties node (Image4 AP manifest tags).
DarwinDevicePropertyTable darwin_device_manifest_properties(void);

// Virtual Apple Silicon IODeviceTree:/product and IODeviceTree:/chosen/asmb nodes.
DarwinDevicePropertyTable darwin_device_product_properties(void);
DarwinDevicePropertyTable darwin_device_asmb_properties(void);

// Virtual BootPolicy IOResources service (BootPolicyUserClient SEP mailbox).
DarwinDevicePropertyTable darwin_device_boot_policy_properties(void);
int darwin_device_boot_policy_conforms(const char *class_name);
uint32_t darwin_device_boot_policy_call_method(const DarwinIOMethod *method, size_t output_capacity,
                                               uint8_t *out_struct, size_t out_struct_cap, size_t *out_struct_size);

#endif
