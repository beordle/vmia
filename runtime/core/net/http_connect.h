#ifndef ELF_RUNTIME_CORE_NET_HTTP_CONNECT_H
#define ELF_RUNTIME_CORE_NET_HTTP_CONNECT_H

// The client side of an HTTP proxy's CONNECT (RFC 9110, section 9.3.6), with the Basic scheme's
// credentials when the proxy has a username (RFC 7617), as a state machine over bytes, as
// core/net/socks5.h's: the caller moves the bytes between it and a connection to the proxy
// (core/net/socket.c, through core/net/tunnel.h), and the machine says what it waits for. It reads
// the reply's header a byte at a time, so that nothing after it (the destination's first bytes,
// which a server that speaks first sends at once) is taken from the tunnel.
//
// Pure: no host calls.

#include "egress.h"

typedef enum {
    KERNEL_HTTP_CONNECT_WRITE, // the bytes of kernel_http_connect_output are to be sent
    KERNEL_HTTP_CONNECT_READ,  // one byte of the reply is to be received (kernel_http_connect_input)
    KERNEL_HTTP_CONNECT_DONE,  // the proxy connected the tunnel (a 2xx reply)
    KERNEL_HTTP_CONNECT_FAILED // `error` (a positive Linux errno) says why
} KernelHttpConnectWant;

enum { KERNEL_HTTP_CONNECT_REQUEST_MAX = 1536, KERNEL_HTTP_CONNECT_REPLY_MAX = 4096 };

typedef struct {
    uint8_t want; // KernelHttpConnectWant
    int error;
    int status;   // the reply's status code, once read
    char request[KERNEL_HTTP_CONNECT_REQUEST_MAX];
    uint16_t length, sent;
    char reply[KERNEL_HTTP_CONNECT_REPLY_MAX];
    uint16_t received;
} KernelHttpConnect;

// Starts the request for a tunnel to `destination` (an address or a name, which the proxy
// resolves) on a connection to proxy->server that the caller has just made.
void kernel_http_connect_start(KernelHttpConnect *http, const KernelEgressProxy *proxy,
                               const KernelNetEndpoint *destination);

// WRITE: the bytes still to send; the caller sends some and says how many.
const uint8_t *kernel_http_connect_output(const KernelHttpConnect *http, size_t *size);
void kernel_http_connect_sent(KernelHttpConnect *http, size_t count);
// READ: where the next byte of the reply goes (one byte); the caller says how many it received, 0
// at the end of the connection.
uint8_t *kernel_http_connect_input(KernelHttpConnect *http, size_t *size);
void kernel_http_connect_received(KernelHttpConnect *http, size_t count);
// Ends the exchange as failed with `error` (the connection to the proxy failed).
void kernel_http_connect_fail(KernelHttpConnect *http, int error);

// The Linux errno connect gives for a proxy's reply status that is not 2xx.
int kernel_http_connect_status_errno(int status);

#endif
