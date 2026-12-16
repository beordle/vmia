#ifndef _VMIA_ARPA_NAMESER_H
#define _VMIA_ARPA_NAMESER_H

#include <stdint.h>
#include <sys/types.h>

#ifdef __cplusplus
extern "C" {
#endif

#define NS_PACKETSZ  512
#define NS_MAXDNAME  1025
#define NS_MAXMSG    65535
#define NS_HFIXEDSZ  12
#define NS_QFIXEDSZ  4
#define NS_RRFIXEDSZ 10

#define C_IN    1
#define C_ANY   255

#define T_A     1
#define T_NS    2
#define T_CNAME 5
#define T_SOA   6
#define T_PTR   12
#define T_MX    15
#define T_TXT   16
#define T_AAAA  28
#define T_SRV   33
#define T_ANY   255

#define NOERROR  0
#define FORMERR  1
#define SERVFAIL 2
#define NXDOMAIN 3
#define NOTIMP   4
#define REFUSED  5

typedef struct {
    unsigned id :16;
    unsigned rd :1;
    unsigned tc :1;
    unsigned aa :1;
    unsigned opcode :4;
    unsigned qr :1;
    unsigned rcode :4;
    unsigned cd :1;
    unsigned ad :1;
    unsigned unused :1;
    unsigned ra :1;
    unsigned qdcount :16;
    unsigned ancount :16;
    unsigned nscount :16;
    unsigned arcount :16;
} HEADER;

#define GETSHORT(s, cp) do { \
    const unsigned char *t_cp = (const unsigned char *)(cp); \
    (s) = ((uint16_t)t_cp[0] << 8) | ((uint16_t)t_cp[1]); \
    (cp) += 2; \
} while (0)

#define GETLONG(l, cp) do { \
    const unsigned char *t_cp = (const unsigned char *)(cp); \
    (l) = ((uint32_t)t_cp[0] << 24) | ((uint32_t)t_cp[1] << 16) | \
          ((uint32_t)t_cp[2] << 8)  | ((uint32_t)t_cp[3]); \
    (cp) += 4; \
} while (0)

#ifdef __cplusplus
}
#endif

#endif
