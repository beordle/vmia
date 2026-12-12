// The Mbed TLS settings vmia builds with (MBEDTLS_CONFIG_FILE; refactor/34-fetch.md): a TLS client
// and nothing else, for fetching over HTTPS (core/fetch/). Every unit that includes an Mbed TLS
// header does so through third_party/mbedtls/vmia_mbedtls.h, which names this file, so that
// every one of them sees the same settings.
//
// What it takes:
//   - TLS 1.3 and 1.2, client side only; the server's name (SNI); no renegotiation, no session
//     tickets or resumption (a fetch is one connection), no compression, no DTLS.
//   - Key exchange: ECDHE over X25519, P-256 or P-384. The server's certificate may hold an RSA
//     (PKCS#1 v1.5, PSS) or ECDSA key; the chain is checked by the host's verifier or, where the
//     host has none, by Mbed TLS against the host's trusted roots (core/fetch/tls.c).
//   - Ciphers: AES-GCM (128, 256) and ChaCha20-Poly1305. AES uses the CPU's instructions where
//     there are some: AES-NI on x86-64, the Armv8 crypto extension on AArch64.
//   - No file system, network or time-of-day code of Mbed TLS's own: the host gives it bytes, and
//     time() for the certificates' validity.

#ifndef VMIA_MBEDTLS_CONFIG_H
#define VMIA_MBEDTLS_CONFIG_H

// ---- Platform
#define MBEDTLS_HAVE_ASM
#define MBEDTLS_HAVE_TIME
#define MBEDTLS_HAVE_TIME_DATE
#define MBEDTLS_PLATFORM_C
#define MBEDTLS_DEPRECATED_REMOVED
#define MBEDTLS_ERROR_C

// ---- Randomness: the host's (getrandom, BCryptGenRandom, /dev/urandom), through CTR_DRBG.
#define MBEDTLS_ENTROPY_C
#define MBEDTLS_CTR_DRBG_C

// ---- Hashes and symmetric ciphers
#define MBEDTLS_MD_C
#define MBEDTLS_SHA224_C
#define MBEDTLS_SHA256_C
// Apple Silicon targets advertising SHA2 can use Mbed TLS's Armv8
// compression function for both TLS and Mach-O CodeDirectory page hashes.
#if defined(__APPLE__) && defined(__aarch64__) && defined(__ARM_FEATURE_SHA2) && defined(__ARM_NEON)
#define MBEDTLS_SHA256_USE_ARMV8_A_CRYPTO_ONLY
#endif
#define MBEDTLS_SHA384_C
#define MBEDTLS_SHA512_C
#define MBEDTLS_HKDF_C
#define MBEDTLS_CIPHER_C
#define MBEDTLS_AES_C
// AES's tables are constants, not made on first use: no writable globals (tools/globals.txt).
#define MBEDTLS_AES_ROM_TABLES
#define MBEDTLS_AESNI_C
#define MBEDTLS_AESCE_C
#define MBEDTLS_GCM_C
#define MBEDTLS_CHACHA20_C
#define MBEDTLS_POLY1305_C
#define MBEDTLS_CHACHAPOLY_C

// ---- Public keys
#define MBEDTLS_BIGNUM_C
#define MBEDTLS_RSA_C
#define MBEDTLS_PKCS1_V15
#define MBEDTLS_PKCS1_V21
#define MBEDTLS_ECP_C
#define MBEDTLS_ECDH_C
#define MBEDTLS_ECDSA_C
#define MBEDTLS_ECP_DP_SECP256R1_ENABLED
#define MBEDTLS_ECP_DP_SECP384R1_ENABLED
#define MBEDTLS_ECP_DP_CURVE25519_ENABLED
#define MBEDTLS_ECP_NIST_OPTIM
#define MBEDTLS_PK_C
#define MBEDTLS_PK_PARSE_C

// ---- Certificates
#define MBEDTLS_ASN1_PARSE_C
#define MBEDTLS_ASN1_WRITE_C
#define MBEDTLS_OID_C
#define MBEDTLS_BASE64_C
#define MBEDTLS_PEM_PARSE_C
#define MBEDTLS_X509_USE_C
#define MBEDTLS_X509_CRT_PARSE_C
// RSA-PSS signatures: TLS 1.3 servers with an RSA key sign with them, and certificates may too.
#define MBEDTLS_X509_RSASSA_PSS_SUPPORT

// ---- PSA Crypto: TLS 1.3 derives its keys through it.
#define MBEDTLS_PSA_CRYPTO_C
#define MBEDTLS_USE_PSA_CRYPTO

// ---- TLS
#define MBEDTLS_SSL_TLS_C
#define MBEDTLS_SSL_CLI_C
#define MBEDTLS_SSL_PROTO_TLS1_2
#define MBEDTLS_SSL_PROTO_TLS1_3
#define MBEDTLS_SSL_TLS1_3_COMPATIBILITY_MODE
#define MBEDTLS_SSL_TLS1_3_KEY_EXCHANGE_MODE_EPHEMERAL_ENABLED
#define MBEDTLS_KEY_EXCHANGE_ECDHE_RSA_ENABLED
#define MBEDTLS_KEY_EXCHANGE_ECDHE_ECDSA_ENABLED
#define MBEDTLS_SSL_SERVER_NAME_INDICATION
#define MBEDTLS_SSL_EXTENDED_MASTER_SECRET
#define MBEDTLS_SSL_ENCRYPT_THEN_MAC
#define MBEDTLS_SSL_KEEP_PEER_CERTIFICATE

#endif
