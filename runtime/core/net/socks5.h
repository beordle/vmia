#ifndef ELF_RUNTIME_CORE_NET_SOCKS5_H
#define ELF_RUNTIME_CORE_NET_SOCKS5_H

// The client side of SOCKS5 (RFC 1928) with username and password authentication (RFC 1929), as
// a state machine over bytes: the caller moves the bytes between it and a connection to the
// server (core/net/socket.c), and the machine says what it waits for. It asks for exactly the bytes
// of the reply it is reading, so nothing after the reply (the first bytes of a CONNECT's data) is
// read by it.
//
// Pure: no host calls.

#include "egress.h"

typedef enum {
    KERNEL_SOCKS5_CONNECT = 1,       // a TCP connection to the destination
    KERNEL_SOCKS5_UDP_ASSOCIATE = 3, // a UDP relay (the destination is where datagrams may come from)
} KernelSocks5Command;

typedef enum {
    KERNEL_SOCKS5_WRITE, // the bytes of kernel_socks5_output are to be sent
    KERNEL_SOCKS5_READ,  // the bytes kernel_socks5_input asks for are to be received
    KERNEL_SOCKS5_DONE,  // the server granted the command: `bound` is its BND.ADDR and BND.PORT
    KERNEL_SOCKS5_FAILED // `error` (a positive Linux errno) says why
} KernelSocks5Want;

typedef struct {
    uint8_t want;    // KernelSocks5Want
    uint8_t phase;   // which message is being sent or read
    uint8_t command; // KernelSocks5Command
    int error;
    KernelNetEndpoint destination;
    KernelNetEndpoint bound;
    const KernelEgressProxy *proxy;
    uint8_t buffer[515]; // the message being sent, or the reply being read
    uint16_t length;     // bytes of it to send or read
    uint16_t done;       // bytes of it sent or read
} KernelSocks5;

// Starts the handshake for `command` to `destination` (an address or a name) on a connection to
// proxy->server that the caller has just made. `proxy` must outlive the machine.
void kernel_socks5_start(KernelSocks5 *socks, const KernelEgressProxy *proxy, KernelSocks5Command command,
                         const KernelNetEndpoint *destination);

// WRITE: the bytes still to send. The caller sends some and says how many.
const uint8_t *kernel_socks5_output(const KernelSocks5 *socks, size_t *size);
void kernel_socks5_sent(KernelSocks5 *socks, size_t count);

// READ: where to receive into and how many bytes, at most, belong to the reply. The caller
// receives some and says how many; 0 is the end of the connection.
uint8_t *kernel_socks5_input(KernelSocks5 *socks, size_t *size);
void kernel_socks5_received(KernelSocks5 *socks, size_t count);

// Ends the handshake as failed with `error` (the connection to the server failed).
void kernel_socks5_fail(KernelSocks5 *socks, int error);

// The Linux errno for a SOCKS5 reply code (RFC 1928, section 6).
int kernel_socks5_reply_errno(uint8_t reply);

// ---- UDP ASSOCIATE datagrams ----------------------------------------------------------------------
// A datagram to or from the relay starts with RSV (2 bytes, 0), FRAG (1 byte) and the address of
// the other end (ATYP, address, port).

enum { KERNEL_SOCKS5_UDP_HEADER_MAX = 4 + 1 + 255 + 2 };

// Writes the header for a datagram to `destination` into `out` (KERNEL_SOCKS5_UDP_HEADER_MAX
// bytes). Returns its length.
size_t kernel_socks5_udp_header(const KernelNetEndpoint *destination, uint8_t *out);

// Reads the header of a datagram from the relay: the address it came from into *source. Returns
// the header's length, or 0 for a datagram to drop: malformed, or a fragment (FRAG is not 0;
// fragmentation is not supported).
size_t kernel_socks5_udp_parse(const uint8_t *datagram, size_t size, KernelNetEndpoint *source);

#endif
