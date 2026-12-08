// The SOCKS5 client state machine and datagram header codec (socks5.h).

#include "socks5.h"
#include "../linux_errno.h"

#include <string.h>

enum {
    VERSION = 5,
    AUTH_VERSION = 1, // RFC 1929
    METHOD_NONE = 0,
    METHOD_PASSWORD = 2,
    METHOD_REFUSED = 0xff,
    ATYP_INET = 1,
    ATYP_NAME = 3,
    ATYP_INET6 = 4,
};

// The messages of the handshake, in order. Each is sent (WRITE) or read (READ).
enum {
    PHASE_GREETING,    // VER, NMETHODS, METHODS
    PHASE_METHOD,      // VER, METHOD
    PHASE_AUTH,        // VER, ULEN, UNAME, PLEN, PASSWD
    PHASE_AUTH_STATUS, // VER, STATUS
    PHASE_REQUEST,     // VER, CMD, RSV, ATYP, DST.ADDR, DST.PORT
    PHASE_REPLY,       // VER, REP, RSV, ATYP and the first byte of BND.ADDR
    PHASE_REPLY_REST,  // the rest of BND.ADDR, BND.PORT
};

static size_t write_address(const KernelNetEndpoint *endpoint, uint8_t *out) {
    size_t at = 0;
    if (endpoint->family == KERNEL_NET_INET) {
        out[at++] = ATYP_INET;
        memcpy(out + at, endpoint->address, 4);
        at += 4;
    } else if (endpoint->family == KERNEL_NET_INET6) {
        out[at++] = ATYP_INET6;
        memcpy(out + at, endpoint->address, 16);
        at += 16;
    } else {
        size_t length = strnlen(endpoint->name, 255);
        out[at++] = ATYP_NAME;
        out[at++] = (uint8_t)length;
        memcpy(out + at, endpoint->name, length);
        at += length;
    }
    out[at++] = (uint8_t)(endpoint->port >> 8);
    out[at++] = (uint8_t)endpoint->port;
    return at;
}

// Reads ATYP, the address and the port at `in` (`size` bytes). Returns the bytes read, or 0.
static size_t read_address(const uint8_t *in, size_t size, KernelNetEndpoint *endpoint) {
    if (!size) return 0;
    size_t length;
    *endpoint = (KernelNetEndpoint){0};
    switch (in[0]) {
    case ATYP_INET:
        if (size < 1 + 4 + 2) return 0;
        endpoint->family = KERNEL_NET_INET;
        memcpy(endpoint->address, in + 1, 4);
        length = 1 + 4;
        break;
    case ATYP_INET6:
        if (size < 1 + 16 + 2) return 0;
        endpoint->family = KERNEL_NET_INET6;
        memcpy(endpoint->address, in + 1, 16);
        length = 1 + 16;
        break;
    case ATYP_NAME:
        if (size < 2 || !in[1] || size < 2 + (size_t)in[1] + 2 || memchr(in + 2, 0, in[1])) return 0;
        endpoint->family = KERNEL_NET_NAME;
        memcpy(endpoint->name, in + 2, in[1]);
        length = 2 + (size_t)in[1];
        break;
    default:
        return 0;
    }
    endpoint->port = (uint16_t)(in[length] << 8 | in[length + 1]);
    return length + 2;
}

static void send_message(KernelSocks5 *socks, int phase, size_t length) {
    socks->phase = (uint8_t)phase;
    socks->want = KERNEL_SOCKS5_WRITE;
    socks->length = (uint16_t)length;
    socks->done = 0;
}

static void read_message(KernelSocks5 *socks, int phase, size_t length) {
    socks->phase = (uint8_t)phase;
    socks->want = KERNEL_SOCKS5_READ;
    socks->length = (uint16_t)length;
    socks->done = 0;
}

void kernel_socks5_fail(KernelSocks5 *socks, int error) {
    socks->want = KERNEL_SOCKS5_FAILED;
    socks->error = error;
}

void kernel_socks5_start(KernelSocks5 *socks, const KernelEgressProxy *proxy, KernelSocks5Command command,
                         const KernelNetEndpoint *destination) {
    *socks = (KernelSocks5){.proxy = proxy, .command = (uint8_t)command, .destination = *destination};
    uint8_t *out = socks->buffer;
    size_t at = 0;
    out[at++] = VERSION;
    if (proxy->username[0]) {
        out[at++] = 2;
        out[at++] = METHOD_NONE;
        out[at++] = METHOD_PASSWORD;
    } else {
        out[at++] = 1;
        out[at++] = METHOD_NONE;
    }
    send_message(socks, PHASE_GREETING, at);
}

const uint8_t *kernel_socks5_output(const KernelSocks5 *socks, size_t *size) {
    *size = socks->want == KERNEL_SOCKS5_WRITE ? (size_t)(socks->length - socks->done) : 0;
    return socks->buffer + socks->done;
}

uint8_t *kernel_socks5_input(KernelSocks5 *socks, size_t *size) {
    *size = socks->want == KERNEL_SOCKS5_READ ? (size_t)(socks->length - socks->done) : 0;
    return socks->buffer + socks->done;
}

static void send_request(KernelSocks5 *socks) {
    uint8_t *out = socks->buffer;
    out[0] = VERSION;
    out[1] = socks->command;
    out[2] = 0;
    send_message(socks, PHASE_REQUEST, 3 + write_address(&socks->destination, out + 3));
}

static void send_credentials(KernelSocks5 *socks) {
    const KernelEgressProxy *proxy = socks->proxy;
    size_t user = strnlen(proxy->username, 255), password = strnlen(proxy->password, 255), at = 0;
    uint8_t *out = socks->buffer;
    out[at++] = AUTH_VERSION;
    out[at++] = (uint8_t)user;
    memcpy(out + at, proxy->username, user);
    at += user;
    out[at++] = (uint8_t)password;
    memcpy(out + at, proxy->password, password);
    at += password;
    send_message(socks, PHASE_AUTH, at);
}

void kernel_socks5_sent(KernelSocks5 *socks, size_t count) {
    if (socks->want != KERNEL_SOCKS5_WRITE) return;
    socks->done = (uint16_t)(socks->done + count);
    if (socks->done < socks->length) return;
    switch (socks->phase) {
    case PHASE_GREETING: read_message(socks, PHASE_METHOD, 2); break;
    case PHASE_AUTH: read_message(socks, PHASE_AUTH_STATUS, 2); break;
    case PHASE_REQUEST: read_message(socks, PHASE_REPLY, 5); break;
    }
}

// A whole reply message is in the buffer.
static void reply_complete(KernelSocks5 *socks) {
    const uint8_t *in = socks->buffer;
    switch (socks->phase) {
    case PHASE_METHOD:
        if (in[0] != VERSION) kernel_socks5_fail(socks, LINUX_EPROTO);
        else if (in[1] == METHOD_NONE) send_request(socks);
        else if (in[1] == METHOD_PASSWORD && socks->proxy->username[0]) send_credentials(socks);
        else if (in[1] == METHOD_REFUSED) kernel_socks5_fail(socks, LINUX_EACCES);
        else kernel_socks5_fail(socks, LINUX_EPROTO);
        return;
    case PHASE_AUTH_STATUS:
        if (in[0] != AUTH_VERSION) kernel_socks5_fail(socks, LINUX_EPROTO);
        else if (in[1]) kernel_socks5_fail(socks, LINUX_EACCES);
        else send_request(socks);
        return;
    case PHASE_REPLY: {
        if (in[0] != VERSION || in[2]) {
            kernel_socks5_fail(socks, LINUX_EPROTO);
            return;
        }
        if (in[1]) {
            kernel_socks5_fail(socks, kernel_socks5_reply_errno(in[1]));
            return;
        }
        // VER REP RSV ATYP and one byte are in; the rest of the address and the port follow.
        size_t rest = in[3] == ATYP_INET ? 4 - 1 + 2 : in[3] == ATYP_INET6 ? 16 - 1 + 2
                    : in[3] == ATYP_NAME && in[4] ? (size_t)in[4] + 2 : 0;
        if (!rest) {
            kernel_socks5_fail(socks, LINUX_EPROTO);
            return;
        }
        socks->phase = PHASE_REPLY_REST;
        socks->length = (uint16_t)(5 + rest);
        return;
    }
    case PHASE_REPLY_REST:
        if (!read_address(in + 3, socks->length - 3u, &socks->bound)) kernel_socks5_fail(socks, LINUX_EPROTO);
        else socks->want = KERNEL_SOCKS5_DONE;
        return;
    }
}

void kernel_socks5_received(KernelSocks5 *socks, size_t count) {
    if (socks->want != KERNEL_SOCKS5_READ) return;
    if (!count) {
        kernel_socks5_fail(socks, LINUX_ECONNRESET); // the server closed the connection
        return;
    }
    socks->done = (uint16_t)(socks->done + count);
    if (socks->done == socks->length) reply_complete(socks);
}

int kernel_socks5_reply_errno(uint8_t reply) {
    switch (reply) {
    case 0x02: return LINUX_EACCES;        // connection not allowed by ruleset
    case 0x03: return LINUX_ENETUNREACH;   // network unreachable
    case 0x04: return LINUX_EHOSTUNREACH;  // host unreachable
    case 0x05: return LINUX_ECONNREFUSED;  // connection refused
    case 0x06: return LINUX_ETIMEDOUT;     // TTL expired
    case 0x07: return LINUX_EOPNOTSUPP;    // command not supported
    case 0x08: return LINUX_EAFNOSUPPORT;  // address type not supported
    default: return LINUX_ECONNREFUSED;    // 0x01, general SOCKS server failure, and unassigned codes
    }
}

size_t kernel_socks5_udp_header(const KernelNetEndpoint *destination, uint8_t *out) {
    out[0] = out[1] = out[2] = 0; // RSV, FRAG
    return 3 + write_address(destination, out + 3);
}

size_t kernel_socks5_udp_parse(const uint8_t *datagram, size_t size, KernelNetEndpoint *source) {
    if (size < 4 || datagram[0] || datagram[1] || datagram[2]) return 0;
    size_t length = read_address(datagram + 3, size - 3, source);
    return length ? 3 + length : 0;
}
