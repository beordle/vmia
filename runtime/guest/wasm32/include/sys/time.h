#ifndef _VMIA_SYS_TIME_H
#define _VMIA_SYS_TIME_H

#include <sys/types.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef long long suseconds_t;

struct timeval {
    time_t tv_sec;
    suseconds_t tv_usec;
};

int gettimeofday(struct timeval *tv, void *tz);
int utimes(const char *filename, const struct timeval times[2]);

#define timercmp(a, b, CMP) \
    (((a)->tv_sec == (b)->tv_sec) ? ((a)->tv_usec CMP (b)->tv_usec) : ((a)->tv_sec CMP (b)->tv_sec))

#ifdef __cplusplus
}
#endif

#include <sys/select.h>

#endif
