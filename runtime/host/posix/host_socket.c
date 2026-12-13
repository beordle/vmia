// host_socket() of a POSIX host (host/common/host_socket.h).
#include "host_net_broker.h"

#include <sys/socket.h>

static int (*socket_broker)(int domain, int type, int protocol);

void posix_host_net_set_socket_broker(int (*fn)(int domain, int type, int protocol)) { socket_broker = fn; }

int host_socket(int domain, int type, int protocol) {
    return socket_broker ? socket_broker(domain, type, protocol) : socket(domain, type, protocol);
}
