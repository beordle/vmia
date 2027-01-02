#include "bootstrap.h"

#include <string.h>

enum {
    XPC_MAGIC = 0x40585043u, XPC_MAGIC_V5 = 0x7870633fu, XPC_VERSION = 5, XPC_REPLY = 0x20000000u,
    XPC_INT64 = 0x3000, XPC_UINT64 = 0x4000, XPC_STRING = 0x9000,
    XPC_UUID = 0xa000, XPC_MACH_SEND = 0xd000, XPC_DICTIONARY = 0xf000, XPC_MACH_RECEIVE = 0x15000,
};

static uint32_t read_u32(const unsigned char *data) {
    uint32_t value;
    memcpy(&value, data, sizeof(value));
    return value;
}

static uint64_t read_u64(const unsigned char *data) {
    uint64_t value;
    memcpy(&value, data, sizeof(value));
    return value;
}

static size_t aligned(size_t size) { return (size + 3) & ~(size_t)3; }

int darwin_bootstrap_request(const void *message, size_t size, uint32_t bootstrap,
                             const char **name, uint32_t *user) {
    enum { COMPLEX_PREFIX = 40, XPC_PREFIX = 20 };
    const unsigned char *data = message;
    if (size < sizeof(DarwinMachHeader) + XPC_PREFIX || size > DARWIN_BOOTSTRAP_MESSAGE_MAX) return 0;
    DarwinMachHeader header;
    memcpy(&header, data, sizeof(header));
    if (header.size != size || header.remote_port != bootstrap) return 0;
    // libxpc resolves named connections and checks in Mach service listeners without a domain right.
    int xpc_lookup = header.id == DARWIN_BOOTSTRAP_XPC_LOOKUP;
    int xpc_check_in = header.id == DARWIN_BOOTSTRAP_XPC_CHECK_IN;
    int simple_bootstrap_lookup = (header.id == DARWIN_BOOTSTRAP_LOOKUP) && !(header.bits & 0x80000000u);
    int xpc_simple = xpc_lookup || xpc_check_in || simple_bootstrap_lookup;
    size_t prefix = xpc_simple ? sizeof(header) : COMPLEX_PREFIX;
    if (xpc_simple) {
        if (header.bits & 0x80000000u) return 0;
    } else if ((header.id != DARWIN_BOOTSTRAP_LOOKUP && header.id != DARWIN_BOOTSTRAP_CHECK_IN) ||
               size < COMPLEX_PREFIX + XPC_PREFIX || !(header.bits & 0x80000000u) ||
               read_u32(data + 24) != 1 || read_u32(data + 28) != bootstrap ||
               (data[38] != 19 && data[38] != 17) || data[39] != 0) return 0;
    const unsigned char *xpc = data + prefix;
    size_t xpc_size = size - prefix;
    uint32_t magic = read_u32(xpc);
    if ((magic != XPC_MAGIC && magic != XPC_MAGIC_V5) || read_u32(xpc + 4) != XPC_VERSION ||
        read_u32(xpc + 8) != XPC_DICTIONARY || read_u32(xpc + 12) != xpc_size - 16)
        return 0;
    size_t pos = XPC_PREFIX;
    uint32_t entries = read_u32(xpc + 16);
    uint32_t domain = 0, handle = 0;
    int have_name = 0, have_domain = 0, have_type = 0, have_handle = 0, have_lookup = 0;
    for (uint32_t i = 0; i < entries; ++i) {
        const char *key = (const char *)xpc + pos;
        const char *end = memchr(key, 0, xpc_size - pos);
        if (!end) return 0;
        pos += aligned((size_t)(end - key) + 1);
        if (pos > xpc_size || xpc_size - pos < 4) return 0;
        uint32_t type = read_u32(xpc + pos);
        pos += 4;
        if (type == XPC_STRING && !strcmp(key, "name")) {
            if (have_name || xpc_size - pos < 4) return 0;
            size_t length = read_u32(xpc + pos);
            pos += 4;
            if (!length || length > 128 || aligned(length) > xpc_size - pos ||
                memchr(xpc + pos, 0, length) != xpc + pos + length - 1) return 0;
            *name = (const char *)xpc + pos;
            have_name = 1;
            pos += aligned(length);
        } else if (type == XPC_MACH_SEND && !strcmp(key, "domain-port")) {
            if (xpc_simple || have_domain) return 0;
            have_domain = 1;
        } else if ((type == XPC_INT64 || type == XPC_UINT64) && xpc_size - pos >= 8) {
            uint64_t value = read_u64(xpc + pos);
            if (!strcmp(key, "type")) {
                if (have_type || value > UINT32_MAX) return 0;
                domain = (uint32_t)value;
                have_type = 1;
            } else if (!strcmp(key, "handle")) {
                if (have_handle || value > UINT32_MAX) return 0;
                handle = (uint32_t)value;
                have_handle = 1;
            } else if (xpc_lookup && !strcmp(key, "lookup-handle")) {
                if (have_lookup || value) return 0;
                have_lookup = 1;
            } else if (!xpc_lookup && !xpc_check_in && !strcmp(key, "targetpid")) {
                if (value) return 0;
            } else if (strcmp(key, "flags") && strcmp(key, "subsystem") && strcmp(key, "routine")) {
                return 0;
            }
            pos += 8;
        } else if (!xpc_lookup && !xpc_check_in && type == XPC_UUID && xpc_size - pos >= 16 && !strcmp(key, "instance")) {
            if (read_u64(xpc + pos) || read_u64(xpc + pos + 8)) return 0;
            pos += 16;
        } else {
            return 0;
        }
    }
    if (pos != xpc_size || !have_name || !have_type) return 0;
    if (simple_bootstrap_lookup) {
        if (domain != 1u && domain != 2u && domain != 5u && domain != 7u) return 0;
    } else if (xpc_lookup) {
        if (!have_handle || !have_lookup) return 0;
        // System domain (type=1, handle=0), per-user domain (type=2, handle=uid),
        // process XPC domain (type=5, handle=pid) for bundle XPCServices,
        // and current session domain (type=7, handle=0) used by NSXPCConnection / libxpc.
        if (handle) {
            if (domain != 2u && domain != 5u) return 0;
        } else if (domain != 1u && domain != 7u) {
            return 0;
        }
    } else if (xpc_check_in) {
        // XPC_CONNECTION_MACH_SERVICE_LISTENER checks in against the process domain (type=6, handle=0).
        if (!have_handle || handle || (domain != 6u && domain != 7u)) return 0;
    } else if (!have_domain || domain != 7 || handle) {
        return 0;
    }
    *user = handle;
    return 1;
}

int darwin_bootstrap_register_request(const void *message, size_t size, uint32_t bootstrap,
                                      const char **name, uint32_t *service_port) {
    enum { COMPLEX2_PREFIX = 52, XPC_PREFIX = 20 };
    const unsigned char *data = message;
    if (size < COMPLEX2_PREFIX + XPC_PREFIX || size > DARWIN_BOOTSTRAP_MESSAGE_MAX) return 0;
    DarwinMachHeader header;
    memcpy(&header, data, sizeof(header));
    if (header.size != size || header.remote_port != bootstrap ||
        (header.id != DARWIN_BOOTSTRAP_REGISTER && header.id != DARWIN_BOOTSTRAP_REGISTER2) ||
        !(header.bits & 0x80000000u) || read_u32(data + 24) != 2)
        return 0;
    uint32_t d0 = read_u32(data + 28), d1 = read_u32(data + 40);
    if (data[39] != 0 || data[51] != 0) return 0;
    const unsigned char *xpc = data + COMPLEX2_PREFIX;
    size_t xpc_size = size - COMPLEX2_PREFIX;
    uint32_t magic = read_u32(xpc);
    if ((magic != XPC_MAGIC && magic != XPC_MAGIC_V5) || read_u32(xpc + 4) != XPC_VERSION ||
        read_u32(xpc + 8) != XPC_DICTIONARY || read_u32(xpc + 12) != xpc_size - 16)
        return 0;
    size_t pos = XPC_PREFIX;
    uint32_t entries = read_u32(xpc + 16);
    int have_name = 0;
    uint32_t next_desc = 0;
    for (uint32_t i = 0; i < entries; ++i) {
        const char *key = (const char *)xpc + pos;
        const char *end = memchr(key, 0, xpc_size - pos);
        if (!end) return 0;
        pos += aligned((size_t)(end - key) + 1);
        if (pos > xpc_size || xpc_size - pos < 4) return 0;
        uint32_t type = read_u32(xpc + pos);
        pos += 4;
        if (type == XPC_STRING && !strcmp(key, "name")) {
            if (have_name || xpc_size - pos < 4) return 0;
            size_t length = read_u32(xpc + pos);
            pos += 4;
            if (!length || length > 128 || aligned(length) > xpc_size - pos ||
                memchr(xpc + pos, 0, length) != xpc + pos + length - 1) return 0;
            *name = (const char *)xpc + pos;
            have_name = 1;
            pos += aligned(length);
        } else if (type == XPC_MACH_SEND) {
            ++next_desc;
        } else if (type == 0x2000 /* XPC_BOOL */ && xpc_size - pos >= 4) {
            pos += 4;
        } else if ((type == XPC_INT64 || type == XPC_UINT64) && xpc_size - pos >= 8) {
            pos += 8;
        } else if (type == XPC_UUID && xpc_size - pos >= 16) {
            pos += 16;
        } else {
            return 0;
        }
    }
    if (pos != xpc_size || !have_name || next_desc != 2) return 0;
    uint32_t sp = d0 == bootstrap ? d1 : (d1 == bootstrap ? d0 : 0);
    if (!sp || sp == bootstrap) return 0;
    *service_port = sp;
    return 1;
}

static void put_u32(unsigned char **out, uint32_t value) {
    memcpy(*out, &value, sizeof(value));
    *out += sizeof(value);
}

static void put_key(unsigned char **out, const char *key, uint32_t type) {
    size_t length = strlen(key) + 1;
    memcpy(*out, key, length);
    *out += aligned(length);
    put_u32(out, type);
}

size_t darwin_bootstrap_lookup_reply(void *message, uint32_t local, uint32_t sequence,
                                     uint32_t pid, uint32_t version, uint32_t service, int status) {
    unsigned char *out = message;
    memset(out, 0, DARWIN_BOOTSTRAP_MESSAGE_MAX);
    DarwinMachHeader header = {.bits = 18u << 8, .local_port = local, .id = XPC_REPLY};
    out += sizeof(header);
    if (!status) {
        header.bits |= 0x80000000u;
        const uint32_t descriptor[] = {1, service, 0, 17u << 16};
        memcpy(out, descriptor, sizeof(descriptor));
        out += sizeof(descriptor);
    }

    put_u32(&out, XPC_MAGIC);
    put_u32(&out, XPC_VERSION);
    put_u32(&out, XPC_DICTIONARY);
    unsigned char *length = out;
    out += sizeof(uint32_t);
    put_u32(&out, 3);
    put_key(&out, "rec_execcnt", XPC_UINT64);
    put_u32(&out, version);
    put_u32(&out, 0);
    put_key(&out, "req_pid", XPC_UINT64);
    put_u32(&out, pid);
    put_u32(&out, 0);
    if (status) {
        put_key(&out, "error", XPC_INT64);
        put_u32(&out, (uint32_t)status);
        put_u32(&out, 0);
    } else {
        put_key(&out, "port", XPC_MACH_SEND);
    }
    header.size = (uint32_t)(out - (unsigned char *)message);
    put_u32(&length, (uint32_t)(out - length - sizeof(uint32_t)));
    memcpy(message, &header, sizeof(header));

    // The sender is the VMIA bootstrap service in the guest's root domain.
    const uint32_t trailer[] = {0, 52, sequence, 0, 0, UINT32_MAX, 0, 0, 0, 0, 1, 0, 1};
    memcpy(out, trailer, sizeof(trailer));
    return header.size + sizeof(trailer);
}

size_t darwin_bootstrap_check_in_reply(void *message, uint32_t local, uint32_t sequence, uint32_t port) {
    DarwinMachHeader header = {.bits = 0x80001200u, .size = 72, .local_port = local, .id = XPC_REPLY};
    unsigned char *out = message;
    memset(message, 0, DARWIN_BOOTSTRAP_MESSAGE_MAX);
    memcpy(out, &header, sizeof(header));
    out += sizeof(header);
    const uint32_t body[] = {1, port, 0, 16u << 16, XPC_MAGIC, XPC_VERSION, XPC_DICTIONARY, 16, 1};
    memcpy(out, body, sizeof(body));
    out += sizeof(body);
    put_key(&out, "port", XPC_MACH_RECEIVE);
    const uint32_t trailer[] = {0, 52, sequence, 0, 0, UINT32_MAX, 0, 0, 0, 0, 1, 0, 1};
    memcpy(out, trailer, sizeof(trailer));
    return header.size + sizeof(trailer);
}

size_t darwin_bootstrap_register_reply(void *message, uint32_t local, uint32_t sequence, int status) {
    DarwinMachHeader header = {.bits = 18u << 8, .local_port = local, .id = XPC_REPLY};
    unsigned char *out = message;
    memset(message, 0, DARWIN_BOOTSTRAP_MESSAGE_MAX);
    out += sizeof(header);
    put_u32(&out, XPC_MAGIC);
    put_u32(&out, XPC_VERSION);
    put_u32(&out, XPC_DICTIONARY);
    unsigned char *length = out;
    out += sizeof(uint32_t);
    if (status) {
        put_u32(&out, 1);
        put_key(&out, "error", XPC_INT64);
        put_u32(&out, (uint32_t)status);
        put_u32(&out, 0);
    } else {
        put_u32(&out, 0);
    }
    header.size = (uint32_t)(out - (unsigned char *)message);
    put_u32(&length, (uint32_t)(out - length - sizeof(uint32_t)));
    memcpy(message, &header, sizeof(header));
    const uint32_t trailer[] = {0, 52, sequence, 0, 0, UINT32_MAX, 0, 0, 0, 0, 1, 0, 1};
    memcpy(out, trailer, sizeof(trailer));
    return header.size + sizeof(trailer);
}

size_t darwin_bootstrap_service_info_reply(void *message, uint32_t local, uint32_t sequence,
                                           const char *identifier) {
    enum { XPC_STRING = 0x9000u };
    DarwinMachHeader header = {.bits = 18u << 8, .local_port = local, .id = XPC_REPLY};
    unsigned char *out = message;
    memset(message, 0, DARWIN_BOOTSTRAP_MESSAGE_MAX);
    size_t id_len = identifier ? strlen(identifier) : 0;
    if (id_len > 200) id_len = 200;
    out += sizeof(header);
    put_u32(&out, XPC_MAGIC);
    put_u32(&out, XPC_VERSION);
    put_u32(&out, XPC_DICTIONARY);
    unsigned char *root_len = out;
    out += sizeof(uint32_t);
    put_u32(&out, 2); // "identifier", "xpcservice-dict"
    // 1. "identifier": string
    put_key(&out, "identifier", XPC_STRING);
    put_u32(&out, (uint32_t)(id_len + 1));
    if (id_len) memcpy(out, identifier, id_len); // identifier may be NULL (id_len 0)
    out[id_len] = '\0';
    out += (id_len + 1 + 3u) & ~3u;
    // 2. "xpcservice-dict": { "ServiceType": "Application" }
    put_key(&out, "xpcservice-dict", XPC_DICTIONARY);
    unsigned char *sub_len = out;
    out += sizeof(uint32_t);
    put_u32(&out, 1);
    put_key(&out, "ServiceType", XPC_STRING);
    const char svc_type[] = "Application";
    put_u32(&out, (uint32_t)sizeof(svc_type));
    memcpy(out, svc_type, sizeof(svc_type));
    out += (sizeof(svc_type) + 3u) & ~3u;
    put_u32(&sub_len, (uint32_t)(out - sub_len - sizeof(uint32_t)));
    header.size = (uint32_t)(out - (unsigned char *)message);
    put_u32(&root_len, (uint32_t)(out - root_len - sizeof(uint32_t)));
    memcpy(message, &header, sizeof(header));
    const uint32_t trailer[] = {0, 52, sequence, 0, 0, UINT32_MAX, 0, 0, 0, 0, 1, 0, 1};
    memcpy(out, trailer, sizeof(trailer));
    return header.size + sizeof(trailer);
}
