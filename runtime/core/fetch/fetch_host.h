#ifndef ELF_RUNTIME_CORE_FETCH_FETCH_HOST_H
#define ELF_RUNTIME_CORE_FETCH_FETCH_HOST_H

// What fetching asks of a host (refactor/34-fetch.md, section 3): a TCP connection, the trust the
// host places in certificates, and the host's proxy. HTTP, TLS and what to do with them are
// core/fetch's, the same on every host; each host implements these once (host/posix with
// host/linux or host/darwin, host/win32).

#include <stddef.h>

// ---- A TCP connection
typedef struct FetchSocket FetchSocket;

// Connects to `host` (a DNS name, or an IPv4 or IPv6 address without brackets) at `port`, trying
// each address the name has until one answers, within FETCH_CONNECT_SECONDS. NULL, with why in
// `message`, when none does.
FetchSocket *fetch_socket_connect(const char *host, unsigned port, char *message, size_t capacity);

// Sends some of `size` bytes: how many (more than 0), or -1 (`message` says why).
long fetch_socket_send(FetchSocket *socket, const void *data, size_t size, char *message, size_t capacity);

// Receives up to `capacity` bytes: how many, 0 when the peer closed the connection, -1 when it
// failed or nothing came for FETCH_IDLE_SECONDS (`message` says why).
long fetch_socket_receive(FetchSocket *socket, void *buffer, size_t capacity, char *message, size_t message_capacity);

void fetch_socket_close(FetchSocket *socket);

enum { FETCH_CONNECT_SECONDS = 30, FETCH_IDLE_SECONDS = 60 };

// ---- Trust
//
// A host trusts certificates in one of two ways, and says which by fetch_trust_roots:
//   - it keeps files of trusted root certificates (Linux and the other POSIX systems but
//     Darwin): fetch_trust_roots gives them, and Mbed TLS checks a server's chain against them;
//   - it has a verifier of its own (Windows: CertGetCertificateChain; Darwin: SecTrust), which
//     knows roots no file lists (fetched on demand, given by policy, in a keychain):
//     fetch_trust_roots gives none, and fetch_trust_verify judges each server's chain.
// SSL_CERT_FILE and SSL_CERT_DIR name roots on every host (FetchSettings): files are then read
// from there and checked by Mbed TLS, whatever the host would do.

// Gives `add` the bytes of each file of trusted roots (PEM, or one DER certificate a file): those
// of `file` and of the files in `directory` when either is given, else the host's own. Returns how
// many files it gave (0: the host keeps none, it has a verifier), or -1 with why in `message`
// (a named file that cannot be read, or `add` failed).
typedef int (*FetchAddRoots)(void *context, const unsigned char *bytes, size_t size);
int fetch_trust_roots(const char *file, const char *directory, FetchAddRoots add, void *context, char *message,
                      size_t capacity);

// One certificate of a chain, DER-encoded.
typedef struct {
    const unsigned char *der;
    size_t size;
} FetchCertificate;

// The host's verdict on the chain a server sent for `host` (chain[0] the server's own
// certificate, the others as the server sent them): 0 when the host trusts it for a TLS server
// of that name now, else -1 with why in `message`. A host that keeps roots says -1.
int fetch_trust_verify(const FetchCertificate *chain, size_t count, const char *host, char *message, size_t capacity);

// ---- The host's proxy
//
// The proxy the host's own settings name for an https URL of `host`, as a URL ("http://h:p"), in
// `proxy`; "" when there is none or the host has no such setting (Linux: there the environment is
// the only setting, which FetchSettings carries). 0, or -1 when it does not fit.
int fetch_system_proxy(const char *host, char *proxy, size_t capacity);

#endif
