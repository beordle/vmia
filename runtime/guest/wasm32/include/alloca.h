#ifndef _VMIA_ALLOCA_H
#define _VMIA_ALLOCA_H

#ifndef alloca
#define alloca(n) __builtin_alloca(n)
#endif

#endif
