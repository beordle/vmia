// Cross-platform pure-C Mach-O embedded code signature verifier (RFC 5652 CMS + X.509 via Mbed TLS).
// Verifies CodeDirectory page hashes, special slots, and Apple Root CA CMS certificate chains
// without spawning /usr/bin/codesign or depending on host macOS Security.framework.

#include "abi/darwin/codesign.h"
#include "abi/darwin/apple_roots.h"

#include "third_party/mbedtls/include/mbedtls/asn1.h"
#include "third_party/mbedtls/include/mbedtls/md.h"
#include "third_party/mbedtls/include/mbedtls/pk.h"
#include "third_party/mbedtls/include/mbedtls/rsa.h"
#include "third_party/mbedtls/include/mbedtls/sha256.h"
#include "third_party/mbedtls/include/mbedtls/sha512.h"
#include "third_party/mbedtls/include/psa/crypto.h"

#ifndef VMIA_MBEDTLS_CONFIG_H
#error "Mbed TLS was built with settings other than vmia's (third_party/mbedtls/UPSTREAM.txt)"
#endif

#include <stdlib.h>
#include <string.h>

enum {
    CS_MAGIC_REQUIREMENTS = 0xfade0c01u,
    CS_MAGIC_CODEDIRECTORY = 0xfade0c02u,
    CS_MAGIC_EMBEDDED_SIGNATURE = 0xfade0cc0u,
    CS_MAGIC_BLOBWRAPPER = 0xfade0b01u,
    CS_MAGIC_ENTITLEMENTS = 0xfade7171u,
    CS_MAGIC_DER_ENTITLEMENTS = 0xfade7172u,

    CS_SLOT_CODEDIRECTORY = 0u,
    CS_SLOT_INFOSLOT = 1u,
    CS_SLOT_REQUIREMENTS = 2u,
    CS_SLOT_RESOURCEDIR = 3u,
    CS_SLOT_ENTITLEMENTS = 5u,
    CS_SLOT_DER_ENTITLEMENTS = 7u,
    CS_SLOT_ALT_CD_FIRST = 0x1000u,
    CS_SLOT_ALT_CD_LAST = 0x1005u,
    CS_SLOT_SIGNATURESLOT = 0x10000u,

    CS_HASHTYPE_SHA1 = 1,
    CS_HASHTYPE_SHA256 = 2,
    CS_HASHTYPE_SHA256_TRUNCATED = 3,
    CS_HASHTYPE_SHA384 = 4,

    MH_MAGIC_32 = 0xfeedfaceu,
    MH_MAGIC_64 = 0xfeedfacfu,
    FAT_MAGIC_BE = 0xcafebabeu,
    FAT_MAGIC_64_BE = 0xcafebabfu,
    LC_CODE_SIGNATURE = 0x1du,
};

static uint32_t read_be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static uint64_t read_be64(const uint8_t *p) {
    return ((uint64_t)read_be32(p) << 32) | (uint64_t)read_be32(p + 4);
}

static uint32_t read_le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static int is_all_zero(const uint8_t *p, size_t n) {
    uint8_t acc = 0;
    for (size_t i = 0; i < n; ++i) acc |= p[i];
    return acc == 0;
}

static int hash_bytes(uint8_t hash_type, const uint8_t *data, size_t len, uint8_t out[64], size_t *out_len) {
    if (hash_type == CS_HASHTYPE_SHA256 || hash_type == CS_HASHTYPE_SHA256_TRUNCATED) {
        if (mbedtls_sha256(data, len, out, 0) != 0) return 0;
        *out_len = (hash_type == CS_HASHTYPE_SHA256_TRUNCATED) ? 20 : 32;
        return 1;
    }
    if (hash_type == CS_HASHTYPE_SHA384) {
        if (mbedtls_sha512(data, len, out, 1) != 0) return 0;
        *out_len = 48;
        return 1;
    }
    return 0;
}

static mbedtls_md_type_t md_from_oid(const uint8_t *oid, size_t len) {
    static const uint8_t oid_sha256[] = {0x60, 0x86, 0x48, 0x01, 0x65, 0x03, 0x04, 0x02, 0x01};
    static const uint8_t oid_sha384[] = {0x60, 0x86, 0x48, 0x01, 0x65, 0x03, 0x04, 0x02, 0x02};
    static const uint8_t oid_sha512[] = {0x60, 0x86, 0x48, 0x01, 0x65, 0x03, 0x04, 0x02, 0x03};
    if (len == sizeof(oid_sha256) && memcmp(oid, oid_sha256, len) == 0) return MBEDTLS_MD_SHA256;
    if (len == sizeof(oid_sha384) && memcmp(oid, oid_sha384, len) == 0) return MBEDTLS_MD_SHA384;
    if (len == sizeof(oid_sha512) && memcmp(oid, oid_sha512, len) == 0) return MBEDTLS_MD_SHA512;
    return MBEDTLS_MD_NONE;
}

static int compute_md(mbedtls_md_type_t md_type, const uint8_t *data, size_t len, uint8_t out[64], size_t *out_len) {
    const mbedtls_md_info_t *info = mbedtls_md_info_from_type(md_type);
    if (!info) return 0;
    *out_len = mbedtls_md_get_size(info);
    return mbedtls_md(info, data, len, out) == 0;
}

static void sha1_compute(const uint8_t *data, size_t len, uint8_t out[20]) {
    uint32_t h0 = 0x67452301u, h1 = 0xefcdab89u, h2 = 0x98badcfeu, h3 = 0x10325476u, h4 = 0xc3d2e1f0u;
    uint64_t total_bits = (uint64_t)len * 8u;
    size_t padded = ((len + 9u) + 63u) & ~(size_t)63u;
    for (size_t off = 0; off < padded; off += 64) {
        uint8_t block[64];
        memset(block, 0, sizeof(block));
        if (off < len) {
            size_t n = len - off < 64 ? len - off : 64;
            memcpy(block, data + off, n);
        }
        if (off <= len && len < off + 64) block[len - off] = 0x80;
        if (off + 64 == padded) {
            for (int b = 0; b < 8; ++b) block[56 + b] = (uint8_t)(total_bits >> (56 - b * 8));
        }
        uint32_t w[80];
        for (int i = 0; i < 16; ++i) w[i] = read_be32(block + i * 4);
        for (int i = 16; i < 80; ++i) {
            uint32_t v = w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16];
            w[i] = (v << 1) | (v >> 31);
        }
        uint32_t a = h0, b = h1, c = h2, d = h3, e = h4;
        for (int i = 0; i < 80; ++i) {
            uint32_t f, k;
            if (i < 20) { f = (b & c) | ((~b) & d); k = 0x5a827999u; }
            else if (i < 40) { f = b ^ c ^ d; k = 0x6ed9eba1u; }
            else if (i < 60) { f = (b & c) | (b & d) | (c & d); k = 0x8f1bbcdcu; }
            else { f = b ^ c ^ d; k = 0xca62c1d6u; }
            uint32_t tmp = ((a << 5) | (a >> 27)) + f + e + k + w[i];
            e = d; d = c; c = (b << 30) | (b >> 2); b = a; a = tmp;
        }
        h0 += a; h1 += b; h2 += c; h3 += d; h4 += e;
    }
    uint32_t hs[5] = {h0, h1, h2, h3, h4};
    for (int i = 0; i < 5; ++i) {
        out[i * 4 + 0] = (uint8_t)(hs[i] >> 24);
        out[i * 4 + 1] = (uint8_t)(hs[i] >> 16);
        out[i * 4 + 2] = (uint8_t)(hs[i] >> 8);
        out[i * 4 + 3] = (uint8_t)(hs[i]);
    }
}

static int verify_rsa_sha1_pkcs1v15(mbedtls_pk_context *pk, const uint8_t *tbs, size_t tbs_len,
                                    const uint8_t *sig, size_t sig_len) {
    if (!mbedtls_pk_can_do(pk, MBEDTLS_PK_RSA)) return 0;
    mbedtls_rsa_context *rsa = mbedtls_pk_rsa(*pk);
    size_t klen = mbedtls_rsa_get_len(rsa);
    if (sig_len != klen || klen < 46 || klen > 512) return 0;
    uint8_t em[512];
    if (mbedtls_rsa_public(rsa, sig, em) != 0) return 0;
    static const uint8_t di_sha1[15] = {
        0x30, 0x21, 0x30, 0x09, 0x06, 0x05, 0x2b, 0x0e, 0x03, 0x02, 0x1a, 0x05, 0x00, 0x04, 0x14
    };
    uint8_t digest[20];
    sha1_compute(tbs, tbs_len, digest);
    size_t tlen = sizeof(di_sha1) + sizeof(digest);
    if (klen < tlen + 11) return 0;
    if (em[0] != 0x00 || em[1] != 0x01) return 0;
    size_t ps_end = klen - tlen - 1;
    for (size_t i = 2; i < ps_end; ++i)
        if (em[i] != 0xff) return 0;
    if (em[ps_end] != 0x00) return 0;
    if (memcmp(em + ps_end + 1, di_sha1, sizeof(di_sha1)) != 0) return 0;
    return memcmp(em + ps_end + 1 + sizeof(di_sha1), digest, sizeof(digest)) == 0;
}

typedef struct {
    const uint8_t *raw;
    size_t raw_len;
    const uint8_t *tbs;
    size_t tbs_len;
    const uint8_t *serial;
    size_t serial_len;
    const uint8_t *issuer;
    size_t issuer_len;
    const uint8_t *subject;
    size_t subject_len;
    const uint8_t *sig_oid;
    size_t sig_oid_len;
    const uint8_t *sig;
    size_t sig_len;
    mbedtls_pk_context pk;
    int pk_ok;
} ParsedCert;

static int parse_x509_der(const uint8_t *der, size_t der_len, ParsedCert *c) {
    memset(c, 0, sizeof(*c));
    mbedtls_pk_init(&c->pk);
    c->raw = der;
    c->raw_len = der_len;

    unsigned char *p = (unsigned char *)der;
    const unsigned char *end = der + der_len;
    size_t len = 0;
    if (mbedtls_asn1_get_tag(&p, end, &len, MBEDTLS_ASN1_CONSTRUCTED | MBEDTLS_ASN1_SEQUENCE) != 0) return 0;
    const unsigned char *cert_end = p + len;

    // tbsCertificate SEQUENCE
    unsigned char *tbs_start = p;
    size_t tbs_body = 0;
    if (mbedtls_asn1_get_tag(&p, cert_end, &tbs_body, MBEDTLS_ASN1_CONSTRUCTED | MBEDTLS_ASN1_SEQUENCE) != 0) return 0;
    unsigned char *tp = p;
    const unsigned char *tbs_end = p + tbs_body;
    p = (unsigned char *)tbs_end;
    c->tbs = tbs_start;
    c->tbs_len = (size_t)(tbs_end - tbs_start);

    // Optional [0] EXPLICIT version
    if (tp < tbs_end && *tp == (MBEDTLS_ASN1_CONTEXT_SPECIFIC | MBEDTLS_ASN1_CONSTRUCTED | 0)) {
        if (mbedtls_asn1_get_tag(&tp, tbs_end, &len, MBEDTLS_ASN1_CONTEXT_SPECIFIC | MBEDTLS_ASN1_CONSTRUCTED | 0) != 0)
            return 0;
        tp += len;
    }
    // serialNumber INTEGER
    if (mbedtls_asn1_get_tag(&tp, tbs_end, &c->serial_len, MBEDTLS_ASN1_INTEGER) != 0) return 0;
    c->serial = tp;
    tp += c->serial_len;
    // signature AlgorithmIdentifier (skip)
    if (mbedtls_asn1_get_tag(&tp, tbs_end, &len, MBEDTLS_ASN1_CONSTRUCTED | MBEDTLS_ASN1_SEQUENCE) != 0) return 0;
    tp += len;
    // issuer Name (full TLV)
    unsigned char *iss_start = tp;
    if (mbedtls_asn1_get_tag(&tp, tbs_end, &len, MBEDTLS_ASN1_CONSTRUCTED | MBEDTLS_ASN1_SEQUENCE) != 0) return 0;
    tp += len;
    c->issuer = iss_start;
    c->issuer_len = (size_t)(tp - iss_start);
    // validity SEQUENCE (skip)
    if (mbedtls_asn1_get_tag(&tp, tbs_end, &len, MBEDTLS_ASN1_CONSTRUCTED | MBEDTLS_ASN1_SEQUENCE) != 0) return 0;
    tp += len;
    // subject Name (full TLV)
    unsigned char *sub_start = tp;
    if (mbedtls_asn1_get_tag(&tp, tbs_end, &len, MBEDTLS_ASN1_CONSTRUCTED | MBEDTLS_ASN1_SEQUENCE) != 0) return 0;
    tp += len;
    c->subject = sub_start;
    c->subject_len = (size_t)(tp - sub_start);
    // subjectPublicKeyInfo
    if (mbedtls_pk_parse_subpubkey(&tp, tbs_end, &c->pk) != 0) return 0;
    c->pk_ok = 1;

    // Outer signatureAlgorithm
    if (mbedtls_asn1_get_tag(&p, cert_end, &len, MBEDTLS_ASN1_CONSTRUCTED | MBEDTLS_ASN1_SEQUENCE) != 0) return 0;
    const unsigned char *alg_end = p + len;
    if (mbedtls_asn1_get_tag(&p, alg_end, &c->sig_oid_len, MBEDTLS_ASN1_OID) != 0) return 0;
    c->sig_oid = p;
    p = (unsigned char *)alg_end;

    // Outer signatureValue BIT STRING
    mbedtls_asn1_bitstring sig_bs = {0};
    if (mbedtls_asn1_get_bitstring(&p, cert_end, &sig_bs) != 0 || sig_bs.unused_bits != 0) return 0;
    c->sig = sig_bs.p;
    c->sig_len = sig_bs.len;
    return 1;
}

static int verify_cert_issued_by(const ParsedCert *child, ParsedCert *issuer) {
    if (!issuer->pk_ok || child->issuer_len != issuer->subject_len ||
        memcmp(child->issuer, issuer->subject, child->issuer_len) != 0)
        return 0;

    static const uint8_t oid_sha1_rsa[]   = {0x2a, 0x86, 0x48, 0x86, 0xf7, 0x0d, 0x01, 0x01, 0x05};
    static const uint8_t oid_sha256_rsa[] = {0x2a, 0x86, 0x48, 0x86, 0xf7, 0x0d, 0x01, 0x01, 0x0b};
    static const uint8_t oid_sha384_rsa[] = {0x2a, 0x86, 0x48, 0x86, 0xf7, 0x0d, 0x01, 0x01, 0x0c};
    static const uint8_t oid_sha512_rsa[] = {0x2a, 0x86, 0x48, 0x86, 0xf7, 0x0d, 0x01, 0x01, 0x0d};
    static const uint8_t oid_sha256_ec[]  = {0x2a, 0x86, 0x48, 0xce, 0x3d, 0x04, 0x03, 0x02};
    static const uint8_t oid_sha384_ec[]  = {0x2a, 0x86, 0x48, 0xce, 0x3d, 0x04, 0x03, 0x03};
    static const uint8_t oid_sha512_ec[]  = {0x2a, 0x86, 0x48, 0xce, 0x3d, 0x04, 0x03, 0x04};

    if (child->sig_oid_len == sizeof(oid_sha1_rsa) && memcmp(child->sig_oid, oid_sha1_rsa, child->sig_oid_len) == 0)
        return verify_rsa_sha1_pkcs1v15(&issuer->pk, child->tbs, child->tbs_len, child->sig, child->sig_len);

    mbedtls_md_type_t md = MBEDTLS_MD_NONE;
    if ((child->sig_oid_len == sizeof(oid_sha256_rsa) && memcmp(child->sig_oid, oid_sha256_rsa, child->sig_oid_len) == 0) ||
        (child->sig_oid_len == sizeof(oid_sha256_ec) && memcmp(child->sig_oid, oid_sha256_ec, child->sig_oid_len) == 0))
        md = MBEDTLS_MD_SHA256;
    else if ((child->sig_oid_len == sizeof(oid_sha384_rsa) && memcmp(child->sig_oid, oid_sha384_rsa, child->sig_oid_len) == 0) ||
             (child->sig_oid_len == sizeof(oid_sha384_ec) && memcmp(child->sig_oid, oid_sha384_ec, child->sig_oid_len) == 0))
        md = MBEDTLS_MD_SHA384;
    else if ((child->sig_oid_len == sizeof(oid_sha512_rsa) && memcmp(child->sig_oid, oid_sha512_rsa, child->sig_oid_len) == 0) ||
             (child->sig_oid_len == sizeof(oid_sha512_ec) && memcmp(child->sig_oid, oid_sha512_ec, child->sig_oid_len) == 0))
        md = MBEDTLS_MD_SHA512;
    else
        return 0;

    uint8_t hash[64];
    size_t hlen = 0;
    if (!compute_md(md, child->tbs, child->tbs_len, hash, &hlen)) return 0;
    return mbedtls_pk_verify(&issuer->pk, md, hash, hlen, child->sig, child->sig_len) == 0;
}

static int verify_chain_to_apple_roots(const ParsedCert *leaf, ParsedCert *pool, size_t n_pool,
                                       ParsedCert *roots, size_t n_roots) {
    const ParsedCert *cur = leaf;
    for (int depth = 0; depth < 6; ++depth) {
        for (size_t i = 0; i < n_roots; ++i) {
            if (cur->raw_len == roots[i].raw_len && memcmp(cur->raw, roots[i].raw, cur->raw_len) == 0)
                return 1;
            if (verify_cert_issued_by(cur, &roots[i]))
                return 1;
        }
        const ParsedCert *next_issuer = NULL;
        for (size_t i = 0; i < n_pool; ++i) {
            if (&pool[i] == cur) continue;
            if (verify_cert_issued_by(cur, &pool[i])) {
                next_issuer = &pool[i];
                break;
            }
        }
        if (!next_issuer) return 0;
        cur = next_issuer;
    }
    return 0;
}

// Minimal BER/DER tag parser supporting both definite length and BER indefinite length (0x80 ... 0x00 0x00),
// which Apple's CMS SignedData uses for ContentInfo / SignedData / encapContentInfo / certificates.
static int ber_get_tag(unsigned char **p, const unsigned char *end, size_t *out_len, int *out_indef, int expected_tag) {
    if (*p >= end || **p != (unsigned char)expected_tag) return -1;
    unsigned char *q = *p + 1;
    if (q >= end) return -1;
    uint8_t b = *q++;
    if (b == 0x80) {
        *p = q;
        *out_len = (size_t)(end - q);
        if (out_indef) *out_indef = 1;
        return 0;
    }
    if (out_indef) *out_indef = 0;
    if ((b & 0x80) == 0) {
        if ((size_t)(end - q) < b) return -1;
        *out_len = b;
        *p = q;
        return 0;
    }
    size_t n = b & 0x7fu;
    if (!n || n > 4 || (size_t)(end - q) < n) return -1;
    size_t len = 0;
    for (size_t i = 0; i < n; ++i) len = (len << 8) | *q++;
    if ((size_t)(end - q) < len) return -1;
    *out_len = len;
    *p = q;
    return 0;
}

static int ber_skip_tlv(unsigned char **p, const unsigned char *end, int depth) {
    if (depth > 32 || *p >= end) return -1;
    uint8_t tag = *(*p)++;
    if (*p >= end) return -1;
    uint8_t b = *(*p)++;
    if (b == 0x80) {
        if (!(tag & MBEDTLS_ASN1_CONSTRUCTED)) return -1;
        while (*p + 2 <= end) {
            if ((*p)[0] == 0x00 && (*p)[1] == 0x00) {
                *p += 2;
                return 0;
            }
            if (ber_skip_tlv(p, end, depth + 1) != 0) return -1;
        }
        return -1;
    }
    size_t len = 0;
    if ((b & 0x80) == 0) {
        len = b;
    } else {
        size_t n = b & 0x7fu;
        if (!n || n > 4 || (size_t)(end - *p) < n) return -1;
        for (size_t i = 0; i < n; ++i) len = (len << 8) | *(*p)++;
    }
    if ((size_t)(end - *p) < len) return -1;
    *p += len;
    return 0;
}

static int ber_is_eoc(const unsigned char *p, const unsigned char *end) {
    return p + 2 <= end && p[0] == 0x00 && p[1] == 0x00;
}

// Verify RFC 5652 CMS SignedData over `cd_blob` (CodeDirectory) and check that the signer cert
// chains to one of the built-in Apple Root CAs.
static int verify_cms_apple(const uint8_t *cms, size_t cms_len,
                            const uint8_t *cd_blob, size_t cd_len, uint8_t fingerprint[32]) {
    // 1. ContentInfo ::= SEQUENCE { contentType OID(signedData), [0] EXPLICIT SignedData }
    unsigned char *p = (unsigned char *)cms;
    const unsigned char *end = cms + cms_len;
    size_t len = 0;
    int indef = 0;
    if (ber_get_tag(&p, end, &len, &indef, MBEDTLS_ASN1_CONSTRUCTED | MBEDTLS_ASN1_SEQUENCE) != 0)
        return 0;
    const unsigned char *ci_end = indef ? end : p + len;

    // OID 1.2.840.113549.1.7.2 (pkcs7-signedData)
    static const uint8_t oid_signed_data[] = {0x2a, 0x86, 0x48, 0x86, 0xf7, 0x0d, 0x01, 0x07, 0x02};
    if (ber_get_tag(&p, ci_end, &len, &indef, MBEDTLS_ASN1_OID) != 0 || indef ||
        len != sizeof(oid_signed_data) || memcmp(p, oid_signed_data, len) != 0)
        return 0;
    p += len;

    // [0] EXPLICIT SignedData
    if (ber_get_tag(&p, ci_end, &len, &indef, MBEDTLS_ASN1_CONTEXT_SPECIFIC | MBEDTLS_ASN1_CONSTRUCTED | 0) != 0)
        return 0;
    const unsigned char *sd_wrap_end = indef ? ci_end : p + len;

    if (ber_get_tag(&p, sd_wrap_end, &len, &indef, MBEDTLS_ASN1_CONSTRUCTED | MBEDTLS_ASN1_SEQUENCE) != 0)
        return 0;
    const unsigned char *sd_end = indef ? sd_wrap_end : p + len;

    // version INTEGER
    int version = 0;
    if (mbedtls_asn1_get_int(&p, sd_end, &version) != 0) return 0;

    // digestAlgorithms SET OF AlgorithmIdentifier (skip)
    if (p >= sd_end || *p != (MBEDTLS_ASN1_CONSTRUCTED | MBEDTLS_ASN1_SET) || ber_skip_tlv(&p, sd_end, 0) != 0)
        return 0;

    // encapContentInfo SEQUENCE (skip)
    if (p >= sd_end || *p != (MBEDTLS_ASN1_CONSTRUCTED | MBEDTLS_ASN1_SEQUENCE) || ber_skip_tlv(&p, sd_end, 0) != 0)
        return 0;

    // [0] IMPLICIT certificates (optional in spec, required here)
    if (p >= sd_end || *p != (MBEDTLS_ASN1_CONTEXT_SPECIFIC | MBEDTLS_ASN1_CONSTRUCTED | 0))
        return 0;
    int certs_indef = 0;
    if (ber_get_tag(&p, sd_end, &len, &certs_indef, MBEDTLS_ASN1_CONTEXT_SPECIFIC | MBEDTLS_ASN1_CONSTRUCTED | 0) != 0)
        return 0;
    const unsigned char *certs_p = p;
    const unsigned char *certs_end = certs_indef ? sd_end : p + len;
    if (certs_indef) {
        while (p < sd_end && !ber_is_eoc(p, sd_end)) {
            if (ber_skip_tlv(&p, sd_end, 0) != 0) return 0;
        }
        if (!ber_is_eoc(p, sd_end)) return 0;
        certs_end = p;
        p += 2;
    } else {
        p = (unsigned char *)certs_end;
    }

    // Optional [1] IMPLICIT crls (skip if present)
    if (p < sd_end && *p == (MBEDTLS_ASN1_CONTEXT_SPECIFIC | MBEDTLS_ASN1_CONSTRUCTED | 1)) {
        if (ber_skip_tlv(&p, sd_end, 0) != 0) return 0;
    }

    // signerInfos SET OF SignerInfo
    int sis_indef = 0;
    if (ber_get_tag(&p, sd_end, &len, &sis_indef, MBEDTLS_ASN1_CONSTRUCTED | MBEDTLS_ASN1_SET) != 0)
        return 0;
    const unsigned char *sis_p = p;
    const unsigned char *sis_end = sis_indef ? sd_end : p + len;

    // Parse all embedded X.509 certificates + built-in Apple Root CAs
    ParsedCert certs[16];
    ParsedCert roots[4];
    size_t n_certs = 0, n_roots = 0;

    int ok = 0;
    if (psa_crypto_init() != PSA_SUCCESS) goto cleanup;

    for (size_t i = 0; i < sizeof(darwin_apple_root_certs) / sizeof(darwin_apple_root_certs[0]) && n_roots < 4; ++i) {
        if (parse_x509_der(darwin_apple_root_certs[i].der, darwin_apple_root_certs[i].len, &roots[n_roots]))
            ++n_roots;
    }

    {
        unsigned char *cp = (unsigned char *)certs_p;
        while (cp < certs_end && n_certs < 16) {
            unsigned char *cert_start = cp;
            size_t cert_body_len = 0;
            if (mbedtls_asn1_get_tag(&cp, certs_end, &cert_body_len,
                                     MBEDTLS_ASN1_CONSTRUCTED | MBEDTLS_ASN1_SEQUENCE) != 0)
                goto cleanup;
            cp += cert_body_len;
            size_t cert_total = (size_t)(cp - cert_start);
            if (!parse_x509_der(cert_start, cert_total, &certs[n_certs]))
                goto cleanup;
            ++n_certs;
        }
    }

    // Iterate SignerInfos; succeed if any SignerInfo validly signs cd_blob with an Apple-chained cert.
    {
        unsigned char *sp = (unsigned char *)sis_p;
        while (sp < sis_end) {
            if (sis_indef && ber_is_eoc(sp, sis_end)) break;
            size_t si_len = 0;
            int si_indef = 0;
            if (ber_get_tag(&sp, sis_end, &si_len, &si_indef, MBEDTLS_ASN1_CONSTRUCTED | MBEDTLS_ASN1_SEQUENCE) != 0)
                break;
            unsigned char *si_p = sp;
            const unsigned char *si_end = si_indef ? sis_end : sp + si_len;
            if (si_indef) {
                unsigned char *scan = sp;
                while (scan < sis_end && !ber_is_eoc(scan, sis_end)) {
                    if (ber_skip_tlv(&scan, sis_end, 0) != 0) break;
                }
                si_end = scan;
                sp = ber_is_eoc(scan, sis_end) ? scan + 2 : (unsigned char *)sis_end;
            } else {
                sp += si_len;
            }

            int si_ver = 0;
            if (mbedtls_asn1_get_int(&si_p, si_end, &si_ver) != 0 || si_ver != 1) continue;

            // sid: IssuerAndSerialNumber ::= SEQUENCE { issuer Name, serialNumber INTEGER }
            size_t sid_len = 0;
            if (mbedtls_asn1_get_tag(&si_p, si_end, &sid_len, MBEDTLS_ASN1_CONSTRUCTED | MBEDTLS_ASN1_SEQUENCE) != 0)
                continue;
            const unsigned char *sid_end = si_p + sid_len;
            unsigned char *issuer_start = si_p;
            size_t issuer_body = 0;
            if (mbedtls_asn1_get_tag(&si_p, sid_end, &issuer_body,
                                     MBEDTLS_ASN1_CONSTRUCTED | MBEDTLS_ASN1_SEQUENCE) != 0)
                continue;
            si_p += issuer_body;
            size_t issuer_total = (size_t)(si_p - issuer_start);

            size_t serial_len = 0;
            if (mbedtls_asn1_get_tag(&si_p, sid_end, &serial_len, MBEDTLS_ASN1_INTEGER) != 0) continue;
            const unsigned char *serial_bytes = si_p;
            si_p = (unsigned char *)sid_end;

            // digestAlgorithm AlgorithmIdentifier ::= SEQUENCE { OID, ANY OPTIONAL }
            size_t da_len = 0;
            if (mbedtls_asn1_get_tag(&si_p, si_end, &da_len, MBEDTLS_ASN1_CONSTRUCTED | MBEDTLS_ASN1_SEQUENCE) != 0)
                continue;
            const unsigned char *da_end = si_p + da_len;
            size_t oid_len = 0;
            if (mbedtls_asn1_get_tag(&si_p, da_end, &oid_len, MBEDTLS_ASN1_OID) != 0) continue;
            mbedtls_md_type_t md_type = md_from_oid(si_p, oid_len);
            si_p = (unsigned char *)da_end;
            if (md_type == MBEDTLS_MD_NONE) continue;

            // signedAttrs [0] IMPLICIT Attributes (required for Apple CMS)
            if (si_p >= si_end || *si_p != (MBEDTLS_ASN1_CONTEXT_SPECIFIC | MBEDTLS_ASN1_CONSTRUCTED | 0))
                continue;
            unsigned char *sa_tag_start = si_p;
            size_t sa_body_len = 0;
            if (mbedtls_asn1_get_tag(&si_p, si_end, &sa_body_len,
                                     MBEDTLS_ASN1_CONTEXT_SPECIFIC | MBEDTLS_ASN1_CONSTRUCTED | 0) != 0)
                continue;
            unsigned char *sa_body_start = si_p;
            const unsigned char *sa_end = si_p + sa_body_len;
            size_t sa_total = (size_t)(sa_end - sa_tag_start);
            si_p = (unsigned char *)sa_end;

            // signatureAlgorithm AlgorithmIdentifier (skip; mbedtls_pk_verify uses key + md_type)
            size_t sigalg_len = 0;
            if (mbedtls_asn1_get_tag(&si_p, si_end, &sigalg_len, MBEDTLS_ASN1_CONSTRUCTED | MBEDTLS_ASN1_SEQUENCE) != 0)
                continue;
            si_p += sigalg_len;

            // signature OCTET STRING
            size_t sig_len = 0;
            if (mbedtls_asn1_get_tag(&si_p, si_end, &sig_len, MBEDTLS_ASN1_OCTET_STRING) != 0) continue;
            const unsigned char *sig_bytes = si_p;

            // Verify messageDigest attribute inside signedAttrs matches hash(cd_blob)
            static const uint8_t oid_msg_digest[] = {0x2a, 0x86, 0x48, 0x86, 0xf7, 0x0d, 0x01, 0x09, 0x04};
            uint8_t cd_digest[64];
            size_t cd_digest_len = 0;
            if (!compute_md(md_type, cd_blob, cd_len, cd_digest, &cd_digest_len)) continue;

            int msg_digest_matched = 0;
            unsigned char *ap = sa_body_start;
            while (ap < sa_end) {
                size_t attr_len = 0;
                if (mbedtls_asn1_get_tag(&ap, sa_end, &attr_len, MBEDTLS_ASN1_CONSTRUCTED | MBEDTLS_ASN1_SEQUENCE) != 0)
                    break;
                const unsigned char *attr_end = ap + attr_len;
                size_t aoid_len = 0;
                if (mbedtls_asn1_get_tag(&ap, attr_end, &aoid_len, MBEDTLS_ASN1_OID) == 0 &&
                    aoid_len == sizeof(oid_msg_digest) && memcmp(ap, oid_msg_digest, aoid_len) == 0) {
                    ap += aoid_len;
                    size_t set_len = 0, oct_len = 0;
                    if (mbedtls_asn1_get_tag(&ap, attr_end, &set_len, MBEDTLS_ASN1_CONSTRUCTED | MBEDTLS_ASN1_SET) == 0 &&
                        mbedtls_asn1_get_tag(&ap, ap + set_len, &oct_len, MBEDTLS_ASN1_OCTET_STRING) == 0 &&
                        oct_len == cd_digest_len && memcmp(ap, cd_digest, cd_digest_len) == 0) {
                        msg_digest_matched = 1;
                    }
                }
                ap = (unsigned char *)attr_end;
            }
            if (!msg_digest_matched) continue;

            // Find matching leaf certificate by issuer + serial
            ParsedCert *signer = NULL;
            for (size_t ci = 0; ci < n_certs; ++ci) {
                if (certs[ci].issuer_len == issuer_total &&
                    memcmp(certs[ci].issuer, issuer_start, issuer_total) == 0 &&
                    certs[ci].serial_len == serial_len &&
                    memcmp(certs[ci].serial, serial_bytes, serial_len) == 0) {
                    signer = &certs[ci];
                    break;
                }
            }
            if (!signer) continue;

            // Build DER(SET OF signedAttrs) by replacing leading 0xa0 with 0x31, hash, and verify signature
            uint8_t *sa_der = malloc(sa_total);
            if (!sa_der) continue;
            memcpy(sa_der, sa_tag_start, sa_total);
            sa_der[0] = MBEDTLS_ASN1_CONSTRUCTED | MBEDTLS_ASN1_SET; // 0x31
            uint8_t sa_hash[64];
            size_t sa_hash_len = 0;
            int sig_ok = compute_md(md_type, sa_der, sa_total, sa_hash, &sa_hash_len) &&
                         mbedtls_pk_verify(&signer->pk, md_type, sa_hash, sa_hash_len, sig_bytes, sig_len) == 0;
            free(sa_der);
            if (!sig_ok) continue;

            // Verify certificate chain against Apple Root CAs (supports SHA-1/SHA-256/SHA-384/SHA-512 RSA & ECDSA).
            if (verify_chain_to_apple_roots(signer, certs, n_certs, roots, n_roots) &&
                (!fingerprint || mbedtls_sha256(signer->raw, signer->raw_len, fingerprint, 0) == 0)) {
                ok = 1;
                break;
            }
        }
    }

cleanup:
    for (size_t i = 0; i < n_certs; ++i) mbedtls_pk_free(&certs[i].pk);
    for (size_t i = 0; i < n_roots; ++i) mbedtls_pk_free(&roots[i].pk);
    return ok;
}

static int xml_has_entitlement(const uint8_t *xml, size_t xml_len, const char *key) {
    if (!xml || !xml_len || !key || !*key) return 0;
    size_t klen = strlen(key);
    char pattern[256];
    if (klen + 12 >= sizeof(pattern)) return 0;
    memcpy(pattern, "<key>", 5);
    memcpy(pattern + 5, key, klen);
    memcpy(pattern + 5 + klen, "</key>", 6);
    size_t plen = 11 + klen;
    for (size_t i = 0; i + plen <= xml_len; ++i) {
        if (memcmp(xml + i, pattern, plen) == 0) {
            // Ensure the value is not <false/>
            size_t j = i + plen;
            while (j < xml_len && (xml[j] == ' ' || xml[j] == '\t' || xml[j] == '\n' || xml[j] == '\r')) ++j;
            if (j + 8 <= xml_len && memcmp(xml + j, "<false/>", 8) == 0) return 0;
            return 1;
        }
    }
    return 0;
}

static int verify_thin_slice(const uint8_t *slice, size_t slice_size,
                             const DarwinCodesignPolicy *policy,
                             DarwinCodesignReadFile read_bundle_file, void *ctx,
                             DarwinCodesignResult *out) {
    if (slice_size < 32) return 0;
    uint32_t magic = read_le32(slice);
    size_t hdr_size = 0;
    if (magic == MH_MAGIC_64) hdr_size = 32;
    else if (magic == MH_MAGIC_32) hdr_size = 28;
    else return 0;

    uint32_t ncmds = read_le32(slice + 16);
    uint32_t sizeofcmds = read_le32(slice + 20);
    if (hdr_size + (uint64_t)sizeofcmds > slice_size) return 0;

    uint32_t sig_off = 0, sig_size = 0;
    size_t pos = hdr_size;
    for (uint32_t i = 0; i < ncmds; ++i) {
        if (pos + 8 > hdr_size + sizeofcmds) return 0;
        uint32_t cmd = read_le32(slice + pos);
        uint32_t cmdsize = read_le32(slice + pos + 4);
        if (cmdsize < 8 || pos + cmdsize > hdr_size + sizeofcmds) return 0;
        if (cmd == LC_CODE_SIGNATURE && cmdsize >= 16) {
            sig_off = read_le32(slice + pos + 8);
            sig_size = read_le32(slice + pos + 12);
            break;
        }
        pos += cmdsize;
    }
    if (!sig_off || !sig_size || (uint64_t)sig_off + sig_size > slice_size || sig_size < 12)
        return 0;

    const uint8_t *sb = slice + sig_off;
    if (read_be32(sb) != CS_MAGIC_EMBEDDED_SIGNATURE) return 0;
    uint32_t sb_len = read_be32(sb + 4);
    uint32_t sb_cnt = read_be32(sb + 8);
    if (sb_len > sig_size || 12 + (uint64_t)sb_cnt * 8 > sb_len) return 0;

    const uint8_t *cd = NULL, *req = NULL, *xml = NULL, *der = NULL, *cms = NULL;
    size_t cd_len = 0, req_len = 0, xml_len = 0, der_len = 0, cms_len = 0;
    uint8_t best_hash_type = 0;

    for (uint32_t i = 0; i < sb_cnt; ++i) {
        uint32_t slot = read_be32(sb + 12 + i * 8);
        uint32_t boff = read_be32(sb + 16 + i * 8);
        if ((uint64_t)boff + 8 > sb_len) continue;
        uint32_t bmagic = read_be32(sb + boff);
        uint32_t blen = read_be32(sb + boff + 4);
        if (blen < 8 || (uint64_t)boff + blen > sb_len) continue;
        const uint8_t *blob = sb + boff;
        if ((slot == CS_SLOT_CODEDIRECTORY || (slot >= CS_SLOT_ALT_CD_FIRST && slot <= CS_SLOT_ALT_CD_LAST)) &&
            bmagic == CS_MAGIC_CODEDIRECTORY && blen >= 44) {
            uint8_t ht = blob[37];
            if (!cd || (ht == CS_HASHTYPE_SHA256 && best_hash_type != CS_HASHTYPE_SHA256)) {
                cd = blob;
                cd_len = blen;
                best_hash_type = ht;
            }
        } else if (slot == CS_SLOT_REQUIREMENTS && bmagic == CS_MAGIC_REQUIREMENTS) {
            req = blob;
            req_len = blen;
        } else if (slot == CS_SLOT_ENTITLEMENTS && bmagic == CS_MAGIC_ENTITLEMENTS) {
            xml = blob;
            xml_len = blen;
        } else if (slot == CS_SLOT_DER_ENTITLEMENTS && bmagic == CS_MAGIC_DER_ENTITLEMENTS) {
            der = blob;
            der_len = blen;
        } else if (slot == CS_SLOT_SIGNATURESLOT && bmagic == CS_MAGIC_BLOBWRAPPER) {
            cms = blob + 8;
            cms_len = blen - 8;
        }
    }
    if (!cd || cd_len < 44) return 0;

    uint32_t cd_version = read_be32(cd + 8);
    uint32_t hash_offset = read_be32(cd + 16);
    uint32_t ident_offset = read_be32(cd + 20);
    uint32_t n_special = read_be32(cd + 24);
    uint32_t n_code = read_be32(cd + 28);
    uint64_t code_limit = read_be32(cd + 32);
    uint8_t hash_size = cd[36];
    uint8_t hash_type = cd[37];
    uint8_t platform = cd[38];
    uint8_t page_shift = cd[39];
    if (policy && policy->require_platform && platform == 0) return 0;
    if (cd_version >= 0x20300 && cd_len >= 64) {
        uint64_t limit64 = read_be64(cd + 56);
        if (limit64) code_limit = limit64;
    }
    if (!hash_size || hash_size > 64 || page_shift > 20) return 0;
    if (hash_type != CS_HASHTYPE_SHA256 && hash_type != CS_HASHTYPE_SHA256_TRUNCATED && hash_type != CS_HASHTYPE_SHA384)
        return 0;
    if (code_limit > slice_size) return 0;
    if ((uint64_t)n_special * hash_size > hash_offset) return 0;
    if ((uint64_t)hash_offset + (uint64_t)n_code * hash_size > cd_len) return 0;
    if (ident_offset >= cd_len) return 0;

    // Extract identifier
    size_t ident_len = 0;
    while (ident_offset + ident_len < cd_len && cd[ident_offset + ident_len] != 0) ++ident_len;
    if (ident_offset + ident_len >= cd_len) return 0;
    const char *ident = (const char *)(cd + ident_offset);

    // Check identifier policy early
    if (policy && policy->require_identifier && strcmp(ident, policy->require_identifier) != 0)
        return 0;

    // Check entitlement policy early
    if (policy && policy->require_entitlement) {
        if (!xml || xml_len <= 8 || !xml_has_entitlement(xml + 8, xml_len - 8, policy->require_entitlement))
            return 0;
    }

    // Step 2: Verify EVERY page hash in CodeDirectory (0 .. n_code - 1)
    size_t page_size = page_shift ? ((size_t)1u << page_shift) : (size_t)code_limit;
    if (!page_size || !code_limit || n_code != (code_limit - 1) / page_size + 1) return 0;
    for (uint32_t i = 0; i < n_code; ++i) {
        uint64_t off = (uint64_t)i * page_size;
        if (off >= code_limit) return 0;
        size_t chunk = (code_limit - off < page_size) ? (size_t)(code_limit - off) : page_size;
        uint8_t digest[64];
        size_t dlen = 0;
        if (!hash_bytes(hash_type, slice + off, chunk, digest, &dlen) || dlen < hash_size)
            return 0;
        const uint8_t *expected = cd + hash_offset + (size_t)i * hash_size;
        if (memcmp(digest, expected, hash_size) != 0) return 0;
    }

    // Verify embedded special slots (-2 Requirements, -5 XML Entitlements, -7 DER Entitlements)
    // and optional external bundle slots (-1 Info.plist, -3 CodeResources)
    const struct { uint32_t slot; const uint8_t *blob; size_t len; } embedded_specials[] = {
        {CS_SLOT_REQUIREMENTS, req, req_len},
        {CS_SLOT_ENTITLEMENTS, xml, xml_len},
        {CS_SLOT_DER_ENTITLEMENTS, der, der_len},
    };
    for (size_t i = 0; i < sizeof(embedded_specials) / sizeof(embedded_specials[0]); ++i) {
        uint32_t s = embedded_specials[i].slot;
        if (s > n_special) continue;
        const uint8_t *expected = cd + hash_offset - (size_t)s * hash_size;
        if (is_all_zero(expected, hash_size)) continue;
        if (!embedded_specials[i].blob) return 0;
        uint8_t digest[64];
        size_t dlen = 0;
        if (!hash_bytes(hash_type, embedded_specials[i].blob, embedded_specials[i].len, digest, &dlen) ||
            dlen < hash_size || memcmp(digest, expected, hash_size) != 0)
            return 0;
    }
    if (read_bundle_file) {
        const struct { uint32_t slot; const char *path; } external_specials[] = {
            {CS_SLOT_INFOSLOT, "Info.plist"},
            {CS_SLOT_RESOURCEDIR, "_CodeSignature/CodeResources"},
        };
        for (size_t i = 0; i < sizeof(external_specials) / sizeof(external_specials[0]); ++i) {
            uint32_t s = external_specials[i].slot;
            if (s > n_special) continue;
            const uint8_t *expected = cd + hash_offset - (size_t)s * hash_size;
            if (is_all_zero(expected, hash_size)) continue;
            uint8_t *fdata = NULL;
            size_t fsize = 0;
            if (read_bundle_file(ctx, external_specials[i].path, &fdata, &fsize) != 0 || !fdata)
                return 0;
            uint8_t digest[64];
            size_t dlen = 0;
            int match = hash_bytes(hash_type, fdata, fsize, digest, &dlen) &&
                        dlen >= hash_size && memcmp(digest, expected, hash_size) == 0;
            free(fdata);
            if (!match) return 0;
        }
    }

    // Step 3: Verify CMS SignedData against Apple Root CA chain
    int apple_ok = (cms && cms_len > 0) ? verify_cms_apple(cms, cms_len, cd, cd_len, out ? out->signer : NULL) : 0;
    if (policy && policy->require_apple_anchor && !apple_ok)
        return 0;

    if (out) {
        out->valid = 1;
        out->apple_platform = apple_ok;
        (void)mbedtls_sha256(cd, cd_len, out->cdhash, 0);
        size_t copy = ident_len < sizeof(out->identifier) - 1 ? ident_len : sizeof(out->identifier) - 1;
        memcpy(out->identifier, ident, copy);
        out->identifier[copy] = 0;
    }
    return 1;
}

int darwin_codesign_verify(const uint8_t *image, size_t size,
                           const DarwinCodesignPolicy *policy,
                           DarwinCodesignReadFile read_bundle_file, void *ctx,
                           DarwinCodesignResult *out) {
    if (out) memset(out, 0, sizeof(*out));
    if (!image || size < 32) return 0;

    uint32_t be_magic = read_be32(image);
    if (be_magic == FAT_MAGIC_BE || be_magic == FAT_MAGIC_64_BE) {
        uint32_t nfat = read_be32(image + 4);
        if (!nfat || nfat > 16) return 0;
        size_t ent_size = (be_magic == FAT_MAGIC_64_BE) ? 32 : 20;
        if (8 + (uint64_t)nfat * ent_size > size) return 0;
        DarwinCodesignResult best = {0};
        for (uint32_t i = 0; i < nfat; ++i) {
            const uint8_t *ent = image + 8 + i * ent_size;
            uint32_t cputype = read_be32(ent);
            uint64_t off = (be_magic == FAT_MAGIC_64_BE) ? read_be64(ent + 8) : read_be32(ent + 8);
            uint64_t len = (be_magic == FAT_MAGIC_64_BE) ? read_be64(ent + 16) : read_be32(ent + 12);
            if (off > size || len > size - off) return 0;
            DarwinCodesignResult slice_res = {0};
            if (!verify_thin_slice(image + off, (size_t)len, policy, read_bundle_file, ctx, &slice_res))
                return 0;
            if (!best.valid || cputype == 0x0100000cu) best = slice_res;
        }
        if (out) *out = best;
        return best.valid;
    }

    return verify_thin_slice(image, size, policy, read_bundle_file, ctx, out);
}

int darwin_codesign_verify_arm64_at_policy(const uint8_t *image, size_t size, uint64_t offset,
                                           const DarwinCodesignPolicy *policy,
                                           DarwinCodesignResult *out) {
    if (!image || size < 32 || !out) return 0;
    memset(out, 0, sizeof(*out));
    uint32_t magic = read_be32(image);
    if (magic == FAT_MAGIC_BE || magic == FAT_MAGIC_64_BE) {
        uint32_t count = read_be32(image + 4);
        size_t stride = magic == FAT_MAGIC_64_BE ? 32 : 20;
        if (count > 16 || count > (size - 8) / stride) return 0;
        for (uint32_t i = 0; i < count; ++i) {
            const uint8_t *entry = image + 8 + i * stride;
            if (read_be32(entry) != 0x0100000cu) continue;
            uint64_t start = stride == 32 ? read_be64(entry + 8) : read_be32(entry + 8);
            uint64_t len = stride == 32 ? read_be64(entry + 16) : read_be32(entry + 12);
            if (start != offset) continue;
            if (start > size || len > size - start || len < 32) return 0;
            return read_le32(image + start + 4) == 0x0100000cu &&
                   verify_thin_slice(image + start, (size_t)len, policy, NULL, NULL, out);
        }
        return 0;
    }
    return !offset && read_le32(image + 4) == 0x0100000cu &&
           verify_thin_slice(image, size, policy, NULL, NULL, out);
}

int darwin_codesign_verify_arm64_at(const uint8_t *image, size_t size, uint64_t offset,
                                    DarwinCodesignResult *out) {
    const DarwinCodesignPolicy policy = {.require_apple_anchor = 1};
    return darwin_codesign_verify_arm64_at_policy(image, size, offset, &policy, out);
}
