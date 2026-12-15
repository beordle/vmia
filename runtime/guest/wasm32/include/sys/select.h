#ifndef _VMIA_SYS_SELECT_H
#define _VMIA_SYS_SELECT_H

#include <sys/time.h>
#include <sys/types.h>

#ifdef __cplusplus
extern "C" {
#endif

#define FD_SETSIZE 1024

typedef struct {
    unsigned long fds_bits[FD_SETSIZE / (8 * sizeof(unsigned long))];
} fd_set;

#define FD_ZERO(set) do { \
    for (size_t _i = 0; _i < sizeof((set)->fds_bits) / sizeof((set)->fds_bits[0]); ++_i) \
        (set)->fds_bits[_i] = 0; \
} while (0)
#define FD_SET(d, set)   do { if ((unsigned)(d) < FD_SETSIZE) (set)->fds_bits[(unsigned)(d) / (8 * sizeof(unsigned long))] |=  (1UL << ((unsigned)(d) % (8 * sizeof(unsigned long)))); } while (0)
#define FD_CLR(d, set)   do { if ((unsigned)(d) < FD_SETSIZE) (set)->fds_bits[(unsigned)(d) / (8 * sizeof(unsigned long))] &= ~(1UL << ((unsigned)(d) % (8 * sizeof(unsigned long)))); } while (0)
#define FD_ISSET(d, set) ((unsigned)(d) < FD_SETSIZE && (((set)->fds_bits[(unsigned)(d) / (8 * sizeof(unsigned long))] &  (1UL << ((unsigned)(d) % (8 * sizeof(unsigned long))))) != 0))

int select(int nfds, fd_set *readfds, fd_set *writefds, fd_set *exceptfds, struct timeval *timeout);

#ifdef __cplusplus
}
#endif

#endif
