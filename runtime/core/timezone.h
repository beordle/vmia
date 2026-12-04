#ifndef VMIA_CORE_TIMEZONE_H
#define VMIA_CORE_TIMEZONE_H

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define VMIA_TIMEZONE_ENV "VMIA_TZ"
enum { VMIA_TIMEZONE_SIZE = 256 };

// Apply the configured timezone only to the initial guest environment.
static inline int guest_timezone_environment(char value[VMIA_TIMEZONE_SIZE + sizeof("TZ=")]) {
    const char *timezone = getenv(VMIA_TIMEZONE_ENV);
    if (!timezone || !*timezone) return 0;
    if (strlen(timezone) >= VMIA_TIMEZONE_SIZE) return -1;
    snprintf(value, VMIA_TIMEZONE_SIZE + sizeof("TZ="), "TZ=%s", timezone);
    return 1;
}

#endif
