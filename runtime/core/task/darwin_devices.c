#include "darwin_devices.h"

#include <string.h>

// ============================================================================
// 1. Platform Identity (IOPlatformExpertDevice)
// ============================================================================

static const DarwinIOProperty darwin_dev_platform_props[] = {
    {"model", "VMIA", DARWIN_IO_PROPERTY_DATA, sizeof("VMIA")},
    {"board-id", "Mac-VMIA", DARWIN_IO_PROPERTY_DATA, sizeof("Mac-VMIA")},
    {"product-name", "VMIA Virtual Mac", DARWIN_IO_PROPERTY_STRING, sizeof("VMIA Virtual Mac") - 1},
    {"IOPlatformUUID", "00000000-0000-1000-8000-02564D494101", DARWIN_IO_PROPERTY_STRING,
     sizeof("00000000-0000-1000-8000-02564D494101") - 1},
    {"IOPlatformSerialNumber", "VMIA00000001", DARWIN_IO_PROPERTY_STRING, sizeof("VMIA00000001") - 1},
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

enum {
    DARWIN_NVRAM_MAX_ENTRIES = 32,
    DARWIN_NVRAM_KEY_MAX = 96,
    DARWIN_NVRAM_VAL_MAX = 256,
};

typedef struct {
    int used;
    char key[DARWIN_NVRAM_KEY_MAX];
    uint8_t value[DARWIN_NVRAM_VAL_MAX];
    uint32_t type;
    uint32_t size;
    DarwinIOProperty prop;
} DarwinNvramEntry;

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

static DarwinNvramEntry darwin_nvram_store[DARWIN_NVRAM_MAX_ENTRIES];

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

const DarwinIOProperty *darwin_device_nvram_get(const char *key) {
    if (!key) return NULL;
    for (size_t i = 0; i < DARWIN_NVRAM_MAX_ENTRIES; ++i) {
        if (darwin_nvram_store[i].used && !strcmp(darwin_nvram_store[i].key, key))
            return &darwin_nvram_store[i].prop;
    }
    size_t count = sizeof(darwin_dev_nvram_defaults) / sizeof(DarwinIOProperty);
    for (size_t i = 0; i < count; ++i) {
        if (!strcmp(darwin_dev_nvram_defaults[i].key, key))
            return &darwin_dev_nvram_defaults[i];
    }
    return NULL;
}

int darwin_device_nvram_set(const char *key, const void *value, uint32_t type, uint32_t size) {
    if (!key || !*key) return -1;
    // Standard Apple sync/delete pseudo-keys succeed as no-ops.
    if (!strcmp(key, "IONVRAM-SYNCNOW-PROPERTY") || !strcmp(key, "IONVRAM-FORCESYNCNOW-PROPERTY"))
        return 0;
    size_t klen = strlen(key);
    if (klen >= DARWIN_NVRAM_KEY_MAX || size > DARWIN_NVRAM_VAL_MAX) return -1;

    DarwinNvramEntry *slot = NULL;
    for (size_t i = 0; i < DARWIN_NVRAM_MAX_ENTRIES; ++i) {
        if (darwin_nvram_store[i].used && !strcmp(darwin_nvram_store[i].key, key)) {
            slot = &darwin_nvram_store[i];
            break;
        }
        if (!slot && !darwin_nvram_store[i].used) slot = &darwin_nvram_store[i];
    }
    if (!slot) return -1;
    slot->used = 1;
    memcpy(slot->key, key, klen + 1);
    if (size && value) memcpy(slot->value, value, size);
    if (type == DARWIN_IO_PROPERTY_STRING && size < DARWIN_NVRAM_VAL_MAX) slot->value[size] = '\0';
    slot->type = type;
    slot->size = size;
    slot->prop = (DarwinIOProperty){
        .key = slot->key,
        .value = slot->value,
        .type = slot->type,
        .size = slot->size,
    };
    return 0;
}

size_t darwin_device_nvram_list(DarwinIOProperty *out, size_t max_count) {
    size_t n = 0;
    size_t def_count = sizeof(darwin_dev_nvram_defaults) / sizeof(DarwinIOProperty);
    for (size_t i = 0; i < def_count && n < max_count; ++i) {
        const DarwinIOProperty *override = NULL;
        for (size_t j = 0; j < DARWIN_NVRAM_MAX_ENTRIES; ++j) {
            if (darwin_nvram_store[j].used && !strcmp(darwin_nvram_store[j].key, darwin_dev_nvram_defaults[i].key)) {
                override = &darwin_nvram_store[j].prop;
                break;
            }
        }
        out[n++] = override ? *override : darwin_dev_nvram_defaults[i];
    }
    for (size_t j = 0; j < DARWIN_NVRAM_MAX_ENTRIES && n < max_count; ++j) {
        if (!darwin_nvram_store[j].used) continue;
        int is_default = 0;
        for (size_t i = 0; i < def_count; ++i) {
            if (!strcmp(darwin_nvram_store[j].key, darwin_dev_nvram_defaults[i].key)) {
                is_default = 1;
                break;
            }
        }
        if (!is_default) out[n++] = darwin_nvram_store[j].prop;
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

static const DarwinIOProperty darwin_dev_smc_props[] = {
    {"IOClass", "AppleSMC", DARWIN_IO_PROPERTY_STRING, sizeof("AppleSMC") - 1},
    {"IOUserClientClass", "AppleSMCClient", DARWIN_IO_PROPERTY_STRING, sizeof("AppleSMCClient") - 1},
    {"smc-version", "2.0f1", DARWIN_IO_PROPERTY_STRING, sizeof("2.0f1") - 1},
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

// Standard 80-byte AppleSMCClient SMCKeyData_t structure (matches macOS IOKit ABI).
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
    uint8_t bytes[32];
} SMCKeyData;

_Static_assert(sizeof(SMCKeyData) == 80, "AppleSMCClient SMCKeyData_t size");

enum {
    SMC_SELECTOR_OPEN = 0,
    SMC_SELECTOR_CLOSE = 1,
    SMC_SELECTOR_HANDLE_YPC_EVENT = 2,

    SMC_CMD_READ_KEY = 5,
    SMC_CMD_WRITE_KEY = 6,
    SMC_CMD_GET_KEY_FROM_INDEX = 8,
    SMC_CMD_GET_KEY_INFO = 9,

    SMC_RESULT_OK = 0x00,
    SMC_RESULT_KEY_NOT_FOUND = 0x84,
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

static DarwinSmcKeyEntry darwin_smc_keys[] = {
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

static DarwinSmcKeyEntry *darwin_smc_find_key(uint32_t key) {
    size_t count = sizeof(darwin_smc_keys) / sizeof(darwin_smc_keys[0]);
    for (size_t i = 0; i < count; ++i) {
        if (darwin_smc_keys[i].key == key) return &darwin_smc_keys[i];
    }
    return NULL;
}

uint32_t darwin_device_smc_call_method(const DarwinIOMethod *method,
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
        if (method->input_size < sizeof(SMCKeyData) || !method->input ||
            !out_struct || out_struct_cap < sizeof(SMCKeyData) || method->output_size < sizeof(SMCKeyData)) {
            return DARWIN_IO_RETURN_BAD_ARGUMENT;
        }
        SMCKeyData in, out;
        memcpy(&in, method->input, sizeof(in));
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
                out.result = SMC_RESULT_KEY_NOT_FOUND;
            }
        } else if (in.data8 == SMC_CMD_GET_KEY_INFO) {
            DarwinSmcKeyEntry *entry = darwin_smc_find_key(in.key);
            if (entry) {
                out.keyInfo.dataSize = entry->data_size;
                out.keyInfo.dataType = entry->data_type;
                out.keyInfo.dataAttributes = entry->data_attrs;
                out.result = SMC_RESULT_OK;
            } else {
                out.result = SMC_RESULT_KEY_NOT_FOUND;
            }
        } else if (in.data8 == SMC_CMD_READ_KEY) {
            DarwinSmcKeyEntry *entry = darwin_smc_find_key(in.key);
            if (entry) {
                out.keyInfo.dataSize = entry->data_size;
                out.keyInfo.dataType = entry->data_type;
                out.keyInfo.dataAttributes = entry->data_attrs;
                if (entry->key == SMC_FOURCC('#', 'K', 'E', 'Y')) {
                    out.bytes[0] = (uint8_t)((key_count >> 24) & 0xff);
                    out.bytes[1] = (uint8_t)((key_count >> 16) & 0xff);
                    out.bytes[2] = (uint8_t)((key_count >> 8) & 0xff);
                    out.bytes[3] = (uint8_t)(key_count & 0xff);
                } else {
                    memcpy(out.bytes, entry->value, entry->data_size);
                }
                out.result = SMC_RESULT_OK;
            } else {
                out.result = SMC_RESULT_KEY_NOT_FOUND;
            }
        } else if (in.data8 == SMC_CMD_WRITE_KEY) {
            DarwinSmcKeyEntry *entry = darwin_smc_find_key(in.key);
            if (entry && entry->data_size <= sizeof(entry->value)) {
                memcpy(entry->value, in.bytes, entry->data_size);
            }
            out.result = SMC_RESULT_OK;
        } else {
            out.result = SMC_RESULT_OK;
        }

        memcpy(out_struct, &out, sizeof(out));
        if (out_struct_size) *out_struct_size = sizeof(out);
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
