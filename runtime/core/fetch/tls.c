// TLS client connections with Mbed TLS (core/fetch/tls.h, refactor/34-fetch.md, section 4).

#include "core/fetch/tls.h"

// Through the [fetch] section's include path: Mbed TLS's headers find vmia's settings
// (third_party/mbedtls/UPSTREAM.txt).
#include "third_party/mbedtls/include/mbedtls/ctr_drbg.h"
#include "third_party/mbedtls/include/mbedtls/entropy.h"
#include "third_party/mbedtls/include/mbedtls/error.h"
#include "third_party/mbedtls/include/mbedtls/net_sockets.h"
#include "third_party/mbedtls/include/mbedtls/ssl.h"
#include "third_party/mbedtls/include/mbedtls/x509_crt.h"
#include "third_party/mbedtls/include/psa/crypto.h"

#ifndef VMIA_MBEDTLS_CONFIG_H
#error "Mbed TLS was built with settings other than vmia's (third_party/mbedtls/UPSTREAM.txt)"
#endif

#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { CHAIN_MAX = 16 }; // certificates of a server's chain handed to the host's verifier

struct TlsClient {
    mbedtls_entropy_context entropy;
    mbedtls_ctr_drbg_context random;
    mbedtls_ssl_config config;
    mbedtls_x509_crt roots;
    int has_roots;  // else the host's verifier judges
    int roots_given;
};

struct TlsConnection {
    TlsClient *client;
    FetchSocket *socket;
    mbedtls_ssl_context ssl;
    unsigned char *pending;
    size_t pending_size, pending_at;
    int transport_failed;  // the socket failed: `why` says how
    int clean_end;
    int handshake_done;
    char why[256];
};

static void say(char *message, size_t capacity, const char *format, ...) {
    if (!capacity) return;
    va_list arguments;
    va_start(arguments, format);
    vsnprintf(message, capacity, format, arguments);
    va_end(arguments);
}

// Mbed TLS's words for `code`, with its number.
static void say_error(char *message, size_t capacity, const char *what, int code) {
    char words[160];
    mbedtls_strerror(code, words, sizeof(words));
    say(message, capacity, "%s: %s (-0x%04x)", what, words, (unsigned)-code);
}

// A file of roots from the host: PEM (one or more certificates) or one DER certificate.
static int add_roots(void *context, const unsigned char *bytes, size_t size) {
    TlsClient *client = context;
    ++client->roots_given;
    // PEM must end in a NUL, counted in its size.
    unsigned char *copy = malloc(size + 1);
    if (!copy) return -1;
    memcpy(copy, bytes, size);
    copy[size] = 0;
    int pem = size >= 11 && strstr((const char *)copy, "-----BEGIN") != NULL;
    // Files that hold no certificate, or some that cannot be read, are passed over: a directory of
    // roots holds other files too. That some certificate was read is checked once all are given.
    if (pem) (void)mbedtls_x509_crt_parse(&client->roots, copy, size + 1);
    else (void)mbedtls_x509_crt_parse_der(&client->roots, copy, size);
    free(copy);
    return 0;
}

TlsClient *tls_client_new(const char *roots_file, const char *roots_directory, char *message, size_t capacity) {
    TlsClient *client = calloc(1, sizeof(*client));
    if (!client) {
        say(message, capacity, "out of memory");
        return NULL;
    }
    mbedtls_entropy_init(&client->entropy);
    mbedtls_ctr_drbg_init(&client->random);
    mbedtls_ssl_config_init(&client->config);
    mbedtls_x509_crt_init(&client->roots);
    psa_status_t psa = psa_crypto_init();
    if (psa != PSA_SUCCESS) {
        say(message, capacity, "the cryptography cannot start (PSA error %d)", (int)psa);
        tls_client_free(client);
        return NULL;
    }
    int status = mbedtls_ctr_drbg_seed(&client->random, mbedtls_entropy_func, &client->entropy,
                                       (const unsigned char *)"vmia fetch", 10);
    if (status) {
        say_error(message, capacity, "no randomness", status);
        tls_client_free(client);
        return NULL;
    }
    int files = fetch_trust_roots(roots_file, roots_directory, add_roots, client, message, capacity);
    if (files < 0) {
        tls_client_free(client);
        return NULL;
    }
    if (files > 0) {
        // Some certificate must have been read, or every server would be refused for no clear reason.
        if (!client->roots.raw.p) {
            say(message, capacity, "no trusted root certificate could be read from %s",
                roots_file ? roots_file : roots_directory ? roots_directory : "the host's files of them");
            tls_client_free(client);
            return NULL;
        }
        client->has_roots = 1;
    }
    status = mbedtls_ssl_config_defaults(&client->config, MBEDTLS_SSL_IS_CLIENT, MBEDTLS_SSL_TRANSPORT_STREAM,
                                         MBEDTLS_SSL_PRESET_DEFAULT);
    if (status) {
        say_error(message, capacity, "TLS cannot be set up", status);
        tls_client_free(client);
        return NULL;
    }
    mbedtls_ssl_conf_min_tls_version(&client->config, MBEDTLS_SSL_VERSION_TLS1_2);
    mbedtls_ssl_conf_rng(&client->config, mbedtls_ctr_drbg_random, &client->random);
    if (client->has_roots) {
        mbedtls_ssl_conf_ca_chain(&client->config, &client->roots, NULL);
        mbedtls_ssl_conf_authmode(&client->config, MBEDTLS_SSL_VERIFY_REQUIRED);
    } else {
        // The chain is the host's to judge, after the handshake (tls_connect). Mbed TLS still
        // checks that the server holds the key of the certificate it sent.
        mbedtls_ssl_conf_authmode(&client->config, MBEDTLS_SSL_VERIFY_OPTIONAL);
    }
    return client;
}

void tls_client_free(TlsClient *client) {
    if (!client) return;
    mbedtls_ssl_config_free(&client->config);
    mbedtls_x509_crt_free(&client->roots);
    mbedtls_ctr_drbg_free(&client->random);
    mbedtls_entropy_free(&client->entropy);
    mbedtls_psa_crypto_free();
    free(client);
}

static int bio_send(void *context, const unsigned char *data, size_t size) {
    TlsConnection *connection = context;
    if (size > INT_MAX) size = INT_MAX;
    long sent = fetch_socket_send(connection->socket, data, size, connection->why, sizeof(connection->why));
    if (sent < 0) {
        connection->transport_failed = 1;
        return MBEDTLS_ERR_NET_SEND_FAILED;
    }
    return (int)sent;
}

static int bio_receive(void *context, unsigned char *buffer, size_t capacity) {
    TlsConnection *connection = context;
    if (capacity > INT_MAX) capacity = INT_MAX;
    if (connection->pending_at < connection->pending_size) {
        size_t size = connection->pending_size - connection->pending_at;
        if (size > capacity) size = capacity;
        memcpy(buffer, connection->pending + connection->pending_at, size);
        connection->pending_at += size;
        return (int)size;
    }
    long got = fetch_socket_receive(connection->socket, buffer, capacity, connection->why, sizeof(connection->why));
    if (got < 0) {
        connection->transport_failed = 1;
        return MBEDTLS_ERR_NET_RECV_FAILED;
    }
    return (int)got; // 0: the connection ended
}

// Why the connection failed with `code`: the socket's words when it was the socket.
static void say_failure(TlsConnection *connection, char *message, size_t capacity, const char *what, int code) {
    if (connection->transport_failed) say(message, capacity, "%s: %s", what, connection->why);
    else if (code == MBEDTLS_ERR_SSL_CONN_EOF) say(message, capacity, "%s: the server closed the connection", what);
    else say_error(message, capacity, what, code);
}

// The host's verdict on the chain the server sent.
static int verify_with_host(TlsConnection *connection, const char *host, char *message, size_t capacity) {
    const mbedtls_x509_crt *certificate = mbedtls_ssl_get_peer_cert(&connection->ssl);
    if (!certificate || !certificate->raw.p) {
        say(message, capacity, "the server sent no certificate");
        return -1;
    }
    FetchCertificate chain[CHAIN_MAX];
    size_t count = 0;
    for (; certificate && certificate->raw.p && count < CHAIN_MAX; certificate = certificate->next)
        chain[count].der = certificate->raw.p, chain[count].size = certificate->raw.len, ++count;
    char why[256] = "";
    if (fetch_trust_verify(chain, count, host, why, sizeof(why))) {
        say(message, capacity, "the server's certificate is not trusted: %s", why);
        return -1;
    }
    return 0;
}

TlsConnection *tls_connect(TlsClient *client, FetchSocket *socket, const void *pending, size_t pending_size,
                           const char *host, int *retryable, char *message, size_t capacity) {
    TlsConnection *connection = calloc(1, sizeof(*connection));
    if (!connection || (pending_size && !(connection->pending = malloc(pending_size)))) {
        free(connection);
        say(message, capacity, "out of memory");
        return NULL;
    }
    connection->client = client;
    connection->socket = socket;
    if (pending_size) memcpy(connection->pending, pending, pending_size);
    connection->pending_size = pending_size;
    mbedtls_ssl_init(&connection->ssl);
    int status = mbedtls_ssl_setup(&connection->ssl, &client->config);
    if (!status) status = mbedtls_ssl_set_hostname(&connection->ssl, host);
    if (status) {
        say_error(message, capacity, "TLS cannot be set up", status);
        tls_close(connection);
        return NULL;
    }
    mbedtls_ssl_set_bio(&connection->ssl, connection, bio_send, bio_receive, NULL);
    do status = mbedtls_ssl_handshake(&connection->ssl);
    while (status == MBEDTLS_ERR_SSL_WANT_READ || status == MBEDTLS_ERR_SSL_WANT_WRITE);
    if (status == MBEDTLS_ERR_X509_CERT_VERIFY_FAILED) {
        // Checked against the roots: what was wrong with the chain, its first line.
        char why[512];
        mbedtls_x509_crt_verify_info(why, sizeof(why), "", mbedtls_ssl_get_verify_result(&connection->ssl));
        why[strcspn(why, "\n")] = 0;
        say(message, capacity, "the server's certificate is not trusted: %s", why);
        tls_close(connection);
        return NULL;
    }
    if (status) {
        if (retryable) *retryable = connection->transport_failed || status == MBEDTLS_ERR_SSL_CONN_EOF;
        say_failure(connection, message, capacity, "the TLS handshake failed", status);
        tls_close(connection);
        return NULL;
    }
    connection->handshake_done = 1;
    if (!client->has_roots && verify_with_host(connection, host, message, capacity)) {
        tls_close(connection);
        return NULL;
    }
    return connection;
}

int tls_send(TlsConnection *connection, const void *data, size_t size, char *message, size_t capacity) {
    const unsigned char *bytes = data;
    while (size) {
        int sent = mbedtls_ssl_write(&connection->ssl, bytes, size);
        if (sent == MBEDTLS_ERR_SSL_WANT_READ || sent == MBEDTLS_ERR_SSL_WANT_WRITE) continue;
        if (sent <= 0) {
            say_failure(connection, message, capacity, "sending failed", sent);
            return -1;
        }
        bytes += sent;
        size -= (size_t)sent;
    }
    return 0;
}

long tls_receive(TlsConnection *connection, void *buffer, size_t capacity, char *message, size_t message_capacity) {
    if (capacity > INT_MAX) capacity = INT_MAX;
    for (;;) {
        int got = mbedtls_ssl_read(&connection->ssl, buffer, capacity);
        if (got > 0) return got;
        if (got == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY) {
            connection->clean_end = 1;
            return 0;
        }
        // The connection ended without close_notify: the caller decides whether that is a truncation.
        if (got == 0 || got == MBEDTLS_ERR_SSL_CONN_EOF) return 0;
        if (got == MBEDTLS_ERR_SSL_WANT_READ || got == MBEDTLS_ERR_SSL_WANT_WRITE) continue;
        say_failure(connection, message, message_capacity, "receiving failed", got);
        return -1;
    }
}

int tls_closed_cleanly(const TlsConnection *connection) { return connection->clean_end; }

void tls_close(TlsConnection *connection) {
    if (!connection) return;
    // Goodbye, if the connection still works; its answer is not waited for.
    if (connection->handshake_done && !connection->transport_failed)
        (void)mbedtls_ssl_close_notify(&connection->ssl);
    mbedtls_ssl_free(&connection->ssl);
    free(connection->pending);
    free(connection);
}
