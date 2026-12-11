#ifndef VMIA_DARWIN_DEVICES_H
#define VMIA_DARWIN_DEVICES_H

#include "../../abi/darwin/iokit.h"

#include <stddef.h>
#include <stdint.h>

// Independent virtual device models exposed through the Darwin IOKit registry:
//   - Platform identity (IOPlatformExpertDevice properties)
//   - IODTNVRAM (virtual NVRAM variable store)
//   - AppleSmartBattery / IOPMPowerSource (virtual AC + battery telemetry)
//   - AppleSMC (virtual System Management Controller + AppleSMCClient RPC)
//   - VMIAEthernetController + en0 IOEthernetInterface (virtual network interface)

typedef struct {
    const DarwinIOProperty *properties;
    size_t count;
} DarwinDevicePropertyTable;

// Static property tables for each modeled device.
DarwinDevicePropertyTable darwin_device_platform_properties(void);
DarwinDevicePropertyTable darwin_device_nvram_properties(void);
DarwinDevicePropertyTable darwin_device_power_source_properties(void);
DarwinDevicePropertyTable darwin_device_smc_properties(void);
DarwinDevicePropertyTable darwin_device_net_controller_properties(void);
DarwinDevicePropertyTable darwin_device_net_interface_properties(void);

// Multi-level IOKit class conformance checks for each modeled device.
int darwin_device_nvram_conforms(const char *class_name);
int darwin_device_power_source_conforms(const char *class_name);
int darwin_device_smc_conforms(const char *class_name);
int darwin_device_net_controller_conforms(const char *class_name);
int darwin_device_net_interface_conforms(const char *class_name);

// Mutable virtual NVRAM key-value store (IODTNVRAM).
const DarwinIOProperty *darwin_device_nvram_get(const char *key);
int darwin_device_nvram_set(const char *key, const void *value, uint32_t type, uint32_t size);
size_t darwin_device_nvram_list(DarwinIOProperty *out, size_t max_count);

// Virtual AppleSMCClient IOConnectCallMethod handler.
// Returns an IOKit status (0 == kIOReturnSuccess) and fills out_struct / out_struct_size.
uint32_t darwin_device_smc_call_method(const DarwinIOMethod *method,
                                       uint8_t *out_struct, size_t out_struct_cap, size_t *out_struct_size,
                                       uint64_t *out_scalars, uint32_t *out_scalar_count);

#endif
