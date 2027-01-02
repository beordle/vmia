#include "personality/darwin/configd.h"

#include "abi/darwin/wire.h"
#include "personality/darwin/xpc.h"

#include <string.h>

static const char PLIST_IPV4[] =
    "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
    "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" "
    "\"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
    "<plist version=\"1.0\"><dict>"
    "<key>PrimaryInterface</key><string>en0</string>"
    "<key>PrimaryService</key><string>vmia-default</string>"
    "<key>Router</key><string>10.0.2.2</string>"
    "</dict></plist>\n";

static const char PLIST_DNS[] =
    "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
    "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" "
    "\"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
    "<plist version=\"1.0\"><dict>"
    "<key>ServerAddresses</key><array><string>8.8.8.8</string><string>1.1.1.1</string></array>"
    "</dict></plist>\n";

static const char PLIST_PROXIES[] =
    "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
    "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" "
    "\"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
    "<plist version=\"1.0\"><dict>"
    "<key>HTTPEnable</key><integer>0</integer>"
    "<key>HTTPSEnable</key><integer>0</integer>"
    "<key>SOCKSEnable</key><integer>0</integer>"
    "</dict></plist>\n";

static const char PLIST_EN0_IPV4[] =
    "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
    "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" "
    "\"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
    "<plist version=\"1.0\"><dict>"
    "<key>Addresses</key><array><string>10.0.2.15</string></array>"
    "<key>Router</key><string>10.0.2.2</string>"
    "<key>SubnetMasks</key><array><string>255.255.255.0</string></array>"
    "</dict></plist>\n";

static const char PLIST_EN0_LINK[] =
    "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
    "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" "
    "\"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
    "<plist version=\"1.0\"><dict>"
    "<key>Active</key><true/>"
    "</dict></plist>\n";

static const char PLIST_SYSTEM[] =
    "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
    "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" "
    "\"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
    "<plist version=\"1.0\"><dict>"
    "<key>ComputerName</key><string>vmia</string>"
    "<key>HostName</key><string>vmia.local</string>"
    "<key>LocalHostName</key><string>vmia</string>"
    "</dict></plist>\n";

static const char PLIST_EMPTY_ARRAY[] =
    "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
    "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" "
    "\"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
    "<plist version=\"1.0\"><array/></plist>\n";

static const char PLIST_EMPTY_DICT[] =
    "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
    "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" "
    "\"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
    "<plist version=\"1.0\"><dict/></plist>\n";

static int key_equals(const char *key, size_t key_len, const char *lit) {
    size_t n = strlen(lit);
    return key_len == n && !memcmp(key, lit, n);
}

const char *darwin_configd_lookup_key(const char *key, size_t key_len, size_t *out_len) {
    if (!key) return NULL;
    // Strip trailing NUL if the caller included it in xmlData length.
    while (key_len && key[key_len - 1] == '\0') --key_len;
    const char *val = NULL;
    size_t len = 0;
    if (key_equals(key, key_len, "State:/Network/Global/IPv4")) {
        val = PLIST_IPV4;
        len = sizeof(PLIST_IPV4) - 1;
    } else if (key_equals(key, key_len, "State:/Network/Global/DNS") ||
               key_equals(key, key_len, "State:/Network/Service/vmia-default/DNS")) {
        val = PLIST_DNS;
        len = sizeof(PLIST_DNS) - 1;
    } else if (key_equals(key, key_len, "State:/Network/Global/Proxies") ||
               key_equals(key, key_len, "Setup:/Network/Global/Proxies")) {
        val = PLIST_PROXIES;
        len = sizeof(PLIST_PROXIES) - 1;
    } else if (key_equals(key, key_len, "State:/Network/Interface/en0/IPv4") ||
               key_equals(key, key_len, "State:/Network/Service/vmia-default/IPv4")) {
        val = PLIST_EN0_IPV4;
        len = sizeof(PLIST_EN0_IPV4) - 1;
    } else if (key_equals(key, key_len, "State:/Network/Interface/en0/Link")) {
        val = PLIST_EN0_LINK;
        len = sizeof(PLIST_EN0_LINK) - 1;
    } else if (key_equals(key, key_len, "Setup:/System")) {
        val = PLIST_SYSTEM;
        len = sizeof(PLIST_SYSTEM) - 1;
    }
    if (out_len) *out_len = len;
    return val;
}

const char *darwin_configd_empty_array_plist(size_t *out_len) {
    if (out_len) *out_len = sizeof(PLIST_EMPTY_ARRAY) - 1;
    return PLIST_EMPTY_ARRAY;
}

const char *darwin_configd_empty_dict_plist(size_t *out_len) {
    if (out_len) *out_len = sizeof(PLIST_EMPTY_DICT) - 1;
    return PLIST_EMPTY_DICT;
}

static void put_ndr(unsigned char *p) {
    static const unsigned char ndr[8] = {0, 0, 0, 0, 1, 0, 0, 0};
    memcpy(p, ndr, sizeof(ndr));
}

static void put_trailer(unsigned char *p) {
    const uint32_t trailer[2] = {0, 8};
    memcpy(p, trailer, sizeof(trailer));
}

size_t darwin_configd_open_reply(void *out, uint32_t local_port, uint32_t session_port, int32_t sc_status) {
    unsigned char *buf = out;
    memset(buf, 0, 60);
    DarwinMachHeader hdr = {
        .bits = 0x80000000u | (18u << 8), // MACH_MSGH_BITS_COMPLEX | local=MOVE_SEND_ONCE
        .size = 52,
        .remote_port = 0,
        .local_port = local_port,
        .id = DARWIN_CONFIGD_OPEN + 100,
    };
    memcpy(buf, &hdr, sizeof(hdr));
    uint32_t count = 1;
    memcpy(buf + 24, &count, sizeof(count));
    DarwinMachPortDescriptor desc = {
        .name = session_port,
        .disposition = 17, // MACH_MSG_TYPE_PORT_SEND (MOVE_SEND)
        .type = 0,
    };
    memcpy(buf + 28, &desc, sizeof(desc));
    put_ndr(buf + 40);
    memcpy(buf + 48, &sc_status, sizeof(sc_status));
    put_trailer(buf + 52);
    return 60;
}

size_t darwin_configd_simple_reply(void *out, uint32_t local_port, int32_t req_id,
                                   int with_instance, int32_t sc_status) {
    unsigned char *buf = out;
    uint32_t msg_size = with_instance ? 44u : 40u;
    memset(buf, 0, msg_size + 8);
    DarwinMachHeader hdr = {
        .bits = 18u << 8,
        .size = msg_size,
        .remote_port = 0,
        .local_port = local_port,
        .id = req_id + 100,
    };
    memcpy(buf, &hdr, sizeof(hdr));
    put_ndr(buf + 24);
    int32_t ret_code = 0;
    memcpy(buf + 32, &ret_code, sizeof(ret_code));
    if (with_instance) {
        int32_t instance = 1;
        memcpy(buf + 36, &instance, sizeof(instance));
        memcpy(buf + 40, &sc_status, sizeof(sc_status));
    } else {
        memcpy(buf + 36, &sc_status, sizeof(sc_status));
    }
    put_trailer(buf + msg_size);
    return msg_size + 8;
}

size_t darwin_configd_ool_reply(void *out, uint32_t local_port, int32_t req_id,
                                int with_instance, uint64_t ool_addr, uint32_t ool_size, int32_t sc_status) {
    unsigned char *buf = out;
    uint32_t msg_size = with_instance ? 64u : 60u;
    memset(buf, 0, msg_size + 8);
    DarwinMachHeader hdr = {
        .bits = 0x80000000u | (18u << 8),
        .size = msg_size,
        .remote_port = 0,
        .local_port = local_port,
        .id = req_id + 100,
    };
    memcpy(buf, &hdr, sizeof(hdr));
    uint32_t count = 1;
    memcpy(buf + 24, &count, sizeof(count));
    DarwinMachOolDescriptor ool = {
        .address = ool_size ? ool_addr : 0,
        .deallocate = ool_size ? 1 : 0,
        .copy = 0,
        .pad = 0,
        .type = 1, // MACH_MSG_OOL_DESCRIPTOR
        .size = ool_size,
    };
    memcpy(buf + 28, &ool, sizeof(ool));
    put_ndr(buf + 44);
    memcpy(buf + 52, &ool_size, sizeof(ool_size));
    if (with_instance) {
        int32_t instance = 1;
        memcpy(buf + 56, &instance, sizeof(instance));
        memcpy(buf + 60, &sc_status, sizeof(sc_status));
    } else {
        memcpy(buf + 56, &sc_status, sizeof(sc_status));
    }
    put_trailer(buf + msg_size);
    return msg_size + 8;
}

size_t darwin_nwi_handle_xpc(const void *xpc_in, size_t xpc_in_len, void *out_buf, size_t out_cap) {
    (void)xpc_in;
    (void)xpc_in_len;
    if (!out_buf || out_cap < 384) return 0;
    // Build a 268-byte nwi_state (NWI_STATE_VERSION = 0x20170601, max_ifstate_count = 1):
    // 40-byte header + 1*112-byte IPv4 nwi_ifstate + 1*112-byte IPv6 nwi_ifstate + 1*4-byte index.
    // Verified against libsystem_info nwi_state_get_{first_ifstate,reachability_flags,generation}.
    unsigned char nwi[268];
    memset(nwi, 0, sizeof(nwi));
    uint32_t version = 0x20170601u;
    uint32_t max_if = 1u, v4_cnt = 1u, v6_cnt = 0u;
    uint32_t reach_dns = 2u, state_flags = 0u, reach_v4 = 2u, reach_v6 = 0u;
    uint64_t gen = 1u;
    memcpy(nwi + 0x00, &version, 4);
    memcpy(nwi + 0x04, &max_if, 4);
    memcpy(nwi + 0x08, &v4_cnt, 4);
    memcpy(nwi + 0x0c, &v6_cnt, 4);
    memcpy(nwi + 0x10, &reach_dns, 4);
    memcpy(nwi + 0x14, &state_flags, 4);
    memcpy(nwi + 0x18, &reach_v4, 4);
    memcpy(nwi + 0x1c, &reach_v6, 4);
    memcpy(nwi + 0x20, &gen, 8);
    // IPv4 nwi_ifstate[0] at offset 0x28 (112 bytes)
    unsigned char *ifs = nwi + 0x28;
    memcpy(ifs + 0x00, "en0", 3);
    uint64_t if_flags = 0x00001014u;
    uint32_t rank = 0x0100000bu;
    uint32_t af = 2u; // AF_INET
    static const unsigned char ip[4] = {10, 0, 2, 15};
    memcpy(ifs + 0x10, &if_flags, 8);
    memcpy(ifs + 0x1c, &rank, 4);
    memcpy(ifs + 0x20, &af, 4);
    memcpy(ifs + 0x24, ip, 4);
    memcpy(ifs + 0x34, &gen, 8);
    memcpy(ifs + 0x3c, &reach_v4, 4);

    DarwinXpcWriter w = {.buf = out_buf, .cap = out_cap, .pos = 0, .overflow = 0};
    darwin_xpc_write_header(&w);
    size_t root = darwin_xpc_begin_container(&w, DARWIN_XPC_DICTIONARY, 1u);
    darwin_xpc_write_kv_data(&w, "configuration", nwi, sizeof(nwi));
    darwin_xpc_end_container(&w, root, 1u);
    return w.overflow ? 0 : w.pos;
}
