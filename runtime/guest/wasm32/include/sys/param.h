#ifndef _VMIA_SYS_PARAM_H
#define _VMIA_SYS_PARAM_H

#include <limits.h>
#include <sys/types.h>

#ifndef MAXPATHLEN
#define MAXPATHLEN 4096
#endif
#ifndef MIN
#define MIN(a, b) (((a) < (b)) ? (a) : (b))
#endif
#ifndef MAX
#define MAX(a, b) (((a) > (b)) ? (a) : (b))
#endif
#ifndef NBBY
#define NBBY 8
#endif

#endif
