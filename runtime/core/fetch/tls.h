#ifndef ELF_RUNTIME_CORE_FETCH_TLS_H
#define ELF_RUNTIME_CORE_FETCH_TLS_H

// TLS client connections over a host's TCP connection, with Mbed TLS (third_party/mbedtls;
// refactor/34-fetch.md, section 4). TLS 1.3 or 1.2, the server's name sent (SNI) and checked.
//
// Whom to trust is the host's (core/fetch/fetch_host.h): when roots are named (SSL_CERT_FILE,
// SSL_CERT_DIR) or the host keeps files of them, Mbed TLS checks the server's chain against them
// during the handshake; else the host's verifier judges the chain the server sent once the
// handshake is done, before a byte of the request is sent.

#include "core/fetch/fetch_host.h"

#include <stddef.h>

// What every connection of a fetch shares: the trusted roots or the host's verifier, the random
// generator, the settings. One at a time in a process: it starts and ends Mbed TLS's PSA
// cryptography, which is the process's.
typedef struct TlsClient TlsClient;

// NULL, with why in `message`, when the roots named cannot be read or hold no certificate, or the
// host has neither roots nor a verifier.
TlsClient *tls_client_new(const char *roots_file, const char *roots_directory, char *message, size_t capacity);
void tls_client_free(TlsClient *client);

typedef struct TlsConnection TlsConnection;

// Shakes hands with the server `host` over `socket` (which the connection uses, but does not own:
// close it after tls_close). `pending` holds bytes already read from the socket that are the
// server's (after a proxy's answer to CONNECT). NULL, with why in `message`, when the handshake
// fails or the server is not trusted.
TlsConnection *tls_connect(TlsClient *client, FetchSocket *socket, const void *pending, size_t pending_size,
                           const char *host, char *message, size_t capacity);

// Sends all `size` bytes: 0, or -1 with why in `message`.
int tls_send(TlsConnection *connection, const void *data, size_t size, char *message, size_t capacity);

// Receives up to `capacity` bytes: how many; 0 at the end of the connection; -1 with why in
// `message`. tls_closed_cleanly says whether the end was the server's close_notify.
long tls_receive(TlsConnection *connection, void *buffer, size_t capacity, char *message, size_t message_capacity);
int tls_closed_cleanly(const TlsConnection *connection);

// Says goodbye (close_notify) and frees the connection.
void tls_close(TlsConnection *connection);
// Frees it without a word: in a process forked meanwhile, whose parent goes on with the connection.
void tls_forget(TlsConnection *connection);

#endif
