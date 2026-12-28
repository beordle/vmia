#include "abi/darwin/trust.h"

#include "third_party/mbedtls/include/mbedtls/pem.h"
#include "third_party/mbedtls/include/mbedtls/x509_crt.h"
#include "third_party/mbedtls/include/psa/crypto.h"

#ifndef VMIA_MBEDTLS_CONFIG_H
#error "Mbed TLS was built with settings other than vmia's (third_party/mbedtls/UPSTREAM.txt)"
#endif

#include <stdlib.h>
#include <string.h>

typedef struct {
    const mbedtls_x509_crt *crt;
    unsigned char *orig_der;
    size_t orig_len;
} RewrittenAnchor;

struct DarwinTrustStore {
    mbedtls_x509_crt roots;
    int has_roots;
    int psa_ready;
    RewrittenAnchor *rewritten;
    size_t rewritten_count;
    size_t rewritten_cap;
};

typedef struct {
    int has_verify_date;
    mbedtls_x509_time verify_time;
    const mbedtls_x509_crt *chain[DARWIN_TRUST_MAX_CHAIN];
    int max_depth;
} TrustVerifyCtx;

DarwinTrustStore *darwin_trust_store_create(void) {
    DarwinTrustStore *store = calloc(1, sizeof(*store));
    if (!store) return NULL;
    mbedtls_x509_crt_init(&store->roots);
    return store;
}

void darwin_trust_store_destroy(DarwinTrustStore *store) {
    if (!store) return;
    for (size_t i = 0; i < store->rewritten_count; ++i)
        free(store->rewritten[i].orig_der);
    free(store->rewritten);
    mbedtls_x509_crt_free(&store->roots);
    free(store);
}

static void store_ensure_psa(DarwinTrustStore *store) {
    if (store->psa_ready) return;
    if (psa_crypto_init() == PSA_SUCCESS) store->psa_ready = 1;
}

static const mbedtls_x509_crt *crt_tail(const mbedtls_x509_crt *head) {
    if (!head || !head->raw.p) return NULL;
    while (head->next) head = head->next;
    return head;
}

static void record_rewritten_anchor(DarwinTrustStore *store, const mbedtls_x509_crt *crt,
                                    const unsigned char *orig_der, size_t orig_len) {
    if (!store || !crt || !orig_der || !orig_len) return;
    if (store->rewritten_count == store->rewritten_cap) {
        size_t next_cap = store->rewritten_cap ? store->rewritten_cap * 2 : 64;
        RewrittenAnchor *grown = realloc(store->rewritten, next_cap * sizeof(*grown));
        if (!grown) return;
        store->rewritten = grown;
        store->rewritten_cap = next_cap;
    }
    unsigned char *copy = malloc(orig_len);
    if (!copy) return;
    memcpy(copy, orig_der, orig_len);
    store->rewritten[store->rewritten_count++] = (RewrittenAnchor){
        .crt = crt,
        .orig_der = copy,
        .orig_len = orig_len,
    };
}

// Parse a trusted root anchor DER certificate.
// Vendored Mbed TLS omits MBEDTLS_SHA1_C, which causes mbedtls_x509_crt_parse_der()
// to reject legacy SHA-1 self-signed root CAs (e.g. DigiCert, AAA Certificate Services)
// even though a trust anchor's own self-signature is never verified per RFC 5280 §6.1.
// For trusted root anchors only, rewrite the 9-byte sha1WithRSAEncryption OID to
// sha256WithRSAEncryption so the root's Subject and SubjectPublicKeyInfo can be loaded;
// leaf and intermediate signatures remain strictly verified with SHA-256/384/512.
static int parse_trust_anchor_der(mbedtls_x509_crt *anchors, DarwinTrustStore *orig_store,
                                  const unsigned char *der, size_t der_len) {
    int rc = mbedtls_x509_crt_parse_der(anchors, der, der_len);
    if (rc == 0) return 0;
    // Mbed TLS combines high-level X.509 error (-0x2600) with low-level OID error (-0x002E).
    int hi = (rc < 0) ? -((-rc) & 0xFF80) : 0;
    if (hi != MBEDTLS_ERR_X509_UNKNOWN_SIG_ALG) return rc;

    static const unsigned char kSha1RsaOid[11] = {
        0x06, 0x09, 0x2a, 0x86, 0x48, 0x86, 0xf7, 0x0d, 0x01, 0x01, 0x05
    };
    static const unsigned char kSha256RsaOid[11] = {
        0x06, 0x09, 0x2a, 0x86, 0x48, 0x86, 0xf7, 0x0d, 0x01, 0x01, 0x0b
    };

    unsigned char *patched = malloc(der_len);
    if (!patched) return rc;
    memcpy(patched, der, der_len);
    int replaced = 0;
    for (size_t i = 0; i + sizeof(kSha1RsaOid) <= der_len; ++i) {
        if (memcmp(patched + i, kSha1RsaOid, sizeof(kSha1RsaOid)) == 0) {
            memcpy(patched + i, kSha256RsaOid, sizeof(kSha256RsaOid));
            replaced = 1;
            i += sizeof(kSha1RsaOid) - 1;
        }
    }
    if (replaced) {
        rc = mbedtls_x509_crt_parse_der(anchors, patched, der_len);
        if (rc == 0 && orig_store)
            record_rewritten_anchor(orig_store, crt_tail(anchors), der, der_len);
    }
    free(patched);
    return rc;
}

int darwin_trust_store_add_pem(DarwinTrustStore *store, const unsigned char *pem, size_t pem_len) {
    if (!store || !pem || !pem_len) return -1;
    store_ensure_psa(store);
    unsigned char *copy = malloc(pem_len + 1);
    if (!copy) return -1;
    memcpy(copy, pem, pem_len);
    copy[pem_len] = '\0';

    const unsigned char *cur = copy;
    size_t rem = pem_len + 1;
    int added = 0;
    while (rem > 1) {
        mbedtls_pem_context pctx;
        mbedtls_pem_init(&pctx);
        size_t use_len = 0;
        int prc = mbedtls_pem_read_buffer(&pctx,
                                          "-----BEGIN CERTIFICATE-----",
                                          "-----END CERTIFICATE-----",
                                          cur, NULL, 0, &use_len);
        if (prc == 0) {
            size_t der_len = 0;
            const unsigned char *der = mbedtls_pem_get_buffer(&pctx, &der_len);
            if (der && der_len &&
                parse_trust_anchor_der(&store->roots, store, der, der_len) == 0) {
                added++;
            }
            mbedtls_pem_free(&pctx);
            if (use_len == 0 || use_len >= rem) break;
            cur += use_len;
            rem -= use_len;
        } else {
            mbedtls_pem_free(&pctx);
            break;
        }
    }
    free(copy);
    if (added > 0 && store->roots.raw.p != NULL) {
        store->has_roots = 1;
        return 0;
    }
    return -1;
}

int darwin_trust_store_add_der(DarwinTrustStore *store, const unsigned char *der, size_t der_len) {
    if (!store || !der || !der_len) return -1;
    store_ensure_psa(store);
    if (parse_trust_anchor_der(&store->roots, store, der, der_len) == 0 && store->roots.raw.p != NULL) {
        store->has_roots = 1;
        return 0;
    }
    return -1;
}

int darwin_trust_store_has_roots(const DarwinTrustStore *store) {
    return store && store->has_roots;
}

static void unix_sec_to_x509_time(int64_t unix_sec, mbedtls_x509_time *out) {
    int64_t days = unix_sec / 86400;
    int64_t rem = unix_sec % 86400;
    if (rem < 0) {
        rem += 86400;
        days -= 1;
    }
    // Howard Hinnant civil-from-days algorithm (exact proleptic Gregorian UTC).
    int64_t z = days + 719468;
    int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    uint64_t doe = (uint64_t)(z - era * 146097);
    uint64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    int64_t y = (int64_t)yoe + era * 400;
    uint64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    uint64_t mp = (5 * doy + 2) / 153;
    uint64_t d = doy - (153 * mp + 2) / 5 + 1;
    uint64_t m = mp < 10 ? mp + 3 : mp - 9;
    y += (m <= 2);

    out->year = (int)y;
    out->mon = (int)m;
    out->day = (int)d;
    out->hour = (int)(rem / 3600);
    out->min = (int)((rem % 3600) / 60);
    out->sec = (int)(rem % 60);
}

static int compare_x509_time(const mbedtls_x509_time *a, const mbedtls_x509_time *b) {
    if (a->year != b->year) return a->year < b->year ? -1 : 1;
    if (a->mon != b->mon) return a->mon < b->mon ? -1 : 1;
    if (a->day != b->day) return a->day < b->day ? -1 : 1;
    if (a->hour != b->hour) return a->hour < b->hour ? -1 : 1;
    if (a->min != b->min) return a->min < b->min ? -1 : 1;
    if (a->sec != b->sec) return a->sec < b->sec ? -1 : 1;
    return 0;
}

static int trust_verify_cb(void *data, mbedtls_x509_crt *crt, int depth, uint32_t *flags) {
    TrustVerifyCtx *ctx = data;
    if (depth >= 0 && depth < DARWIN_TRUST_MAX_CHAIN) {
        ctx->chain[depth] = crt;
        if (depth > ctx->max_depth) ctx->max_depth = depth;
    }
    if (ctx->has_verify_date) {
        *flags &= ~(uint32_t)(MBEDTLS_X509_BADCERT_EXPIRED | MBEDTLS_X509_BADCERT_FUTURE);
        if (compare_x509_time(&ctx->verify_time, &crt->valid_from) < 0)
            *flags |= MBEDTLS_X509_BADCERT_FUTURE;
        if (compare_x509_time(&ctx->verify_time, &crt->valid_to) > 0)
            *flags |= MBEDTLS_X509_BADCERT_EXPIRED;
    }
    return 0;
}

static int run_verify(mbedtls_x509_crt *chain, mbedtls_x509_crt *trust_ca,
                      const char *hostname, int has_verify_date,
                      const mbedtls_x509_time *verify_time,
                      uint32_t *flags_out, TrustVerifyCtx *vctx_out) {
    memset(vctx_out, 0, sizeof(*vctx_out));
    vctx_out->has_verify_date = has_verify_date;
    if (has_verify_date) vctx_out->verify_time = *verify_time;
    vctx_out->max_depth = -1;
    uint32_t flags = 0;
    int rc = mbedtls_x509_crt_verify_with_profile(
        chain, trust_ca, NULL, &mbedtls_x509_crt_profile_default,
        hostname, &flags, trust_verify_cb, vctx_out);
    *flags_out = flags;
    return rc;
}

static uint32_t map_mbedtls_flags(uint32_t mf) {
    uint32_t out = 0;
    if (mf & MBEDTLS_X509_BADCERT_CN_MISMATCH) out |= DARWIN_TRUST_FLAG_HOSTNAME;
    if (mf & (MBEDTLS_X509_BADCERT_EXPIRED | MBEDTLS_X509_BADCERT_FUTURE))
        out |= DARWIN_TRUST_FLAG_TEMPORAL;
    if (mf & MBEDTLS_X509_BADCERT_NOT_TRUSTED) out |= DARWIN_TRUST_FLAG_ANCHOR;
    if (mf && out == 0) out |= DARWIN_TRUST_FLAG_OTHER;
    return out;
}

static void find_original_der(const DarwinTrustStore *store, const mbedtls_x509_crt *crt,
                              const unsigned char **ptr_out, size_t *len_out) {
    for (size_t i = 0; store && i < store->rewritten_count; ++i) {
        if (store->rewritten[i].crt == crt) {
            *ptr_out = store->rewritten[i].orig_der;
            *len_out = store->rewritten[i].orig_len;
            return;
        }
    }
    *ptr_out = crt->raw.p;
    *len_out = crt->raw.len;
}

void darwin_trust_evaluate(DarwinTrustStore *store,
                           const DarwinTrustDer *certs, size_t cert_count,
                           const DarwinTrustDer *anchors, size_t anchor_count,
                           int allow_system_roots,
                           const char *hostname,
                           int has_verify_unix_sec, int64_t verify_unix_sec,
                           DarwinTrustOutcome *out) {
    memset(out, 0, sizeof(*out));
    out->result = DARWIN_TRUST_RESULT_FATAL_FAILURE;
    out->flags = DARWIN_TRUST_FLAG_ANCHOR;
    if (!store || !certs || cert_count == 0) return;

    store_ensure_psa(store);

    mbedtls_x509_crt chain;
    mbedtls_x509_crt custom_anchors;
    mbedtls_x509_crt_init(&chain);
    mbedtls_x509_crt_init(&custom_anchors);

    if (mbedtls_x509_crt_parse_der(&chain, certs[0].ptr, certs[0].len) != 0) {
        mbedtls_x509_crt_free(&custom_anchors);
        mbedtls_x509_crt_free(&chain);
        return;
    }
    for (size_t i = 1; i < cert_count; ++i)
        (void)mbedtls_x509_crt_parse_der(&chain, certs[i].ptr, certs[i].len);

    int has_custom = 0;
    for (size_t i = 0; i < anchor_count; ++i) {
        if (parse_trust_anchor_der(&custom_anchors, NULL, anchors[i].ptr, anchors[i].len) == 0)
            has_custom = 1;
    }

    mbedtls_x509_time vtime;
    memset(&vtime, 0, sizeof(vtime));
    if (has_verify_unix_sec) unix_sec_to_x509_time(verify_unix_sec, &vtime);

    const char *cn = (hostname && hostname[0]) ? hostname : NULL;
    uint32_t mflags = MBEDTLS_X509_BADCERT_NOT_TRUSTED;
    TrustVerifyCtx vctx;
    memset(&vctx, 0, sizeof(vctx));
    vctx.max_depth = -1;

    int rc = -1;
    if (has_custom) {
        rc = run_verify(&chain, &custom_anchors, cn, has_verify_unix_sec, &vtime, &mflags, &vctx);
        if ((rc != 0 || mflags != 0) && allow_system_roots && store->has_roots) {
            uint32_t sys_flags = 0;
            TrustVerifyCtx sys_ctx;
            int sys_rc = run_verify(&chain, &store->roots, cn, has_verify_unix_sec, &vtime,
                                    &sys_flags, &sys_ctx);
            if (sys_rc == 0 && sys_flags == 0) {
                rc = sys_rc;
                mflags = sys_flags;
                vctx = sys_ctx;
            }
        }
    } else if (allow_system_roots && store->has_roots) {
        rc = run_verify(&chain, &store->roots, cn, has_verify_unix_sec, &vtime, &mflags, &vctx);
    }

    if (rc == 0 && mflags == 0) {
        out->result = DARWIN_TRUST_RESULT_UNSPECIFIED;
        out->flags = 0;
        for (int d = 0; d <= vctx.max_depth && d < DARWIN_TRUST_MAX_CHAIN; ++d) {
            const mbedtls_x509_crt *c = vctx.chain[d];
            if (!c || !c->raw.p || !c->raw.len) continue;
            const unsigned char *src = NULL;
            size_t slen = 0;
            find_original_der(store, c, &src, &slen);
            unsigned char *copy = malloc(slen);
            if (!copy) break;
            memcpy(copy, src, slen);
            out->chain_der[out->chain_count] = copy;
            out->chain_len[out->chain_count] = slen;
            out->chain_count++;
        }
    } else {
        out->result = DARWIN_TRUST_RESULT_RECOVERABLE_FAILURE;
        out->flags = map_mbedtls_flags(mflags);
    }

    mbedtls_x509_crt_free(&custom_anchors);
    mbedtls_x509_crt_free(&chain);
}

void darwin_trust_outcome_free(DarwinTrustOutcome *out) {
    if (!out) return;
    for (size_t i = 0; i < out->chain_count && i < DARWIN_TRUST_MAX_CHAIN; ++i) {
        free(out->chain_der[i]);
        out->chain_der[i] = NULL;
        out->chain_len[i] = 0;
    }
    out->chain_count = 0;
}
