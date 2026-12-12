// Freestanding Mach-O: use the SDK's actual layout to read VMIA's socket counters.
#include <sys/types.h>
#include <sys/sysctl.h>
#include <net/if.h>
#include <net/if_dl.h>
#include <net/route.h>
#include <netinet/in.h>
#include <stdint.h>

static long bsd(long number, long a, long b, long c, long d, long e, long f) {
    register long x0 asm("x0") = a, x1 asm("x1") = b, x2 asm("x2") = c, x3 asm("x3") = d;
    register long x4 asm("x4") = e, x5 asm("x5") = f, x16 asm("x16") = number;
    asm volatile("svc #0x80\n\tcneg x0, x0, cs"
                 : "+r"(x0), "+r"(x1) : "r"(x2), "r"(x3), "r"(x4), "r"(x5), "r"(x16) : "memory", "cc");
    return x0;
}

static long long sent(void) {
    int mib[] = {CTL_NET, PF_ROUTE, 0, AF_UNSPEC, NET_RT_IFLIST2, 1};
    size_t length = 0;
    if (bsd(202, (long)mib, 6, 0, (long)&length, 0, 0)) return -1;
    uint8_t buffer[1024] __attribute__((aligned(8)));
    if (length < sizeof(struct if_msghdr2) || length > sizeof(buffer)) return -2;
    if (bsd(202, (long)mib, 6, (long)buffer, (long)&length, 0, 0)) return -3;
    const struct if_msghdr2 *msg = (void *)buffer;
    const struct sockaddr_dl *sdl = (void *)(msg + 1);
    if (msg->ifm_type != RTM_IFINFO2 || msg->ifm_index != 1 || msg->ifm_version != RTM_VERSION ||
        msg->ifm_msglen > length || sdl->sdl_family != AF_LINK || sdl->sdl_nlen != 3 ||
        sdl->sdl_data[0] != 'l' || sdl->sdl_data[1] != 'o' || sdl->sdl_data[2] != '0') return -4;
    return (long long)msg->ifm_data.ifi_obytes;
}

static int test(void) {
    long fd = bsd(97, AF_INET, SOCK_DGRAM, 0, 0, 0, 0);
    if (fd < 0) return 10;
    long long before = sent();
    if (before < 0) return (int)(10 - before);
    struct sockaddr_in peer = {.sin_len = sizeof(peer), .sin_family = AF_INET,
                               .sin_port = 0x3930, .sin_addr.s_addr = 0x0100007f};
    if (bsd(133, fd, (long)"hello", 5, 0, (long)&peer, sizeof(peer)) != 5) return 15;
    if (sent() != before + 5) return 16;
    return 0;
}

void start(void) {
    bsd(1, test(), 0, 0, 0, 0, 0);
    __builtin_trap();
}
