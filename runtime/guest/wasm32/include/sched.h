#ifndef _VMIA_SCHED_H
#define _VMIA_SCHED_H

#include <stddef.h>
#include <sys/types.h>

#ifdef __cplusplus
extern "C" {
#endif

#define CPU_SETSIZE 1024
typedef struct cpu_set_t {
    unsigned long __bits[CPU_SETSIZE / (8 * sizeof(unsigned long))];
} cpu_set_t;

#define CPU_ZERO(set) do { \
    for (size_t _i = 0; _i < sizeof((set)->__bits) / sizeof((set)->__bits[0]); ++_i) \
        (set)->__bits[_i] = 0; \
} while (0)
#define CPU_SET(cpu, set)   ((set)->__bits[(unsigned)(cpu) / (8 * sizeof(unsigned long))] |=  (1UL << ((unsigned)(cpu) % (8 * sizeof(unsigned long)))))
#define CPU_CLR(cpu, set)   ((set)->__bits[(unsigned)(cpu) / (8 * sizeof(unsigned long))] &= ~(1UL << ((unsigned)(cpu) % (8 * sizeof(unsigned long)))))
#define CPU_ISSET(cpu, set) (((set)->__bits[(unsigned)(cpu) / (8 * sizeof(unsigned long))] &  (1UL << ((unsigned)(cpu) % (8 * sizeof(unsigned long))))) != 0)
static inline int __vmia_cpu_count(const cpu_set_t *set) {
    int c = 0;
    for (size_t i = 0; i < sizeof(set->__bits) / sizeof(set->__bits[0]); ++i)
        c += __builtin_popcountl(set->__bits[i]);
    return c;
}
#define CPU_COUNT(set) __vmia_cpu_count(set)

int sched_yield(void);
int sched_getaffinity(pid_t pid, size_t cpusetsize, cpu_set_t *mask);
int sched_setaffinity(pid_t pid, size_t cpusetsize, const cpu_set_t *mask);

#ifdef __cplusplus
}
#endif

#endif
