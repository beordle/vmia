#ifndef _VMIA_MUSL_PTHREAD_ARCH_H
#define _VMIA_MUSL_PTHREAD_ARCH_H

extern uintptr_t __vmia_tp;

static inline uintptr_t __get_tp(void) {
    return __vmia_tp;
}

#define TLS_ABOVE_TP
#define GAP_ABOVE_TP 0
#define DTP_OFFSET 0
#define MC_PC __gregs[0]

#endif
