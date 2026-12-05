#include "core/net/socket.h"
#include "core/errno_map.h"

#include <errno.h>
#include <limits.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>
#ifdef __APPLE__
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/sysctl.h>
#include <sys/time.h>
#if defined(TCP_CONNECTION_INFO) && __has_include(<netinet/tcp_fsm.h>)
#include <netinet/tcp_fsm.h>
#define HAVE_TCP_CONNECTION_STATE
#endif
#endif

int64_t host_socket_stream_queued(uintptr_t native) {
    int bytes;
    return ioctl((int)native, FIONREAD, &bytes) ? -1 : bytes;
}

int host_socket_stream_fin(uintptr_t native) {
#ifdef HAVE_TCP_CONNECTION_STATE
    // Darwin poll can leave FIN indistinguishable from queued data until the bytes are consumed.
    struct tcp_connection_info info;
    socklen_t length = sizeof(info);
    if (!getsockopt((int)native, IPPROTO_TCP, TCP_CONNECTION_INFO, &info, &length))
        return info.tcpi_state == TCPS_CLOSE_WAIT || info.tcpi_state == TCPS_CLOSING ||
               info.tcpi_state == TCPS_LAST_ACK || info.tcpi_state == TCPS_TIME_WAIT ||
               info.tcpi_state == TCPS_CLOSED;
#else
    (void)native;
#endif
    return 0;
}

int host_socket_set_linger(uintptr_t native, KernelSocketLinger linger) {
    int name = SO_LINGER;
#if defined(__APPLE__) && defined(SO_LINGER_SEC)
    // Darwin stores linger in signed short kernel ticks. Saturate before conversion.
    struct clockinfo clock = {0};
    size_t size = sizeof(clock);
    if (sysctlbyname("kern.clockrate", &clock, &size, NULL, 0) || clock.hz <= 0)
        clock.hz = (int)sysconf(_SC_CLK_TCK);
    if (clock.hz <= 0) return -LINUX_EIO;
    int maximum = SHRT_MAX / clock.hz;
    if (linger.seconds > maximum) linger.seconds = maximum;
    name = SO_LINGER_SEC;
#endif
    const struct linger option = {.l_onoff = linger.enabled, .l_linger = linger.seconds};
    return setsockopt((int)native, SOL_SOCKET, name, &option, sizeof(option))
        ? -linux_errno_from_posix(errno) : 0;
}

void host_socket_close(uintptr_t native) { close((int)native); }
