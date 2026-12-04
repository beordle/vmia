/* Declaration stub for compile checks; see tools/macos-sdk-stubs/README.md. */
#ifndef VMIA_STUB_REMOVEFILE_H
#define VMIA_STUB_REMOVEFILE_H

#include <stdint.h>

typedef struct _removefile_state *removefile_state_t;
typedef uint32_t removefile_flags_t;

#define REMOVEFILE_RECURSIVE (1 << 0)

int removefile(const char *path, removefile_state_t state, removefile_flags_t flags);

#endif
