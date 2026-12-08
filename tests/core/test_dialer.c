// The broker's dials (core/net/dialer.c), with a host that plays the proxy: a connection that is
// in progress until the test lets it be made, and a proxy that answers when the test says.

#include "check.h"

#include "core/linux_errno.h"
#include "core/net/dialer.h"
#include "core/net/egress.h"

#include <string.h>

typedef struct {
    int open, closed, connected, refuse;
    char sent[2048];
    size_t sent_size;
    const char *reply;
    size_t reply_size; // 0: strlen(reply)
    size_t replied;
    int done;
    KernelObjectId description;
    uint32_t serial;
    uintptr_t socket;
    int error;
    KernelNetEndpoint relay;
} Host;

static int host_open(void *context, unsigned family, uintptr_t *socket) {
    Host *host = context;
    (void)family;
    *socket = (uintptr_t)++host->open;
    return 0;
}

static int host_connect(void *context, uintptr_t socket, unsigned family, const KernelNetEndpoint *server) {
    (void)context, (void)socket, (void)family;
    CHECK_EQ(server->port, 3128);
    return -LINUX_EINPROGRESS;
}

static int host_error(void *context, uintptr_t socket) {
    Host *host = context;
    (void)socket;
    if (host->refuse) return -LINUX_ECONNREFUSED;
    return host->connected ? 0 : -LINUX_EINPROGRESS;
}

static int64_t host_send(void *context, uintptr_t socket, const void *bytes, size_t size) {
    Host *host = context;
    (void)socket;
    memcpy(host->sent + host->sent_size, bytes, size);
    host->sent_size += size;
    return (int64_t)size;
}

static int64_t host_recv(void *context, uintptr_t socket, void *bytes, size_t size) {
    Host *host = context;
    (void)socket;
    size_t total = host->reply ? host->reply_size ? host->reply_size : strlen(host->reply) : 0;
    if (host->replied >= total) return -LINUX_EAGAIN;
    size_t left = total - host->replied;
    if (size > left) size = left;
    memcpy(bytes, host->reply + host->replied, size);
    host->replied += size;
    return (int64_t)size;
}

static void host_close(void *context, uintptr_t socket) {
    (void)socket;
    ++((Host *)context)->closed;
}

static void host_done(void *context, const KernelDialEnd *end) {
    Host *host = context;
    ++host->done;
    host->description = end->description;
    host->serial = end->serial;
    host->socket = end->socket;
    host->error = end->error;
    host->relay = end->relay;
}

static const KernelDialerHost host_calls = {host_open, host_connect, host_error, host_send,
                                            host_recv, host_close, host_done};

static size_t waits(const KernelDialer *dialer, unsigned *events) {
    KernelDialerWait wait[4];
    size_t count = kernel_dialer_waits(dialer, wait, 4);
    if (count) *events = wait[0].events;
    return count;
}

int main(void) {
    KernelEgressConfig config;
    CHECK(!kernel_egress_parse("http://127.0.0.1:3128", &config));
    KernelNetEndpoint destination = {.family = KERNEL_NET_NAME, .port = 443};
    strcpy(destination.name, "example.com");
    const KernelObjectId description = {7, 2};

    // A dial: in progress until the connection to the proxy is made, then the request, then the
    // proxy's answer, and the connected socket goes to the host.
    Host host = {0};
    static KernelDialer dialer;
    kernel_dialer_init(&dialer, &host_calls, &host, &config.proxy);
    CHECK_EQ(kernel_dialer_start(&dialer, description, 5, KERNEL_SOCKS5_CONNECT, 2 /* AF_INET */, &destination), 0);
    unsigned events = 0;
    CHECK_EQ(waits(&dialer, &events), 1u);
    CHECK_EQ(events, (unsigned)KERNEL_DIAL_WAIT_OUT);
    kernel_dialer_step(&dialer, 1);
    CHECK_EQ(host.sent_size, 0u); // the connection is not made yet
    host.connected = 1;
    kernel_dialer_step(&dialer, 1);
    CHECK(host.sent_size > 8 && !memcmp(host.sent, "CONNECT example.com:443 ", 24));
    CHECK_EQ(waits(&dialer, &events), 1u);
    CHECK_EQ(events, (unsigned)KERNEL_DIAL_WAIT_IN);
    CHECK_EQ(host.done, 0);
    host.reply = "HTTP/1.1 200 Connection established\r\n\r\n";
    kernel_dialer_step(&dialer, 1);
    CHECK_EQ(host.done, 1);
    CHECK_EQ(host.error, 0);
    CHECK_EQ(host.serial, 5u);
    CHECK(kernel_object_same(host.description, description));
    CHECK_EQ(host.socket, (uintptr_t)1);
    CHECK_EQ(host.closed, 0); // the host keeps it
    CHECK_EQ(waits(&dialer, &events), 0u);

    // A refused connection to the proxy: done with its error, the socket closed.
    host = (Host){.refuse = 1};
    kernel_dialer_init(&dialer, &host_calls, &host, &config.proxy);
    CHECK_EQ(kernel_dialer_start(&dialer, description, 6, KERNEL_SOCKS5_CONNECT, 2, &destination), 0);
    kernel_dialer_step(&dialer, 1);
    CHECK_EQ(host.done, 1);
    CHECK_EQ(host.error, -LINUX_ECONNREFUSED);
    CHECK_EQ(host.closed, 1);

    // A proxy that refuses the destination: the status's errno.
    host = (Host){.connected = 1, .reply = "HTTP/1.1 403 Forbidden\r\n\r\n"};
    kernel_dialer_init(&dialer, &host_calls, &host, &config.proxy);
    CHECK_EQ(kernel_dialer_start(&dialer, description, 7, KERNEL_SOCKS5_CONNECT, 2, &destination), 0);
    kernel_dialer_step(&dialer, 1);
    CHECK_EQ(host.error, -LINUX_EACCES);

    // A new connect of the description gives the dial in progress up; a description no process
    // holds any more has its dial cancelled, without `done`.
    host = (Host){0};
    kernel_dialer_init(&dialer, &host_calls, &host, &config.proxy);
    CHECK_EQ(kernel_dialer_start(&dialer, description, 8, KERNEL_SOCKS5_CONNECT, 2, &destination), 0);
    CHECK_EQ(kernel_dialer_start(&dialer, description, 9, KERNEL_SOCKS5_CONNECT, 2, &destination), 0);
    CHECK_EQ(host.closed, 1);
    CHECK_EQ(waits(&dialer, &events), 1u);
    kernel_dialer_cancel(&dialer, description);
    CHECK_EQ(host.closed, 2);
    CHECK_EQ(waits(&dialer, &events), 0u);
    CHECK_EQ(host.done, 0);

    // A UDP association through a SOCKS5 server: the relay it names, or its own address when it
    // names none; an HTTP proxy has no way for UDP.
    KernelEgressConfig socks;
    CHECK(!kernel_egress_parse("socks5://127.0.0.1:3128", &socks));
    static const char socks_reply[] = {5, 0, 5, 0, 0, 1, 0, 0, 0, 0, 0x12, 0x34};
    host = (Host){.connected = 1, .reply = socks_reply, .reply_size = sizeof(socks_reply)};
    kernel_dialer_init(&dialer, &host_calls, &host, &socks.proxy);
    KernelNetEndpoint any = {.family = KERNEL_NET_INET};
    CHECK_EQ(kernel_dialer_start(&dialer, description, 11, KERNEL_SOCKS5_UDP_ASSOCIATE, 2, &any), 0);
    kernel_dialer_step(&dialer, 1);
    CHECK_EQ(host.done, 1);
    CHECK_EQ(host.error, 0);
    CHECK_EQ(host.relay.family, KERNEL_NET_INET);
    CHECK_EQ(host.relay.port, 0x1234);
    CHECK(!memcmp(host.relay.address, "\x7f\0\0\1", 4));
    CHECK_EQ(host.closed, 0);
    kernel_dialer_init(&dialer, &host_calls, &host, &config.proxy);
    CHECK_EQ(kernel_dialer_start(&dialer, description, 12, KERNEL_SOCKS5_UDP_ASSOCIATE, 2, &any), -LINUX_ENETUNREACH);

    // A broker without a proxy does not dial: the member makes the handshake itself.
    kernel_dialer_init(&dialer, &host_calls, &host, NULL);
    CHECK_EQ(kernel_dialer_start(&dialer, description, 10, KERNEL_SOCKS5_CONNECT, 2, &destination), -LINUX_ENOSYS);
    return check_result();
}
