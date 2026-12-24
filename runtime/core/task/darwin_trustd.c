#include "core/task/darwin_trustd.h"

#include "abi/darwin/trust.h"
#include "core/fd/files.h"
#include "core/fs/fs.h"
#include "core/linux_errno.h"
#include "core/task/darwin_xpc.h"
#include "core/task/task.h"

#include <stdlib.h>
#include <string.h>

enum {
    TRUSTD_OP_EVALUATE = 8u,
    TRUSTD_OP_TRUST_SETTINGS_COPY_DATA = 128u,
    TRUSTD_MAX_INPUT_CERTS = 32,
    TRUSTD_MAX_ANCHORS = 128,
    TRUSTD_ROOTS_FILE_MAX = 2 * 1024 * 1024, // 2 MiB cap for /etc/ssl/cert.pem
};

// CFAbsoluteTime epoch (2001-01-01 00:00:00 UTC) minus Unix epoch (1970-01-01 00:00:00 UTC).
static const int64_t CF_EPOCH_UNIX_OFFSET = 978307200LL;

struct DarwinTrustdState {
    DarwinTrustStore *store;
    int roots_loaded;
};

typedef struct {
    uint64_t operation;
    int has_verify_date;
    double verify_date;
    int has_anchors;
    int keychains_allowed;
    char ssl_hostname[256];
    DarwinTrustDer certs[TRUSTD_MAX_INPUT_CERTS];
    size_t cert_count;
    DarwinTrustDer anchors[TRUSTD_MAX_ANCHORS];
    size_t anchor_count;
} TrustEvalRequest;

DarwinTrustdState *darwin_trustd_create(void) {
    DarwinTrustdState *state = calloc(1, sizeof(*state));
    if (!state) return NULL;
    state->store = darwin_trust_store_create();
    if (!state->store) {
        free(state);
        return NULL;
    }
    return state;
}

void darwin_trustd_destroy(DarwinTrustdState *state) {
    if (!state) return;
    darwin_trust_store_destroy(state->store);
    free(state);
}

int darwin_trustd_add_roots_pem(DarwinTrustdState *state, const unsigned char *pem, size_t pem_len) {
    if (!state || !state->store) return -1;
    if (darwin_trust_store_add_pem(state->store, pem, pem_len) == 0) {
        state->roots_loaded = 1;
        return 0;
    }
    return -1;
}

static unsigned char *trustd_vfs_read_file(KernelFiles *files, const char *path, size_t *len_out) {
    *len_out = 0;
    if (!files || !path || !path[0]) return NULL;
    KernelPath kp;
    if (kernel_path_resolve(files, KERNEL_AT_FDCWD, path, KERNEL_PATH_FOLLOW, &kp))
        return NULL;
    unsigned char *buf = NULL;
    const KernelMount *m = kp.mount;
    KernelOpened opened = {0};
    int err = (m && m->ops && m->ops->open)
                  ? m->ops->open(m->fs, kp.node, kp.rest, KOPEN_RDONLY, 0, NULL, &opened)
                  : -LINUX_ENOENT;
    if (err == -LINUX_ENOENT && m && m->fallback && m->fallback->ops && m->fallback->ops->open) {
        const char *rel = kernel_mount_relative_path(m->fallback, path);
        if (rel) err = m->fallback->ops->open(m->fallback->fs, m->fallback->root, rel, KOPEN_RDONLY, 0, NULL, &opened);
    }
    if (!err) {
        GuestFdResource res = opened.resource;
        size_t cap = 262144;
        buf = malloc(cap + 1);
        if (buf) {
            size_t total = 0;
            while (total < TRUSTD_ROOTS_FILE_MAX) {
                if (total == cap) {
                    size_t next_cap = cap * 2;
                    if (next_cap > TRUSTD_ROOTS_FILE_MAX) next_cap = TRUSTD_ROOTS_FILE_MAX;
                    unsigned char *grown = realloc(buf, next_cap + 1);
                    if (!grown) break;
                    buf = grown;
                    cap = next_cap;
                }
                int64_t n = -1;
                if (res.ops && res.ops->pread)
                    n = res.ops->pread(res.metadata, buf + total, cap - total, (int64_t)total);
                else if (res.ops && res.ops->read)
                    n = res.ops->read(res.metadata, buf + total, cap - total, 0);
                if (n <= 0) break;
                if ((size_t)n > cap - total) n = (int64_t)(cap - total);
                total += (size_t)n;
            }
            if (total == 0) {
                free(buf);
                buf = NULL;
            } else {
                if (total > cap) total = cap;
                buf[total] = '\0';
                *len_out = total;
            }
        }
        kernel_opened_release(&opened);
    }
    kernel_path_release(&kp);
    return buf;
}

static void trustd_ensure_system_roots(DarwinTrustdState *state, KernelTask *task) {
    if (state->roots_loaded) return;
    state->roots_loaded = 1;
    if (!task || !task->process || !task->process->files) return;
    static const char *const kPaths[] = {
        "/etc/ssl/cert.pem",
        "/private/etc/ssl/cert.pem",
        "/etc/ssl/certs/ca-certificates.crt",
    };
    for (size_t i = 0; i < sizeof(kPaths) / sizeof(kPaths[0]); ++i) {
        size_t len = 0;
        unsigned char *pem = trustd_vfs_read_file(task->process->files, kPaths[i], &len);
        if (!pem) continue;
        int rc = darwin_trust_store_add_pem(state->store, pem, len);
        free(pem);
        if (rc == 0) return;
    }
}

static int parse_data_array(const unsigned char *data, size_t len, size_t *pos,
                            DarwinTrustDer *out, size_t max_items, size_t *count_out) {
    uint32_t count = 0;
    size_t end = 0;
    if (!darwin_xpc_begin_read_container(data, len, pos, DARWIN_XPC_ARRAY, &count, &end))
        return 0;
    *count_out = 0;
    for (uint32_t i = 0; i < count && *pos < end; ++i) {
        const unsigned char *ptr = NULL;
        size_t dlen = 0;
        if (darwin_xpc_read_data(data, end, pos, &ptr, &dlen)) {
            if (*count_out < max_items && dlen > 0) {
                out[*count_out].ptr = ptr;
                out[*count_out].len = dlen;
                (*count_out)++;
            }
        } else {
            if (!darwin_xpc_skip_value(data, end, pos, 1)) return 0;
        }
    }
    *pos = end;
    return 1;
}

static int parse_policy_options(const unsigned char *data, size_t len, size_t *pos,
                                char *hostname_out, size_t hostname_cap) {
    uint32_t count = 0;
    size_t end = 0;
    if (!darwin_xpc_begin_read_container(data, len, pos, DARWIN_XPC_DICTIONARY, &count, &end))
        return 0;
    for (uint32_t i = 0; i < count && *pos < end; ++i) {
        const char *key = darwin_xpc_read_key(data, end, pos);
        if (!key) return 0;
        if (!strcmp(key, "SSLHostname") && !hostname_out[0]) {
            if (!darwin_xpc_read_string(data, end, pos, hostname_out, hostname_cap)) return 0;
        } else {
            if (!darwin_xpc_skip_value(data, end, pos, 2)) return 0;
        }
    }
    *pos = end;
    return 1;
}

static int parse_policies_array(const unsigned char *data, size_t len, size_t *pos,
                                char *hostname_out, size_t hostname_cap) {
    uint32_t count = 0;
    size_t end = 0;
    if (!darwin_xpc_begin_read_container(data, len, pos, DARWIN_XPC_ARRAY, &count, &end))
        return 0;
    for (uint32_t i = 0; i < count && *pos < end; ++i) {
        uint32_t pair_count = 0;
        size_t pair_end = 0;
        size_t saved = *pos;
        if (darwin_xpc_begin_read_container(data, end, pos, DARWIN_XPC_ARRAY, &pair_count, &pair_end)) {
            for (uint32_t j = 0; j < pair_count && *pos < pair_end; ++j) {
                if (*pos + 4 <= pair_end && darwin_xpc_rd_u32(data + *pos) == DARWIN_XPC_DICTIONARY) {
                    if (!parse_policy_options(data, pair_end, pos, hostname_out, hostname_cap)) return 0;
                } else {
                    if (!darwin_xpc_skip_value(data, pair_end, pos, 2)) return 0;
                }
            }
            *pos = pair_end;
        } else {
            *pos = saved;
            if (!darwin_xpc_skip_value(data, end, pos, 1)) return 0;
        }
    }
    *pos = end;
    return 1;
}

static int parse_trust_request(const void *xpc, size_t xpc_len, TrustEvalRequest *req) {
    memset(req, 0, sizeof(*req));
    req->keychains_allowed = -1;
    const unsigned char *data = xpc;
    uint32_t count = 0;
    size_t pos = 0, end = 0;
    if (!darwin_xpc_begin_read_root(xpc, xpc_len, &count, &pos, &end)) return 0;

    for (uint32_t i = 0; i < count && pos < end; ++i) {
        const char *key = darwin_xpc_read_key(data, end, &pos);
        if (!key) return 0;
        if (!strcmp(key, "operation")) {
            if (!darwin_xpc_read_u64(data, end, &pos, &req->operation)) return 0;
        } else if (!strcmp(key, "verifyDate")) {
            if (!darwin_xpc_read_double(data, end, &pos, &req->verify_date)) return 0;
            req->has_verify_date = 1;
        } else if (!strcmp(key, "keychainsAllowed")) {
            if (!darwin_xpc_read_bool(data, end, &pos, &req->keychains_allowed)) return 0;
        } else if (!strcmp(key, "certificates")) {
            if (!parse_data_array(data, end, &pos, req->certs, TRUSTD_MAX_INPUT_CERTS, &req->cert_count))
                return 0;
        } else if (!strcmp(key, "anchors")) {
            req->has_anchors = 1;
            if (!parse_data_array(data, end, &pos, req->anchors, TRUSTD_MAX_ANCHORS, &req->anchor_count))
                return 0;
        } else if (!strcmp(key, "policies")) {
            if (!parse_policies_array(data, end, &pos, req->ssl_hostname, sizeof(req->ssl_hostname)))
                return 0;
        } else {
            if (!darwin_xpc_skip_value(data, end, &pos, 0)) return 0;
        }
    }
    return 1;
}

static size_t der_len_size(size_t len) {
    if (len < 128) return 1;
    if (len < 256) return 2;
    return 3;
}

static size_t der_write_len(unsigned char *dst, size_t cap, size_t pos, size_t len) {
    if (len < 128) {
        if (pos + 1 > cap) return 0;
        dst[pos++] = (unsigned char)len;
    } else if (len < 256) {
        if (pos + 2 > cap) return 0;
        dst[pos++] = 0x81u;
        dst[pos++] = (unsigned char)len;
    } else {
        if (pos + 3 > cap) return 0;
        dst[pos++] = 0x82u;
        dst[pos++] = (unsigned char)(len >> 8);
        dst[pos++] = (unsigned char)(len & 0xffu);
    }
    return pos;
}

// Encode a DER-encoded CFArray of N CFDictionaries (`details` field in trustd XPC reply).
// Each cert gets `{}` (0x31 0x00) when trusted; cert 0 gets failure bool-false keys on error.
static size_t build_details_der(unsigned char *buf, size_t cap, size_t chain_len, uint32_t flags) {
    unsigned char leaf_body[256];
    size_t leaf_len = 0;
    const char *keys[4];
    size_t key_count = 0;
    if (flags & DARWIN_TRUST_FLAG_HOSTNAME) keys[key_count++] = "SSLHostname";
    if (flags & DARWIN_TRUST_FLAG_TEMPORAL) keys[key_count++] = "TemporalValidity";
    if (flags & DARWIN_TRUST_FLAG_ANCHOR) keys[key_count++] = "AnchorTrusted";
    if ((flags & DARWIN_TRUST_FLAG_OTHER) && key_count == 0) keys[key_count++] = "ValidIntermediates";

    for (size_t i = 0; i < key_count; ++i) {
        size_t klen = strlen(keys[i]);
        size_t kv_body = 1 + der_len_size(klen) + klen + 3;
        size_t entry_len = 1 + der_len_size(kv_body) + kv_body;
        if (leaf_len + entry_len > sizeof(leaf_body)) break;
        leaf_body[leaf_len++] = 0x30u;
        leaf_len = der_write_len(leaf_body, sizeof(leaf_body), leaf_len, kv_body);
        leaf_body[leaf_len++] = 0x0cu;
        leaf_len = der_write_len(leaf_body, sizeof(leaf_body), leaf_len, klen);
        memcpy(leaf_body + leaf_len, keys[i], klen);
        leaf_len += klen;
        leaf_body[leaf_len++] = 0x01u;
        leaf_body[leaf_len++] = 0x01u;
        leaf_body[leaf_len++] = 0x00u;
    }

    size_t leaf_set_len = 1 + der_len_size(leaf_len) + leaf_len;
    size_t rest_count = chain_len > 0 ? chain_len - 1 : 0;
    size_t seq_body_len = (chain_len > 0 ? leaf_set_len : 0) + rest_count * 2;
    size_t total = 1 + der_len_size(seq_body_len) + seq_body_len;
    if (total > cap) return 0;

    size_t p = 0;
    buf[p++] = 0x30u;
    p = der_write_len(buf, cap, p, seq_body_len);
    if (!p) return 0;
    if (chain_len > 0) {
        buf[p++] = 0x31u;
        p = der_write_len(buf, cap, p, leaf_len);
        if (!p) return 0;
        if (leaf_len) {
            memcpy(buf + p, leaf_body, leaf_len);
            p += leaf_len;
        }
        for (size_t i = 1; i < chain_len; ++i) {
            buf[p++] = 0x31u;
            buf[p++] = 0x00u;
        }
    }
    return p;
}

static size_t handle_trust_evaluate(DarwinTrustdState *state, KernelTask *task,
                                    const TrustEvalRequest *req,
                                    void *out_buf, size_t out_cap) {
    trustd_ensure_system_roots(state, task);

    // When SecTrustSetAnchorCertificates was called without SecTrustSetAnchorCertificatesOnly(false),
    // Security.framework sets keychainsAllowed=false; otherwise system roots are allowed too.
    int allow_system = (req->keychains_allowed != 0) && (!req->has_anchors || req->keychains_allowed == 1);
    int64_t verify_unix = req->has_verify_date ? ((int64_t)req->verify_date + CF_EPOCH_UNIX_OFFSET) : 0;

    DarwinTrustOutcome outcome;
    darwin_trust_evaluate(state->store,
                          req->certs, req->cert_count,
                          req->has_anchors ? req->anchors : NULL, req->anchor_count,
                          allow_system,
                          req->ssl_hostname[0] ? req->ssl_hostname : NULL,
                          req->has_verify_date, verify_unix,
                          &outcome);

    DarwinTrustDer out_chain[TRUSTD_MAX_INPUT_CERTS];
    size_t out_chain_count = 0;
    if (outcome.result == DARWIN_TRUST_RESULT_UNSPECIFIED && outcome.chain_count > 0) {
        for (size_t i = 0; i < outcome.chain_count && out_chain_count < TRUSTD_MAX_INPUT_CERTS; ++i) {
            out_chain[out_chain_count].ptr = outcome.chain_der[i];
            out_chain[out_chain_count].len = outcome.chain_len[i];
            out_chain_count++;
        }
    }
    if (out_chain_count == 0) {
        for (size_t i = 0; i < req->cert_count && i < TRUSTD_MAX_INPUT_CERTS; ++i)
            out_chain[out_chain_count++] = req->certs[i];
    }

    unsigned char details_der[512];
    size_t details_len = build_details_der(details_der, sizeof(details_der), out_chain_count,
                                           outcome.result == DARWIN_TRUST_RESULT_UNSPECIFIED ? 0u : outcome.flags);
    static const unsigned char kEmptyDictDer[2] = {0x31u, 0x00u};

    DarwinXpcWriter w = {.buf = out_buf, .cap = out_cap, .pos = 0, .overflow = 0};
    darwin_xpc_write_header(&w);
    size_t root_off = darwin_xpc_begin_container(&w, DARWIN_XPC_DICTIONARY, 4u);
    darwin_xpc_write_kv_i64(&w, "result", outcome.result);
    darwin_xpc_write_key(&w, "chain");
    size_t chain_off = darwin_xpc_begin_container(&w, DARWIN_XPC_ARRAY, (uint32_t)out_chain_count);
    for (size_t i = 0; i < out_chain_count; ++i) {
        darwin_xpc_write_u32(&w, DARWIN_XPC_DATA);
        darwin_xpc_write_u32(&w, (uint32_t)out_chain[i].len);
        darwin_xpc_write_bytes(&w, out_chain[i].ptr, out_chain[i].len);
        size_t rem = out_chain[i].len & 3u;
        if (rem) darwin_xpc_write_zero(&w, 4u - rem);
    }
    darwin_xpc_end_container(&w, chain_off, (uint32_t)out_chain_count);
    darwin_xpc_write_kv_data(&w, "details", details_der, details_len);
    darwin_xpc_write_kv_data(&w, "info", kEmptyDictDer, sizeof(kEmptyDictDer));
    darwin_xpc_end_container(&w, root_off, 4u);

    darwin_trust_outcome_free(&outcome);
    return w.overflow ? 0 : w.pos;
}

static size_t handle_trust_settings_copy_data(void *out_buf, size_t out_cap) {
    static const char kEmptyTrustSettingsPlist[] =
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
        "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" "
        "\"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
        "<plist version=\"1.0\">\n"
        "<dict>\n"
        "\t<key>trustList</key>\n"
        "\t<dict/>\n"
        "\t<key>trustVersion</key>\n"
        "\t<integer>1</integer>\n"
        "</dict>\n"
        "</plist>\n";
    DarwinXpcWriter w = {.buf = out_buf, .cap = out_cap, .pos = 0, .overflow = 0};
    darwin_xpc_write_header(&w);
    size_t root_off = darwin_xpc_begin_container(&w, DARWIN_XPC_DICTIONARY, 1u);
    darwin_xpc_write_kv_data(&w, "status", kEmptyTrustSettingsPlist, sizeof(kEmptyTrustSettingsPlist) - 1);
    darwin_xpc_end_container(&w, root_off, 1u);
    return w.overflow ? 0 : w.pos;
}

size_t darwin_trustd_handle_xpc(DarwinTrustdState *state, KernelTask *task,
                                const void *xpc_in, size_t xpc_len,
                                void *out_buf, size_t out_cap) {
    if (!state || !xpc_in || !out_buf || out_cap < 64) return 0;
    TrustEvalRequest req;
    if (!parse_trust_request(xpc_in, xpc_len, &req)) return 0;

    if (req.operation == TRUSTD_OP_EVALUATE)
        return handle_trust_evaluate(state, task, &req, out_buf, out_cap);

    if (req.operation == TRUSTD_OP_TRUST_SETTINGS_COPY_DATA)
        return handle_trust_settings_copy_data(out_buf, out_cap);

    // Other trustd operations not yet modeled: return errSecItemNotFound (-25300).
    DarwinXpcWriter w = {.buf = out_buf, .cap = out_cap, .pos = 0, .overflow = 0};
    darwin_xpc_write_header(&w);
    size_t root_off = darwin_xpc_begin_container(&w, DARWIN_XPC_DICTIONARY, 1u);
    darwin_xpc_write_kv_i64(&w, "status", -25300);
    darwin_xpc_end_container(&w, root_off, 1u);
    return w.overflow ? 0 : w.pos;
}
