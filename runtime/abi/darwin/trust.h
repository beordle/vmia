#ifndef ELF_RUNTIME_ABI_DARWIN_TRUST_H
#define ELF_RUNTIME_ABI_DARWIN_TRUST_H

// Pure X.509 certificate chain verification for built-in Darwin com.apple.trustd,
// backed by vendored Mbed TLS (no host headers, no VFS).

#include <stddef.h>
#include <stdint.h>

enum {
    DARWIN_TRUST_MAX_CHAIN = 16,
    DARWIN_TRUST_RESULT_UNSPECIFIED = 4,         // kSecTrustResultUnspecified (trusted)
    DARWIN_TRUST_RESULT_RECOVERABLE_FAILURE = 5, // kSecTrustResultRecoverableTrustFailure
    DARWIN_TRUST_RESULT_FATAL_FAILURE = 6,       // kSecTrustResultFatalTrustFailure

    DARWIN_TRUST_FLAG_HOSTNAME = 1u << 0,
    DARWIN_TRUST_FLAG_TEMPORAL = 1u << 1,
    DARWIN_TRUST_FLAG_ANCHOR = 1u << 2,
    DARWIN_TRUST_FLAG_OTHER = 1u << 3,
};

typedef struct {
    const unsigned char *ptr;
    size_t len;
} DarwinTrustDer;

typedef struct DarwinTrustStore DarwinTrustStore;

typedef struct {
    int64_t result; // DARWIN_TRUST_RESULT_*
    uint32_t flags; // DARWIN_TRUST_FLAG_*
    // Owned DER copies of verified chain [leaf, ..., matched_root] when result == UNSPECIFIED.
    unsigned char *chain_der[DARWIN_TRUST_MAX_CHAIN];
    size_t chain_len[DARWIN_TRUST_MAX_CHAIN];
    size_t chain_count;
} DarwinTrustOutcome;

DarwinTrustStore *darwin_trust_store_create(void);
void darwin_trust_store_destroy(DarwinTrustStore *store);
int darwin_trust_store_add_pem(DarwinTrustStore *store, const unsigned char *pem, size_t pem_len);
int darwin_trust_store_add_der(DarwinTrustStore *store, const unsigned char *der, size_t der_len);
int darwin_trust_store_has_roots(const DarwinTrustStore *store);

void darwin_trust_evaluate(DarwinTrustStore *store,
                           const DarwinTrustDer *certs, size_t cert_count,
                           const DarwinTrustDer *anchors, size_t anchor_count,
                           int allow_system_roots,
                           const char *hostname,
                           int has_verify_unix_sec, int64_t verify_unix_sec,
                           DarwinTrustOutcome *out);

void darwin_trust_outcome_free(DarwinTrustOutcome *out);

#endif
