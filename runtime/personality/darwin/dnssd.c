#include "personality/darwin/dnssd.h"
#include "personality/darwin/xpc.h"

#include <string.h>

enum {
    DNSSD_FLAG_ADD = 0x40000002u, // kDNSServiceFlagsAdd | 0x40000000 (XPC batch marker)
    DNSSD_ERR_NO_SUCH_RECORD = -65554,
    DNSSD_CLASS_IN = 1,
    DNSSD_TYPE_A = 1,
    DNSSD_TYPE_HTTPS = 65,
};

static int parse_params_dict(const unsigned char *data, size_t len, size_t *pos,
                             DarwinDnssdRequest *out) {
    uint32_t count = 0;
    size_t end = 0;
    if (!darwin_xpc_begin_read_container(data, len, pos, DARWIN_XPC_DICTIONARY, &count, &end))
        return 0;

    for (uint32_t i = 0; i < count && *pos < end; ++i) {
        const char *key = darwin_xpc_read_key(data, end, pos);
        if (!key) return 0;

        if (!strcmp(key, "hostname")) {
            if (!darwin_xpc_read_string(data, end, pos, out->hostname, sizeof(out->hostname))) return 0;
        } else if (!strcmp(key, "protocols")) {
            if (!darwin_xpc_read_u64(data, end, pos, &out->protocols)) return 0;
        } else if (!strcmp(key, "flags")) {
            if (!darwin_xpc_read_u64(data, end, pos, &out->flags)) return 0;
        } else if (!strcmp(key, "service_scheme")) {
            char tmp[64];
            if (!darwin_xpc_read_string(data, end, pos, tmp, sizeof(tmp))) return 0;
            if (tmp[0]) out->has_service_scheme = 1;
        } else {
            if (!darwin_xpc_skip_value(data, end, pos, 1)) return 0;
        }
    }
    *pos = end;
    return 1;
}

int darwin_dnssd_parse_request(const void *xpc, size_t xpc_len, DarwinDnssdRequest *out) {
    if (!out) return 0;
    memset(out, 0, sizeof(*out));
    const unsigned char *data = xpc;
    uint32_t count = 0;
    size_t p = 0, end = 0;
    if (!darwin_xpc_begin_read_root(xpc, xpc_len, &count, &p, &end)) return 0;

    for (uint32_t i = 0; i < count && p < end; ++i) {
        const char *key = darwin_xpc_read_key(data, end, &p);
        if (!key) return 0;

        if (!strcmp(key, "command")) {
            char cmd[64];
            if (!darwin_xpc_read_string(data, end, &p, cmd, sizeof(cmd))) return 0;
            if (!strcmp(cmd, "getaddrinfo")) out->command = DARWIN_DNSSD_CMD_GETADDRINFO;
            else if (!strcmp(cmd, "stop")) out->command = DARWIN_DNSSD_CMD_STOP;
        } else if (!strcmp(key, "id")) {
            if (!darwin_xpc_read_u64(data, end, &p, &out->id)) return 0;
        } else if (!strcmp(key, "params")) {
            if (!parse_params_dict(data, end, &p, out)) return 0;
        } else {
            if (!darwin_xpc_skip_value(data, end, &p, 0)) return 0;
        }
    }
    return 1;
}

static void w_result_positive(DarwinXpcWriter *w, const char *fqdn, const DarwinDnsRecord *rec) {
    size_t off = darwin_xpc_begin_container(w, DARWIN_XPC_DICTIONARY, 9u);
    darwin_xpc_write_kv_u64(w, "flags", DNSSD_FLAG_ADD);
    darwin_xpc_write_kv_i64(w, "error", 0);
    darwin_xpc_write_kv_u64(w, "interface_index", 0xffffffffULL);
    darwin_xpc_write_kv_u64(w, "rclass", DNSSD_CLASS_IN);
    darwin_xpc_write_kv_empty_array(w, "cname_update");
    darwin_xpc_write_kv_data(w, "rdata", rec->rdata, rec->rdlen);
    darwin_xpc_write_kv_str(w, "rname", fqdn);
    darwin_xpc_write_kv_u64(w, "rtype", rec->type);
    darwin_xpc_write_kv_u64(w, "rprotocol", 0);
    darwin_xpc_end_container(w, off, 9u);
}

static void w_result_negative(DarwinXpcWriter *w, const char *fqdn, uint16_t rtype) {
    size_t off = darwin_xpc_begin_container(w, DARWIN_XPC_DICTIONARY, 9u);
    darwin_xpc_write_kv_u64(w, "flags", DNSSD_FLAG_ADD);
    darwin_xpc_write_kv_i64(w, "error", DNSSD_ERR_NO_SUCH_RECORD);
    darwin_xpc_write_kv_u64(w, "interface_index", 0);
    darwin_xpc_write_kv_u64(w, "rclass", DNSSD_CLASS_IN);
    darwin_xpc_write_kv_data(w, "rdata", NULL, 0);
    darwin_xpc_write_kv_i64(w, "negative_reason", 3);
    darwin_xpc_write_kv_str(w, "rname", fqdn);
    darwin_xpc_write_kv_u64(w, "rtype", rtype);
    darwin_xpc_write_kv_u64(w, "rprotocol", 0);
    darwin_xpc_end_container(w, off, 9u);
}

size_t darwin_dnssd_build_response(const DarwinDnssdRequest *req,
                                   const DarwinDnsRecord *records, size_t count,
                                   void *out, size_t cap) {
    if (!req || !out || cap < 64) return 0;

    char fqdn[260];
    size_t hlen = strlen(req->hostname);
    if (hlen > 255) hlen = 255;
    memcpy(fqdn, req->hostname, hlen);
    if (hlen > 0 && fqdn[hlen - 1] != '.') fqdn[hlen++] = '.';
    fqdn[hlen] = '\0';

    uint32_t total_items = (uint32_t)count;
    int emit_neg_https = req->has_service_scheme ? 1 : 0;
    int emit_neg_a = (count == 0) ? 1 : 0;
    total_items += (uint32_t)(emit_neg_https + emit_neg_a);

    DarwinXpcWriter w = {.buf = out, .cap = cap, .pos = 0, .overflow = 0};
    darwin_xpc_write_header(&w);
    size_t root_off = darwin_xpc_begin_container(&w, DARWIN_XPC_DICTIONARY, 3u);
    darwin_xpc_write_kv_u64(&w, "id", req->id);
    darwin_xpc_write_key(&w, "results");
    size_t arr_off = darwin_xpc_begin_container(&w, DARWIN_XPC_ARRAY, total_items);
    if (emit_neg_https) w_result_negative(&w, fqdn, DNSSD_TYPE_HTTPS);
    if (emit_neg_a) {
        w_result_negative(&w, fqdn, DNSSD_TYPE_A);
    } else {
        for (size_t i = 0; i < count; ++i) w_result_positive(&w, fqdn, &records[i]);
    }
    darwin_xpc_end_container(&w, arr_off, total_items);
    darwin_xpc_write_kv_i64(&w, "error", 0);
    darwin_xpc_end_container(&w, root_off, 3u);

    return w.overflow ? 0 : w.pos;
}
