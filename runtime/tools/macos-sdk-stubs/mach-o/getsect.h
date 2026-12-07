/* Declaration stub for compile checks; see tools/macos-sdk-stubs/README.md. */
#ifndef VMIA_STUB_MACH_O_GETSECT_H
#define VMIA_STUB_MACH_O_GETSECT_H

#include <stdint.h>

struct mach_header_64;
uint8_t *getsectiondata(const struct mach_header_64 *mhp, const char *segname, const char *sectname,
                        unsigned long *size);

#endif
