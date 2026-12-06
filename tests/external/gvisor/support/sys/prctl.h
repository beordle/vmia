#ifndef VMIA_GVISOR_MUSL_PRCTL_H
#define VMIA_GVISOR_MUSL_PRCTL_H

// Some gVisor tests include both the Linux UAPI and musl's declaration of
// prctl(). Keep the UAPI's struct prctl_mm_map when both headers define it.
#include <linux/prctl.h>
#define prctl_mm_map vmia_musl_prctl_mm_map
#include_next <sys/prctl.h>
#undef prctl_mm_map

#endif
